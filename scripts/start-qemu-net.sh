#!/bin/bash
# 启动 QEMU (带 vmnet-shared 桥接网络)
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

echo "启动 QEMU (vmnet-shared 桥接网络)..."
echo "VM 启动后会通过 DHCP 获取 IP，可从 macOS ping 该 IP"

qemu-system-aarch64 \
    -machine virt,accel=hvf \
    -cpu host \
    -m 1024 \
    -nographic \
    -kernel "$KERNEL" \
    -initrd "$INITRD" \
    -append "console=ttyAMA0 nokaslr" \
    -nic vmnet-shared,model=virtio-net-pci
