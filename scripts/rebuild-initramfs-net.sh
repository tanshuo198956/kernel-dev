#!/bin/bash
# 重建含网络配置的 initramfs
set -e

BUSYBOX_DIR="$HOME/kernel-dev/busybox"
INITRAMFS_DIR="$HOME/kernel-dev/initramfs"
OUTPUT="$HOME/kernel-dev/rootfs.cpio.gz"
PROXY="http://127.0.0.1:6789"

mkdir -p "$INITRAMFS_DIR"

echo "=== 通过 Podman 重建带网络的 initramfs ==="
HTTPS_PROXY=$PROXY HTTP_PROXY=$PROXY podman run --rm \
    -v "$BUSYBOX_DIR":/busybox:z \
    -v "$INITRAMFS_DIR":/initramfs:z \
    -v "$HOME/kernel-dev":/output:z \
    --platform linux/arm64 \
    docker.io/library/gcc:14 \
    bash -c '
        set -e
        apt-get update -qq && apt-get install -y -qq cpio > /dev/null 2>&1

        # 如果 busybox 没编译过，先编译
        if [ ! -f /busybox/busybox ]; then
            cd /busybox
            make clean > /dev/null 2>&1 || true
            make defconfig
            sed -i "s/# CONFIG_STATIC is not set/CONFIG_STATIC=y/" .config
            sed -i "s/CONFIG_TC=y/# CONFIG_TC is not set/" .config
            sed -i "s/CONFIG_WERROR=y/# CONFIG_WERROR is not set/" .config
            make oldconfig < /dev/null
            make -j$(nproc)
        fi

        rm -rf /initramfs/*
        cd /busybox && make CONFIG_PREFIX=/initramfs install

        cd /initramfs
        mkdir -p proc sys dev etc tmp run var usr/share/udhcpc

        # udhcpc 默认脚本
        cat > usr/share/udhcpc/default.script << "DHCPEOF"
#!/bin/sh
case "$1" in
    bound|renew)
        ip addr flush dev "$interface"
        ip addr add "$ip/$mask" dev "$interface"
        if [ -n "$router" ]; then
            ip route add default via "$router"
        fi
        if [ -n "$dns" ]; then
            echo "nameserver $dns" > /etc/resolv.conf
        fi
        ;;
esac
DHCPEOF
        chmod +x usr/share/udhcpc/default.script

        # init 脚本 — 带网络
        cat > init << "INITEOF"
#!/bin/sh
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev
mkdir -p /dev/pts
mount -t devpts none /dev/pts

echo "============================================"
echo "  Linux Kernel Debug Environment (Network)"
echo "============================================"

# 配置网络
echo "[*] Configuring network..."
ip link set lo up
ip link set eth0 up

# 尝试 DHCP 获取 IP (vmnet-shared 提供 DHCP)
udhcpc -i eth0 -s /usr/share/udhcpc/default.script -q 2>/dev/null

# 显示网络信息
echo "[*] Network configured:"
ip addr show eth0 | grep "inet "
echo "============================================"

exec /bin/sh
INITEOF
        chmod +x init

        find . | cpio -o -H newc 2>/dev/null | gzip > /output/rootfs.cpio.gz
        echo "=== initramfs (网络版) 构建完成 ==="
        ls -lh /output/rootfs.cpio.gz
    '

echo "完成: $OUTPUT"
ls -lh "$OUTPUT"
