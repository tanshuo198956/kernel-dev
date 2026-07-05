# Linux 网络学习笔记

基于内核源码的 Linux 网络协议栈学习文档，配合 QEMU + GDB 调试环境使用。

## 目录导航

### [中断子系统](网络学习/中断/)

从硬件中断到软中断，理解网络包如何从网卡进入内核。

| 文件 | 说明 |
|------|------|
| [irq-architecture.md](网络学习/中断/irq-architecture.md) | 硬中断架构：从 GIC 到驱动 handler |
| [softirq-architecture.md](网络学习/中断/softirq-architecture.md) | 软中断架构：NET_RX_SOFTIRQ 如何驱动收包 |
| [handle.c.annotated.c](网络学习/中断/handle.c.annotated.c) | 源码注释：中断分发核心 |
| [manage.c.annotated.c](网络学习/中断/manage.c.annotated.c) | 源码注释：request_irq API |
| [softirq.c.annotated.c](网络学习/中断/softirq.c.annotated.c) | 源码注释：softirq 完整实现 |

---

### [IPv4 协议栈](网络学习/IPv4/)

IP 层的收包、发包、转发，以及 ICMP 处理。

| 文件 | 说明 |
|------|------|
| [ipv4-architecture.md](网络学习/IPv4/ipv4-architecture.md) | 总架构：收发包流程、Netfilter 钩子、协议分发 |
| [skb-lifecycle.md](网络学习/IPv4/skb-lifecycle.md) | sk_buff 生命周期：分配、指针变化、释放 |
| [ip_input.c.annotated.c](网络学习/IPv4/ip_input.c.annotated.c) | 源码注释：IP 收包 |
| [ip_output.c.annotated.c](网络学习/IPv4/ip_output.c.annotated.c) | 源码注释：IP 发包 |
| [ip_forward.c.annotated.c](网络学习/IPv4/ip_forward.c.annotated.c) | 源码注释：IP 转发 |
| [icmp.c.annotated.c](网络学习/IPv4/icmp.c.annotated.c) | 源码注释：ICMP (ping) |

---

### [ARP / 邻居子系统](网络学习/IPv4/ARP/)

IP 地址到 MAC 地址的解析机制。

| 文件 | 说明 |
|------|------|
| [arp-architecture.md](网络学习/IPv4/ARP/arp-architecture.md) | 架构：邻居子系统、NUD 状态机、ARP 缓存 |
| [arp.c.annotated.c](网络学习/IPv4/ARP/arp.c.annotated.c) | 源码注释：ARP 收发处理核心 |

---

### [Netfilter 四表五链](网络学习/IPv4/四表五链/)

Linux 防火墙/NAT 的内核实现。

| 文件 | 说明 |
|------|------|
| [netfilter-architecture.md](网络学习/IPv4/四表五链/netfilter-architecture.md) | 架构：五链位置、四表优先级、conntrack、NAT |
| [netfilter-core.annotated.c](网络学习/IPv4/四表五链/netfilter-core.annotated.c) | 源码注释：NF_HOOK 实现机制 |

---

### [路由子系统](网络学习/IPv4/路由/)

内核如何决定包往哪里走。

| 文件 | 说明 |
|------|------|
| [routing-architecture.md](网络学习/IPv4/路由/routing-architecture.md) | 架构：FIB trie、策略路由、ECMP、路由缓存 |
| [route.c.annotated.c](网络学习/IPv4/路由/route.c.annotated.c) | 源码注释：路由查找核心函数 |

---

### [虚拟网络设备](网络学习/IPv4/虚拟网络设备/)

veth、bridge、tun/tap 等虚拟设备的工作原理。

| 文件 | 说明 |
|------|------|
| [vnet-architecture.md](网络学习/IPv4/虚拟网络设备/vnet-architecture.md) | 架构：各类虚拟设备原理 + Docker 网络 |
| [veth.c.annotated.c](网络学习/IPv4/虚拟网络设备/veth.c.annotated.c) | 源码注释：veth pair 实现 |

---

## 建议阅读路径

```
入门 → 深入 → 综合
  │       │       │
  ▼       ▼       ▼

1. ipv4-architecture.md     先建立全局视野
2. irq-architecture.md      理解中断如何驱动网络
3. softirq-architecture.md  理解上下半部分离
4. skb-lifecycle.md          理解核心数据结构
5. ip_input.c.annotated.c   跟着源码走收包路径
6. ip_output.c.annotated.c  跟着源码走发包路径
7. 各子系统架构文档          按兴趣深入
8. 实验任务 (见主 README)    动手验证
```

## 配合调试环境使用

所有文档中的断点建议都可以直接在本项目的调试环境中验证：

```bash
# 启动调试 (VS Code)
F5 → 选择 "Kernel: 网络调试"

# 或手动
./scripts/start-qemu-net-debug.sh   # 终端 1
./scripts/gdb-connect.sh            # 终端 2
```

详见 [主 README 的调试配置部分](../README.md#日常调试vs-code-一键-f5)。
