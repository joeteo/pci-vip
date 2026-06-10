#include <linux/module.h>
#include <linux/pci.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>

#include "vip_dma_uapi.h"

#define DRV_NAME        "vip-dma"

#define VIP_VID         0x1234
#define VIP_DID         0x600D

// BAR0 레지스터 오프셋
#define REG_ID          0x00
#define REG_STATUS      0x04
#define REG_COMMAND     0x08
#define REG_SQ_BASE_L   0x40
#define REG_SQ_BASE_H   0x44
#define REG_SQ_SIZE     0x48
#define REG_SQ_TAIL     0x4C
#define REG_SQ_HEAD     0x50
#define REG_CQ_BASE_L   0x54
#define REG_CQ_BASE_H   0x58
#define REG_CQ_SIZE     0x5C
#define REG_CQ_HEAD     0x60
#define REG_CQ_TAIL     0x64

#define VIP_CMD_RESET   (1u << 0)

// SQ/CQ 큐의 depth (슬롯 수)
#define VIP_QUEUE_DEPTH  16

// SQ 디스크립터 (DMA를 통해 장치가 직접 읽음, pci-vip-dma.c의 VipSqDesc와 동일)
struct vip_sq_desc {
    __u64 in_addr;
    __u64 out_addr;
    __u32 width;
    __u32 height;
    __u32 format;
    __u32 filter;
    __u32 param;      // Brightness 파라미터 (Bit8: Sign, Bit7:0: 절댓값 0~255)
    __u32 id;
    __u32 reserved[2];
};  // 48 bytes

// CQ 완료 엔트리 (DMA를 통해 장치가 직접 씀, pci-vip-dma.c의 VipCqDesc와 동일)
struct vip_cq_entry {
    __u32 id;
    __u32 status;
    __u32 sq_head;   // 해당 완료 시점에서 장치가 읽은 SQ 슬롯 인덱스
    __u32 phase;
};  // 16 bytes

// DMA 데이터 버퍼 풀 항목 (REQBUFS로 할당)
struct vip_buf_info {
    void       *cpu_addr;  // dma_alloc_coherent 반환 CPU 가상 주소 (앱 mmap, memcpy에 사용)
    dma_addr_t  dma_addr;  // 장치가 DMA로 접근할 물리 주소 (SQ 디스크립터에 기록)
};

// SQ 슬롯별 job 메타데이터 (IRQ 핸들러에서 out_index 조회용)
struct vip_job_meta {
    __u32 out_index;
    bool  valid;
};

// 디바이스 컨텍스트 (PCI 장치 1개당 독립적으로 동적 할당되어 관리됨)
struct vip_dev {
    struct pci_dev *pdev;
    void __iomem   *bar0;

    /* char device 관리용 멤버 */
    dev_t           devt;
    struct cdev     cdev;
    struct device  *device;

    /* 동기화 */
    struct mutex    lock;      // sleep 가능한 프로세스 컨텍스트 전용 뮤텍스
    spinlock_t      cq_lock;   // IRQ 핸들러와 공유하는 자원 보호용 스핀락
    wait_queue_head_t wq;      // poll/DQBUF 대기 큐

    /* SQ (Submission Queue): 드라이버가 작업 디스크립터를 쓰고, 장치가 DMA로 읽어감 */
    struct vip_sq_desc *sq;     // dma_alloc_coherent CPU 가상 주소
    dma_addr_t          sq_dma; // DMA 물리 주소
    __u32               sq_tail;// 드라이버의 다음 write 위치

    /* CQ (Completion Queue): 장치가 완료 엔트리를 DMA로 쓰고, IRQ 핸들러가 읽음 */
    struct vip_cq_entry *cq;
    dma_addr_t           cq_dma;
    __u32                cq_head;        // 드라이버의 다음 read 위치
    __u32                expected_phase; // 현재 기대하는 phase 비트 (초기값 1)

    /* job 메타데이터 테이블: SQ 슬롯 인덱스 → 앱 out_index 매핑 (IRQ 핸들러 조회용) */
    struct vip_job_meta jobs[VIP_QUEUE_DEPTH];

    /* 완료 결과 ring buffer: IRQ 핸들러가 채우고, DQBUF ioctl이 소비함 */
    struct vip_dqbuf done_queue[VIP_QUEUE_DEPTH];
    __u32            dq_head;
    __u32            dq_tail;
    __u32            dq_count;

    /* DMA 데이터 버퍼 풀 정보 (REQBUFS로 할당) */
    struct vip_buf_info *buf_infos;
    __u32                buf_count;
    __u32                buf_size;
};

static struct class *vip_class;
static dev_t         vip_base_devt;
static atomic_t      vip_minor = ATOMIC_INIT(0);

// MMIO BAR Read/Write 헬퍼 함수
static inline u32 vip_reg_read(struct vip_dev *v, u32 off)
{
    return ioread32(v->bar0 + off);
}

static inline void vip_reg_write(struct vip_dev *v, u32 off, u32 val)
{
    iowrite32(val, v->bar0 + off);
}

// IRQ 핸들러 (MSI 전용)
static irqreturn_t vip_dma_irq_handler(int irq, void *data)
{
    struct vip_dev *v = data;
    unsigned long flags;
    bool wakeup = false;
    
    // IRQ 컨텍스트에서는 sleep 불가이므로 mutex 대신 spinlock 사용 
    spin_lock_irqsave(&v->cq_lock, flags);

    // phase로 새 완료 엔트리를 판별하며 CQ 순회
    while (v->cq[v->cq_head].phase == v->expected_phase) {
        struct vip_cq_entry *entry = &v->cq[v->cq_head];

        // done_queue에 완료 결과 추가 (DQBUF ioctl이 소비할 때까지 보관)
        if (v->dq_count < VIP_QUEUE_DEPTH) {
            struct vip_dqbuf *d = &v->done_queue[v->dq_tail];
            d->job_id    = entry->id;
            d->out_index = v->jobs[entry->sq_head].out_index;
            d->status    = entry->status;
            v->dq_tail   = (v->dq_tail + 1) % VIP_QUEUE_DEPTH;
            v->dq_count++;
            wakeup = true;
        }

        // CQ 헤드 포인터 전진 및 한 바퀴 돌면 expected_phase 반전
        v->cq_head = (v->cq_head + 1) % VIP_QUEUE_DEPTH;
        if (v->cq_head == 0)
            v->expected_phase ^= 1;
    }

    // 처리한 CQ 슬롯을 장치에 반납 (도어벨)
    vip_reg_write(v, REG_CQ_HEAD, v->cq_head);

    spin_unlock_irqrestore(&v->cq_lock, flags);

    if (wakeup)
        wake_up_interruptible(&v->wq);

    return IRQ_HANDLED;
}

// open 콜백 함수
static int vip_dma_open(struct inode *inode, struct file *filp)
{
    struct vip_dev *v = container_of(inode->i_cdev, struct vip_dev, cdev);
    filp->private_data = v;
    return 0;
}

// release 콜백 함수 (유저가 close 시스템콜 호출 시 콜백됨)
static int vip_dma_release(struct inode *inode, struct file *filp)
{
    struct vip_dev *v = filp->private_data;
    int i;

    mutex_lock(&v->lock);

    // REQBUFS로 할당한 DMA 버퍼 풀을 해제
    if (v->buf_infos) {
        for (i = 0; i < v->buf_count; i++) {
            if (v->buf_infos[i].cpu_addr)
                dma_free_coherent(&v->pdev->dev, v->buf_size,
                                  v->buf_infos[i].cpu_addr, v->buf_infos[i].dma_addr);
        }
        kfree(v->buf_infos);
        v->buf_infos = NULL;
        v->buf_count = 0;
        v->buf_size  = 0;
    }
    mutex_unlock(&v->lock);
    return 0;
}

// mmap 콜백 함수
// offset = index * buf_size 형태로 버퍼 인덱스를 지정
// dma_alloc_coherent로 할당한 시스템 RAM DMA 버퍼를 유저 공간에 직접 매핑
static int vip_dma_mmap(struct file *filp, struct vm_area_struct *vma)
{
    struct vip_dev *v = filp->private_data;
    unsigned long offset = vma->vm_pgoff << PAGE_SHIFT;
    unsigned long size   = vma->vm_end - vma->vm_start;
    __u32 idx;

    if (!v->buf_infos)
        return -ENXIO;

    idx = offset / v->buf_size;
    if (idx >= v->buf_count || size > v->buf_size)
        return -EINVAL;

    // dma_mmap_coherent()는 DMA coherent 메모리를 유저 공간에 매핑하는 함수로
    // 내부에선 적절한 pgprot 플래그 설정과 remap_pfn_range() 호출을 통해 매핑을 수행함
    // vm_pgoff를 0으로 초기화해야 버퍼 시작부터 정상 매핑됨
    vma->vm_pgoff = 0;
    return dma_mmap_coherent(&v->pdev->dev, vma,
                             v->buf_infos[idx].cpu_addr,
                             v->buf_infos[idx].dma_addr,
                             size);
}

// poll 콜백 함수
static __poll_t vip_dma_poll(struct file *filp, poll_table *wait)
{
    struct vip_dev *v = filp->private_data;
    unsigned long flags;
    __u32 count;
    __poll_t mask = 0;

    // 이벤트 발생 시 깨어날 수 있도록 대기 큐에 등록
    poll_wait(filp, &v->wq, wait);

    spin_lock_irqsave(&v->cq_lock, flags);
    count = v->dq_count;
    spin_unlock_irqrestore(&v->cq_lock, flags);

    if (count > 0)
        mask |= EPOLLIN | EPOLLRDNORM;

    return mask;
}

// ioctl 콜백 함수
static long vip_dma_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct vip_dev *v = filp->private_data;

    if (_IOC_TYPE(cmd) != VIP_DMA_IOC_MAGIC)
        return -ENOTTY;

    mutex_lock(&v->lock);

    switch (cmd) {

    case VIP_DMA_IOCTL_GET_ID: {
        u32 id = vip_reg_read(v, REG_ID);
        if (copy_to_user((void __user *)arg, &id, sizeof(id))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }
        break;
    }

    case VIP_DMA_IOCTL_REQBUFS: {
        struct vip_reqbufs req;
        struct vip_buf_info *buf_infos;
        int i;

        if (copy_from_user(&req, (void __user *)arg, sizeof(req))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }

        // 이미 할당된 경우 재할당 거부
        if (v->buf_infos) {
            mutex_unlock(&v->lock);
            return -EBUSY;
        }

        if (req.count == 0 || req.count > 32 || req.buf_size == 0) {
            mutex_unlock(&v->lock);
            return -EINVAL;
        }

        // mmap하려면 버퍼 크기는 반드시 페이지 단위 정렬되야함
        // PAGE_ALIGN 매크로는 주어진 주소나 크기를 가장 가까운 페이지 경계로 올림 처리함
        req.buf_size = PAGE_ALIGN(req.buf_size);

        buf_infos = kcalloc(req.count, sizeof(*buf_infos), GFP_KERNEL);
        if (!buf_infos) {
            mutex_unlock(&v->lock);
            return -ENOMEM;
        }

        for (i = 0; i < req.count; i++) {
            buf_infos[i].cpu_addr = dma_alloc_coherent(&v->pdev->dev, req.buf_size, &buf_infos[i].dma_addr, GFP_KERNEL);
            if (!buf_infos[i].cpu_addr) {
                // 리턴값이 null인 경우 지금까지 할당된 버퍼 해제
                while (--i >= 0)
                    dma_free_coherent(&v->pdev->dev, req.buf_size, buf_infos[i].cpu_addr, buf_infos[i].dma_addr);
                kfree(buf_infos);
                mutex_unlock(&v->lock);
                return -ENOMEM;
            }
        }

        v->buf_infos = buf_infos;
        v->buf_count = req.count;
        v->buf_size  = req.buf_size;

        // 실제 할당 크기(PAGE_ALIGN 적용값)를 유저에게 반환
        if (copy_to_user((void __user *)arg, &req, sizeof(req))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }
        break;
    }

    case VIP_DMA_IOCTL_QBUF: {
        struct vip_qbuf qbuf;
        struct vip_sq_desc *desc;
        __u32 sq_head, sq_next;

        if (copy_from_user(&qbuf, (void __user *)arg, sizeof(qbuf))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }

        if (!v->buf_infos) {
            mutex_unlock(&v->lock);
            return -ENXIO;
        }

        if (qbuf.in_index >= v->buf_count || qbuf.out_index >= v->buf_count) {
            mutex_unlock(&v->lock);
            return -EINVAL;
        }

        // SQ 꽉 찼는지 확인 (sq_next == sq_head 이면 full)
        sq_head = vip_reg_read(v, REG_SQ_HEAD);
        sq_next = (v->sq_tail + 1) % VIP_QUEUE_DEPTH;
        if (sq_next == sq_head) {
            mutex_unlock(&v->lock);
            return -EBUSY;
        }

        // SQ 디스크립터 작성
        desc           = &v->sq[v->sq_tail];
        desc->in_addr  = v->buf_infos[qbuf.in_index].dma_addr;  // 장치가 DMA로 읽을 주소
        desc->out_addr = v->buf_infos[qbuf.out_index].dma_addr; // 장치가 DMA로 쓸 주소
        desc->width    = qbuf.width;
        desc->height   = qbuf.height;
        desc->format   = qbuf.format;
        desc->filter   = qbuf.filter;
        desc->param    = qbuf.param < 0 ?
            (0x100u | (__u32)(-qbuf.param & 0xFF))
            : (__u32)(qbuf.param & 0xFF);
        desc->id       = qbuf.job_id;

        // CQ의 sq_head를 보고 유저 버퍼의 out_index를 알아낼 수 있도록 SQ 슬롯 인덱스와 out_index 매핑 정보 기록
        v->jobs[v->sq_tail].out_index = qbuf.out_index;
        v->jobs[v->sq_tail].valid     = true;

        // sq_tail 전진 후 장치에 도어벨 (REG_SQ_TAIL 쓰기)
        v->sq_tail = sq_next;
        vip_reg_write(v, REG_SQ_TAIL, v->sq_tail);
        break;
    }

    case VIP_DMA_IOCTL_DQBUF: {
        struct vip_dqbuf result;
        unsigned long flags;

        // IRQ 핸들러와의 공유자원을 안전하게 접근하기 위해 spinlock 사용
        spin_lock_irqsave(&v->cq_lock, flags);

        // done_queue에서 완료 결과 하나를 꺼냄 (비어있으면 -EAGAIN)
        if (v->dq_count == 0) {
            spin_unlock_irqrestore(&v->cq_lock, flags);
            mutex_unlock(&v->lock);
            return -EAGAIN;
        }
        result = v->done_queue[v->dq_head];
        v->dq_head = (v->dq_head + 1) % VIP_QUEUE_DEPTH;
        v->dq_count--;
        spin_unlock_irqrestore(&v->cq_lock, flags);

        if (copy_to_user((void __user *)arg, &result, sizeof(result))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }
        break;
    }

    default:
        mutex_unlock(&v->lock);
        return -ENOTTY;
    }

    mutex_unlock(&v->lock);
    return 0;
}

static const struct file_operations vip_dma_fops = {
    .owner          = THIS_MODULE,
    .open           = vip_dma_open,
    .release        = vip_dma_release,
    .unlocked_ioctl = vip_dma_ioctl,
    .mmap           = vip_dma_mmap,
    .poll           = vip_dma_poll,
};

static int vip_dma_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct vip_dev *v;
    int ret, minor;

    // 1. PCI 장치 활성화
    ret = pci_enable_device(pdev);
    if (ret)
        return ret;

    // 2. BAR 자원 점유
    ret = pci_request_regions(pdev, DRV_NAME);
    if (ret)
        goto err_disable;

    // 3. DMA 버스 마스터 활성화 (장치가 DMA 트랜잭션을 개시할 수 있도록)
    pci_set_master(pdev);

    // 4. DMA 마스크 설정 (ARMv7 32비트 환경)
    ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (ret)
        goto err_regions;

    // 5. 디바이스 컨텍스트 동적 할당
    v = devm_kzalloc(&pdev->dev, sizeof(*v), GFP_KERNEL);
    if (!v) {
        ret = -ENOMEM;
        goto err_regions;
    }

    // 6. mutex, spinlock, wait queue 초기화
    v->pdev = pdev;
    mutex_init(&v->lock);
    spin_lock_init(&v->cq_lock);
    init_waitqueue_head(&v->wq);
    v->expected_phase = 1; // pci-vip-dma.c에서 cq_phase 초기값이 1이므로 맞춰줌

    // 7. BAR0 (MMIO 레지스터 영역) 커널 가상 주소 맵핑
    v->bar0 = pci_iomap(pdev, 0, 0);
    if (!v->bar0) {
        ret = -EIO;
        goto err_regions;
    }

    // 8. 장치 소프트 리셋
    // 이전 드라이버가 남겼을지 모를 장치의 내부 상태(포인터/phase) 초기화
    vip_reg_write(v, REG_COMMAND, VIP_CMD_RESET);

    // 9. SQ DMA 버퍼 할당 (0으로 초기화됨)
    v->sq = dma_alloc_coherent(&pdev->dev,
                               VIP_QUEUE_DEPTH * sizeof(struct vip_sq_desc),
                               &v->sq_dma, GFP_KERNEL);
    if (!v->sq) {
        ret = -ENOMEM;
        goto err_iounmap;
    }

    // 10. CQ DMA 버퍼 할당 (0으로 초기화됨)
    v->cq = dma_alloc_coherent(&pdev->dev,
                               VIP_QUEUE_DEPTH * sizeof(struct vip_cq_entry),
                               &v->cq_dma, GFP_KERNEL);
    if (!v->cq) {
        ret = -ENOMEM;
        goto err_sq;
    }

    // 11. 장치에 SQ/CQ 물리 주소 및 크기 등록
    vip_reg_write(v, REG_SQ_BASE_L, lower_32_bits(v->sq_dma));
    vip_reg_write(v, REG_SQ_BASE_H, upper_32_bits(v->sq_dma));
    vip_reg_write(v, REG_SQ_SIZE,   VIP_QUEUE_DEPTH);
    vip_reg_write(v, REG_CQ_BASE_L, lower_32_bits(v->cq_dma));
    vip_reg_write(v, REG_CQ_BASE_H, upper_32_bits(v->cq_dma));
    vip_reg_write(v, REG_CQ_SIZE,   VIP_QUEUE_DEPTH);

    // 12. MSI 인터럽트 벡터 최소/최대 1개 할당
    ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
    if (ret < 0)
        goto err_cq;

    // 13. IRQ 핸들러 등록 (MSI는 다른 장치와 IRQ 라인을 공유하지 않고, 해당 장치 전용이므로 IRQF_SHARED 플래그 설정 불필요)
    ret = request_irq(pci_irq_vector(pdev, 0), vip_dma_irq_handler, 0, DRV_NAME, v);
    if (ret)
        goto err_irq_vectors;

    // 14. Minor 번호 발급 및 char device 등록
    minor = atomic_fetch_add(1, &vip_minor);
    v->devt = MKDEV(MAJOR(vip_base_devt), minor);
    cdev_init(&v->cdev, &vip_dma_fops);
    ret = cdev_add(&v->cdev, v->devt, 1);
    if (ret)
        goto err_irq;

    // 15. /dev/vipd<N> 장치 노드 생성
    v->device = device_create(vip_class, &pdev->dev, v->devt, NULL, "vipd%d", minor);
    if (IS_ERR(v->device)) {
        ret = PTR_ERR(v->device);
        goto err_cdev;
    }

    pci_set_drvdata(pdev, v);

    dev_info(&pdev->dev, "VIP-DMA device registered as /dev/vipd%d\n", minor);
    return 0;

err_cdev:
    cdev_del(&v->cdev);
err_irq:
    free_irq(pci_irq_vector(pdev, 0), v);
err_irq_vectors:
    pci_free_irq_vectors(pdev);
err_cq:
    dma_free_coherent(&pdev->dev,
                      VIP_QUEUE_DEPTH * sizeof(struct vip_cq_entry),
                      v->cq, v->cq_dma);
err_sq:
    dma_free_coherent(&pdev->dev,
                      VIP_QUEUE_DEPTH * sizeof(struct vip_sq_desc),
                      v->sq, v->sq_dma);
err_iounmap:
    pci_iounmap(pdev, v->bar0);
err_regions:
    pci_release_regions(pdev);
err_disable:
    pci_disable_device(pdev);
    return ret;
}

static void vip_dma_remove(struct pci_dev *pdev)
{
    struct vip_dev *v = pci_get_drvdata(pdev);
    int i;

    device_destroy(vip_class, v->devt);
    cdev_del(&v->cdev);
    free_irq(pci_irq_vector(pdev, 0), v);

    // REQBUFS로 할당한 데이터 버퍼 풀 해제
    if (v->buf_infos) {
        for (i = 0; i < v->buf_count; i++) {
            if (v->buf_infos[i].cpu_addr)
                dma_free_coherent(&pdev->dev, v->buf_size,
                                  v->buf_infos[i].cpu_addr, v->buf_infos[i].dma_addr);
        }
        kfree(v->buf_infos);
    }

    dma_free_coherent(&pdev->dev,
                      VIP_QUEUE_DEPTH * sizeof(struct vip_cq_entry),
                      v->cq, v->cq_dma);
    dma_free_coherent(&pdev->dev,
                      VIP_QUEUE_DEPTH * sizeof(struct vip_sq_desc),
                      v->sq, v->sq_dma);
    pci_free_irq_vectors(pdev);
    pci_iounmap(pdev, v->bar0);
    pci_release_regions(pdev);
    pci_disable_device(pdev);
}

static const struct pci_device_id vip_dma_pci_tbl[] = {
    { PCI_DEVICE(VIP_VID, VIP_DID) },
    { 0, }
};
MODULE_DEVICE_TABLE(pci, vip_dma_pci_tbl);

static struct pci_driver vip_dma_pci_driver = {
    .name     = DRV_NAME,
    .id_table = vip_dma_pci_tbl,
    .probe    = vip_dma_probe,
    .remove   = vip_dma_remove,
};

static int __init vip_dma_init(void)
{
    int ret;

    ret = alloc_chrdev_region(&vip_base_devt, 0, 256, DRV_NAME);
    if (ret)
        return ret;

    vip_class = class_create(DRV_NAME);
    if (IS_ERR(vip_class)) {
        unregister_chrdev_region(vip_base_devt, 256);
        return PTR_ERR(vip_class);
    }

    return pci_register_driver(&vip_dma_pci_driver);
}

static void __exit vip_dma_exit(void)
{
    pci_unregister_driver(&vip_dma_pci_driver);
    class_destroy(vip_class);
    unregister_chrdev_region(vip_base_devt, 256);
}

module_init(vip_dma_init);
module_exit(vip_dma_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("JSH");
MODULE_DESCRIPTION("QEMU VIP-DMA PCI driver");
