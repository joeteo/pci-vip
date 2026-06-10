QEMU_WORKSPACE	=/home/jo/workspace/qemu-workspace
CROSS_COMPILE   ?= $(QEMU_WORKSPACE)/arm-gnu-toolchain/bin/arm-none-linux-gnueabihf-
CC := $(CROSS_COMPILE)gcc

CFLAGS := -Wall -O2

all: vipctl vipctl_dma

vipctl: vipctl.c vip_uapi.h
	$(CC) $(CFLAGS) -o $@ vipctl.c

vipctl_dma: vipctl_dma.c vip_dma_uapi.h
	$(CC) $(CFLAGS) -o $@ vipctl_dma.c

clean:
	rm -f vipctl vipctl_dma

# cd /mnt/shared/app
# ./vipctl /dev/vip0 ../host/input.raw ../host/output_gray.raw 1024 1536 gray
# ./vipctl /dev/vip1 ../host/input.raw ../host/output_invert.raw 1024 1536 invert
# ./vipctl /dev/vip0 ../host/input.raw ../host/output_brighter.raw 1024 1536 bright 100
# ./vipctl /dev/vip1 ../host/input.raw ../host/output_darker.raw 1024 1536 bright -100

# mkdir /tmp

# cp /mnt/shared/host/input_vid.raw /tmp/input_vid.raw

# /mnt/shared/app/vipctl_dma /dev/vipd0 /tmp/input_vid.raw /tmp/output_vid_gray.raw 640 480 gray
# cp /tmp/output_vid_gray.raw /mnt/shared/host/
# rm /tmp/output_vid_gray.raw
# ffplay -f rawvideo -pixel_format rgb24 -video_size 640x480 -framerate 30 output_vid_gray.raw

# /mnt/shared/app/vipctl_dma /dev/vipd0 /tmp/input_vid.raw /tmp/output_vid_invert.raw 640 480 invert
# cp /tmp/output_vid_invert.raw /mnt/shared/host/
# rm /tmp/output_vid_invert.raw
# ffplay -f rawvideo -pixel_format rgb24 -video_size 640x480 -framerate 30 output_vid_invert.raw

# /mnt/shared/app/vipctl_dma /dev/vipd0 /tmp/input_vid.raw /tmp/output_vid_brighter.raw 640 480 bright 100
# cp /tmp/output_vid_brighter.raw /mnt/shared/host/
# rm /tmp/output_vid_brighter.raw
# ffplay -f rawvideo -pixel_format rgb24 -video_size 640x480 -framerate 30 output_vid_brighter.raw

# /mnt/shared/app/vipctl_dma /dev/vipd0 /tmp/input_vid.raw /tmp/output_vid_darker.raw 640 480 bright -100
# cp /tmp/output_vid_darker.raw /mnt/shared/host/
# rm /tmp/output_vid_darker.raw
# ffplay -f rawvideo -pixel_format rgb24 -video_size 640x480 -framerate 30 output_vid_darker.raw