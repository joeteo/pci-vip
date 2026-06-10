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
#include <linux/io.h>
#include <linux/mm.h>

#include "vip_uapi.h"

#define DRV_NAME     "vip"

#define VIP_VID      0x1234
#define VIP_DID      0xFEE1

// VIP BAR0 레지스터 오프셋
#define REG_ID       0x00
#define REG_STATUS   0x04
#define REG_COMMAND  0x08
#define REG_FILTER   0x0C
#define REG_WIDTH    0x10
#define REG_HEIGHT   0x14
#define REG_FORMAT   0x18
#define REG_PARAM    0x1C
#define REG_IRQ_ACK  0x20

#define VIP_ST_BUSY  (1u << 0)
#define VIP_ST_DONE  (1u << 1)
#define VIP_ST_ERR   (1u << 2)
#define VIP_CMD_START (1u << 0)

// 디바이스 컨텍스트
// 드라이버에서 해당 장치 인스턴스를 관리하기 위해 필요한 모든 상태 정보와 커널 객체를 포함한 구조체
// 동적할당으로 PCI 장치 1개당 독립적으로 생성됨
struct vip_dev {
    struct pci_dev *pdev;         // 커널이 인식한 PCI 장치 정보를 담고 있는 구조체 포인터

    void __iomem *bar0;           // BAR0 MMIO 레지스터에 접근하기 위해 커널 가상 주소 공간에 맵핑한 주소 포인터

    /* BAR1 접근용 멤버 */
    resource_size_t bar1_phys;    // BAR1 mmap 처리를 위한 물리 주소
    resource_size_t bar1_len;     // BAR1 mmap 처리를 위한 길이

    /* char device 관리용 멤버*/
    dev_t devt;                   // 해당 장치에 할당된 Major/Minor 번호
    struct cdev cdev;             // 이 장치를 캐릭터 디바이스로 등록하기 위한 객체
    struct device *device;        // 장치 노드를 생성하고 관리하기 위한 구조체

    /* 동기화 및 이벤트 처리용 멤버 */
    struct mutex lock;            // 여러 프로세스가 동시에 ioctl을 호출해 동시에 레지스터에 건드리는 상황을 보호하기 위한 뮤텍스
    wait_queue_head_t wq;         // 밑의 done과 함께 장치의 작업이 끝날 때까지 유저 프로세스를 잠재웠다가 깨우는 용도로 쓰임
    atomic_t done;
};

// 클래스(/sys/class/vip 디렉토리)를 관리하는 구조체
// 모든 vip 장치는 이 클래스 아래 소속됨
static struct class *vip_class;

// 할당 받은 장치 번호의 시작점을 저장
// [31:20]은 Major 번호, [19:0]은 Minor 번호
static dev_t vip_base_devt;

// 장치가 발견될 때마다 0, 1, 2... 순서대로 부여할 Minor 번호 카운터
static atomic_t vip_minor = ATOMIC_INIT(0);

// VIP 상태 레지스터 값을 단일 상태(enum vip_state)로 변환
static enum vip_state vip_status_reg_to_state(u32 status)
{
    if (status & VIP_ST_ERR)
        return VIP_STATE_ERR;

    if (status & VIP_ST_BUSY)
        return VIP_STATE_BUSY;

    if (status & VIP_ST_DONE)
        return VIP_STATE_DONE;

    return VIP_STATE_IDLE;
}

// MMIO BAR Read 헬퍼 함수
static inline u32 vip_reg_read(struct vip_dev *v, u32 off)
{
    return ioread32(v->bar0 + off);
}

// MMIO BAR Write 헬퍼 함수
static inline void vip_reg_write(struct vip_dev *v, u32 off, u32 val)
{
    iowrite32(val, v->bar0 + off);
}

// IRQ 핸들러
static irqreturn_t vip_irq_handler(int irq, void *data)
{
    printk("irq handler called\n");

    // 두 번째 인자로 request_irq 등록 시 넘겨준 컨텍스트 포인터가 넘어옴
    struct vip_dev *v = data;
    u32 st = vip_reg_read(v, REG_STATUS);

    // 1. STATUS 레지스터 DONE 비트가 Set 되어있는지 확인
    if (!(st & VIP_ST_DONE))
        return IRQ_NONE;

    // 2. 장치에 INTx Ack 신호를 보내서 하드웨어 인터럽트 라인 해제
    vip_reg_write(v, REG_IRQ_ACK, 1);

    // 3. 내부 done 플래그 설정 및 대기 중인 프로세스 깨우기
    atomic_set(&v->done, 1);
    wake_up_interruptible(&v->wq);
    return IRQ_HANDLED;
}

// open 콜백 함수
static int vip_open(struct inode *inode, struct file *filp)
{
    // container_of() 매크로를 사용하여 inode 내의 cdev 주소를 이용해, 이를 포함하고 있는 
    // vip_dev 구조체의 시작 주소를 계산해 가져옴
    struct vip_dev *v = container_of(inode->i_cdev, struct vip_dev, cdev);

    // 이후 다른 fops 콜백 함수에서 꺼내 쓸 수 있도록 private_data에 보관
    filp->private_data = v;
    return 0;
}

// release 콜백 함수
static int vip_release(struct inode *inode, struct file *filp)
{
    return 0;
}

// mmap 콜백 함수
static int vip_mmap(struct file *filp, struct vm_area_struct *vma)
{
    struct vip_dev *v = filp->private_data;

    // vma에는 커널이 유저 공간에 미리 할당한 가상 메모리 영역 정보가 넘어옴
    
    // size는 유저가 mmap(NULL, size, ...)으로 요청한 크기임
    unsigned long size = vma->vm_end - vma->vm_start;

    // PFN(Page Frame Number) : 물리 주소를 페이지 단위(보통 4KB)로 나눈 번호
    // PAGE_SHIFT는 커널에 정의된 시스템 상수임 PAGE_SIZE를 출력하면 페이지의 실제 크기를 알 수 있음

    // 1. 물리 주소를 PFN으로 변환
    unsigned long pfn  = v->bar1_phys >> PAGE_SHIFT;

    if (size > v->bar1_len)
        return -EINVAL;

    // 2. VMA 캐시 정책 및 플래그 설정
    vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
    vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);

    // 3. 유저 가상 주소와 장치 물리 주소를 연결
    if (remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot))
        return -EAGAIN;

    return 0;
}

// poll 콜백 함수
static __poll_t vip_poll(struct file *filp, poll_table *wait)
{
    struct vip_dev *v = filp->private_data;
    __poll_t mask = 0;

    // 1. poll_table 대기 큐에 등록
    // 당장 조건이 맞지 않더라도 나중에 wake_up이 발생하면 커널이 이 프로세스를 다시 깨워 poll을 수행하도록 예약함
    poll_wait(filp, &v->wq, wait);

    // 2. 내부 done 플래그가 set되어 있으면 읽을 데이터가 있음을 뜻하는 비트마스크 설정
    if (atomic_read(&v->done))
        mask |= POLLIN | POLLRDNORM;

    // 3. 현재 비트마스크 반환 (0이면 아무 이벤트도 없었다는 뜻)
    return mask;

    // 1차 호출에서 0이 리턴되면 커널을 유저 프로세스를 잠재우고, 이후 wake_up_interruptible(&v->wq)이 호출되면
    // 커널이 프로세스를 깨운 뒤 wait 인자에는 NULL을 담아서 다시 한번 vip_poll 함수를 호출하고 시스템 콜을 종료함
}

// ioctl 콜백 함수
static long vip_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct vip_dev *v = filp->private_data;

    // 유효한 명령인지 검사
    if (_IOC_TYPE(cmd) != VIP_IOC_MAGIC)
        return -ENOTTY;

    // 뮤텍스 락
    mutex_lock(&v->lock);

    switch (cmd) {

    case VIP_IOCTL_GET_ID: {
        u32 id = vip_reg_read(v, REG_ID);
        // 커널 데이터를 유저 메모리 공간으로 복사
        if (copy_to_user((void __user *)arg, &id, sizeof(id))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }
        break;
    }

    case VIP_IOCTL_CONFIG: {
        struct vip_config cfg;

        // 유저 데이터를 커널 공간으로 복사
        if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }

        // 이미지 프로세싱 관련 메타데이터를 장치 레지스터에 씀
        vip_reg_write(v, REG_WIDTH,  cfg.width);
        vip_reg_write(v, REG_HEIGHT, cfg.height);
        vip_reg_write(v, REG_FORMAT, cfg.format);
        vip_reg_write(v, REG_FILTER, cfg.filter);
        vip_reg_write(v, REG_PARAM,  cfg.param < 0
            ? (0x100u | (u32)(-cfg.param & 0xFF))
            : (u32)(cfg.param & 0xFF));
        break;
    }

    case VIP_IOCTL_START:
        atomic_set(&v->done, 0);
        vip_reg_write(v, REG_COMMAND, VIP_CMD_START);
        break;

    case VIP_IOCTL_GET_STATUS: {
        struct vip_status st = {
            .status = vip_status_reg_to_state(vip_reg_read(v, REG_STATUS)),
        };
        if (copy_to_user((void __user *)arg, &st, sizeof(st))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }
        break;
    }

    case VIP_IOCTL_WAIT_DONE: {
        struct vip_wait w;
        long ret;

        if (copy_from_user(&w, (void __user *)arg, sizeof(w))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }

        // 대기(Sleep)에 들어가기 전 반드시 뮤텍스 해제
        mutex_unlock(&v->lock);

        if (w.timeout_ms == 0) {
            // 인터럽트 핸들러가 wake_up을 호출할 때까지 무기한 대기
            ret = wait_event_interruptible(v->wq, atomic_read(&v->done));
        } else {
            // 유저가 요청한 시간(ms) 동안 대기
            ret = wait_event_interruptible_timeout(v->wq, atomic_read(&v->done), msecs_to_jiffies(w.timeout_ms));
        }

        // 다시 뮤텍스 락
        mutex_lock(&v->lock); 

        if (ret == 0) { mutex_unlock(&v->lock); return -ETIMEDOUT; }
        if (ret < 0)  { mutex_unlock(&v->lock); return ret; }

        w.status = vip_status_reg_to_state(vip_reg_read(v, REG_STATUS));

        if (copy_to_user((void __user *)arg, &w, sizeof(w))) {
            mutex_unlock(&v->lock);
            return -EFAULT;
        }
        break;
    }

    case VIP_IOCTL_ACK_IRQ:
        vip_reg_write(v, REG_IRQ_ACK, 1);
        atomic_set(&v->done, 0);
        break;

    default:
        mutex_unlock(&v->lock);
        return -ENOTTY;
    }

    // 뮤텍스 언락, 각 분기에서 리턴 시에도 반드시 뮤텍스를 해제해야 함
    mutex_unlock(&v->lock);
    return 0;
}

// 유저 공간의 시스템 콜과 드라이버 함수를 연결하는 file_operations 구조체
static const struct file_operations vip_fops = {
    .owner          = THIS_MODULE,
    .open           = vip_open,
    .release        = vip_release,
    .unlocked_ioctl = vip_ioctl,
    .mmap           = vip_mmap,
    .poll           = vip_poll,
};

// 등록된 ID 테이블과 일치하는 PCI 장치를 찾았을 때 호출되는 probe 함수)
static int vip_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct vip_dev *v;
    int ret, minor;

    // 1. PCI 장치 활성화
    ret = pci_enable_device(pdev);
    if (ret)
        return ret;

    // 2. BAR 자원 점유
    // 다른 드라이버가 이 장치의 BAR 영역을 사용하지 못하도록 함
    ret = pci_request_regions(pdev, DRV_NAME);
    if (ret)
        goto err_disable;

    // 3. 디바이스 컨텍스트 동적 할당
    v = devm_kzalloc(&pdev->dev, sizeof(*v), GFP_KERNEL);
    if (!v) {
        ret = -ENOMEM;
        goto err_regions;
    }

    // 4. 디바이스 컨텍스트 내부 변수 초기화
    v->pdev = pdev;
    mutex_init(&v->lock);
    init_waitqueue_head(&v->wq);
    atomic_set(&v->done, 0);

    // 5. BAR0(MMIO) 물리 주소를 커널 가상 공간 주소로 변환하여 접근 가능하게 함
    v->bar0 = pci_iomap(pdev, 0, 0);
    if (!v->bar0) {
        ret = -EIO;
        goto err_regions;
    }

    // 6. BAR1 mmap 처리를 위해 물리 주소 시작점과 길이를 기록
    v->bar1_phys = pci_resource_start(pdev, 1);
    v->bar1_len  = pci_resource_len(pdev, 1);

    // 7. 인터럽트 핸들러 등록
    ret = request_irq(pdev->irq, vip_irq_handler, IRQF_SHARED, DRV_NAME, v);
    if (ret)
        goto err_iounmap;

    // 8. 새로운 Minor 번호를 발급하고 Major 번호랑 합쳐 디바이스 컨텍스트 내에 저장함
    minor = atomic_fetch_add(1, &vip_minor);
    v->devt = MKDEV(MAJOR(vip_base_devt), minor);

    // 9. char device 구조체 초기화 및 file_operations 구조체와 연결
    cdev_init(&v->cdev, &vip_fops);

    // 10. 커널에 char device 등록
    ret = cdev_add(&v->cdev, v->devt, 1);
    if (ret)
        goto err_irq;

    // 11. device_create()를 통해 /dev/vip* 장치 노드 생성
    v->device = device_create(vip_class, &pdev->dev, v->devt, NULL, "vip%d", minor);
    if (IS_ERR(v->device)) {
        ret = PTR_ERR(v->device);
        goto err_cdev;
    }

    // 12. pdev 객체에 드라이버 데이터(디바이스 컨텍스트)를 연결해 둠
    pci_set_drvdata(pdev, v);

    // 커널 메시지 출력
    dev_info(&pdev->dev, "VIP device registered as /dev/vip%d\n", minor);
    return 0;

    // 도중에 에러 발생 시 할당한 자원 해제
err_cdev:
    cdev_del(&v->cdev);
err_irq:
    free_irq(pdev->irq, v);
err_iounmap:
    pci_iounmap(pdev, v->bar0);
err_regions:
    pci_release_regions(pdev);
err_disable:
    pci_disable_device(pdev);
    return ret;
}

// 장치가 제거되거나 드라이버가 언로드될 때 호출되는 remove 함수
static void vip_remove(struct pci_dev *pdev)
{
    // 디바이스 컨텍스트 포인터 가져옴
    struct vip_dev *v = pci_get_drvdata(pdev);

    // probe에서 수행한 자원 할당의 역순으로 해제를 진행함

    // 1. 장치 노드 제거
    device_destroy(vip_class, v->devt);

    // 2. char device 등록 해제
    cdev_del(&v->cdev);

    // 3. 인터럽트 핸들러 해제
    free_irq(pdev->irq, v);

    // 4. BAR0 MMIO 맵핑 해제
    pci_iounmap(pdev, v->bar0);

    // 5. BAR 사용 요청 해제
    pci_release_regions(pdev);

    // 6. PCI 장치 비활성화
    pci_disable_device(pdev);
}

// PCI ID 테이블
static const struct pci_device_id vip_pci_tbl[] = {
    { PCI_DEVICE(VIP_VID, VIP_DID) },
    { 0, }
};
MODULE_DEVICE_TABLE(pci, vip_pci_tbl);

// PCI 드라이버 구조체
static struct pci_driver vip_pci_driver = {
    .name     = DRV_NAME,       // 드라이버 식별 문자열
    .id_table = vip_pci_tbl,    // 이 드라이버가 지원하는 장치 ID 리스트
    .probe    = vip_probe,      // 장치가 발견되었을 때 호출되는 초기화 함수
    .remove   = vip_remove,     // 장치가 제거되거나 드라이버 언로드 시 호출되는 해제 함수
};

// 모듈이 커널에 로드될 때 호출되는 __init 함수
static int __init vip_init(void)
{
    int ret;

    // 1. 장치 번호 할당
    // Major 번호를 할당 받고 0번부터 최대 256까지의 Minor 번호를 사용할 수 있도록 예약
    ret = alloc_chrdev_region(&vip_base_devt, 0, 256, DRV_NAME);
    if (ret)
        return ret;

    // 2. 장치 클래스 생성
    // /sys/class/DRV_NAME 디렉토리가 생성됨
    vip_class = class_create(DRV_NAME);
    if (IS_ERR(vip_class)) {
        unregister_chrdev_region(vip_base_devt, 256);
        return PTR_ERR(vip_class);
    }

    // 3. PCI 드라이버 등록
    return pci_register_driver(&vip_pci_driver);
}

// 모듈이 제거될 때 호출되는 __exit 함수
static void __exit vip_exit(void)
{
    // __init 함수의 역순으로 자원 해제

    // PCI 드라이버 등록 해제
    pci_unregister_driver(&vip_pci_driver);
    // 클래스 제거 및 장치 Major 번호 반납
    class_destroy(vip_class);
    unregister_chrdev_region(vip_base_devt, 256);
}

module_init(vip_init);
module_exit(vip_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("JSH");
MODULE_DESCRIPTION("QEMU VIP PCI driver");
