#!/bin/bash
# 启动 QEMU 运行内核（正常模式）
KERNEL="$HOME/kernel-dev/linux/arch/arm64/boot/Image"
INITRD="$HOME/kernel-dev/rootfs.cpio.gz"

if [ ! -f "$KERNEL" ]; then
    echo "错误: 内核镜像不存在，请先运行 build-kernel.sh"
    exit 1
fi

if [ ! -f "$INITRD" ]; then
    echo "错误: rootfs 不存在，请先运行 build-initramfs.sh"
    exit 1
fi

qemu-system-aarch64 \
    -machine virt,accel=hvf \
    -cpu host \
    -m 1024 \
    -nographic \
    -kernel "$KERNEL" \
    -initrd "$INITRD" \
    -append "console=ttyAMA0 nokaslr"
