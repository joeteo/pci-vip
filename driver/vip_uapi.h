#pragma once
#include <linux/ioctl.h>
#include <linux/types.h>

#define VIP_IOC_MAGIC           'V'

enum vip_format {
    VIP_FMT_RGB24 = 0,
    VIP_FMT_BGR24 = 1,
};

enum vip_filter {
    VIP_FILT_GRAY   = 0,
    VIP_FILT_INVERT = 1,
    VIP_FILT_BRIGHT = 2,
};

enum vip_state {
    VIP_STATE_IDLE = 0,
    VIP_STATE_BUSY = 1,
    VIP_STATE_DONE = 2,
    VIP_STATE_ERR  = 3,
};

struct vip_config {
    __u32 width;
    __u32 height;
    __u32 format;
    __u32 filter;
    __s32 param;
};

struct vip_status {
    __u32 status;
};

struct vip_wait {
    __u32 timeout_ms;
    __u32 status;
};

#define VIP_IOCTL_GET_ID        _IOR(VIP_IOC_MAGIC, 0x06, __u32)
#define VIP_IOCTL_CONFIG        _IOW(VIP_IOC_MAGIC, 0x01, struct vip_config)
#define VIP_IOCTL_START         _IO(VIP_IOC_MAGIC, 0x02)
#define VIP_IOCTL_GET_STATUS    _IOR(VIP_IOC_MAGIC, 0x03, struct vip_status)
#define VIP_IOCTL_WAIT_DONE     _IOWR(VIP_IOC_MAGIC, 0x04, struct vip_wait)
#define VIP_IOCTL_ACK_IRQ       _IO(VIP_IOC_MAGIC, 0x05)