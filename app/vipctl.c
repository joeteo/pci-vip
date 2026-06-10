#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <errno.h>

#include "vip_uapi.h"

int get_filter_type(const char *name) {
    if (strcasecmp(name, "gray") == 0)   return VIP_FILT_GRAY;
    if (strcasecmp(name, "invert") == 0) return VIP_FILT_INVERT;
    if (strcasecmp(name, "bright") == 0) return VIP_FILT_BRIGHT;
    return -1;
}

void print_usage(const char *prog) {
    printf("Usage: %s <dev> <in.raw> <out.raw> <w> <h> <filter> [param]\n", prog);
    printf("\nAvailable Filters:\n");
    printf("  gray   : Convert image to grayscale\n");
    printf("  invert : Invert image colors\n");
    printf("  bright : Adjust brightness (use [param] for intensity)\n");
    printf("\nExample:\n");
    printf("  %s /dev/vip0 in.raw out.raw 640 480 gray\n", prog);
    printf("\n");
}

int main(int argc, char *argv[]) {
    if (argc < 7) {
        print_usage(argv[0]);
        return -1;
    }

    int ret = 0;
    int dev_fd = -1, in_fd = -1, out_fd = -1;

    char *dev_path = argv[1];
    char *in_path  = argv[2];
    char *out_path = argv[3];
    uint32_t w = atoi(argv[4]);
    uint32_t h = atoi(argv[5]);

    int filter = get_filter_type(argv[6]);
    if (filter < 0) {
        fprintf(stderr, "Error: Invalid filter type '%s'\n", argv[6]);
        return -1;
    }
    
    int32_t param = (argc > 7 ? atoi(argv[7]) : 0);
    size_t size = (size_t)w * h * 3; // RGB24 (3 bytes per pixel)
    uint32_t *bar1 = MAP_FAILED;
    uint32_t *in_mem = MAP_FAILED;
    void *out_mem = NULL;

    // 1. 장치 파일 및 입력 이미지 파일 열기
    dev_fd = open(dev_path, O_RDWR);
    in_fd = open(in_path, O_RDONLY);
    if (dev_fd < 0 || in_fd < 0) {
        perror("Eror: open files failed");
        ret = -1; goto cleanup;
    }

    // 2. 장치 식별자 체크 (통신 검증)
    uint32_t hw_id = 0;
    if (ioctl(dev_fd, VIP_IOCTL_GET_ID, &hw_id) < 0) {
        perror("Error: get_id ioctl failed");
        ret = -1; goto cleanup;
    }
    printf("VIP Hardware ID: 0x%08X\n", hw_id);

    if (hw_id != 0xFEE1600D) {
        fprintf(stderr, "Error: VIP ID mismatch(read: 0x%08X)\n", hw_id);
        ret = -1; goto cleanup;
    }

    // 2. 메모리 매핑 (BAR1 데이터 영역)
    bar1 = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, dev_fd, 0);
    in_mem = mmap(NULL, size, PROT_READ, MAP_PRIVATE, in_fd, 0);
    if (bar1 == MAP_FAILED || in_mem == MAP_FAILED) {
        perror("Error: mmap failed");
        ret = -1; goto cleanup;
    }

    // 3. 장치 BAR1 영역으로 데이터 전송
    printf("[1/4] Copying data to BAR1 area (%zu bytes)...\n", size);
    memcpy(bar1, in_mem, size);

    // 4. 장치 설정 및 처리 시작
    struct vip_config cfg = {
        .width = w,
        .height = h,
        .format = 0, // RGB24
        .filter = filter,
        .param = param
    };

    printf("[2/4] Start VIP Device filter processing...\n");
    if (ioctl(dev_fd, VIP_IOCTL_CONFIG, &cfg) < 0) {
        perror("Error: config ioctl failed");
        ret = -1; goto cleanup;
    }
    if (ioctl(dev_fd, VIP_IOCTL_START) < 0) {
        perror("Eror: start ioctl failed");
        ret = -1; goto cleanup;
    }

    // 5. 처리 완료 대기 (INTx 방식)
    printf("[3/4] Waiting for completion (up to 5 secs)...\n");
    struct vip_wait wait_info = { .timeout_ms = 5000 };
    if (ioctl(dev_fd, VIP_IOCTL_WAIT_DONE, &wait_info) < 0) {
        if (errno == ETIMEDOUT) {
            perror("Error: timeout occurred");
        } else {
            perror("Error: wait IOCTL failed");
        }
        ret = -1; goto cleanup;
    }

    if (wait_info.status == VIP_STATE_ERR) {
        fprintf(stderr, "Error: Hardware reported an internal error\n");
        ret = -1; goto cleanup;
    }

    // 6. 필터 프로세싱 결과 저장
    out_fd = open(out_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (out_fd >= 0) {
        printf("[4/4] Saving result to %s\n", argv[3]);

        out_mem = malloc(size);
        if (!out_mem) {
            perror("Error: malloc failed");
            ret = -1; goto cleanup;
        }

        // BAR1에서 일반 유저 RAM으로 데이터 복사
        memcpy(out_mem, bar1, size);

        if (write(out_fd, out_mem, size) != (ssize_t)size) {
            perror("Error: file write failed");
            ret = -1;
        }
    }

    // 7. 인터럽트 ACK
    ioctl(dev_fd, VIP_IOCTL_ACK_IRQ);
    printf("Process completed successfully!\n");

cleanup:
    if (out_mem != NULL) free(out_mem);  // malloc은 free로 해제
    if (in_mem != MAP_FAILED) munmap(in_mem, size); // mmap은 munmap으로 해제
    if (bar1 != MAP_FAILED) munmap(bar1, size);
    if (out_fd >= 0) close(out_fd);
    if (in_fd >= 0) close(in_fd);
    if (dev_fd >= 0) close(dev_fd);
    return ret;
}