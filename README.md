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

---

## Linux 网络协议栈全景架构图

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                           用户空间 (User Space)                              │
│                                                                             │
│   ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌─────────────┐ │
│   │  ping    │  │  curl    │  │  nginx   │  │  iperf   │  │ tcpdump     │ │
│   │  (ICMP)  │  │  (TCP)   │  │  (TCP)   │  │ (TCP/UDP)│  │ (AF_PACKET) │ │
│   └────┬─────┘  └────┬─────┘  └────┬─────┘  └────┬─────┘  └──────┬──────┘ │
│        │              │              │              │               │        │
└────────┼──────────────┼──────────────┼──────────────┼───────────────┼────────┘
         │   socket()   │  send()      │  recv()      │               │
         │   sendto()   │  connect()   │  accept()    │               │
─────────┼──────────────┼──────────────┼──────────────┼───────────────┼─────────
         │              │              │              │               │
┌════════╪══════════════╪══════════════╪══════════════╪═══════════════╪════════┐
║        ▼              ▼              ▼              ▼               ▼        ║
║  ┌─────────────────────────────────────────────────────────────────────┐    ║
║  │              BSD Socket 层 (net/socket.c)                           │    ║
║  │    sys_socket / sys_sendto / sys_recvfrom / sys_connect             │    ║
║  │    → sock->ops->sendmsg() / recvmsg()                              │    ║
║  └─────────────────────────────┬───────────────────────────────────────┘    ║
║                                │                                            ║
║  ┌─────────────────────────────▼───────────────────────────────────────┐    ║
║  │              传输层 (L4) — Transport Layer                           │    ║
║  │                                                                     │    ║
║  │   ┌─────────┐    ┌─────────┐    ┌─────────┐    ┌─────────────┐    │    ║
║  │   │   TCP   │    │   UDP   │    │  ICMP   │    │    RAW      │    │    ║
║  │   │         │    │         │    │         │    │             │    │    ║
║  │   │连接管理  │    │无连接   │    │控制报文  │    │原始套接字   │    │    ║
║  │   │流量控制  │    │尽力投递  │    │ping/错误 │    │自定义协议   │    │    ║
║  │   │拥塞控制  │    │         │    │         │    │             │    │    ║
║  │   └────┬────┘    └────┬────┘    └────┬────┘    └──────┬──────┘    │    ║
║  │        └──────────────┴──────────────┴────────────────┘           │    ║
║  └─────────────────────────────┬───────────────────────────────────────┘    ║
║                                │                                            ║
║  ┌═════════════════════════════╪═══════════════════════════════════════┐    ║
║  ║             网络层 (L3) — IPv4  (net/ipv4/)                        ║    ║
║  ║                             │                                      ║    ║
║  ║  ┌─────────────────────────────────────────────────────────────┐   ║    ║
║  ║  │                                                             │   ║    ║
║  ║  │          ┌──────────────┐                                   │   ║    ║
║  ║  │          │   路由决策    │                                   │   ║    ║
║  ║  │          │  FIB Lookup  │                                   │   ║    ║
║  ║  │          └──┬───────┬───┘                                   │   ║    ║
║  ║  │    本机交付  │       │ 转发                                   │   ║    ║
║  ║  │   ┌─────────▼──┐  ┌─▼──────────┐  ┌────────────────────┐   │   ║    ║
║  ║  │   │ip_local_   │  │ip_forward()│  │ip_output()         │   │   ║    ║
║  ║  │   │deliver()   │  │ TTL--      │  │ IP 头构建           │   │   ║    ║
║  ║  │   │ 分片重组    │  │ 路由转发   │  │ 分片               │   │   ║    ║
║  ║  │   └────────────┘  └────────────┘  └────────────────────┘   │   ║    ║
║  ║  │                                                             │   ║    ║
║  ║  │  ┌─── Netfilter (四表五链) ──────────────────────────────┐  │   ║    ║
║  ║  │  │  PRE_ROUTING → INPUT / FORWARD → OUTPUT → POST_ROUTING│  │   ║    ║
║  ║  │  │  raw → mangle → nat → filter (按优先级执行)           │  │   ║    ║
║  ║  │  │  conntrack (连接追踪) + NAT (地址转换)                 │  │   ║    ║
║  ║  │  └───────────────────────────────────────────────────────┘  │   ║    ║
║  ║  │                                                             │   ║    ║
║  ║  └─────────────────────────────────────────────────────────────┘   ║    ║
║  ╚═════════════════════════════╪═══════════════════════════════════════╝    ║
║                                │                                            ║
║  ┌─────────────────────────────▼───────────────────────────────────────┐    ║
║  │              邻居子系统 (Neighbour / ARP)                            │    ║
║  │    IP → MAC 地址解析 / NUD 状态机 / 邻居缓存                        │    ║
║  └─────────────────────────────┬───────────────────────────────────────┘    ║
║                                │                                            ║
║  ┌─────────────────────────────▼───────────────────────────────────────┐    ║
║  │              链路层 (L2) — 网络设备框架                              │    ║
║  │                                                                     │    ║
║  │   收包: netif_receive_skb() → ptype 分发 → ip_rcv()                │    ║
║  │   发包: dev_queue_xmit() → Qdisc (TC) → driver                    │    ║
║  │                                                                     │    ║
║  │   ┌──────────────────────────────────────────────────────────┐     │    ║
║  │   │  虚拟网络设备                                             │     │    ║
║  │   │  ┌──────┐ ┌────────┐ ┌───────┐ ┌───────┐ ┌───────────┐ │     │    ║
║  │   │  │ veth │ │ bridge │ │tun/tap│ │macvlan│ │ VXLAN/GRE │ │     │    ║
║  │   │  └──────┘ └────────┘ └───────┘ └───────┘ └───────────┘ │     │    ║
║  │   └──────────────────────────────────────────────────────────┘     │    ║
║  └─────────────────────────────┬───────────────────────────────────────┘    ║
║                                │                                            ║
║  ┌─────────────────────────────▼───────────────────────────────────────┐    ║
║  │              设备驱动 + NAPI + Softirq                               │    ║
║  │                                                                     │    ║
║  │   硬中断 (IRQ)                                                      │    ║
║  │     → napi_schedule() → raise NET_RX_SOFTIRQ                       │    ║
║  │                                                                     │    ║
║  │   软中断 (Softirq)                                                  │    ║
║  │     → net_rx_action() → napi_poll() → 驱动 poll 函数               │    ║
║  │     → GRO 合并 → netif_receive_skb()                               │    ║
║  └─────────────────────────────┬───────────────────────────────────────┘    ║
╚════════════════════════════════╪════════════════════════════════════════════╝
                                 │
─────────────────────────────────┼──────────────────────────────────────────────
                                 │ DMA
                                 ▼
┌─────────────────────────────────────────────────────────────────────────────┐
│                           硬件 (Hardware)                                    │
│                                                                             │
│   ┌────────────┐    ┌────────────────────┐    ┌──────────────────────────┐  │
│   │  网卡 NIC  │    │  中断控制器 (GIC)   │    │   DMA 引擎               │  │
│   │  RX/TX Ring│    │  中断路由和分发     │    │   网卡 ↔ 内存            │  │
│   └────────────┘    └────────────────────┘    └──────────────────────────┘  │
└─────────────────────────────────────────────────────────────────────────────┘
```

## 网络学习文档索引

> 所有文档链接可直接在 GitHub 网页点击查看。源码注释文件 (`.annotated.c`) 带有语法高亮。

### 📂 [docs/网络学习/中断/](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/%E4%B8%AD%E6%96%AD/) — 中断子系统

| 文档 | 内容 | 阅读顺序 |
|------|------|:---:|
| [irq-architecture.md](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/%E4%B8%AD%E6%96%AD/irq-architecture.md) | 硬中断全景：硬件→GIC→CPU→驱动 handler 完整链路 | 1 |
| [softirq-architecture.md](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/%E4%B8%AD%E6%96%AD/softirq-architecture.md) | 软中断：handle_softirqs 循环、ksoftirqd、10种softirq | 2 |
| [handle.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/%E4%B8%AD%E6%96%AD/handle.c.annotated.c) | IRQ 核心分发代码注释 | 3 |
| [manage.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/%E4%B8%AD%E6%96%AD/manage.c.annotated.c) | request_irq / free_irq API 注释 | 4 |
| [softirq.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/%E4%B8%AD%E6%96%AD/softirq.c.annotated.c) | softirq + tasklet 完整实现注释 (1202行) | 5 |

### 📂 [docs/网络学习/IPv4/](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/) — IPv4 协议栈

| 文档 | 内容 | 阅读顺序 |
|------|------|:---:|
| [ipv4-architecture.md](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/ipv4-architecture.md) | IPv4 收发包、路由、Netfilter 总架构图 | 1 |
| [skb-lifecycle.md](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/skb-lifecycle.md) | sk_buff 从驱动分配到协议栈的完整生命周期 | 2 |
| [ip_input.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/ip_input.c.annotated.c) | IP 收包路径注释 (ip_rcv → ip_local_deliver) | 3 |
| [ip_output.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/ip_output.c.annotated.c) | IP 发包路径注释 (ip_queue_xmit → ip_output → 分片) | 4 |
| [ip_forward.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/ip_forward.c.annotated.c) | IP 转发注释 (TTL → Netfilter → 输出) | 5 |
| [icmp.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/icmp.c.annotated.c) | ICMP 注释 (ping 收发、错误报文) | 6 |

### 📂 [docs/网络学习/IPv4/ARP/](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/ARP/) — 地址解析

| 文档 | 内容 |
|------|------|
| [arp-architecture.md](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/ARP/arp-architecture.md) | ARP/邻居子系统架构、NUD 状态机、缓存管理 |
| [arp.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/ARP/arp.c.annotated.c) | ARP 核心函数注释 (arp_rcv → arp_process) |

### 📂 [docs/网络学习/IPv4/四表五链/](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E5%9B%9B%E8%A1%A8%E4%BA%94%E9%93%BE/) — Netfilter

| 文档 | 内容 |
|------|------|
| [netfilter-architecture.md](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E5%9B%9B%E8%A1%A8%E4%BA%94%E9%93%BE/netfilter-architecture.md) | 四表五链完整架构、conntrack、NAT 原理 |
| [netfilter-core.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E5%9B%9B%E8%A1%A8%E4%BA%94%E9%93%BE/netfilter-core.annotated.c) | NF_HOOK 实现、hook 注册机制注释 |

### 📂 [docs/网络学习/IPv4/路由/](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E8%B7%AF%E7%94%B1/) — 路由子系统

| 文档 | 内容 |
|------|------|
| [routing-architecture.md](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E8%B7%AF%E7%94%B1/routing-architecture.md) | FIB trie、路由查找、策略路由、ECMP |
| [route.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E8%B7%AF%E7%94%B1/route.c.annotated.c) | 路由查找核心函数注释 |

### 📂 [docs/网络学习/IPv4/虚拟网络设备/](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E8%99%9A%E6%8B%9F%E7%BD%91%E7%BB%9C%E8%AE%BE%E5%A4%87/) — 虚拟设备

| 文档 | 内容 |
|------|------|
| [vnet-architecture.md](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E8%99%9A%E6%8B%9F%E7%BD%91%E7%BB%9C%E8%AE%BE%E5%A4%87/vnet-architecture.md) | veth/bridge/tun/bonding/VXLAN 架构 |
| [veth.c.annotated.c](docs/%E7%BD%91%E7%BB%9C%E5%AD%A6%E4%B9%A0/IPv4/%E8%99%9A%E6%8B%9F%E7%BD%91%E7%BB%9C%E8%AE%BE%E5%A4%87/veth.c.annotated.c) | veth pair 核心函数注释 |

---

## 实验任务

以下实验由浅入深，完成后你将对 Linux 网络栈有系统性认知。

### 实验 1：追踪一个 ping 包的完整旅程

**目标：** 理解包从用户空间到网卡再回来的完整路径

**步骤：**
1. 启动调试环境（F5，选 "Kernel: 网络调试"）
2. 在 QEMU shell 中执行 `ping 127.0.0.1`
3. 观察断点依次命中：`ip_rcv` → `ip_local_deliver` → `icmp_rcv` → `icmp_echo`
4. 在每个断点处：
   - 用 `-exec bt` 查看调用栈
   - 用 `-exec print *skb` 查看 skb 状态
   - 记录 `skb->data` 指向的位置变化

**验收标准：** 画出完整的调用链图，标注每一步 skb 指针的变化

---

### 实验 2：观察 softirq 如何串联中断与协议栈

**目标：** 理解 hardirq → softirq → 协议栈的分界点

**步骤：**
1. 设置断点：`netif_receive_skb`、`net_rx_action`、`__do_softirq`
2. 在 QEMU 中触发网络包（ping 外部地址）
3. 观察：
   - `net_rx_action` 是在哪个上下文执行的？（看 `in_softirq()`）
   - 从中断到 `ip_rcv` 之间经过了哪些函数？
   - softirq 执行超过 2ms 或 10 次会怎样？

**验收标准：** 解释为什么网络收包要分成 hardirq 和 softirq 两阶段

---

### 实验 3：路由决策 — 本机 vs 转发

**目标：** 理解路由查找如何决定包的去向

**步骤：**
1. 设置断点：`ip_route_input_noref`、`ip_local_deliver`、`ip_forward`
2. 分别触发两种场景：
   - 本机包：`ping 127.0.0.1`（应命中 `ip_local_deliver`）
   - 转发包：配置双网口 + `echo 1 > /proc/sys/net/ipv4/ip_forward`
3. 在 `ip_route_input_noref` 断点处：
   - 检查返回的 `rtable->rt_type`（RTN_LOCAL vs RTN_UNICAST）
   - 检查 `dst.input` 函数指针指向谁

**验收标准：** 说明内核如何在 `ip_rcv_finish` 中通过 `dst_input(skb)` 分流

---

### 实验 4：Netfilter 拦截实验

**目标：** 理解 iptables 规则如何在内核中生效

**步骤：**
1. 在 QEMU 中添加规则：`iptables -A INPUT -p icmp -j DROP`
2. 设置断点：`nf_hook_slow`、`ipt_do_table`（如果编译进去了）
3. 再次 `ping 127.0.0.1`，观察：
   - `nf_hook_slow` 在哪个 NF_HOOK 点被调用？
   - verdict 是什么？（NF_DROP = 0, NF_ACCEPT = 1）
   - 包在哪里被释放？
4. 删除规则后再试，对比区别

**验收标准：** 解释 NF_HOOK 宏如何遍历 hook 链表并根据 verdict 决定包命运

---

### 实验 5：ARP 解析全过程

**目标：** 理解第一次通信时 MAC 地址如何获取

**步骤：**
1. 使用网络版 initramfs 启动 (`start-qemu-net-debug.sh`)
2. 清除 ARP 缓存：`ip neigh flush all`
3. 设置断点：`arp_solicit`、`arp_rcv`、`arp_process`、`neigh_update`
4. 执行 `ping <宿主机IP>`
5. 观察：
   - `arp_solicit` 发出什么内容？
   - `arp_process` 收到回复后如何更新邻居表？
   - 邻居状态从 INCOMPLETE → REACHABLE 的转变

**验收标准：** 画出 ARP 请求-应答时序图，标注内核函数调用

---

### 实验 6：TCP 三次握手内核视角

**目标：** 从内核视角观察连接建立

**步骤：**
1. 在 QEMU 中启动一个简单服务：`nc -l -p 8080`
2. 设置断点：`tcp_v4_rcv`、`tcp_v4_syn_recv_sock`、`tcp_connect`
3. 从另一端连接（或在 QEMU 内 `nc 127.0.0.1 8080`）
4. 观察三次握手每个 SYN/SYN-ACK/ACK 的处理
5. 检查 `sk->sk_state` 的变化：
   - LISTEN → SYN_RECV → ESTABLISHED

**验收标准：** 说明 SYN cookie、半连接队列、全连接队列的关系

---

### 实验 7：综合实验 — 容器网络路径追踪

**目标：** 综合运用所有知识，理解容器网络的完整数据路径

**步骤：**
1. 在内核中配置 veth pair + bridge：
   ```sh
   ip link add veth0 type veth peer name veth1
   ip link add br0 type bridge
   ip link set veth0 master br0
   ip addr add 172.17.0.1/24 dev br0
   ip link set br0 up
   ip link set veth0 up
   ip link set veth1 up
   ip addr add 172.17.0.2/24 dev veth1
   ```
2. 设置断点：`veth_xmit`、`br_handle_frame`、`ip_rcv`、`ip_output`
3. `ping 172.17.0.1`（从 veth1 端 ping bridge）
4. 追踪完整路径：veth1 → veth_xmit → veth0 → br_handle_frame → ip_rcv

**验收标准：** 画出包经过的每个 net_device 和内核函数，理解 bridge 的 L2 转发逻辑

---

## 学习路线建议

```
第一阶段: 建立全局视野 (1-2天)
├── 阅读 ipv4-architecture.md — 理解收发包总流程
├── 阅读 irq-architecture.md — 理解中断如何触发网络处理
├── 完成实验 1 (ping 追踪) — 用调试器验证理解
└── 完成实验 2 (softirq) — 理解中断与协议栈的桥梁

第二阶段: 深入各子系统 (3-5天)
├── 阅读 skb-lifecycle.md — 理解核心数据结构
├── 阅读各 .annotated.c 源码注释 — 对照代码加深理解
├── 完成实验 3 (路由) — 理解包的分流决策
├── 完成实验 4 (Netfilter) — 理解防火墙如何工作
└── 完成实验 5 (ARP) — 理解 L2/L3 如何衔接

第三阶段: 融会贯通 (3-5天)
├── 阅读路由、四表五链、虚拟设备的架构文档
├── 完成实验 6 (TCP) — 理解传输层如何使用 IP 层
├── 完成实验 7 (容器网络) — 综合应用
└── 自选: 修改内核代码，加自定义 printk，观察效果
```

**核心心法：** 网络栈本质上就是一个数据包的流水线。
每个函数都在做同一件事：检查包、修改包、决定包往哪走。
抓住 `skb` 这条线，沿着它在函数间的流转，整个网络栈就是清晰的。
