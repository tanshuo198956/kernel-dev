# Linux 虚拟网络设备架构

## 1. 虚拟网络设备在内核中的实现原理

### 1.1 struct net_device 核心字段

```c
struct net_device {
    char                    name[IFNAMSIZ];     // 设备名 (eth0, veth0, br0...)
    int                     ifindex;            // 接口索引号
    unsigned int            flags;              // IFF_UP, IFF_BROADCAST 等
    unsigned int            priv_flags;         // IFF_NO_QUEUE, IFF_LIVE_ADDR_CHANGE 等
    unsigned int            mtu;                // 最大传输单元
    unsigned char           addr_len;           // MAC 地址长度
    unsigned char           dev_addr[MAX_ADDR_LEN]; // MAC 地址

    /* 操作表 */
    const struct net_device_ops  *netdev_ops;   // 网络设备操作
    const struct ethtool_ops     *ethtool_ops;  // ethtool 操作

    /* 队列 */
    struct netdev_queue     *_tx;               // 发送队列数组
    unsigned int            num_tx_queues;      // 发送队列数
    unsigned int            real_num_tx_queues; // 活跃发送队列数
    unsigned int            real_num_rx_queues; // 活跃接收队列数

    /* 命名空间 */
    struct net              *nd_net;            // 所属 network namespace

    /* 统计 */
    struct pcpu_sw_netstats __percpu *tstats;   // per-CPU 收发统计

    /* 私有数据紧跟 net_device 结构体之后 */
    // netdev_priv(dev) 获取驱动私有数据
};
```

### 1.2 net_device_ops 操作表

```c
struct net_device_ops {
    int  (*ndo_init)(struct net_device *dev);           // 设备初始化
    int  (*ndo_open)(struct net_device *dev);           // ip link set up
    int  (*ndo_stop)(struct net_device *dev);           // ip link set down
    netdev_tx_t (*ndo_start_xmit)(struct sk_buff *skb, // 发包入口
                                  struct net_device *dev);
    void (*ndo_set_rx_mode)(struct net_device *dev);   // 设置混杂/多播
    int  (*ndo_set_mac_address)(struct net_device *dev,// 设置 MAC
                                void *addr);
    struct net_device_stats* (*ndo_get_stats64)(...);   // 获取统计
    int  (*ndo_change_mtu)(struct net_device *dev,     // 修改 MTU
                           int new_mtu);
    int  (*ndo_bpf)(struct net_device *dev,            // XDP/BPF 程序
                    struct netdev_bpf *bpf);
};
```

### 1.3 虚拟设备 vs 物理设备的区别

```
┌─────────────────────────────────────────────────────────────────┐
│                       用户空间                                    │
├─────────────────────────────────────────────────────────────────┤
│                       socket 层                                   │
├─────────────────────────────────────────────────────────────────┤
│                    协议栈 (TCP/IP)                                │
├──────────────────────┬──────────────────────────────────────────┤
│    物理设备驱动       │         虚拟设备驱动                       │
│                      │                                          │
│  ndo_start_xmit:     │  ndo_start_xmit:                        │
│    写硬件寄存器       │    软件转发/封装/重定向                    │
│    DMA 映射          │    无硬件交互                             │
│    触发硬件发送       │    直接调用 netif_rx 等                   │
│                      │                                          │
│  中断驱动收包        │  收包由对端/用户空间触发                    │
├──────────────────────┴──────────────────────────────────────────┤
│                        硬件 (NIC)                                │
└─────────────────────────────────────────────────────────────────┘
```

关键区别:

| 特性         | 物理设备                | 虚拟设备                    |
|-------------|------------------------|----------------------------|
| 硬件依赖     | 需要实际 NIC            | 纯软件实现                  |
| 中断         | 硬件中断 + NAPI         | 软中断或直接调用             |
| DMA          | 需要 DMA 映射           | 不需要                     |
| 队列         | 硬件多队列              | 软件模拟队列                |
| 创建方式     | 内核探测硬件自动创建     | 用户通过 netlink/ioctl 创建 |
| priv_flags   | -                      | IFF_NO_QUEUE 等            |

---

## 2. 各类虚拟网络设备

### 2.1 veth pair (虚拟以太网对)

**原理**: 成对创建, 一端发送的数据直接出现在另一端的接收路径上。

```
┌─────────────────────────────────────────────────────────────┐
│                    Network Namespace A                        │
│                                                             │
│  应用进程                                                    │
│    │                                                        │
│    ▼                                                        │
│  socket                                                     │
│    │                                                        │
│    ▼                                                        │
│  TCP/IP 协议栈                                              │
│    │                                                        │
│    ▼                                                        │
│  ┌──────────┐    veth_xmit()     ┌──────────┐              │
│  │  veth0   │ ─────────────────► │  (peer)  │ ─ ─ ─ ─ ─ ─ ┼ ─ ─ ┐
│  └──────────┘                    └──────────┘              │     │
│              priv->peer                                     │     │
└─────────────────────────────────────────────────────────────┘     │
                                                                    │
┌─────────────────────────────────────────────────────────────┐     │
│                    Network Namespace B                        │     │
│                                                             │     │
│  ┌──────────┐   __netif_rx()                                │     │
│  │  veth1   │ ◄ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ┼ ─ ─ ┘
│  └──────────┘                                               │
│    │                                                        │
│    ▼                                                        │
│  TCP/IP 协议栈                                              │
│    │                                                        │
│    ▼                                                        │
│  socket                                                     │
│    │                                                        │
│    ▼                                                        │
│  应用进程                                                    │
└─────────────────────────────────────────────────────────────┘
```

**veth_xmit 核心流程**:

```
veth_xmit(skb, dev)
    │
    ├── rcu_dereference(priv->peer)  // 获取对端设备指针
    │
    ├── veth_forward_skb(rcv, skb)
    │       │
    │       ├── __dev_forward_skb(dev, skb)
    │       │       │
    │       │       ├── skb_scrub_packet()     // 清理路由缓存等
    │       │       └── eth_type_trans(skb)     // 设置 skb->protocol
    │       │
    │       └── __netif_rx(skb)  // 送入对端接收路径
    │                            // (或 veth_xdp_rx 如果有 XDP)
    │
    └── 更新统计计数器
```

**容器网络典型应用**: 每个容器一个 namespace, veth 一端在容器内, 另一端接在宿主机 bridge 上。

---

### 2.2 bridge (网桥, L2 交换)

**原理**: 类似物理交换机, 基于 MAC 地址进行 L2 转发, 支持 MAC 学习和泛洪。

```
┌────────────────────────────────────────────────────────────────┐
│                         Linux Bridge (br0)                       │
│                                                                │
│  ┌─────────────────────────────────────────────────────────┐   │
│  │                   FDB (转发数据库)                         │   │
│  │  MAC Address          Port        Age                   │   │
│  │  aa:bb:cc:dd:ee:01    veth1       5s                    │   │
│  │  aa:bb:cc:dd:ee:02    veth2       3s                    │   │
│  │  aa:bb:cc:dd:ee:03    eth0        static                │   │
│  └─────────────────────────────────────────────────────────┘   │
│                                                                │
│         port1        port2        port3        port4           │
└─────┬──────────┬──────────┬──────────┬─────────────────────────┘
      │          │          │          │
   ┌──┴──┐   ┌──┴──┐   ┌──┴──┐   ┌──┴──┐
   │veth1│   │veth2│   │veth3│   │eth0 │
   └─────┘   └─────┘   └─────┘   └─────┘
     │          │          │         │
   容器A      容器B      容器C     外部网络
```

**br_handle_frame 处理流程**:

```
网卡收包 → netif_receive_skb()
                │
                ▼
        rx_handler (= br_handle_frame)   // bridge 注册的接收处理
                │
                ├── 检查源 MAC, 学习/更新 FDB
                │
                ├── 查找目的 MAC 在 FDB 中的表项
                │       │
                │       ├── 找到 → 单播转发到对应 port
                │       │           br_forward(dst_port, skb)
                │       │
                │       └── 未找到 → 泛洪到所有其他 port
                │                   br_flood(br, skb)
                │
                ├── 目的 MAC == bridge MAC → 送往本机协议栈
                │                            br_pass_frame_up(skb)
                │
                └── 广播/多播 → 泛洪 + 本机协议栈
```

**MAC 学习过程**:

```
帧到达 port1, 源 MAC = AA:BB:CC:DD:EE:01
    │
    ▼
br_fdb_update(br, port1, src_mac)
    │
    ├── 在 FDB 哈希表中查找 src_mac
    │
    ├── 不存在 → 创建新表项 (mac, port1, jiffies)
    │
    └── 已存在但 port 不同 → 更新 port (MAC 迁移)
```

---

### 2.3 tun/tap (用户空间隧道)

**原理**: 将网络数据包在内核和用户空间之间传递。

- **TUN**: L3 设备, 处理 IP 包 (无以太网头)
- **TAP**: L2 设备, 处理以太网帧 (有以太网头)

```
┌─────────────────────────────────────────────────────────────┐
│                        用户空间                               │
│                                                             │
│  ┌─────────────────────────┐                                │
│  │   VPN 程序 (OpenVPN)     │                                │
│  │                         │                                │
│  │  fd = open("/dev/net/tun")                               │
│  │  read(fd, buf)  ← 读取内核发来的包                        │
│  │  write(fd, buf) → 向内核注入包                            │
│  └───────────┬─────────────┘                                │
│              │ read/write                                    │
├──────────────┼──────────────────────────────────────────────┤
│              │                                              │
│  ┌───────────▼──────────────┐         ┌──────────────┐     │
│  │       tun0/tap0          │         │    eth0      │     │
│  │   (虚拟网络设备)          │         │  (物理设备)   │     │
│  └───────────┬──────────────┘         └──────┬───────┘     │
│              │                                │             │
│              ▼                                ▼             │
│  ┌────────────────────────────────────────────────────┐    │
│  │              TCP/IP 协议栈                           │    │
│  │         路由决策 → 选择出口设备                       │    │
│  └────────────────────────────────────────────────────┘    │
│                          内核空间                            │
└─────────────────────────────────────────────────────────────┘
```

**VPN 完整数据流**:

```
应用程序发送数据
    │
    ▼
路由决策 → 目的地走 tun0 (VPN 路由)
    │
    ▼
数据包写入 tun0 设备 (内核 → 字符设备队列)
    │
    ▼
VPN 进程 read(fd) 获取原始 IP 包
    │
    ▼
VPN 进程加密 + 封装 (UDP/TCP 隧道)
    │
    ▼
VPN 进程 sendto() → 走物理网卡 eth0 → 发往 VPN 服务器
```

**TUN vs TAP 对比**:

| 特性     | TUN              | TAP              |
|---------|-----------------|-----------------|
| 工作层次  | L3 (IP)         | L2 (Ethernet)   |
| 有以太网头 | 否              | 是               |
| 典型用途  | IP 隧道, VPN     | 虚拟机网卡, 桥接  |
| 设备类型  | ARPHRD_NONE     | ARPHRD_ETHER    |

---

### 2.4 bonding (链路聚合)

**原理**: 将多个物理网卡绑定为一个逻辑设备, 实现负载均衡或故障切换。

```
┌─────────────────────────────────────────────────────┐
│                   bond0 (主设备)                      │
│                                                     │
│  ┌────────────────────────────────────────────┐     │
│  │          bonding 模式选择器                   │     │
│  │                                            │     │
│  │  mode=0: balance-rr    (轮询)              │     │
│  │  mode=1: active-backup (主备)              │     │
│  │  mode=2: balance-xor   (XOR 哈希)          │     │
│  │  mode=3: broadcast     (广播)              │     │
│  │  mode=4: 802.3ad       (LACP 动态聚合)      │     │
│  │  mode=5: balance-tlb   (自适应发送)          │     │
│  │  mode=6: balance-alb   (自适应负载均衡)      │     │
│  └────────────────────────────────────────────┘     │
│                                                     │
│         slave1          slave2         slave3       │
└────────┬─────────────────┬───────────────┬──────────┘
         │                 │               │
      ┌──┴──┐           ┌──┴──┐         ┌──┴──┐
      │eth0 │           │eth1 │         │eth2 │
      └──┬──┘           └──┬──┘         └──┬──┘
         │                 │               │
    ─────┴─────────────────┴───────────────┴───── 物理链路
```

**主要工作模式详解**:

```
Mode 1: active-backup (最常用)
    ┌──────────┐
    │  bond0   │
    └────┬─────┘
         │
    ┌────┴────┐
    │         │
 ┌──┴──┐  ┌──┴──┐
 │eth0 │  │eth1 │
 │ACTV │  │BKUP │  ← eth0 故障时自动切换到 eth1
 └─────┘  └─────┘

Mode 4: 802.3ad (LACP)
    ┌──────────┐
    │  bond0   │
    └────┬─────┘
         │          需要交换机也支持 LACP
    ┌────┴────┐
    │         │
 ┌──┴──┐  ┌──┴──┐
 │eth0 │  │eth1 │    两条链路同时收发
 │     │  │     │    带宽叠加
 └─────┘  └─────┘
```

**故障切换流程 (mode=1)**:

```
MII 链路监控 (miimon=100ms)
    │
    ├── 检测到 active slave 链路断开
    │
    ├── bond_select_active_slave()
    │       │
    │       └── 从 backup 列表选择新 active
    │
    ├── 发送免费 ARP (通告 MAC 迁移)
    │
    └── 后续流量走新 active slave
```

---

### 2.5 macvlan / ipvlan

**原理**: 在一个物理接口上创建多个虚拟接口, 各自拥有独立的 MAC 或 IP 地址。

#### macvlan

```
┌────────────────────────────────────────────────────────┐
│                     macvlan 设备                         │
│                                                        │
│  ┌─────────┐   ┌─────────┐   ┌─────────┐             │
│  │macvlan0 │   │macvlan1 │   │macvlan2 │             │
│  │MAC: AA  │   │MAC: BB  │   │MAC: CC  │             │
│  │IP: .10  │   │IP: .11  │   │IP: .12  │             │
│  └────┬────┘   └────┬────┘   └────┬────┘             │
│       │              │              │                  │
│       └──────────────┼──────────────┘                  │
│                      │                                 │
│              ┌───────▼───────┐                         │
│              │   eth0 (下层)  │  MAC: DD               │
│              └───────┬───────┘                         │
└──────────────────────┼─────────────────────────────────┘
                       │
                    物理网络
```

**macvlan 模式**:

| 模式        | 特性                                              |
|------------|--------------------------------------------------|
| bridge     | macvlan 之间可直接通信 (内部 L2 交换)               |
| vepa       | 所有流量都经过外部交换机 (支持策略控制)              |
| private    | macvlan 之间完全隔离                               |
| passthru   | 一个 macvlan 独占底层设备 (用于 802.1q 等场景)      |

#### ipvlan

```
┌────────────────────────────────────────────────────────┐
│                      ipvlan 设备                         │
│                                                        │
│  ┌─────────┐   ┌─────────┐   ┌─────────┐             │
│  │ipvlan0  │   │ipvlan1  │   │ipvlan2  │             │
│  │MAC: 相同│   │MAC: 相同│   │MAC: 相同│  ← 共享 MAC  │
│  │IP: .10  │   │IP: .11  │   │IP: .12  │  ← 不同 IP  │
│  └────┬────┘   └────┬────┘   └────┬────┘             │
│       └──────────────┼──────────────┘                  │
│                      │                                 │
│              ┌───────▼───────┐                         │
│              │   eth0 (下层)  │                         │
│              └───────┬───────┘                         │
└──────────────────────┼─────────────────────────────────┘
                       │
                    物理网络
```

**macvlan vs ipvlan 选择**:

| 场景                  | 选择    | 原因                           |
|----------------------|---------|-------------------------------|
| 交换机限制 MAC 数量    | ipvlan  | 只用一个 MAC                   |
| 需要独立 MAC          | macvlan | 每个设备有唯一 MAC             |
| 802.1x 认证环境       | ipvlan  | 避免多 MAC 导致认证问题          |
| 容器需要 L2 隔离      | macvlan | bridge 模式提供 L2 交换         |

---

### 2.6 VXLAN / GRE (隧道封装)

#### VXLAN (Virtual eXtensible LAN)

**原理**: 在 UDP 之上封装 L2 帧, 实现跨 L3 网络的大二层。

```
原始以太网帧:
┌──────────┬──────────┬─────────────────────┐
│ Dst MAC  │ Src MAC  │     Payload         │
└──────────┴──────────┴─────────────────────┘

VXLAN 封装后:
┌────────────────────────────────────────────────────────────────────┐
│ 外层     │ 外层   │ 外层  │ 外层  │ VXLAN  │ 原始      │ 原始     │
│ Eth 头   │ IP 头  │ UDP头 │      │ 头     │ Eth 头    │ Payload  │
│          │        │:4789  │      │ VNI    │           │          │
│ 14B      │ 20B    │ 8B    │      │ 8B     │ 14B       │          │
└────────────────────────────────────────────────────────────────────┘
                                      │
                              ┌───────┴───────┐
                              │  Flags: 0x08  │
                              │  VNI: 24-bit  │  ← 最多 16M 个虚拟网络
                              │  Reserved     │
                              └───────────────┘
```

**VXLAN 数据流**:

```
VM1 (10.0.1.10)                              VM2 (10.0.1.20)
    │                                            ▲
    ▼                                            │
┌──────────┐                              ┌──────────┐
│  vxlan0  │ VTEP (隧道端点)              │  vxlan0  │ VTEP
│VNI=100   │                              │VNI=100   │
└────┬─────┘                              └────┬─────┘
     │  封装: 加外层 IP + UDP + VXLAN 头        │  解封装
     ▼                                         ▲
┌──────────┐     物理网络 (L3 可达)       ┌──────────┐
│   eth0   │ ──────────────────────────► │   eth0   │
│192.168.1.1│                            │192.168.1.2│
└──────────┘                              └──────────┘
```

#### GRE (Generic Routing Encapsulation)

```
原始 IP 包:
┌──────────┬─────────────────────┐
│  IP 头   │     Payload         │
└──────────┴─────────────────────┘

GRE 封装后:
┌────────────────────────────────────────────────────┐
│ 外层 Eth │ 外层 IP  │ GRE 头   │ 内层 IP │ Payload │
│          │ Proto=47 │ 4-16B   │         │         │
└────────────────────────────────────────────────────┘

GRE 头结构:
┌─┬─┬─┬─┬─────────┬──────────┬─────────────────────┐
│C│R│K│S│ Reserved │ Protocol │ Key (optional, 32b) │
└─┴─┴─┴─┴─────────┴──────────┴─────────────────────┘
 C=Checksum, K=Key present, S=Sequence number
```

**GRE vs VXLAN 对比**:

| 特性       | GRE              | VXLAN              |
|-----------|-----------------|-------------------|
| 封装层次   | L3 over L3       | L2 over L3/UDP    |
| 多租户     | 使用 Key (32-bit) | VNI (24-bit)      |
| 组播支持   | 有限             | 支持组播学习        |
| 典型用途   | 站点互联, IPsec   | 数据中心 overlay   |
| 开销       | 24-28 字节       | 50 字节           |

---

## 3. Docker bridge 模式完整数据流

### 3.1 网络拓扑

```
┌─────────────────────────────────────────────────────────────────────┐
│                           宿主机                                      │
│                                                                     │
│  ┌─────────────────┐    ┌─────────────────┐                        │
│  │   Container A    │    │   Container B    │                        │
│  │                 │    │                 │                        │
│  │  eth0 (veth)    │    │  eth0 (veth)    │                        │
│  │  172.17.0.2/16  │    │  172.17.0.3/16  │                        │
│  └───────┬─────────┘    └───────┬─────────┘                        │
│    ns A  │                ns B  │                                   │
│ ─ ─ ─ ─ ┼ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ┼ ─ ─ ─ ─ ─ ─ ─ ─  namespace 边界 │
│          │                      │                                   │
│    ┌─────┴──────┐        ┌──────┴─────┐                            │
│    │vethXXXXXX1 │        │vethXXXXXX2 │                            │
│    └─────┬──────┘        └──────┬─────┘                            │
│          │                      │                                   │
│    ┌─────┴──────────────────────┴──────────────────┐               │
│    │                docker0 (bridge)                │               │
│    │                172.17.0.1/16                   │               │
│    └──────────────────────┬────────────────────────┘               │
│                           │                                         │
│                    ┌──────┴──────┐                                  │
│                    │  iptables   │                                  │
│                    │  MASQUERADE │                                  │
│                    └──────┬──────┘                                  │
│                           │                                         │
│                    ┌──────┴──────┐                                  │
│                    │    eth0     │                                  │
│                    │ 192.168.1.100│                                  │
│                    └──────┬──────┘                                  │
└───────────────────────────┼─────────────────────────────────────────┘
                            │
                      外部网络 / Internet
```

### 3.2 容器访问外网 (Container A → Internet) 完整路径

```
步骤 1: 容器内应用发包
    Container A 进程: connect(8.8.8.8:53)
    │
    ▼
步骤 2: 容器内路由决策
    路由表: default via 172.17.0.1 dev eth0
    出口设备: eth0 (容器内的 veth 端)
    │
    ▼
步骤 3: veth 穿越 (容器 ns → 宿主 ns)
    容器 eth0 → veth_xmit() → priv->peer → vethXXXXXX1 接收
    │
    ▼
步骤 4: Bridge 入口处理
    vethXXXXXX1 是 docker0 的 port
    → br_handle_frame()
    → 学习源 MAC
    → 查 FDB: 目的 MAC 不在本 bridge
    → br_pass_frame_up(): 送往本机协议栈 (bridge 自身 IP)
    │
    ▼
步骤 5: 宿主机路由决策
    目的 8.8.8.8 不在本地
    路由表: default via 192.168.1.1 dev eth0
    → 需要转发 (ip_forward)
    │
    ▼
步骤 6: Netfilter / iptables 处理
    ┌──────────────────────────────────────────────────────┐
    │  PREROUTING → FORWARD → POSTROUTING                  │
    │                                                      │
    │  FORWARD 链:                                         │
    │    -A DOCKER-FORWARD -i docker0 -j ACCEPT            │
    │                                                      │
    │  POSTROUTING 链 (nat 表):                            │
    │    -A POSTROUTING -s 172.17.0.0/16                   │
    │      ! -o docker0 -j MASQUERADE                      │
    │                                                      │
    │    源地址 NAT: 172.17.0.2 → 192.168.1.100           │
    └──────────────────────────────────────────────────────┘
    │
    ▼
步骤 7: 从物理网卡发出
    eth0 → 物理网络 → 到达目的地
```

### 3.3 容器间通信 (Container A → Container B, 同一 bridge)

```
Container A (172.17.0.2) → Container B (172.17.0.3)
    │
    ├── ARP 请求: who-has 172.17.0.3? (广播)
    │       │
    │       ▼
    │   veth_xmit → docker0 bridge
    │       │
    │       ▼
    │   br_flood(): 泛洪到所有 port (包括 vethXXXXXX2)
    │       │
    │       ▼
    │   Container B 收到 ARP, 回复 MAC
    │
    ├── ARP 完成, 获得 Container B 的 MAC
    │
    └── 数据帧: dst_mac=B_MAC
            │
            ▼
        veth_xmit → docker0 bridge
            │
            ▼
        br_handle_frame()
            │
            ▼
        FDB 查找: B_MAC → vethXXXXXX2
            │
            ▼
        br_forward(vethXXXXXX2, skb)
            │
            ▼
        dev_queue_xmit(vethXXXXXX2)
            │
            ▼
        veth_xmit → Container B 的 eth0 接收
```

---

## 4. Network Namespace 与虚拟设备的关系

### 4.1 namespace 隔离模型

```
┌──────────────────────────────────────────────────────────────────┐
│                         内核                                      │
│                                                                  │
│  ┌─────────────────┐  ┌─────────────────┐  ┌────────────────┐  │
│  │ init_net (默认)  │  │    netns_A      │  │    netns_B     │  │
│  │                 │  │                 │  │                │  │
│  │ • lo            │  │ • lo            │  │ • lo           │  │
│  │ • eth0          │  │ • eth0 (veth端) │  │ • eth0 (veth端)│  │
│  │ • docker0       │  │                 │  │                │  │
│  │ • vethXXXX1     │  │ 独立路由表       │  │ 独立路由表      │  │
│  │ • vethXXXX2     │  │ 独立 iptables   │  │ 独立 iptables  │  │
│  │                 │  │ 独立 socket      │  │ 独立 socket    │  │
│  │ 路由表          │  │                 │  │                │  │
│  │ iptables 规则   │  │                 │  │                │  │
│  │ /proc/net/*     │  │ /proc/net/*     │  │ /proc/net/*    │  │
│  └─────────────────┘  └─────────────────┘  └────────────────┘  │
│                                                                  │
└──────────────────────────────────────────────────────────────────┘
```

### 4.2 namespace 隔离的资源

每个 network namespace 拥有独立的:
- 网络设备列表 (lo, eth0, ...)
- IPv4/IPv6 协议栈实例
- 路由表
- iptables/nftables 规则
- socket 列表
- /proc/net 和 /sys/class/net
- 网络相关 sysctl 参数

### 4.3 跨 namespace 通信方式

```
方式 1: veth pair (最常用)
┌──────────┐     veth pair     ┌──────────┐
│  netns A │ ←────────────────→ │  netns B │
└──────────┘                    └──────────┘

方式 2: 通过 bridge 中转
┌──────────┐     veth     ┌────────┐     veth     ┌──────────┐
│  netns A │ ←──────────→ │ bridge │ ←──────────→ │  netns B │
└──────────┘              └────────┘              └──────────┘

方式 3: macvlan/ipvlan (共享物理口)
┌──────────┐  macvlan0    ┌────────┐   macvlan1   ┌──────────┐
│  netns A │ ←──────────→ │  eth0  │ ←──────────→ │  netns B │
└──────────┘              └────────┘              └──────────┘
```

### 4.4 设备移动到其他 namespace

```bash
# 创建 namespace
ip netns add ns1

# 创建 veth pair
ip link add veth0 type veth peer name veth1

# 将 veth1 移入 ns1
ip link set veth1 netns ns1

# 在 ns1 内配置
ip netns exec ns1 ip addr add 10.0.0.2/24 dev veth1
ip netns exec ns1 ip link set veth1 up
```

**内核实现**: `dev_change_net_namespace()` 将 net_device 从一个 `struct net` 移到另一个:
- 从原 namespace 的设备列表移除
- 添加到目标 namespace 的设备列表
- 更新 `dev->nd_net`
- 重新注册 sysfs 等

---

## 5. 调试命令

### 5.1 ip link — 虚拟设备管理

```bash
# 查看所有设备及状态
ip link show

# 查看详细信息 (包含统计)
ip -s link show dev docker0

# 查看特定类型设备
ip link show type veth
ip link show type bridge
ip link show type vxlan

# 创建 veth pair
ip link add veth0 type veth peer name veth1

# 创建 bridge
ip link add br0 type bridge

# 将设备加入 bridge
ip link set veth0 master br0

# 查看设备所属 master (bridge/bond)
ip link show master docker0

# 查看跨 namespace 的 peer
ip link show dev veth0  # 记下 ifindex 和 link-netns
# 输出: ... link-netnsid 0 ...

# 在指定 namespace 操作
ip -n ns1 link show
ip netns exec ns1 ip link show
```

### 5.2 bridge 命令 — FDB 和 VLAN

```bash
# 查看 FDB (MAC 转发表)
bridge fdb show
bridge fdb show dev docker0

# 输出示例:
# 02:42:ac:11:00:02 dev vethXXX master docker0
# 02:42:ac:11:00:03 dev vethYYY master docker0

# 添加静态 FDB 表项
bridge fdb add 00:11:22:33:44:55 dev veth0 master static

# 查看 bridge VLAN 信息
bridge vlan show

# 查看 bridge 端口状态 (STP)
bridge link show
```

### 5.3 brctl (旧工具, bridge-utils 包)

```bash
# 查看所有 bridge 及端口
brctl show

# 输出示例:
# bridge name   bridge id           STP enabled   interfaces
# docker0       8000.0242c0a80001   no            vethXXX
#                                                 vethYYY

# 查看 MAC 表
brctl showmacs docker0

# 查看 STP 信息
brctl showstp docker0
```

### 5.4 其他调试手段

```bash
# 抓包验证数据流
tcpdump -i docker0 -nn             # bridge 上抓包
tcpdump -i vethXXX -nn             # 特定 veth 端
ip netns exec ns1 tcpdump -i eth0  # namespace 内抓包

# 查看 namespace 列表
ip netns list
ls /var/run/netns/

# 查看 Docker 容器的 namespace
pid=$(docker inspect -f '{{.State.Pid}}' container_name)
nsenter -t $pid -n ip addr

# VXLAN 调试
bridge fdb show dev vxlan0          # 查看 VTEP 转发表
ip -d link show vxlan0              # 查看 VXLAN 设备详情

# 查看 iptables NAT 规则 (Docker 相关)
iptables -t nat -L -n -v
iptables -t filter -L FORWARD -n -v

# 追踪连接 (conntrack)
conntrack -L -n                     # 查看 NAT 映射

# 查看路由决策
ip route get 8.8.8.8
ip route get 8.8.8.8 from 172.17.0.2

# 检查内核转发是否开启
sysctl net.ipv4.ip_forward
cat /proc/sys/net/ipv4/ip_forward
```

### 5.5 常见排查流程

```
容器无法访问外网?
    │
    ├── 1. 容器内 ping 网关 (172.17.0.1)
    │       └── 不通 → 检查 veth 状态, bridge 配置
    │
    ├── 2. 宿主 ping 容器 IP
    │       └── 不通 → bridge fdb 检查, ARP 表
    │
    ├── 3. 宿主机抓 docker0 的包
    │       └── 有包 → 路由/iptables 问题
    │
    ├── 4. 检查 ip_forward
    │       └── 为 0 → sysctl -w net.ipv4.ip_forward=1
    │
    ├── 5. 检查 iptables FORWARD 链
    │       └── DROP → 添加 ACCEPT 规则
    │
    └── 6. 检查 MASQUERADE 规则
            └── 缺失 → iptables -t nat -A POSTROUTING ...
```

---

## 附录: 虚拟设备创建的内核路径

```
用户执行: ip link add veth0 type veth peer name veth1
    │
    ▼
rtnetlink 消息: RTM_NEWLINK
    │
    ▼
rtnl_newlink()
    │
    ├── 查找 rtnl_link_ops (kind="veth")
    │
    ├── rtnl_create_link()  → alloc_netdev() → veth_setup()
    │
    └── ops->newlink()  → veth_newlink()
            │
            ├── 创建 peer 设备
            ├── register_netdevice(peer)
            ├── register_netdevice(dev)
            └── 互相设置 priv->peer 指针
```
