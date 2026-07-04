#!/bin/bash
# 启动 QEMU 调试模式（等待 GDB 连接）
# -S: 启动时暂停 CPU
# -s: 开启 gdbserver，监听 localhost:1234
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

echo "QEMU 已启动，等待 GDB 连接到 localhost:1234 ..."
echo "在另一个终端运行: ./gdb-connect.sh"

qemu-system-aarch64 \
    -machine virt,accel=hvf \
    -cpu host \
    -m 1024 \
    -nographic \
    -kernel "$KERNEL" \
    -initrd "$INITRD" \
    -append "console=ttyAMA0 nokaslr" \
    -s
