#!/bin/bash
# 一键安装所有依赖并克隆源码
set -e

echo "=== 安装 Homebrew 依赖 ==="
brew install qemu gdb coreutils make podman

echo "=== 配置 docker alias 指向 podman ==="
# 添加到 .zshrc（如果不存在的话）
if ! grep -q 'alias docker=podman' ~/.zshrc 2>/dev/null; then
    echo 'alias docker=podman' >> ~/.zshrc
    echo "已添加 alias docker=podman 到 ~/.zshrc"
fi

echo "=== 初始化 Podman 虚拟机 ==="
podman machine init --cpus 4 --memory 4096 --disk-size 50
podman machine start

echo "=== 配置 Podman 使用国内镜像源 ==="
# 在 podman machine 内配置 registries.conf
podman machine ssh bash -c 'cat > /etc/containers/registries.conf << EOF
unqualified-search-registries = ["docker.io"]

[[registry]]
prefix = "docker.io"
location = "registry.cn-hangzhou.aliyuncs.com"
EOF'

echo "=== 克隆 Linux 内核源码 (完整历史，较慢) ==="
if [ ! -d "$HOME/kernel-dev/linux" ]; then
    git clone https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git "$HOME/kernel-dev/linux"
else
    echo "linux/ 已存在，跳过"
fi

echo "=== 克隆 BusyBox ==="
if [ ! -d "$HOME/kernel-dev/busybox" ]; then
    git clone https://git.busybox.net/busybox "$HOME/kernel-dev/busybox"
else
    echo "busybox/ 已存在，跳过"
fi

echo "=== 完成 ==="
echo "接下来运行:"
echo "  ./build-kernel.sh    编译内核"
echo "  ./build-initramfs.sh 构建 rootfs"
echo "  ./start-qemu.sh     启动虚拟机"
