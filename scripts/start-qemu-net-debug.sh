#!/bin/bash
# 启动 QEMU (网络 + GDB 调试模式)
# -S: 启动暂停等待 GDB
# -s: gdbserver 监听 localhost:1234
# 需要 sudo 权限
KERNEL="$HOME/kernel-dev/linux/arch/arm64/boot/Image"
INITRD="$HOME/kernel-dev/rootfs.cpio.gz"

if [ ! -f "$KERNEL" ]; then
    echo "错误: 内核镜像不存在"
    exit 1
fi
if [ ! -f "$INITRD" ]; then
    echo "错误: rootfs 不存在"
    exit 1
fi

if [ "$EUID" -ne 0 ]; then
    echo "vmnet-shared 需要 root 权限，自动 sudo..."
    exec sudo "$0" "$@"
fi

echo "============================================"
echo "  QEMU 网络调试模式"
echo "  GDB 端口: localhost:1234"
echo "  在另一个终端运行: ./gdb-connect.sh"
echo "============================================"

qemu-system-aarch64 \
    -machine virt,accel=hvf \
    -cpu host \
    -m 1024 \
    -nographic \
    -kernel "$KERNEL" \
    -initrd "$INITRD" \
    -append "console=ttyAMA0 nokaslr" \
    -nic vmnet-shared,model=virtio-net-pci \
    -s
