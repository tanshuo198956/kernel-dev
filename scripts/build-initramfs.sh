#!/bin/bash
# 通过 Podman 容器构建基于 BusyBox 的最小 initramfs
set -e

BUSYBOX_DIR="$HOME/kernel-dev/busybox"
INITRAMFS_DIR="$HOME/kernel-dev/initramfs"
OUTPUT="$HOME/kernel-dev/rootfs.cpio.gz"
PROXY="http://127.0.0.1:6789"

if ! command -v podman &>/dev/null; then
    echo "错误: 请先安装 podman (brew install podman)"
    exit 1
fi

if [ ! -d "$BUSYBOX_DIR" ]; then
    echo "错误: BusyBox 源码不存在，请先克隆"
    exit 1
fi

mkdir -p "$INITRAMFS_DIR"

echo "=== 通过 Podman 编译 BusyBox 并构建 initramfs ==="
HTTPS_PROXY=$PROXY HTTP_PROXY=$PROXY podman run --rm \
    -v "$BUSYBOX_DIR":/busybox:z \
    -v "$INITRAMFS_DIR":/initramfs:z \
    -v "$HOME/kernel-dev":/output:z \
    --platform linux/arm64 \
    docker.io/library/gcc:14 \
    bash -c '
        set -e
        apt-get update -qq && apt-get install -y -qq cpio > /dev/null 2>&1
        cd /busybox
        make clean > /dev/null 2>&1 || true
        make defconfig
        sed -i "s/# CONFIG_STATIC is not set/CONFIG_STATIC=y/" .config
        sed -i "s/CONFIG_TC=y/# CONFIG_TC is not set/" .config
        sed -i "s/CONFIG_WERROR=y/# CONFIG_WERROR is not set/" .config
        make oldconfig < /dev/null
        make -j$(nproc)
        rm -rf /initramfs/*
        make CONFIG_PREFIX=/initramfs install

        cd /initramfs
        mkdir -p proc sys dev etc tmp run var
        cat > init << "INITEOF"
#!/bin/sh
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev
mkdir -p /dev/pts
mount -t devpts none /dev/pts
echo "============================================"
echo "  Linux Kernel Debug Environment"
echo "  BusyBox initramfs ready."
echo "============================================"
exec /bin/sh
INITEOF
        chmod +x init
        find . | cpio -o -H newc 2>/dev/null | gzip > /output/rootfs.cpio.gz
    '

echo "=== 完成 ==="
echo "initramfs: $OUTPUT"
ls -lh "$OUTPUT"
