#pragma once
#include <linux/ioctl.h>
#include <linux/types.h>

#define VIP_DMA_IOC_MAGIC  'W'

enum vip_format {
    VIP_DMA_FMT_RGB24 = 0,
    VIP_DMA_FMT_BGR24 = 1,
};

enum vip_filter {
    VIP_DMA_FILT_GRAY   = 0,
    VIP_DMA_FILT_INVERT = 1,
    VIP_DMA_FILT_BRIGHT = 2,
};

/**
 * REQBUFS: DMA 데이터 버퍼 풀 할당 요청
 * count    [in]  요청 버퍼 수
 * buf_size [in]  버퍼 1개 크기 요청값 / [out] 실제 할당 크기 (PAGE_ALIGN 적용됨)
 * mmap offset = index * buf_size 로 각 버퍼에 접근
 */
struct vip_reqbufs {
    __u32 count;
    __u32 buf_size;
};

/**
 * QBUF: 이미지 처리 작업 submit
 * in_index / out_index : REQBUFS로 할당한 버퍼 인덱스
 * param : brightness 조절값 (양수: 밝게, 음수: 어둡게, 유효범위 -255~255)
 * job_id : 앱이 지정하는 작업 식별자 (DQBUF 결과 매칭용)
 */
struct vip_qbuf {
    __u32 in_index;
    __u32 out_index;
    __u32 width;
    __u32 height;
    __u32 format;
    __u32 filter;
    __s32 param;
    __u32 job_id;
};

/**
 * DQBUF: 완료된 작업 결과 수신 (poll 후 호출)
 * status : 0 = 성공, 1 = 에러
 */
struct vip_dqbuf {
    __u32 job_id;
    __u32 out_index;
    __u32 status;
};

#define VIP_DMA_IOCTL_GET_ID    _IOR(VIP_DMA_IOC_MAGIC, 0x01, __u32)
#define VIP_DMA_IOCTL_REQBUFS   _IOWR(VIP_DMA_IOC_MAGIC, 0x02, struct vip_reqbufs)
#define VIP_DMA_IOCTL_QBUF      _IOW(VIP_DMA_IOC_MAGIC, 0x03, struct vip_qbuf)
#define VIP_DMA_IOCTL_DQBUF     _IOR(VIP_DMA_IOC_MAGIC, 0x04, struct vip_dqbuf)
