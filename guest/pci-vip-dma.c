#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "qom/object.h"
#include "qemu/thread.h"
#include "hw/pci/msi.h"

#define TYPE_PCI_VIP_DMA_DEV    "pci-vip-dma"

// Device ID
#define VIP_DMA_DEVICE_ID       0x600D

// BAR0 레지스터 오프셋
#define REG_ID                  0x00   // 장치 식별자 (0xFEE1600D) - RO
#define REG_STATUS              0x04   // 상태 (Bit0: Busy, Bit1: Error) - RO
#define REG_COMMAND             0x08   // Bit0: RESET (self-clearing) - WO

// SQ 관련 레지스터
#define REG_SQ_BASE_L           0x40   // SQ 배열 DMA 물리 주소 Low 32bit - RW
#define REG_SQ_BASE_H           0x44   // SQ 배열 DMA 물리 주소 High 32bit - RW
#define REG_SQ_SIZE             0x48   // SQ 슬롯 수 - RW
#define REG_SQ_TAIL             0x4C   // 드라이버 -> 장치 도어벨 (새 작업 추가) - RW
#define REG_SQ_HEAD             0x50   // 장치 처리 위치 - RO

// CQ 관련 레지스터
#define REG_CQ_BASE_L           0x54   // CQ 배열 DMA 물리 주소 Low 32bit - RW
#define REG_CQ_BASE_H           0x58   // CQ 배열 DMA 물리 주소 High 32bit - RW
#define REG_CQ_SIZE             0x5C   // CQ 슬롯 수 - RW
#define REG_CQ_HEAD             0x60   // 드라이버 -> 장치 도어벨 (슬롯 반납) - RW
#define REG_CQ_TAIL             0x64   // 장치 완료 위치 - RO

#define NUM_REGS                (0x68 / 4)  // 레지스터 배열 크기

#define INTERNAL_BUF_SIZE       (16 * MiB)

// 장치 식별자
#define VIP_IDENTIFIER          0xFEE1600DUL

// REG_STATUS bits
#define VIP_STATUS_BUSY         (1u << 0)
#define VIP_STATUS_ERROR        (1u << 1)

// REG_COMMAND bits
#define VIP_CMD_RESET           (1u << 0)

// Filter Type
#define VIP_FILT_GRAYSCALE      0
#define VIP_FILT_INVERT         1
#define VIP_FILT_BRIGHTNESS     2

// CQ 완료 상태
#define VIP_CQ_STATUS_OK        0
#define VIP_CQ_STATUS_ERROR     1

// SQ 디스크립터 구조체 (드라이버가 시스템 RAM에 작성, 장치가 DMA로 읽음)
// v1에서 BAR0 레지스터에 있던 필터/width/height/format/param이 이 구조체 안으로 이동
typedef struct {
    uint64_t in_addr;      // 입력 이미지 DMA 물리 주소
    uint64_t out_addr;     // 출력 이미지 DMA 물리 주소
    uint32_t width;
    uint32_t height;
    uint32_t format;       // 0: RGB24, 1: BGR24
    uint32_t filter;       // 0: Grayscale, 1: Invert, 2: Brightness
    uint32_t param;        // Brightness 파라미터 (Bit8: Sign, Bit7:0: 절댓값 0~255)
    uint32_t id;           // 작업 식별자 (드라이버가 부여, CQ에 그대로 반환됨)
    uint32_t reserved[2];  // 패딩 (64바이트 캐시라인 정렬 권장)
} VipSqDesc;               // 48 bytes

// CQ 엔트리 구조체 (장치가 DMA로 씀, 드라이버가 읽음)
typedef struct {
    uint32_t id;           // 완료된 작업 식별자 (SQ desc의 id와 동일)
    uint32_t status;       // 0: 성공, 1: 에러
    uint32_t sq_head;      // 완료 시점 장치의 SQ HEAD 위치
    uint32_t phase;        // 위상 비트 (링 한 바퀴마다 0<->1 반전, 새 엔트리 판별용)
} VipCqDesc;              // 16 bytes

// 장치 내부 상태 관리 구조체
typedef struct VipDmaState {
    PCIDevice pdev;         // PCIDevice 상속
    MemoryRegion mmio;      // BAR 0: 제어 및 큐 레지스터 영역

    QemuThread thread;      // 워커 스레드
    QemuMutex thr_mutex;    // 상태 동기화용 뮤텍스
    QemuCond thr_cond;      // 워커 스레드 작업 시작 신호 조건 변수
    bool stopping;          // 워커 스레드 종료 플래그
    bool resetting;         // RESET 요청 플래그 (abort 후 워커가 상태 초기화)

    QEMUBH *irq_bh;

    uint32_t regs[NUM_REGS];   // 내부 레지스터 값 보관 배열
    uint8_t *internal_buf;     // 장치 내부 처리용 버퍼

    // 장치가 내부적으로 관리하는 링 버퍼 상태
    uint32_t sq_head;   // 장치의 SQ 읽기 포인터 (regs[REG_SQ_HEAD/4]와 항상 동기화)
    uint32_t cq_tail;   // 장치의 CQ 쓰기 포인터 (regs[REG_CQ_TAIL/4]와 항상 동기화)
    uint32_t cq_phase;  // 현재 CQ 쓰기 위상 비트 (초기값 1, 한 바퀴마다 반전)
} VipDmaState;

OBJECT_DECLARE_SIMPLE_TYPE(VipDmaState, PCI_VIP_DMA_DEV)

// 나중에 메인루프 컨텍스트에서 지연호출 하기 위한 콜백 함수
static void vip_irq_bh(void *opaque)
{
    VipDmaState *s = opaque;

    // PCI 드라이버에 의해 MSI가 활성화되어 있는지 체크 후 벡터 0번으로 인터럽트를 통지
    // MSI는 INTx와 달리 ACK 없이 단순 메시지 전송으로 완료됨
    if (msi_enabled(&s->pdev)) {
        msi_notify(&s->pdev, 0);
    }
}

// 이미지 프로세싱 알고리즘 수행
// v2에서는 메타데이터(width/height/filter/param/format)를 SQ 디스크립터에서 직접 받음
static bool vip_process_image(VipDmaState *s, const VipSqDesc *desc) {
    uint8_t *buf = s->internal_buf;
    uint32_t w = desc->width;
    uint32_t h = desc->height;
    uint32_t filter = desc->filter;
    int32_t param = (desc->param & 0x100) ? -(int32_t)(desc->param & 0xFF) : (int32_t)(desc->param & 0xFF);
    uint32_t format = desc->format;

    const uint32_t bytes_per_pixel = 3; // RGB or BGR만 지원
    uint32_t total_bytes = w * h * bytes_per_pixel;

    if (total_bytes == 0 || total_bytes > INTERNAL_BUF_SIZE) {
        return false;
    }

    switch (filter) {
        case VIP_FILT_GRAYSCALE:
            for (uint32_t i = 0; i < total_bytes; i += 3) {
                uint8_t r, g, b;
                if (format == 0) {  // RGB
                    r = buf[i]; g = buf[i+1]; b = buf[i+2];
                } else {            // BGR
                    b = buf[i]; g = buf[i+1]; r = buf[i+2];
                }
                uint8_t gray = (uint8_t)((r * 299 + g * 587 + b * 114) / 1000);
                buf[i] = buf[i+1] = buf[i+2] = gray;
            }
            break;

        case VIP_FILT_INVERT:
            for (uint32_t i = 0; i < total_bytes; i++)
                buf[i] = ~buf[i];
            break;

        case VIP_FILT_BRIGHTNESS: {
            int32_t val = param;
            for (uint32_t i = 0; i < total_bytes; i++) {
                int32_t res = (int32_t)buf[i] + val;
                if (res > 255) res = 255;
                if (res < 0)   res = 0;
                buf[i] = (uint8_t)res;
            }
            break;
        }

        default:
            return false;
    }

    return true;
}

// 워커 스레드
static void *vip_worker_thread(void *opaque) {
    VipDmaState *s = opaque;

    while (1) {
        qemu_mutex_lock(&s->thr_mutex);

        // SQ에 새 작업이 생기거나, reset/stop 요청이 올 때까지 대기
        while (!s->stopping && !s->resetting) {
            if (s->regs[REG_SQ_TAIL / 4] != s->sq_head)
                break;
            qemu_cond_wait(&s->thr_cond, &s->thr_mutex);
        }

        if (s->stopping) {
            qemu_mutex_unlock(&s->thr_mutex);
            break;
        }

        if (s->resetting) {
            goto do_reset;
        }

        // 처리에 필요한 정보 스냅샷 (뮤텍스 보호 하에 읽음)
        uint64_t sq_base = ((uint64_t)s->regs[REG_SQ_BASE_H / 4] << 32) | s->regs[REG_SQ_BASE_L / 4];
        uint64_t cq_base = ((uint64_t)s->regs[REG_CQ_BASE_H / 4] << 32) | s->regs[REG_CQ_BASE_L / 4];
        uint32_t sq_size = s->regs[REG_SQ_SIZE / 4];
        uint32_t cq_size = s->regs[REG_CQ_SIZE / 4];
        uint32_t sq_tail_snap = s->regs[REG_SQ_TAIL / 4];
        uint32_t cur_sq_head = s->sq_head;

        // REG_STATUS Busy 비트 설정
        s->regs[REG_STATUS / 4] |= VIP_STATUS_BUSY;

        qemu_mutex_unlock(&s->thr_mutex);   // DMA 작업 동안 뮤텍스 해제

        // 스냅샷한 sq_tail까지 대기 중인 SQ 엔트리를 모두 처리
        bool any_error = false;
        while (cur_sq_head != sq_tail_snap) {
            // RESET 또는 종료 요청 시 즉시 abort
            if (s->resetting || s->stopping) break;

            // 1. SQ[cur_sq_head] 디스크립터를 Host RAM에서 DMA Read
            VipSqDesc desc;
            uint64_t desc_addr = sq_base + (uint64_t)cur_sq_head * sizeof(VipSqDesc);
            pci_dma_read(&s->pdev, desc_addr, &desc, sizeof(desc));

            // 2. 입력 이미지를 Host RAM에서 장치 내부 버퍼로 DMA Read
            uint32_t img_size = desc.width * desc.height * 3;
            bool ok = false;
            if (img_size > 0 && img_size <= INTERNAL_BUF_SIZE) {
                pci_dma_read(&s->pdev, desc.in_addr, s->internal_buf, img_size);

                // 3. 이미지 처리 수행
                ok = vip_process_image(s, &desc);

                // 4. 처리된 이미지를 장치 내부 버퍼에서 Host RAM으로 DMA Write
                if (ok) {
                    pci_dma_write(&s->pdev, desc.out_addr, s->internal_buf, img_size);
                }
            }

            // 5. CQ full인 경우 드라이버가 CQ HEAD를 전진시킬 때까지 대기
            uint32_t next_cq_tail = (s->cq_tail + 1) % cq_size;
            qemu_mutex_lock(&s->thr_mutex);
            while (next_cq_tail == s->regs[REG_CQ_HEAD / 4] && !s->resetting && !s->stopping) {
                qemu_cond_wait(&s->thr_cond, &s->thr_mutex);
            }
            if (s->resetting || s->stopping) {
                qemu_mutex_unlock(&s->thr_mutex);
                break;
            }
            qemu_mutex_unlock(&s->thr_mutex);

            // 6. CQ[cq_tail]에 완료 엔트리 기록 (DMA Write)
            VipCqDesc cq_entry = {
                .id      = desc.id,
                .status  = ok ? VIP_CQ_STATUS_OK : VIP_CQ_STATUS_ERROR,
                .sq_head = cur_sq_head,
                .phase   = s->cq_phase,
            };
            uint64_t cq_addr = cq_base + (uint64_t)s->cq_tail * sizeof(VipCqDesc);
            pci_dma_write(&s->pdev, cq_addr, &cq_entry, sizeof(cq_entry));

            // 7. SQ HEAD, CQ TAIL 포인터 전진
            cur_sq_head = (cur_sq_head + 1) % sq_size;
            s->cq_tail = (s->cq_tail + 1) % cq_size;

            // CQ가 한 바퀴 돌면 phase 비트 반전 (드라이버의 새 엔트리 판별 기준)
            if (s->cq_tail == 0) {
                s->cq_phase ^= 1;
            }

            if (!ok) any_error = true;
        }

        // 8. 레지스터 업데이트 및 MSI 발생
        qemu_mutex_lock(&s->thr_mutex);

        if (s->resetting) {
            goto do_reset;
        }

        s->sq_head = cur_sq_head;
        s->regs[REG_SQ_HEAD / 4] = cur_sq_head;
        s->regs[REG_CQ_TAIL / 4] = s->cq_tail;
        s->regs[REG_STATUS / 4] &= ~VIP_STATUS_BUSY;
        if (any_error) {
            s->regs[REG_STATUS / 4] |= VIP_STATUS_ERROR;
        }
        qemu_mutex_unlock(&s->thr_mutex);

        qemu_bh_schedule(s->irq_bh);
        continue;

do_reset:
        // thr_mutex 보유 상태에서 진입
        s->sq_head  = 0;
        s->cq_tail  = 0;
        s->cq_phase = 1;
        s->regs[REG_SQ_TAIL / 4] = 0;
        s->regs[REG_SQ_HEAD / 4] = 0;
        s->regs[REG_CQ_HEAD / 4] = 0;
        s->regs[REG_CQ_TAIL / 4] = 0;
        s->regs[REG_STATUS / 4]  = 0;
        s->regs[REG_COMMAND / 4] = 0;
        s->resetting = false;
        qemu_mutex_unlock(&s->thr_mutex);
    }
    return NULL;
}

// MMIO read 콜백 함수
static uint64_t vip_mmio_read(void *opaque, hwaddr addr, unsigned size) {
    // addr은 할당된 BAR의 시작 점을 기준으로 오프셋 바이트가 들어옴

    VipDmaState *s = opaque;
    uint32_t index = addr / 4;

    // REG_ID 접근 시
    if (addr == REG_ID) {
        return VIP_IDENTIFIER;
    }

    // 정의된 레지스터 배열 범위 내 접근 시
    if (index < NUM_REGS) {
        return s->regs[index];
    }

    // QEMU는 64비트 값을 리턴해도 드라이버가 읽기 요청한 사이즈에 맞게 잘라서 전달함
    return ~0ULL;
}

// MMIO write 콜백 함수
static void vip_mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size) {
    VipDmaState *s = opaque;
    uint32_t index = addr / 4;
    if (index >= NUM_REGS) return;

    switch (addr) {
        // Read-Only
        case REG_ID:
        case REG_STATUS:
        case REG_SQ_HEAD:
        case REG_CQ_TAIL:
            break;

        case REG_COMMAND:
            // RESET 명령이면 워커 깨워 abort 신호 전송하고, 워커가 상태 초기화 수행
            if (val & VIP_CMD_RESET) {
                qemu_mutex_lock(&s->thr_mutex);
                s->resetting = true;
                qemu_cond_signal(&s->thr_cond);
                qemu_mutex_unlock(&s->thr_mutex);
            }
            break;

        case REG_SQ_TAIL:
            // 새 SQ 엔트리가 추가 알림 (드라이버 -> 장치 도어벨)
            // 워커를 깨워 작업 처리 시작
            qemu_mutex_lock(&s->thr_mutex);
            s->regs[index] = (uint32_t)val;
            qemu_cond_signal(&s->thr_cond);
            qemu_mutex_unlock(&s->thr_mutex);
            break;

        case REG_CQ_HEAD:
            // CQ 슬롯 소비 완료 알림 (드라이버 -> 장치 도어벨)
            // CQ full 상태로 대기 중인 워커를 깨움
            qemu_mutex_lock(&s->thr_mutex);
            s->regs[index] = (uint32_t)val;
            qemu_cond_signal(&s->thr_cond);
            qemu_mutex_unlock(&s->thr_mutex);
            break;

        default:
            s->regs[index] = (uint32_t)val;
            break;
    }
}

static const MemoryRegionOps vip_mmio_ops = {
    .read = vip_mmio_read,
    .write = vip_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    // 구현한 콜백의 실제 데이터 처리 사이즈 범위
    // 이 범위 미만 또는 초과 사이즈로 접근 시 QEMU가 자동으로 병합하거나 쪼개서 콜백 호출함
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4
    },
    // 접근 유효성 체크 범위, 생략 가능함
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8
    },
};

// PCI 장치 생성 시 호출되는 초기화 함수
static void pci_vip_dma_realize(PCIDevice *pdev, Error **errp) {
    VipDmaState *s = PCI_VIP_DMA_DEV(pdev);

    // MSI 인터럽트 초기화 (벡터번호는 장치별로 0부터 시작하며, 1개만 사용함)
    if (msi_init(pdev, 0, 1, true, false, errp)) {
        return;
    }

    // BAR 0: 제어 및 상태(큐 설정 포함) 레지스터 영역 (4KB)
    memory_region_init_io(&s->mmio, OBJECT(s), &vip_mmio_ops, s, "vip-mmio", 4 * KiB);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);

    // 내부 작업용 버퍼 16MB 동적 할당
    s->internal_buf = g_malloc0(INTERNAL_BUF_SIZE);

    // CQ phase 초기값 1로 설정 (드라이버가 CQ를 0으로 초기화하므로 1이어야 새 엔트리로 인식됨)
    s->cq_phase = 1;

    // 워커 스레드 시작
    qemu_mutex_init(&s->thr_mutex);
    qemu_cond_init(&s->thr_cond);
    qemu_thread_create(&s->thread, "vip-worker", vip_worker_thread, s, QEMU_THREAD_JOINABLE);
    s->irq_bh = qemu_bh_new(vip_irq_bh, s);
}

// PCI 장치 소멸 시 호출되는 함수
static void pci_vip_dma_uninit(PCIDevice *pdev) {
    VipDmaState *s = PCI_VIP_DMA_DEV(pdev);

    // 스레드 종료
    qemu_mutex_lock(&s->thr_mutex);
    s->stopping = true;
    qemu_cond_signal(&s->thr_cond);
    qemu_mutex_unlock(&s->thr_mutex);
    qemu_thread_join(&s->thread);

    qemu_bh_delete(s->irq_bh);
    g_free(s->internal_buf);
    msi_uninit(pdev);
}

static void vip_dma_class_init(ObjectClass *class, const void *data) {
    PCIDeviceClass *k = PCI_DEVICE_CLASS(class);
    k->realize = pci_vip_dma_realize;
    k->exit = pci_vip_dma_uninit;
    k->vendor_id = PCI_VENDOR_ID_QEMU;
    k->device_id = VIP_DMA_DEVICE_ID;
    k->class_id = PCI_CLASS_OTHERS;
    set_bit(DEVICE_CATEGORY_MISC, DEVICE_CLASS(class)->categories);
}

static const TypeInfo vip_types[] = {
    {
        .name          = TYPE_PCI_VIP_DMA_DEV,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(VipDmaState),
        .class_init    = vip_dma_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }
};

DEFINE_TYPES(vip_types)
