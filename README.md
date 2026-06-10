# pci-vip: Linux PCIe Driver Development with QEMU Custom Device

QEMU 가상환경에서 커스텀 PCI 장치를 직접 만들고, 그 장치를 제어하는 리눅스 커널 드라이버와 유저 애플리케이션을 작성하는 학습 프로젝트

**장치명:** pci-vip (Virtual Image Processor) — 이미지/영상에 필터를 적용하는 가상 PCI 장치

두 가지 버전으로 구성됨:

| | v1 `pci-vip` | v2 `pci-vip-dma` |
|---|---|---|
| **인터럽트** | INTx | MSI |
| **zero-copy** | X | O |
| **데이터 버퍼** | BAR1 단일 버퍼 (in-place) | DMA 버퍼 풀 (입출력 분리) |
| **작업 제출/완료** | 레지스터 직접 설정 + IRQ wait | SQ/CQ 링 버퍼 (NVMe 방식) |
| **동시 처리** | 불가 (1개) | 가능 (N개 파이프라이닝) |

---

## 개발 환경

| 항목 | 내용 |
|---|---|
| 호스트 | x86_64 Ubuntu 22.04 |
| 게스트 | ARMv7 32-bit BusyBox 기반 최소 Linux |
| 에뮬레이터 | QEMU virt-11.0 |
| 커널 | linux-6.12.65 (multi_v7_defconfig) |
| 툴체인 | arm-none-linux-gnueabihf (Arm GNU 15.2) |

---

## 디렉토리 구조

```
vip-workspace/
├── guest/              QEMU 장치 에뮬레이션 소스
│   ├── pci-vip.c       v1 장치 (INTx + BAR mmap)
│   ├── pci-vip-dma.c   v2 장치 (DMA + MSI + SQ/CQ)
│   └── build-qemu.sh   QEMU 빌드 자동화 스크립트
├── driver/             리눅스 커널 모듈
│   ├── vip_driver.c    v1 드라이버
│   ├── vip_dma_driver.c v2 드라이버
│   ├── vip_uapi.h      v1 ioctl 헤더
│   ├── vip_dma_uapi.h  v2 ioctl 헤더
│   └── Makefile
├── app/                유저 애플리케이션
│   ├── vipctl.c        v1 제어 앱
│   ├── vipctl_dma.c    v2 제어 앱
│   └── Makefile
├── host/               테스트 입력 파일
└── run-qemu.sh         QEMU 실행 스크립트
```

---

## 사전 준비

이 프로젝트는 QEMU, Linux 커널, BusyBox rootfs를 직접 빌드한 환경을 전제로하며, 아래 워크스페이스 구조를 기준으로 설명함

```
qemu-workspace/
├── qemu/                  QEMU 소스 (직접 빌드)
├── linux-6.12.65/         ARMv7 커널 소스
├── arm-gnu-toolchain/     ARM 크로스컴파일 툴체인
├── busybox-1.36.1/        BusyBox 소스
├── rootfs/                루트 파일시스템 디렉토리
├── rootfs.cpio.gz         initramfs 이미지
└── vip-workspace/         ← 이 저장소
```

QEMU 빌드, 커널 빌드, rootfs 구성 방법은 블로그 포스트를 참고하세요. (https://eteo.tistory.com)

---

## 빌드 순서

### 1단계: QEMU 커스텀 장치 등록 (최초 1회)

QEMU 소스의 `hw/misc/Kconfig`에 추가:
```
config PCI_VIP
    bool
    default y if TEST_DEVICES
    depends on PCI

config PCI_VIP_DMA
    bool
    default y if TEST_DEVICES
    depends on PCI
```

`hw/misc/meson.build`에 추가:
```
system_ss.add(when: 'CONFIG_PCI_VIP', if_true: files('pci-vip.c'))
system_ss.add(when: 'CONFIG_PCI_VIP', if_true: files('pci-vip-dma.c'))
```

### 2단계: QEMU 빌드

```bash
cd vip-workspace/guest/
./build-qemu.sh
```

### 3단계: 드라이버 크로스컴파일

```bash
cd vip-workspace/driver/
make
```

### 4단계: 유저앱 크로스컴파일

```bash
cd vip-workspace/app/
make
```

### 5단계: 테스트 입력 파일 생성

```bash
# v1용 정지 이미지: PNG → RGB24 RAW
ffmpeg -i host/penguin.png -f rawvideo -pix_fmt rgb24 host/input_img.raw

# v2용 영상: 컬러바 패턴 5초 (640x480, 30fps)
ffmpeg -f lavfi -i testsrc2=size=640x480:rate=30 -t 5 \
       -f rawvideo -pix_fmt rgb24 host/input_vid.raw
```

---

## 실행 방법

### QEMU 부팅

```bash
cd vip-workspace/
./run-qemu.sh
```

v1 장치 2개(`/dev/vip0`, `/dev/vip1`)와 v2 장치 2개(`/dev/vipd0`, `/dev/vipd1`)가 등록되고, `vip-workspace` 디렉토리가 9p virtio로 게스트의 `hostshare`에 공유됨

### 게스트 부팅 후

```bash
mkdir -p /mnt/shared
mount -t 9p -o trans=virtio hostshare /mnt/shared

insmod /mnt/shared/driver/vip_driver.ko       # v1
insmod /mnt/shared/driver/vip_dma_driver.ko   # v2
```

### v1 테스트 (정지 이미지, 1024×1536)

```bash
cd /mnt/shared/app

./vipctl /dev/vip0 ../host/input_img.raw ../host/output_img_gray.raw     1024 1536 gray
./vipctl /dev/vip1 ../host/input_img.raw ../host/output_img_invert.raw   1024 1536 invert
./vipctl /dev/vip0 ../host/input_img.raw ../host/output_img_brighter.raw 1024 1536 bright 100
./vipctl /dev/vip1 ../host/input_img.raw ../host/output_img_darker.raw   1024 1536 bright -100
```

### v2 테스트 (영상 프레임, 640×480)

```bash
cp /mnt/shared/host/input_vid.raw /tmp/input_vid.raw

cd /mnt/shared/app
./vipctl_dma /dev/vipd0 /tmp/input_vid.raw /tmp/out_gray.raw     640 480 gray
./vipctl_dma /dev/vipd0 /tmp/input_vid.raw /tmp/out_invert.raw   640 480 invert
./vipctl_dma /dev/vipd0 /tmp/input_vid.raw /tmp/out_brighter.raw 640 480 bright 100
./vipctl_dma /dev/vipd0 /tmp/input_vid.raw /tmp/out_darker.raw   640 480 bright -100

cp /tmp/out_*.raw /mnt/shared/host/
```

### 결과 확인 (호스트에서)

```bash
# v1 정지 이미지
ffplay -f rawvideo -pixel_format rgb24 -video_size 1024x1536 host/output_img_gray.raw

# v2 영상
ffplay -f rawvideo -pixel_format rgb24 -video_size 640x480 -framerate 30 host/output_vid_gray.raw
```

---

## 장치 스펙 요약

### v1 레지스터 맵 (BAR0)

| Offset | 이름 | 접근 | 설명 |
|---|---|---|---|
| 0x00 | REG_ID | RO | 장치 식별자 (0xFEE1600D) |
| 0x04 | REG_STATUS | RO | Bit0: Busy, Bit1: Done, Bit2: Error |
| 0x08 | REG_COMMAND | RW | Bit0: Start |
| 0x0C | REG_FILTER | RW | 0: Grayscale, 1: Invert, 2: Brightness |
| 0x10 | REG_WIDTH | RW | 이미지 Width |
| 0x14 | REG_HEIGHT | RW | 이미지 Height |
| 0x18 | REG_FORMAT | RW | 0: RGB24, 1: BGR24 |
| 0x1C | REG_PARAM | RW | Brightness 파라미터 (Bit8: 부호, Bit7:0: 절댓값) |
| 0x20 | REG_IRQ_ACK | WO | INTx deassert |

BAR1: 16MB MMIO (이미지 데이터 버퍼, mmap 용)

### v2 레지스터 맵 (BAR0)

| Offset | 이름 | 접근 | 설명 |
|---|---|---|---|
| 0x00 | REG_ID | RO | 장치 식별자 (0xFEE1600D) |
| 0x08 | REG_COMMAND | WO | Bit0: RESET |
| 0x40 | REG_SQ_BASE_L/H | RW | SQ DMA 물리 주소 Low/High |
| 0x48 | REG_SQ_SIZE | RW | SQ 엔트리 수 |
| 0x4C | REG_SQ_TAIL | RW | 드라이버 도어벨 |
| 0x54 | REG_CQ_BASE_L/H | RW | CQ DMA 물리 주소 Low/High |
| 0x5C | REG_CQ_SIZE | RW | CQ 엔트리 수 |
| 0x60 | REG_CQ_HEAD | RW | 드라이버 슬롯 반납 도어벨 |

### 지원 필터

| 필터 | 값 | param | 동작 |
|---|---|---|---|
| Grayscale | 0 | - | 0.299R + 0.587G + 0.114B |
| Invert | 1 | - | 255 - value |
| Brightness | 2 | 양수/음수 | 각 채널 += param (클램핑) |

param 인코딩: `[Bit8] Sign(1=음수)`, `[Bit7:0] 절댓값`. 예) +100 → `0x064`, -100 → `0x164`