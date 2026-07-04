# Linux Kernel 调试开发环境

在 macOS (Apple Silicon) 上通过 QEMU + GDB 调试 arm64 Linux 内核的完整环境。

## 架构概览

```
┌─────────────────────────────────────────────────────────┐
│  macOS Host (Apple Silicon)                             │
│                                                         │
│  ┌──────────────┐    ┌──────────────────────────────┐   │
│  │   VS Code    │    │  Podman (linux/arm64 容器)    │   │
│  │  + GDB 调试  │    │  ┌─────────────────────────┐ │   │
│  │              │    │  │  gcc:14 交叉编译内核     │ │   │
│  └──────┬───────┘    │  │  gcc:14 编译 BusyBox    │ │   │
│         │ GDB/MI     │  └─────────────────────────┘ │   │
│         │ :1234      └──────────────────────────────┘   │
│         │                                               │
│  ┌──────▼───────────────────────────────────────────┐   │
│  │  QEMU (virt machine, HVF 加速)                   │   │
│  │  ┌─────────────────────────────────────────────┐ │   │
│  │  │  arm64 Linux Kernel + BusyBox initramfs     │ │   │
│  │  │  console=ttyAMA0  nokaslr                   │ │   │
│  │  │  gdbserver :1234                            │ │   │
│  │  └─────────────────────────────────────────────┘ │   │
│  └──────────────────────────────────────────────────┘   │
└─────────────────────────────────────────────────────────┘
```

## 目录结构

```
kernel-dev/
├── linux/                  # Linux 内核源码（mainline）
│   ├── vmlinux             # 编译产物：含调试符号的 ELF
│   └── arch/arm64/boot/Image  # 编译产物：内核镜像
├── busybox/                # BusyBox 源码
├── initramfs/              # initramfs 根文件系统
│   ├── init                # PID 1 启动脚本
│   ├── bin/ sbin/ usr/     # BusyBox 符号链接
│   └── usr/share/udhcpc/   # DHCP 客户端脚本
├── rootfs.cpio.gz          # 打包好的 initramfs
├── toolchain/              # （预留）交叉编译工具链
├── scripts/                # 构建和运行脚本
│   ├── setup.sh            # 一键安装依赖 + 克隆源码
│   ├── build-kernel.sh     # 编译内核（Podman 容器内）
│   ├── build-initramfs.sh  # 构建基础 initramfs
│   ├── rebuild-initramfs-net.sh  # 构建带网络的 initramfs
│   ├── start-qemu.sh       # 正常启动 QEMU
│   ├── start-qemu-debug.sh # GDB 调试模式启动
│   ├── start-qemu-net.sh   # 带网络启动
│   ├── start-qemu-net-debug.sh  # 网络 + GDB 调试
│   └── gdb-connect.sh      # 手动 GDB 连接
├── .vscode/
│   ├── launch.json         # 调试配置（Native Debug 扩展）
│   ├── tasks.json          # 自动化任务
│   └── settings.json       # 编辑器设置
└── Dockerfile.build        # 编译容器镜像定义
```

## 核心机制

### 1. 编译：Podman 容器交叉编译

无需在 macOS 上安装交叉编译工具链。利用 Podman 运行 `linux/arm64` 平台的 gcc:14 容器，在容器内原生编译：

```
macOS → podman run --platform linux/arm64 gcc:14 → make ARCH=arm64
```

内核编译配置要点（`build-kernel.sh`）：
- `DEBUG_INFO` + `DEBUG_INFO_DWARF5` — 完整调试符号
- `GDB_SCRIPTS` — 内核 GDB 辅助脚本
- `FRAME_POINTER` — 保留栈帧指针，便于回溯
- `KGDB` — 内核调试器支持
- `RANDOMIZE_BASE=n` — 关闭 KASLR，地址固定

### 2. 根文件系统：BusyBox initramfs

最小化的 initramfs，仅包含 BusyBox（静态链接）：

- `init` 脚本挂载 `/proc`、`/sys`、`/dev`，然后 `exec /bin/sh`
- 网络版额外配置 `eth0` + DHCP（通过 `udhcpc`）
- 打包方式：`find . | cpio -o -H newc | gzip`

### 3. 虚拟化：QEMU + HVF

利用 macOS Hypervisor Framework 硬件加速：

| 参数 | 作用 |
|------|------|
| `-machine virt,accel=hvf` | ARM virt 平台 + HVF 加速 |
| `-cpu host` | 使用宿主 CPU 特性 |
| `-nographic` | 串口输出到终端（console=ttyAMA0） |
| `-kernel Image` | 直接启动内核，跳过 bootloader |
| `-initrd rootfs.cpio.gz` | 内存根文件系统 |
| `nokaslr` | 关闭地址随机化，断点地址可预测 |
| `-s` | 启动 GDB server 监听 :1234 |
| `-S` | （可选）暂停 CPU 等待 GDB 连接 |

### 4. 调试：GDB 远程调试

```
VS Code (Native Debug) ──GDB/MI──→ GDB ──remote──→ QEMU gdbserver :1234
```

**为什么用 Native Debug 而非 Microsoft C/C++ 扩展？**

Microsoft 的 `cppdbg` 在 macOS 上会校验目标架构，拒绝 aarch64 远程调试。
Native Debug (`webfreak.debug`) 是纯 GDB/MI 透传，不做限制。

**为什么不用 `-S`（CPU 暂停）？**

`-S` 暂停在 MMU 开启前，内核虚拟地址（`0xffff8000...`）不可访问，
软件断点无法写入。去掉 `-S` 让内核自行启动，GDB 后连接时断点正常工作。

### 5. 网络：vmnet-shared 桥接

```
macOS 宿主 ←─ vmnet-shared ─→ QEMU VM (eth0, DHCP)
```

- 需要 root 权限（脚本自动 sudo）
- VM 通过 macOS 的 vmnet 框架获得与宿主同网段的 IP
- 可从宿主直接 ping VM，触发内核网络栈断点

## 使用流程

### 首次安装

```bash
cd ~/kernel-dev/scripts
./setup.sh              # 安装 qemu/gdb/podman，克隆源码
./build-kernel.sh       # 编译内核（~10分钟）
./build-initramfs.sh    # 构建 rootfs
```

### 日常调试（VS Code 一键 F5）

#### 前置准备（仅首次）

1. 安装 VS Code 扩展：在扩展市场搜索 `webfreak.debug`（Native Debug），安装
2. 用 VS Code 打开 `~/kernel-dev` 文件夹作为工作区

#### 一键调试流程

按 **F5**（或菜单 Run → Start Debugging），VS Code 自动完成以下全部步骤：

```
F5 按下
  │
  ├─① kill-qemu task: 杀掉残留的 QEMU 进程
  │
  ├─② start-qemu-debug task: 启动新的 QEMU 虚拟机
  │     └─ 内核自动启动（不暂停），等待 shell 提示符出现
  │
  ├─③ GDB 自动连接 localhost:1234
  │     └─ 加载 vmlinux 符号、设置架构为 aarch64
  │
  └─④ 设置断点 + continue（网络调试配置会预设断点）
```

#### 调试界面布局

```
┌─────────────────────────────────────────────────┐
│  VS Code 编辑器                                  │
│  ┌───────────────────────┬────────────────────┐ │
│  │ 源码 (icmp.c 等)      │  调试面板           │ │
│  │ ← 点击行号设断点       │  - 变量 Variables  │ │
│  │                       │  - 监视 Watch      │ │
│  │                       │  - 调用栈 Call Stack│ │
│  │                       │  - 断点 Breakpoints│ │
│  ├───────────────────────┴────────────────────┤ │
│  │ 底部面板 (Terminal 标签)                     │ │
│  │ ┌──────────────┐ ┌─────────────────────┐   │ │
│  │ │ DEBUG CONSOLE│ │ start-qemu-debug    │   │ │
│  │ │ GDB 命令输入  │ │ ← QEMU 串口终端    │   │ │
│  │ │              │ │    这里输入 ping 等  │   │ │
│  │ └──────────────┘ └─────────────────────┘   │ │
│  └────────────────────────────────────────────┘ │
└─────────────────────────────────────────────────┘
```

#### 操作步骤

1. **按 F5**，在顶部下拉选择配置（如 "Kernel: 网络调试"）
2. **等待底部 Terminal 面板**出现 `/ #` 提示符（表示内核已启动）
3. **点击底部面板的 `start-qemu-debug` 或 `start-qemu-net-debug` 标签页**，这就是 VM 的串口终端
4. **在该终端输入命令**触发断点，如 `ping 127.0.0.1`
5. **断点命中后**，VS Code 自动跳转到源码对应行，左侧显示变量、调用栈

#### 调试控制栏

断点命中后，使用顶部浮动工具栏：

| 按键 | 图标 | 功能 |
|------|------|------|
| F5 | ▶ | Continue — 继续执行 |
| F10 | ⤵ | Step Over — 单步跳过函数调用 |
| F11 | ↓ | Step Into — 单步进入函数 |
| Shift+F11 | ↑ | Step Out — 执行到当前函数返回 |
| Shift+F5 | ■ | Stop — 停止调试 |

#### 调试配置说明

| 配置名 | 行为 | 适用场景 |
|--------|------|----------|
| Kernel: 自动调试 | 内核启动后 GDB 连接暂停 | 手动在源码设断点，通用调试 |
| Kernel: 网络调试 | 预设 icmp_rcv/ip_rcv/tcp_v4_rcv 断点并 continue | ping 触发，分析网络收包路径 |
| Kernel: 停在启动 | GDB 连接后立即暂停 | 调试内核早期初始化代码 |

#### 常见问题

| 问题 | 原因 | 解决 |
|------|------|------|
| "Cannot insert breakpoint" | 内核还没跑起来，MMU 未开启 | 确认去掉了 `-S` 参数；或等内核启动完再连接 |
| 找不到 QEMU 终端 | 终端面板没切到对应标签 | 点击底部 Terminal 面板右侧的标签页切换 |
| "Address already in use" | 残留 QEMU 占用 1234 端口 | `sudo pkill -f qemu-system-aarch64` |
| 断点不命中 | 代码路径没被执行 | 确认在 VM 里执行了触发操作（ping 等） |
| "Parameter 'arch'" 错误 | 用了 Microsoft C/C++ 扩展 | 改用 Native Debug (`webfreak.debug`) |

### 手动调试（终端）

```bash
# 终端 1：启动 QEMU
./start-qemu-debug.sh

# 终端 2：连接 GDB
./gdb-connect.sh
```

### 触发网络断点

在 QEMU 的 shell 中：
```sh
ping 127.0.0.1          # 触发 icmp_rcv
wget http://10.0.2.2    # 触发 tcp_v4_rcv
```

## 内核调试技巧

### Debug Console 常用命令

```
-exec print *skb              # 打印 sk_buff 结构
-exec print ((struct sock *)sk)->sk_state
-exec bt                      # 调用栈回溯
-exec info threads            # 查看所有 CPU/线程
-exec lx-dmesg                # 查看 dmesg（需 GDB_SCRIPTS）
-exec lx-ps                   # 查看进程列表
```

### 在 VS Code 中设置条件断点

右键行号 → "Add Conditional Breakpoint"：
```c
skb->len > 100              // 只在包大于 100 字节时断
icmp_hdr(skb)->type == 8    // 只断 echo request
```

## 依赖

- macOS (Apple Silicon)
- Homebrew: `qemu`, `gdb`, `podman`
- VS Code + Native Debug 扩展 (`webfreak.debug`)
- 网络畅通（拉取容器镜像、克隆源码）
