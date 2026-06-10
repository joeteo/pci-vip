#!/usr/bin/env bash
set -e

QEMU_WORKSPACE=/home/jo/workspace/qemu-workspace
QEMU_BIN=$QEMU_WORKSPACE/qemu/build/qemu-system-arm
KERNEL=$QEMU_WORKSPACE/linux-6.12.65/arch/arm/boot/zImage
INITRD=$QEMU_WORKSPACE/rootfs.cpio.gz

MEM=2048M
MACHINE="virt,highmem=off"

# Launching QEMU
"$QEMU_BIN" \
  -M "$MACHINE" \
  -m "$MEM" \
  -kernel "$KERNEL" \
  -initrd "$INITRD" \
  -append "console=ttyAMA0" \
  -nographic \
  -device pci-vip \
  -device pci-vip \
  -device pci-vip-dma \
  -device pci-vip-dma \
  -fsdev local,id=hostshare,path=$QEMU_WORKSPACE/vip-workspace,security_model=none \
  -device virtio-9p-pci,fsdev=hostshare,mount_tag=hostshare


# mkdir -p /mnt/shared
# mount -t 9p -o trans=virtio hostshare /mnt/shared
# insmod /mnt/shared/driver/vip_driver.ko
# insmod /mnt/shared/driver/vip_dma_driver.ko
