#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "qom/object.h"
#include "qemu/thread.h"

#define TYPE_PCI_VIP_DEV        "pci-vip"

// Device ID
#define VIP_DEVICE_ID           0xFEE1

// BAR0 레지스터 오프셋
#define REG_ID                  0x00   // 장치 식별자 (0xFEE1600D) - RO
#define REG_STATUS              0x04   // 상태 (Bit 0: Busy, Bit 1: Done, Bit 2: Error) - RO
#define REG_COMMAND             0x08   // 제어 시작 신호 (Bit 0: Start Processing)
#define REG_FILTER              0x0C   // Filter 설정 (0: Gray, 1: Invert, 2: Brightness)
#define REG_WIDTH               0x10   // 이미지 Width
#define REG_HEIGHT              0x14   // 이미지 Height
#define REG_FORMAT              0x18   // 픽셀 포맷 (0: RGB, 1: BGR, 24-bit)
#define REG_PARAM               0x1C   // Brightness 설정 (Bit 8: sign, Bit 7-0: 0~255)
#define REG_IRQ_ACK             0x20   // 인터럽트 해제용 - WO

#define NUM_REGS                (0x24 / 4)   // 레지스터 배열 크기 (9개)

// 장치 식별자
#define VIP_IDENTIFIER          0xFEE1600DUL

// REG_STATUS bits
#define VIP_STATUS_BUSY        (1u << 0)
#define VIP_STATUS_DONE        (1u << 1)
#define VIP_STATUS_ERROR       (1u << 2)

// REG_COMMAND bits
#define VIP_CMD_START          (1u << 0)

// Filter Type
#define VIP_FILT_GRAYSCALE      0
#define VIP_FILT_INVERT         1
#define VIP_FILT_BRIGHTNESS     2

// 장치 내부 상태 관리 구조체
typedef struct VipState {
    PCIDevice pdev;         // PCIDevice 상속
    MemoryRegion mmio;      // BAR 0: 제어 및 상태 레지스터 영역
    MemoryRegion data_bar;  // BAR 1: 이미지 데이터 처리 영역

    QemuThread thread;      // 워커 스레드
    QemuMutex thr_mutex;    // 상태 동기화용 뮤텍스
    QemuCond thr_cond;      // 워커 스레드 작업 시작 신호 조건 변수
    bool stopping;          // 워커 스레드 종료 플래그

    QEMUBH *irq_bh;

    uint32_t regs[NUM_REGS];   // 내부 레지스터 값 보관 배열
} VipState;

OBJECT_DECLARE_SIMPLE_TYPE(VipState, PCI_VIP_DEV)

// 나중에 메인루프 컨텍스트에서 지연호출 하기 위한 콜백 함수
static void vip_irq_bh(void *opaque)
{
    VipState *s = opaque;
    // REG_STATUS의 Done 비트가 Set 되어있으면 INTA# assert, 아니면 deassert
    bool done = !!(s->regs[REG_STATUS / 4] & VIP_STATUS_DONE);

    pci_set_irq(&s->pdev, done);
}

// 이미지 프로세싱 알고리즘 수행
static bool vip_process_image(VipState *s) {
    uint8_t *buf = memory_region_get_ram_ptr(&s->data_bar);
    uint32_t w = s->regs[REG_WIDTH / 4];
    uint32_t h = s->regs[REG_HEIGHT / 4];
    uint32_t filter = s->regs[REG_FILTER / 4];
    uint32_t raw_param = s->regs[REG_PARAM / 4];
    int32_t param = (raw_param & 0x100) ? -(int32_t)(raw_param & 0xFF) : (int32_t)(raw_param & 0xFF);
    uint32_t format = s->regs[REG_FORMAT / 4];

    const uint32_t bytes_per_pixel = 3; // RGB or BGR만 지원
    uint32_t total_bytes = w * h * bytes_per_pixel;
    
    if (!buf || total_bytes == 0 || total_bytes > memory_region_size(&s->data_bar)) {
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
    VipState *s = opaque;
    while (1) {
        qemu_mutex_lock(&s->thr_mutex);
        // REG_COMMAND의 Bit 0이 Set 될 때까지 대기
        while (!(s->regs[REG_COMMAND / 4] & VIP_CMD_START) && !s->stopping) {
            qemu_cond_wait(&s->thr_cond, &s->thr_mutex);
        }

        if (s->stopping) {
            qemu_mutex_unlock(&s->thr_mutex);
            break;
        }

        // 1. REG_STATUS Busy 비트 설정
        s->regs[REG_STATUS / 4] = VIP_STATUS_BUSY;
        qemu_mutex_unlock(&s->thr_mutex);

        // 넘 빨리 끝나서 지연시간 500ms 추가
        g_usleep(500000);

        // 2. 이미지 처리 수행
        bool success = vip_process_image(s);

        // 3. RES_STATUS의 Busy 비트 해제, Done 비트 설정, REG_COMMAND의 Start 비트 해제, 인터럽트 발생
        qemu_mutex_lock(&s->thr_mutex);
        s->regs[REG_STATUS / 4] &= ~VIP_STATUS_BUSY;
        s->regs[REG_STATUS / 4] |= VIP_STATUS_DONE;
        if(!success)
            s->regs[REG_STATUS / 4] |= VIP_STATUS_ERROR;
        s->regs[REG_COMMAND / 4] &= ~VIP_CMD_START;
        qemu_mutex_unlock(&s->thr_mutex);
        qemu_bh_schedule(s->irq_bh);
    }
    return NULL;
}

// MMIO read 콜백 함수
static uint64_t vip_mmio_read(void *opaque, hwaddr addr, unsigned size) {
    // addr은 할당된 BAR의 시작 점을 기준으로 오프셋 바이트가 들어옴
    
    VipState *s = opaque;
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
    VipState *s = opaque;
    uint32_t index = addr / 4;
    if (index >= NUM_REGS) return;

    switch (addr) {
        // Read-Only
        case REG_ID:
        case REG_STATUS:
            break;
        case REG_COMMAND:
            qemu_mutex_lock(&s->thr_mutex);
            s->regs[index] = val;
            // Bit 0이 1이면 워커 스레드 깨움
            if (val & VIP_CMD_START) qemu_cond_signal(&s->thr_cond);
            qemu_mutex_unlock(&s->thr_mutex);
            break;

        case REG_IRQ_ACK:
            qemu_mutex_lock(&s->thr_mutex);
            // REG_STATUS의 Done 및 Error 비트 해제
            s->regs[REG_STATUS / 4] &= ~(VIP_STATUS_DONE | VIP_STATUS_ERROR);
            qemu_mutex_unlock(&s->thr_mutex);
            // IRQ 라인 deassert
            pci_set_irq(&s->pdev, 0);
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
        .max_access_size = 4
    },
};

// PCI 장치 생성 시 호출되는 초기화 함수
static void pci_vip_realize(PCIDevice *pdev, Error **errp) {
    VipState *s = PCI_VIP_DEV(pdev);

    // PCIDevice 설정 공간에 인터럽트 핀 사용 등록 (0: None, 1:INTA# ... 4:INTD#)
    pci_config_set_interrupt_pin(pdev->config, 1);

    // BAR 0: 제어 및 상태 레지스터 영역 (4KB)
    memory_region_init_io(&s->mmio, OBJECT(s), &vip_mmio_ops, s, "vip-mmio", 4 * KiB);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);

    // BAR 1: 이미지 데이터 처리 영역 (16MB)
    // BAR 0과 BAR 1 둘 다 MMIO지만 BAR 1은 memory_region_init_io() 대신 
    // memory_region_init_ram()을 써서 호스트의 RAM을 할당해 쓰는 방식으로 
    // 함수 호출 오버헤드를 줄임
    memory_region_init_ram(&s->data_bar, OBJECT(s), "vip-ram", 16 * MiB, errp);
    pci_register_bar(pdev, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->data_bar);

    // 스레드 시작
    qemu_mutex_init(&s->thr_mutex);
    qemu_cond_init(&s->thr_cond);
    qemu_thread_create(&s->thread, "vip-worker", vip_worker_thread, s, QEMU_THREAD_JOINABLE);
    s->irq_bh = qemu_bh_new(vip_irq_bh, s);
}

// PCI 장치 소멸 시 호출되는 함수
static void pci_vip_uninit(PCIDevice *pdev) {
    VipState *s = PCI_VIP_DEV(pdev);

    // 스레드 종료
    qemu_mutex_lock(&s->thr_mutex);
    s->stopping = true;
    qemu_cond_signal(&s->thr_cond);
    qemu_mutex_unlock(&s->thr_mutex);
    qemu_thread_join(&s->thread);

    qemu_bh_delete(s->irq_bh);
}

static void vip_class_init(ObjectClass *class, const void *data) {
    PCIDeviceClass *k = PCI_DEVICE_CLASS(class);
    k->realize = pci_vip_realize;
    k->exit = pci_vip_uninit;
    k->vendor_id = PCI_VENDOR_ID_QEMU;
    k->device_id = VIP_DEVICE_ID;
    k->class_id = PCI_CLASS_OTHERS;
    set_bit(DEVICE_CATEGORY_MISC, DEVICE_CLASS(class)->categories);
}

static const TypeInfo vip_types[] = {
    {
        .name          = TYPE_PCI_VIP_DEV,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(VipState),
        .class_init    = vip_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }
};

DEFINE_TYPES(vip_types)
