#!/bin/bash
# 通过 Podman 容器编译 arm64 Linux 内核（带调试信息）
set -e

KERNEL_DIR="$HOME/kernel-dev/linux"
PROXY="http://127.0.0.1:6789"

if ! command -v podman &>/dev/null; then
    echo "错误: 请先安装 podman (brew install podman)"
    exit 1
fi

if [ ! -d "$KERNEL_DIR" ]; then
    echo "错误: 内核源码不存在，请先克隆"
    exit 1
fi

echo "=== 通过 Podman 编译 arm64 内核 ==="
HTTPS_PROXY=$PROXY HTTP_PROXY=$PROXY podman run --rm \
    -v "$KERNEL_DIR":/linux:z \
    -w /linux \
    --platform linux/arm64 \
    docker.io/library/gcc:14 \
    bash -c '
        set -e
        apt-get update -qq && apt-get install -y -qq bc flex bison libelf-dev libssl-dev > /dev/null 2>&1
        echo "=== 生成 defconfig ==="
        make ARCH=arm64 defconfig
        echo "=== 追加调试配置 ==="
        ./scripts/config --enable DEBUG_INFO
        ./scripts/config --enable DEBUG_INFO_DWARF5
        ./scripts/config --enable GDB_SCRIPTS
        ./scripts/config --enable DEBUG_KERNEL
        ./scripts/config --enable FRAME_POINTER
        ./scripts/config --enable KGDB
        ./scripts/config --enable KGDB_SERIAL_CONSOLE
        ./scripts/config --disable RANDOMIZE_BASE
        ./scripts/config --disable DEBUG_INFO_REDUCED
        ./scripts/config --disable DEBUG_INFO_COMPRESSED
        echo "=== 更新 .config ==="
        make ARCH=arm64 olddefconfig
        echo "=== 开始编译 ($(nproc) 核) ==="
        make ARCH=arm64 -j$(nproc)
        echo "=== 编译完成 ==="
    '

echo ""
echo "内核镜像: $KERNEL_DIR/arch/arm64/boot/Image"
echo "调试符号: $KERNEL_DIR/vmlinux"
ls -lh "$KERNEL_DIR/arch/arm64/boot/Image"
