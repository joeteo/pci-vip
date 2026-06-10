#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <poll.h>
#include <errno.h>

#include "vip_dma_uapi.h"


/**
 * PIPELINE_DEPTH: 동시에 처리할 프레임 수
 * 버퍼 배치: buf[0..PIPE-1] = 입력, buf[PIPE..2*PIPE-1] = 출력
 * 슬롯 i -> in_index=i, out_index=i+PIPELINE_DEPTH 
 */
#define PIPELINE_DEPTH  16
#define NUM_BUFS        (PIPELINE_DEPTH * 2)

static int get_filter_type(const char *name)
{
    if (strcasecmp(name, "gray")   == 0) return VIP_DMA_FILT_GRAY;
    if (strcasecmp(name, "invert") == 0) return VIP_DMA_FILT_INVERT;
    if (strcasecmp(name, "bright") == 0) return VIP_DMA_FILT_BRIGHT;
    return -1;
}

static void print_usage(const char *prog)
{
    printf("Usage: %s <dev> <in.raw> <out.raw> <w> <h> <filter> [param]\n", prog);
    printf("\nAvailable Filters:\n");
    printf("  gray   : Convert to grayscale\n");
    printf("  invert : Invert colors\n");
    printf("  bright : Adjust brightness (use [param] for intensity, e.g. 100 or -100)\n");
    printf("\nExample:\n");
    printf("  %s /dev/vipd0 test.raw out.raw 640 480 gray\n", prog);
    printf("\n");
}

int main(int argc, char *argv[])
{
    if (argc < 7) {
        print_usage(argv[0]);
        return -1;
    }

    const char *dev_path = argv[1];
    const char *in_path  = argv[2];
    const char *out_path = argv[3];
    uint32_t w      = (uint32_t)atoi(argv[4]);
    uint32_t h      = (uint32_t)atoi(argv[5]);
    int32_t  param  = (argc > 7 ? atoi(argv[7]) : 0);

    int filter = get_filter_type(argv[6]);
    if (filter < 0) {
        fprintf(stderr, "Error: Invalid filter type '%s'\n", argv[6]);
        return -1;
    }

    int ret = 0;
    int dev_fd = -1, in_fd = -1, out_fd = -1;
    void *buf_maps[NUM_BUFS];
    void *in_file_map = MAP_FAILED;

    for (int i = 0; i < NUM_BUFS; i++)
        buf_maps[i] = MAP_FAILED;

    size_t frame_size   = (size_t)w * h * 3;
    size_t actual_bufsz = 0;

    // 1. 장치 파일 열기
    dev_fd = open(dev_path, O_RDWR);
    if (dev_fd < 0) {
        perror("Error: open device failed");
        ret = -1;
        goto cleanup;
    }

    // 2. 장치 식별자 확인
    uint32_t hw_id = 0;
    if (ioctl(dev_fd, VIP_DMA_IOCTL_GET_ID, &hw_id) < 0) {
        perror("Error: GET_ID ioctl failed");
        ret = -1;
        goto cleanup;
    }
    printf("VIP Hardware ID: 0x%08X\n", hw_id);
    if (hw_id != 0xFEE1600D) {
        fprintf(stderr, "Error: VIP ID mismatch (read: 0x%08X)\n", hw_id);
        ret = -1;
        goto cleanup;
    }

    // 3. DMA 버퍼 풀 할당 (입력 PIPELINE_DEPTH개 + 출력 PIPELINE_DEPTH개)
    struct vip_reqbufs req = {
        .count    = NUM_BUFS,
        .buf_size = (uint32_t)frame_size,
    };
    if (ioctl(dev_fd, VIP_DMA_IOCTL_REQBUFS, &req) < 0) {
        perror("Error: REQBUFS ioctl failed");
        ret = -1;
        goto cleanup;
    }
    actual_bufsz = req.buf_size;

    // 4. 전체 DMA 버퍼를 유저 공간에 매핑
    for (int i = 0; i < NUM_BUFS; i++) {
        buf_maps[i] = mmap(NULL, actual_bufsz, PROT_READ | PROT_WRITE,
                           MAP_SHARED, dev_fd, (off_t)i * actual_bufsz);
        if (buf_maps[i] == MAP_FAILED) {
            fprintf(stderr, "Error: mmap buf[%d] failed: %s\n", i, strerror(errno));
            ret = -1;
            goto cleanup;
        }
    }

    // 5. 입력 RAW 파일 열기 및 크기 확인
    in_fd = open(in_path, O_RDONLY);
    if (in_fd < 0) {
        perror("Error: open input file failed");
        ret = -1;
        goto cleanup;
    }

    struct stat st;
    if (fstat(in_fd, &st) < 0) {
        perror("Error: fstat failed");
        ret = -1;
        goto cleanup;
    }

    size_t total_size   = (size_t)st.st_size;
    uint32_t total_frames = (uint32_t)(total_size / frame_size);
    if (total_frames == 0) {
        fprintf(stderr, "Error: input file too small for given resolution\n");
        ret = -1;
        goto cleanup;
    }

    printf("Input: %u frames (%ux%u, %.1f MB)\n",
           total_frames, w, h, (double)total_size / (1024 * 1024));

    in_file_map = mmap(NULL, total_size, PROT_READ, MAP_PRIVATE, in_fd, 0);
    if (in_file_map == MAP_FAILED) {
        perror("Error: mmap input file failed");
        ret = -1;
        goto cleanup;
    }

    // 6. 출력 파일 열기
    out_fd = open(out_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        perror("Error: open output file failed");
        ret = -1;
        goto cleanup;
    }

    printf("[Starting] Filter: %s, Param: %d, Pipeline: %d\n", argv[6], param, PIPELINE_DEPTH);

    // 7. 파이프라인 프레임 루프
    struct pollfd pfd = { .fd = dev_fd, .events = POLLIN };
    uint32_t next_submit  = 0;  // 다음 제출할 프레임 번호
    uint32_t next_collect = 0;  // 다음 회수할 프레임 번호
    uint32_t in_flight    = 0;  // 현재 장치에 제출했지만 아직 처리 완료 응답을 받지 못한 프레임 수

    // (1) 최대 PIPELINE_DEPTH개 선행 제출
    while (in_flight < PIPELINE_DEPTH && next_submit < total_frames) {
        uint32_t slot = next_submit % PIPELINE_DEPTH;

        memcpy(buf_maps[slot],
               (uint8_t *)in_file_map + (size_t)next_submit * frame_size,
               frame_size);

        struct vip_qbuf qbuf = {
            .in_index  = slot,
            .out_index = slot + PIPELINE_DEPTH,
            .width     = w,
            .height    = h,
            .format    = VIP_DMA_FMT_RGB24,
            .filter    = (uint32_t)filter,
            .param     = param,
            .job_id    = next_submit,
        };
        if (ioctl(dev_fd, VIP_DMA_IOCTL_QBUF, &qbuf) < 0) {
            perror("Error: QBUF ioctl failed");
            ret = -1;
            goto cleanup;
        }

        next_submit++;
        in_flight++;
    }

    // (2) poll 대기 -> 완료 회수 -> 결과 저장 -> 다음 프레임 제출 -> 반복
    while (in_flight > 0) {
        int poll_ret = poll(&pfd, 1, 5000);
        if (poll_ret <= 0) {
            fprintf(stderr, "Error: poll timeout or error (collecting frame %u)\n",
                    next_collect);
            ret = -1;
            goto cleanup;
        }

        // 완료된 프레임 모두 회수 (인터럽트 1회에 여러 CQ 엔트리가 쌓일 수 있음)
        while (1) {
            struct vip_dqbuf dqbuf;
            if (ioctl(dev_fd, VIP_DMA_IOCTL_DQBUF, &dqbuf) < 0) {
                if (errno == EAGAIN)
                    break;  // 더 이상 완료된 항목 없으면 탈출
                perror("Error: DQBUF ioctl failed");
                ret = -1;
                goto cleanup;
            }

            if (dqbuf.status != 0) {
                fprintf(stderr, "Error: Device reported error on frame %u\n",
                        dqbuf.job_id);
                ret = -1;
                goto cleanup;
            }

            // 결과 저장 (장치가 순서대로 처리하므로 순차 write)
            uint32_t out_slot = dqbuf.out_index;
            if (write(out_fd, buf_maps[out_slot], frame_size) != (ssize_t)frame_size) {
                perror("Error: write output failed");
                ret = -1;
                goto cleanup;
            }

            in_flight--;
            next_collect++;

            if (next_collect % 30 == 0 || next_collect == total_frames)
                printf("Progress: %u/%u frames\n", next_collect, total_frames);

            // 빈 슬롯에 다음 프레임 즉시 제출
            if (next_submit < total_frames) {
                uint32_t slot = next_submit % PIPELINE_DEPTH;

                memcpy(buf_maps[slot],
                       (uint8_t *)in_file_map + (size_t)next_submit * frame_size,
                       frame_size);

                struct vip_qbuf qbuf = {
                    .in_index  = slot,
                    .out_index = slot + PIPELINE_DEPTH,
                    .width     = w,
                    .height    = h,
                    .format    = VIP_DMA_FMT_RGB24,
                    .filter    = (uint32_t)filter,
                    .param     = param,
                    .job_id    = next_submit,
                };
                if (ioctl(dev_fd, VIP_DMA_IOCTL_QBUF, &qbuf) < 0) {
                    perror("Error: QBUF ioctl failed");
                    ret = -1;
                    goto cleanup;
                }

                next_submit++;
                in_flight++;
            }
        }
    }

    printf("Done! Output saved to %s (%u frames)\n", out_path, next_collect);

cleanup:
    if (in_file_map != MAP_FAILED) munmap(in_file_map, total_size);
    for (int i = NUM_BUFS - 1; i >= 0; i--) {
        if (buf_maps[i] != MAP_FAILED)
            munmap(buf_maps[i], actual_bufsz);
    }
    if (out_fd >= 0) close(out_fd);
    if (in_fd >= 0)  close(in_fd);
    if (dev_fd >= 0) close(dev_fd);
    return ret;
}
