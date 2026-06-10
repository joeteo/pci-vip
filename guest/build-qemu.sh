#!/usr/bin/env bash
set -e 

SRC_FILES=("pci-vip.c" "pci-vip-dma.c")
QEMU_HW_MISC="../../qemu/hw/misc"
QEMU_BUILD="../../qemu/build"

CURRENT_DIR="$(pwd)"

# Copy SRC_FILE to QEMU_HW_MISC dir
for f in "${SRC_FILES[@]}"; do
  cp "$f" "$QEMU_HW_MISC/"
done

# Move to QEMU build dir
cd "$QEMU_BUILD"

# Build QEMU
make -j"$(nproc)"
