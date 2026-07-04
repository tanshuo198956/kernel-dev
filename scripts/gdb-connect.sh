#!/bin/bash
# 连接 GDB 到 QEMU 进行内核调试
VMLINUX="$HOME/kernel-dev/linux/vmlinux"

if [ ! -f "$VMLINUX" ]; then
    echo "错误: vmlinux 不存在，请先编译内核"
    exit 1
fi

GDB="gdb"

echo "连接到 QEMU gdbserver (localhost:1234)..."
echo ""
echo "常用网络调试断点:"
echo "  break icmp_rcv         -- ICMP 收包 (ping)"
echo "  break ip_rcv           -- IP 层收包"
echo "  break netif_receive_skb -- 网卡收包入口"
echo "  break tcp_v4_rcv       -- TCP 收包"
echo ""

$GDB "$VMLINUX" \
    -ex "set architecture aarch64" \
    -ex "target remote :1234" \
    -ex "break start_kernel" \
    -ex "continue"
