# ARP (Address Resolution Protocol) 内核实现架构

## 1. ARP 在网络栈中的位置

```
+------------------------------------------------------------------+
|                         应用层 (Socket)                            |
+------------------------------------------------------------------+
|                         传输层 (TCP/UDP)                           |
+------------------------------------------------------------------+
|                         IP 层 (ip_output / ip_forward)            |
|                              |                                    |
|                    需要下一跳 MAC 地址                              |
|                              |                                    |
|                    neigh_resolve_output()                          |
+------------------------------------------------------------------+
|                    邻居子系统 (Neighbour Subsystem)                 |
|                              |                                    |
|            +------------ arp_tbl (neigh_table) -----------+       |
|            |                                              |       |
|            |  struct neighbour (每个 IP-MAC 映射一个)       |       |
|            |  NUD 状态机驱动地址解析                        |       |
|            |                                              |       |
|            +----------------------------------------------+       |
|                              |                                    |
|                     arp_solicit() 发送 ARP 请求                    |
|                     arp_rcv() 接收 ARP 包                          |
+------------------------------------------------------------------+
|                    链路层 (dev_queue_xmit / netif_receive_skb)     |
+------------------------------------------------------------------+
|                    网络设备驱动 (NIC Driver)                        |
+------------------------------------------------------------------+
```

### 关键入口点

| 方向 | 函数 | 说明 |
|------|------|------|
| 发送路径 | `neigh_resolve_output()` | IP 层发包时解析 MAC |
| 发送路径 | `arp_solicit()` | 邻居子系统触发发送 ARP 请求 |
| 接收路径 | `arp_rcv()` | 链路层收到 ARP 包后的入口 |
| 接收路径 | `arp_process()` | ARP 请求/应答的核心处理 |

---

## 2. ARP 请求/应答完整流程

### 2.1 发送方向：IP 层发现需要解析 MAC

```
ip_output() / ip_finish_output2()
        |
        v
+-------------------+
| 查找邻居表项       |  __ipv4_neigh_lookup() 或 neigh_create()
| (arp_tbl)         |
+-------------------+
        |
        |--- 命中 (NUD_REACHABLE/CONNECTED) --> neigh->output() = neigh_connected_output()
        |                                            |
        |                                            v
        |                                       直接用缓存的 MAC 发送
        |
        |--- 未命中 或 NUD_INCOMPLETE/STALE --> neigh->output() = neigh_resolve_output()
                    |
                    v
           +----------------------------+
           | __neigh_event_send()        |
           | 将 skb 排入 arp_queue       |
           | 启动 NUD 定时器             |
           +----------------------------+
                    |
                    v
           +----------------------------+
           | arp_solicit()               |
           | 选择源 IP (arp_announce)    |
           | 构造 ARP REQUEST           |
           +----------------------------+
                    |
                    v
           +----------------------------+
           | arp_send_dst()              |
           |   -> arp_create()           |
           |   -> arp_xmit()            |
           |      -> NF_HOOK(ARP_OUT)   |
           |      -> dev_queue_xmit()   |
           +----------------------------+
                    |
                    v
              ARP 请求从网卡发出
```

### 2.2 接收方向：收到 ARP 包

```
netif_receive_skb()
        |
        v
+-------------------+
| ptype_base 分发   |  ETH_P_ARP -> arp_packet_type.func = arp_rcv
+-------------------+
        |
        v
+-------------------+
| arp_rcv()          |
| - 检查 IFF_NOARP  |
| - 检查 pkt_type   |
| - 校验 ARP 头长度 |
| - NF_HOOK(ARP_IN) |
+-------------------+
        |
        v
+-------------------+
| arp_process()      |  <-- ARP 核心处理逻辑
+-------------------+
        |
        +--- ARP REQUEST (目标是本机 IP)
        |        |
        |        v
        |   arp_ignore() 检查是否应忽略
        |   arp_filter() 检查路由一致性
        |        |
        |        v
        |   neigh_event_ns() 更新/创建请求方的邻居表项
        |        |
        |        v
        |   arp_send_dst(ARPOP_REPLY, ...) 发送 ARP 应答
        |
        +--- ARP REQUEST (目标非本机, 但本机可代理)
        |        |
        |        v
        |   检查 proxy ARP 条件:
        |     arp_fwd_proxy()  -- 标准代理 ARP
        |     arp_fwd_pvlan()  -- Private VLAN 代理
        |     pneigh_lookup()  -- 静态代理表项
        |        |
        |        v
        |   发送 ARP REPLY (用本机 MAC 作为应答)
        |
        +--- ARP REPLY (应答给本机)
                 |
                 v
            __neigh_lookup() 查找已有邻居表项
                 |
                 v
            neigh_update(n, sha, NUD_REACHABLE, ...)
                 |
                 v
            邻居表项更新为 REACHABLE 状态
            释放 arp_queue 中等待的 skb
```

### 2.3 完整时序图 (A 要给 B 发包，不知道 B 的 MAC)

```
主机 A                                          主机 B
  |                                               |
  | ip_output(): 需要 B 的 MAC                    |
  | neigh_resolve_output(): 邻居表没有 B          |
  | __neigh_event_send(): 创建 INCOMPLETE 表项     |
  |   skb 排入 arp_queue                          |
  |   启动重传定时器                               |
  |                                               |
  | arp_solicit()                                  |
  |   选择源 IP (根据 arp_announce)                |
  |   arp_create(ARPOP_REQUEST)                    |
  |                                               |
  |--- ARP REQUEST (广播) ----------------------->|
  |    who-has B.IP tell A.IP                      |
  |                                               |
  |                              arp_rcv()         |
  |                              arp_process()     |
  |                                |               |
  |                       tip==本机? 是            |
  |                       arp_ignore() 检查通过    |
  |                       neigh_event_ns()         |
  |                         更新 A 的邻居表项      |
  |                                |               |
  |                       构造 ARP REPLY           |
  |<-- ARP REPLY (单播) --------------------------|
  |    B.IP is-at B.MAC                            |
  |                                               |
  | arp_rcv()                                      |
  | arp_process()                                  |
  |   是 REPLY, pkt_type==PACKET_HOST             |
  |   neigh_update(NUD_REACHABLE)                  |
  |   更新 B 的 MAC 到邻居表项                     |
  |   刷新 arp_queue 中等待的 skb                  |
  |                                               |
  | 后续数据包直接使用缓存的 MAC 发送               |
  |                                               |
```

---

## 3. 邻居子系统 (Neighbour Subsystem) 架构

### 3.1 核心数据结构关系

```
+----------------------------------+
|        neigh_table (arp_tbl)     |   全局 ARP 邻居表 (IPv4 唯一)
|----------------------------------|
| family     = AF_INET             |
| key_len    = 4 (IPv4 地址长度)   |
| hash       = arp_hash            |
| constructor= arp_constructor     |
| gc_thresh1 = 128                 |  GC 开始清理的阈值
| gc_thresh2 = 512                 |  GC 加速清理的阈值  
| gc_thresh3 = 1024               |  硬上限，超过拒绝新建
| gc_interval= 30s                 |
|----------------------------------|
| nht -> neigh_hash_table          |   哈希表 (RCU 保护)
|          |                       |
|          +-> hash_heads[]        |   哈希桶数组
|          +-> hash_shift          |   哈希位数
|          +-> hash_rnd[]          |   随机种子
|----------------------------------|
| parms -> neigh_parms             |   默认参数
| parms_list                       |   每设备参数链表
| proxy_queue                      |   代理 ARP 延迟队列
| proxy_timer                      |   代理 ARP 定时器
+----------------------------------+
        |
        | hash_heads[i] (每个桶是 hlist)
        v
+------------------+     +------------------+     +------------------+
| struct neighbour |---->| struct neighbour |---->| struct neighbour |
|------------------|     |------------------|     |------------------|
| primary_key[4]   |     | primary_key[4]   |     | primary_key[4]   |
| = 目标 IP 地址    |     |                  |     |                  |
| ha[6]            |     | ha[6]            |     | ha[6]            |
| = 目标 MAC 地址   |     |                  |     |                  |
| nud_state        |     | nud_state        |     | nud_state        |
| dev              |     | dev              |     | dev              |
| output()         |     | output()         |     | output()         |
| ops              |     | ops              |     | ops              |
| arp_queue        |     | arp_queue        |     | arp_queue        |
| timer            |     | timer            |     | timer            |
+------------------+     +------------------+     +------------------+
```

### 3.2 struct neighbour 关键字段说明

```c
struct neighbour {
    struct hlist_node    hash;           // 哈希表链表节点
    struct neigh_table  *tbl;            // 所属邻居表 (arp_tbl)
    struct neigh_parms  *parms;          // 参数 (超时、重传次数等)
    unsigned long        confirmed;      // 最后确认可达的时间戳
    unsigned long        updated;        // 最后更新时间
    rwlock_t             lock;           // 读写锁保护
    refcount_t           refcnt;         // 引用计数
    struct sk_buff_head  arp_queue;      // 等待解析的数据包队列
    unsigned int         arp_queue_len_bytes; // 队列字节数
    struct timer_list    timer;          // NUD 状态机定时器
    atomic_t             probes;         // 已发送的探测次数
    u8                   nud_state;      // NUD 状态
    u8                   type;           // 地址类型 (RTN_UNICAST 等)
    unsigned char        ha[MAX_ADDR_LEN]; // 硬件地址 (MAC)
    struct hh_cache      hh;             // L2 头缓存 (加速发送)
    int                 (*output)();     // 输出函数指针
    const struct neigh_ops *ops;         // 操作函数集
    struct net_device   *dev;            // 关联的网络设备
    u8                   primary_key[];  // 协议地址 (IP)，柔性数组
};
```

### 3.3 NUD 状态机 (Neighbour Unreachability Detection)

```
                    neigh_create()
                         |
                         v
                  +-------------+
                  | NUD_NONE    |  初始状态，尚未尝试解析
                  +-------------+
                         |
                    需要发包 (__neigh_event_send)
                         |
                         v
                  +----------------+
            +---->| NUD_INCOMPLETE |  正在发送 ARP 请求，等待应答
            |     +----------------+
            |            |
            |    收到 ARP REPLY / neigh_update(REACHABLE)
            |            |
            |            v
            |     +---------------+
            |     | NUD_REACHABLE |  地址已解析，可达
            |     +---------------+
            |            |
            |    超时 (reachable_time, 默认 30s)
            |    或长时间无上层确认
            |            |
            |            v
            |     +------------+
            |     | NUD_STALE  |  可能过期，但仍可用
            |     +------------+
            |            |
            |    有新数据包要发送
            |            |
            |            v
            |     +------------+
            |     | NUD_DELAY  |  延迟探测 (等待上层确认)
            |     +------------+    delay_probe_time = 5s
            |            |
            |    延迟超时，无确认
            |            |
            |            v
            |     +------------+
            |     | NUD_PROBE  |  主动发送单播 ARP 探测
            |     +------------+
            |            |
            |      +-----+-----+
            |      |           |
            |   收到应答    超过 ucast_probes 次无应答
            |      |           |
            |      v           v
            | NUD_REACHABLE  +------------+
            |                | NUD_FAILED |  地址解析失败
            +----------------+------------+
                                   |
                              GC 回收或重新尝试
```

#### NUD 状态定义

| 状态 | 值 | 含义 | output 函数 |
|------|----|------|-------------|
| NUD_INCOMPLETE | 0x01 | 正在解析，ARP 请求已发出 | neigh_resolve_output |
| NUD_REACHABLE | 0x02 | 已确认可达 | neigh_connected_output |
| NUD_STALE | 0x04 | 可能过期 | neigh_resolve_output |
| NUD_DELAY | 0x08 | 延迟探测中 | neigh_resolve_output |
| NUD_PROBE | 0x10 | 主动探测中 | neigh_resolve_output |
| NUD_FAILED | 0x20 | 解析失败 | neigh_resolve_output |
| NUD_NOARP | 0x40 | 不需要 ARP | neigh_direct_output |
| NUD_PERMANENT | 0x80 | 静态配置 | neigh_connected_output |

#### 状态组合宏

```c
#define NUD_VALID     (NUD_PERMANENT|NUD_NOARP|NUD_REACHABLE|NUD_PROBE|NUD_STALE|NUD_DELAY)
#define NUD_CONNECTED (NUD_PERMANENT|NUD_NOARP|NUD_REACHABLE)
#define NUD_IN_TIMER  (NUD_INCOMPLETE|NUD_REACHABLE|NUD_DELAY|NUD_PROBE)
```

### 3.4 neigh_ops 操作函数集

```
arp_constructor() 根据设备类型选择 neigh_ops:

+----------------------+     设备无 header_ops (如隧道设备)
| arp_direct_ops       |     不需要 ARP 解析
| .output = neigh_direct_output
| .connected_output = neigh_direct_output
+----------------------+

+----------------------+     设备有 header_ops->cache (如以太网)
| arp_hh_ops           |     使用 L2 头缓存加速
| .solicit = arp_solicit
| .error_report = arp_error_report
| .output = neigh_resolve_output
| .connected_output = neigh_resolve_output
+----------------------+

+----------------------+     设备有 header_ops 但无 cache
| arp_generic_ops      |     通用 ARP 操作
| .solicit = arp_solicit
| .error_report = arp_error_report
| .output = neigh_resolve_output
| .connected_output = neigh_connected_output
+----------------------+
```

---

## 4. ARP 缓存管理

### 4.1 用户空间到内核的映射

```
$ ip neigh show
192.168.1.1 dev eth0 lladdr aa:bb:cc:dd:ee:ff REACHABLE
192.168.1.2 dev eth0 lladdr 11:22:33:44:55:66 STALE
192.168.1.3 dev eth0  FAILED

对应内核数据结构:
+------------------+
| arp_tbl          |  neigh_table
|   .nht           |
|     .hash_heads  |
+------------------+
         |
    hash(192.168.1.1, eth0)
         |
         v
+----------------------------+
| struct neighbour           |
| .primary_key = 192.168.1.1 |  <-- ip neigh 中的 IP 地址
| .dev = eth0                |  <-- dev 字段
| .ha = aa:bb:cc:dd:ee:ff    |  <-- lladdr 字段
| .nud_state = NUD_REACHABLE |  <-- 状态字段 (REACHABLE/STALE/FAILED)
| .updated = <jiffies>       |
| .confirmed = <jiffies>     |
+----------------------------+
```

### 4.2 垃圾回收 (GC)

```
垃圾回收由 neigh_periodic_work() 执行:
  - 每 gc_interval (30s) 运行一次
  - 扫描哈希表中的邻居表项
  - 清理条件:
      entries > gc_thresh1 (128) 且表项处于 NUD_FAILED/NUD_STALE
      entries > gc_thresh3 (1024) 时强制清理

阈值含义:
  gc_thresh1 = 128   : 低于此值不主动 GC
  gc_thresh2 = 512   : 超过此值 GC 变得更激进
  gc_thresh3 = 1024  : 硬上限，新建表项会被拒绝
```

### 4.3 /proc 接口

```
/proc/net/arp  ->  arp_seq_show()
  使用 neigh_seq_start/next/stop 遍历 arp_tbl
  格式: IP地址  HW类型  标志  HW地址  掩码  设备名
  跳过 NUD_NOARP 状态的表项

/proc/sys/net/ipv4/neigh/<dev>/  ->  sysctl 参数 (见第 8 节)
```

---

## 5. ARP 代理 (Proxy ARP)

### 5.1 工作原理

```
当主机 A 发送 ARP 请求查询主机 C 的 MAC，
如果路由器 R 启用了 Proxy ARP 且知道如何到达 C:

主机 A (192.168.1.0/24)          路由器 R           主机 C (10.0.0.0/24)
    |                               |                    |
    |-- ARP: who-has 10.0.0.5 ---->|                    |
    |                               |                    |
    |   R 检查:                      |                    |
    |   1. tip 不是本机 IP           |                    |
    |   2. IN_DEV_FORWARD=1          |                    |
    |   3. 路由表有到 10.0.0.5 的路由|                    |
    |   4. 出口设备 != 入口设备      |                    |
    |   5. IN_DEV_PROXY_ARP=1        |                    |
    |                               |                    |
    |<- ARP REPLY: 10.0.0.5 is-at   |                    |
    |   R 的 MAC 地址                |                    |
    |                               |                    |
    | 后续 A->C 的数据包发到 R 的 MAC|                    |
    |-------- IP 包 --------------->|------- 转发 ------>|
```

### 5.2 内核实现路径

```c
// arp_process() 中的 proxy ARP 判断:
if (IN_DEV_FORWARD(in_dev)) {
    if (addr_type == RTN_UNICAST &&
        (arp_fwd_proxy(in_dev, dev, rt) ||       // 标准 proxy ARP
         arp_fwd_pvlan(in_dev, dev, rt, ...) ||  // Private VLAN proxy
         pneigh_lookup(&arp_tbl, ...)))           // 静态 proxy 表项
    {
        // 发送 ARP REPLY，用本机 MAC 应答
        arp_send_dst(ARPOP_REPLY, ...);
    }
}
```

### 5.3 三种代理模式

| 模式 | 函数 | 启用条件 | 说明 |
|------|------|----------|------|
| 标准代理 | `arp_fwd_proxy()` | `proxy_arp=1` | 出入设备不同时代理 |
| Private VLAN | `arp_fwd_pvlan()` | `proxy_arp_pvlan=1` | 同设备也可代理 (RFC 3069) |
| 静态代理 | `pneigh_lookup()` | `ip neigh add proxy` | 按 IP 精确配置 |

### 5.4 代理延迟队列

```
为避免多个代理同时应答导致冲突:
- 如果 NEIGH_VAR(PROXY_DELAY) != 0 且包不是本地排队的
- 将 skb 排入 proxy_queue
- proxy_timer 到期后调用 parp_redo() -> arp_process() 重新处理
```

---

## 6. Gratuitous ARP

### 6.1 定义

Gratuitous ARP 是一种特殊的 ARP 包，其中 sender IP == target IP:
- 用于通告 IP-MAC 映射变更 (如 VRRP 主备切换)
- 用于检测 IP 冲突 (DAD - Duplicate Address Detection)
- 可以是 REQUEST 也可以是 REPLY

### 6.2 内核识别逻辑

```c
// arp_is_garp():
static bool arp_is_garp(...) {
    bool is_garp = (tip == sip);  // 源 IP == 目标 IP

    // 如果是 REPLY，还要求源 MAC == 目标 MAC
    if (is_garp && ar_op == ARPOP_REPLY)
        is_garp = tha && !memcmp(tha, sha, dev->addr_len);

    // 只接受 RTN_UNICAST 类型的地址
    if (is_garp) {
        *addr_type = inet_addr_type_dev_table(net, dev, sip);
        if (*addr_type != RTN_UNICAST)
            is_garp = false;
    }
    return is_garp;
}
```

### 6.3 处理流程

```
收到 Gratuitous ARP:
    |
    v
arp_accept(in_dev, sip) 检查是否接受
    |
    +-- arp_accept = 0: 不接受 (默认)
    |
    +-- arp_accept = 1: 总是接受
    |
    +-- arp_accept = 2: 仅在 sip 与本机同子网时接受
    |
    v (接受的情况)
如果邻居表项已存在:
    neigh_update(n, sha, NUD_STALE, OVERRIDE)
    更新 MAC 地址

如果邻居表项不存在:
    __neigh_lookup(&arp_tbl, &sip, dev, 1)  // 创建新表项
    neigh_update()
```

### 6.4 DROP_GRATUITOUS_ARP

```c
// 某些无线部署场景下，gratuitous ARP 被视为攻击:
if (sip == tip && IN_DEV_ORCONF(in_dev, DROP_GRATUITOUS_ARP))
    goto out_free_skb;  // 直接丢弃
```

---

## 7. 关键数据结构图示

### 7.1 ARP 报文结构 (struct arphdr)

```
+-------+-------+-------+-------+-------+-------+-------+-------+
|    以太网帧头 (14 字节)                                          |
| dst MAC (6B) | src MAC (6B) | EtherType=0x0806 (2B)            |
+-------+-------+-------+-------+-------+-------+-------+-------+
|                  ARP 报文                                        |
+-------+-------+-------+-------+-------+-------+-------+-------+
| ar_hrd (2B)   | ar_pro (2B)   | ar_hln| ar_pln| ar_op (2B)    |
| 硬件类型=0x01 | 协议类型=0x0800| =6    | =4    | 1=REQ 2=REPLY |
+-------+-------+-------+-------+-------+-------+-------+-------+
| Sender Hardware Address (SHA) - 发送方 MAC (6 字节)              |
+-------+-------+-------+-------+-------+-------+-------+-------+
| Sender Protocol Address (SPA) - 发送方 IP (4 字节)               |
+-------+-------+-------+-------+-------+-------+-------+-------+
| Target Hardware Address (THA) - 目标 MAC (6 字节)                |
+-------+-------+-------+-------+-------+-------+-------+-------+
| Target Protocol Address (TPA) - 目标 IP (4 字节)                 |
+-------+-------+-------+-------+-------+-------+-------+-------+

内核结构体:
struct arphdr {
    __be16 ar_hrd;    // 硬件类型 (ARPHRD_ETHER = 1)
    __be16 ar_pro;    // 协议类型 (ETH_P_IP = 0x0800)
    unsigned char ar_hln;  // 硬件地址长度 (6)
    unsigned char ar_pln;  // 协议地址长度 (4)
    __be16 ar_op;     // 操作码 (ARPOP_REQUEST=1, ARPOP_REPLY=2)
};
// 注意: SHA/SPA/THA/TPA 紧跟在 arphdr 之后，通过指针算术访问
// arp_ptr = (unsigned char *)(arp + 1);
```

### 7.2 邻居表全景

```
                       arp_tbl (struct neigh_table)
                       ==============================
                              |
           +------------------+------------------+
           |                  |                  |
     neigh_hash_table    parms_list         proxy_queue
     (动态哈希表)        (每设备参数)       (延迟代理队列)
           |                  |
           v                  v
  hash_heads[0] ----+    +--------+--------+
  hash_heads[1] -+  |    | eth0   | wlan0  |  neigh_parms
  hash_heads[2]  |  |    | parms  | parms  |  (每设备独立超时参数)
      ...        |  |    +--------+--------+
  hash_heads[N]  |  |
           |     |  |
           v     v  v
        neighbour 链表 (hlist):
        
  [桶0] -> neigh(192.168.1.1/eth0) -> neigh(10.0.0.1/eth0) -> NULL
  [桶1] -> neigh(192.168.1.100/eth0) -> NULL
  [桶2] -> NULL
  ...

  每个 neighbour:
  +--------------------------------+
  | primary_key = IP 地址           |
  | dev = 网络设备                  |
  | ha = MAC 地址                   |
  | nud_state = NUD 状态            |
  | timer = 状态机定时器            |
  | arp_queue = 等待解析的 skb 队列 |
  | ops = arp_generic_ops/hh_ops   |
  | output = neigh_resolve/connected|
  | hh = L2 头缓存                 |
  +--------------------------------+
```

### 7.3 arp_create() 构造的 skb 内存布局

```
skb 结构:
+------------------------------------------+
| headroom (LL_RESERVED_SPACE)             |  为 L2 头预留
+------------------------------------------+
| L2 头 (以太网: 14 字节)                   |  dev_hard_header() 填充
|   dst_mac | src_mac | type=0x0806        |
+------------------------------------------+
| ARP 头 (struct arphdr: 8 字节)            |  <-- skb->network_header
|   ar_hrd | ar_pro | ar_hln | ar_pln      |
|   ar_op                                   |
+------------------------------------------+
| ARP 负载 (28 字节, 以太网+IPv4)           |
|   SHA (6B) | SPA (4B) | THA (6B) | TPA (4B)
+------------------------------------------+
| tailroom (needed_tailroom)               |
+------------------------------------------+

skb 元数据:
  skb->dev = 出口设备
  skb->protocol = ETH_P_ARP (0x0806)
  skb->network_header 指向 arphdr
```

---

## 8. 调试断点建议

### 8.1 GDB/kprobe 断点位置

| 断点函数 | 触发场景 | 观察内容 |
|----------|----------|----------|
| `arp_rcv` | 收到任何 ARP 包 | skb 内容, dev |
| `arp_process` | ARP 包通过 netfilter 后 | sip, tip, sha, arp->ar_op |
| `arp_solicit` | 邻居子系统触发 ARP 请求 | neigh->primary_key, probes |
| `arp_send_dst` | 发送 ARP 包 | type, dest_ip, src_ip |
| `arp_constructor` | 新建邻居表项 | neigh->dev, addr |
| `neigh_update` | 邻居表项状态更新 | neigh, lladdr, new_state |
| `neigh_timer_handler` | NUD 定时器触发 | neigh->nud_state |
| `neigh_resolve_output` | 发包需要解析地址 | neigh, skb |

### 8.2 bpftrace 示例

```bash
# 追踪所有 ARP 请求发送
bpftrace -e 'kprobe:arp_solicit {
    $neigh = (struct neighbour *)arg0;
    $ip = *(uint32 *)($neigh->primary_key);
    printf("ARP solicit for %s dev=%s probes=%d\n",
        ntop(AF_INET, $ip),
        $neigh->dev->name,
        $neigh->probes.counter);
}'

# 追踪 ARP 收包
bpftrace -e 'kprobe:arp_rcv {
    $skb = (struct sk_buff *)arg0;
    $dev = (struct net_device *)arg1;
    printf("ARP rcv on %s pkt_type=%d\n", $dev->name, $skb->pkt_type);
}'

# 追踪邻居状态变化
bpftrace -e 'kprobe:neigh_update {
    $neigh = (struct neighbour *)arg0;
    $new_state = arg2;
    $ip = *(uint32 *)($neigh->primary_key);
    printf("neigh_update %s: old=%d new=%d\n",
        ntop(AF_INET, $ip),
        $neigh->nud_state, $new_state);
}'
```

### 8.3 ftrace 追踪

```bash
# 启用 ARP 相关函数追踪
echo 'arp_rcv arp_process arp_solicit arp_send_dst arp_constructor' > \
    /sys/kernel/debug/tracing/set_ftrace_filter
echo function > /sys/kernel/debug/tracing/current_tracer
echo 1 > /sys/kernel/debug/tracing/tracing_on
cat /sys/kernel/debug/tracing/trace_pipe
```

### 8.4 用户空间调试命令

```bash
# 查看 ARP 缓存
ip neigh show

# 手动添加静态 ARP 表项
ip neigh add 192.168.1.1 lladdr aa:bb:cc:dd:ee:ff dev eth0 nud permanent

# 删除 ARP 表项
ip neigh del 192.168.1.1 dev eth0

# 刷新所有 ARP 缓存
ip neigh flush all

# 添加代理 ARP 表项
ip neigh add proxy 10.0.0.1 dev eth0

# 监视 ARP 变化事件
ip monitor neigh

# 查看邻居表统计
cat /proc/net/stat/arp_cache
```

---

## 9. 相关 sysctl 参数

### 9.1 ARP 行为控制

| 参数路径 | 默认值 | 说明 |
|----------|--------|------|
| `net.ipv4.conf.<dev>.arp_announce` | 0 | ARP 请求中源 IP 的选择策略 |
| `net.ipv4.conf.<dev>.arp_ignore` | 0 | 对 ARP 请求的忽略策略 |
| `net.ipv4.conf.<dev>.arp_filter` | 0 | 基于路由的 ARP 过滤 |
| `net.ipv4.conf.<dev>.arp_accept` | 0 | 是否接受 gratuitous ARP |
| `net.ipv4.conf.<dev>.proxy_arp` | 0 | 是否启用代理 ARP |
| `net.ipv4.conf.<dev>.proxy_arp_pvlan` | 0 | 是否启用 Private VLAN 代理 |
| `net.ipv4.conf.<dev>.drop_gratuitous_arp` | 0 | 是否丢弃 gratuitous ARP |
| `net.ipv4.conf.<dev>.arp_evict_nocarrier` | 1 | 链路断开时是否清除 ARP 缓存 |

### 9.2 arp_announce 详解

```
0 (默认): 使用任何本地 IP 作为 ARP 请求源地址
          允许使用配置在其他接口上的 IP

1: 尽量使用与目标同子网的 IP
   如果 sip 是本地地址且与 target 同子网，则使用
   否则退回到 mode 2

2: 只使用 "最佳" 本地地址
   通过 inet_select_addr() 选择与目标同子网的主 IP
   典型场景: LVS (Linux Virtual Server) 中 Real Server 的配置
```

### 9.3 arp_ignore 详解

```
0 (默认): 对任何本机 IP 的 ARP 请求都应答

1: 只应答目标 IP 配置在入口接口上的请求
   典型场景: LVS DR 模式，避免 VIP 在 lo 上的 ARP 泄露

2: 只应答目标 IP 在入口接口上且与源 IP 同子网的请求

3: 不应答 scope host 的地址 (如 lo 上的地址)

8: 不应答任何 ARP 请求
```

### 9.4 邻居子系统参数

| 参数路径 | 默认值 | 说明 |
|----------|--------|------|
| `net.ipv4.neigh.<dev>.base_reachable_time_ms` | 30000 | REACHABLE 状态基础超时 |
| `net.ipv4.neigh.<dev>.delay_first_probe_time` | 5 | DELAY->PROBE 的等待时间(s) |
| `net.ipv4.neigh.<dev>.gc_stale_time` | 60 | STALE 表项被 GC 的时间(s) |
| `net.ipv4.neigh.<dev>.mcast_solicit` | 3 | 广播探测最大次数 |
| `net.ipv4.neigh.<dev>.ucast_solicit` | 3 | 单播探测最大次数 |
| `net.ipv4.neigh.<dev>.retrans_time_ms` | 1000 | 探测重传间隔(ms) |
| `net.ipv4.neigh.<dev>.locktime` | 1000 | 防止 ARP 抖动的锁定时间(ms) |
| `net.ipv4.neigh.default.gc_interval` | 30 | GC 运行间隔(s) |
| `net.ipv4.neigh.default.gc_thresh1` | 128 | GC 低阈值 |
| `net.ipv4.neigh.default.gc_thresh2` | 512 | GC 中阈值 |
| `net.ipv4.neigh.default.gc_thresh3` | 1024 | GC 高阈值(硬上限) |

### 9.5 探测次序与计数关系

```
arp_solicit() 中的探测逻辑:

总探测次数 probes = atomic_read(&neigh->probes);

probes -= UCAST_PROBES(3)
  如果 < 0: 发送单播 ARP (用缓存的旧 MAC 作为目标)
             这发生在 NUD_PROBE 状态

probes -= APP_PROBES(0)
  如果 < 0: 发送给用户空间 (arpd)

剩余: 发送广播 ARP
  最多 MCAST_PROBES(3) 次

总探测顺序:
  [单播 x 3] -> [APP x 0] -> [广播 x 3]
  超过后 -> NUD_FAILED
```

---

## 附录: ARP 初始化流程

```
arp_init()  [net/ipv4/arp.c]
    |
    +-- neigh_table_init(NEIGH_ARP_TABLE, &arp_tbl)
    |       初始化邻居哈希表、GC 工作队列、代理定时器
    |
    +-- dev_add_pack(&arp_packet_type)
    |       注册 ETH_P_ARP 协议处理器，使 arp_rcv 能收包
    |
    +-- register_pernet_subsys(&arp_net_ops)
    |       创建 /proc/net/arp
    |
    +-- neigh_sysctl_register(NULL, &arp_tbl.parms, NULL)
    |       注册 /proc/sys/net/ipv4/neigh/default/ 参数
    |
    +-- register_netdevice_notifier(&arp_netdev_notifier)
            监听网络设备事件 (地址变更、状态变化)
```
