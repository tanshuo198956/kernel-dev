# Linux IPv4 协议栈架构详解

## 一、IPv4 在网络栈中的位置

```
┌─────────────────────────────────────────────────────────────────┐
│  用户空间                                                        │
│  send() / recv() / connect() / bind()                           │
└───────────────────────────────┬─────────────────────────────────┘
                                │ 系统调用
                                ▼
┌─────────────────────────────────────────────────────────────────┐
│  Socket 层                                                       │
│  BSD Socket API → AF_INET → struct proto_ops                    │
└───────────────────────────────┬─────────────────────────────────┘
                                │
                                ▼
┌─────────────────────────────────────────────────────────────────┐
│  传输层 (L4)                                                     │
│  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐       │
│  │   TCP    │  │   UDP    │  │   ICMP   │  │  RAW     │       │
│  │tcp_v4_rcv│  │ udp_rcv  │  │ icmp_rcv │  │raw_local │       │
│  └────┬─────┘  └────┬─────┘  └────┬─────┘  └────┬─────┘       │
│       └──────────────┴─────────────┴─────────────┘              │
└───────────────────────────────┬─────────────────────────────────┘
                                │ inet_protos[protocol]->handler
                                │
┌═══════════════════════════════╪═════════════════════════════════╗
║  ★ IPv4 网络层 (L3) ★         │                                 ║
║                               │                                 ║
║  ┌────────────────────────────┴──────────────────────────────┐  ║
║  │                    ip_local_deliver()                      │  ║
║  │                    (本机交付：分片重组 → Netfilter → L4)    │  ║
║  └────────────────────────────┬──────────────────────────────┘  ║
║                               │                                 ║
║  ┌────────────────────────────┴──────────────────────────────┐  ║
║  │                    ip_rcv_finish()                         │  ║
║  │                    (路由查找 → 决定本机/转发/丢弃)          │  ║
║  └────────────────────────────┬──────────────────────────────┘  ║
║                               │                                 ║
║  ┌────────────────────────────┴──────────────────────────────┐  ║
║  │                    ip_rcv()                                │  ║
║  │                    (入口：校验 → Netfilter PRE_ROUTING)     │  ║
║  └────────────────────────────┬──────────────────────────────┘  ║
╚═══════════════════════════════╪═════════════════════════════════╝
                                │
                                ▼
┌─────────────────────────────────────────────────────────────────┐
│  链路层 (L2)                                                     │
│  netif_receive_skb() → __netif_receive_skb_core()               │
│    → ptype_all (tcpdump 抓包)                                   │
│    → ptype_base[ETH_P_IP] → ip_rcv                              │
└───────────────────────────────┬─────────────────────────────────┘
                                │
                                ▼
┌─────────────────────────────────────────────────────────────────┐
│  设备驱动 / NAPI                                                 │
│  网卡中断 → softirq → net_rx_action → napi_poll → 驱动 poll    │
└─────────────────────────────────────────────────────────────────┘
```

## 二、IPv4 收包完整流程

```
网卡收到 IP 数据包
    │
    ▼ NAPI poll → netif_receive_skb
    │
    ▼ L2 根据 EtherType (0x0800) 分发
    │
┌───▼──────────────────────────────────────────────────────────────┐
│  ip_rcv() — IP 收包入口                         [ip_input.c:603] │
│                                                                  │
│  ┌─ ip_rcv_core() — 核心校验 ──────────────────────────────────┐ │
│  │                                                              │ │
│  │  1. 丢弃非本机包 (PACKET_OTHERHOST)                          │ │
│  │  2. skb_share_check() — 确保 skb 不被共享                   │ │
│  │  3. pskb_may_pull(sizeof(iphdr)) — 确保能访问 IP 头          │ │
│  │  4. 校验:                                                    │ │
│  │     • iph->ihl >= 5 (头部至少 20 字节)                       │ │
│  │     • iph->version == 4                                      │ │
│  │     • ip_fast_csum() 校验和                                  │ │
│  │     • tot_len 与 skb->len 一致性                             │ │
│  │  5. pskb_trim_rcsum() — 去除链路层填充                       │ │
│  │  6. 设置 transport_header 偏移                               │ │
│  │  7. 清零 IPCB (IP Control Block)                             │ │
│  │                                                              │ │
│  └──────────────────────────────────────────────────────────────┘ │
│                                                                  │
│  NF_HOOK(NF_INET_PRE_ROUTING) ← Netfilter: iptables PREROUTING  │
│    │                                                             │
│    └─→ ip_rcv_finish()                                           │
└──────────────────────────────────────────────────────────────────┘
          │
          ▼
┌──────────────────────────────────────────────────────────────────┐
│  ip_rcv_finish() — 路由决策                     [ip_input.c:478] │
│                                                                  │
│  ┌─ ip_rcv_finish_core() ──────────────────────────────────────┐ │
│  │                                                              │ │
│  │  1. Early Demux (可选优化):                                  │ │
│  │     • TCP: tcp_v4_early_demux() — 快速关联已有连接           │ │
│  │     • UDP: udp_v4_early_demux() — 快速关联已有 socket        │ │
│  │                                                              │ │
│  │  2. 路由查找:                                                │ │
│  │     ip_route_input_noref(skb, daddr, saddr, tos, dev)        │ │
│  │       → fib_lookup() — 查找 FIB (转发信息库)                 │ │
│  │       → 设置 skb_dst(skb) = rtable                           │ │
│  │       → 决定 dst_input 指向:                                 │ │
│  │           ip_local_deliver (本机)                             │ │
│  │           ip_forward       (转发)                             │ │
│  │           ip_error         (不可达)                           │ │
│  │                                                              │ │
│  │  3. IP 选项处理 (如果 ihl > 5):                              │ │
│  │     ip_rcv_options() — 源路由、记录路由等                     │ │
│  │                                                              │ │
│  │  4. 统计: 组播/广播计数                                      │ │
│  │                                                              │ │
│  └──────────────────────────────────────────────────────────────┘ │
│                                                                  │
│  dst_input(skb) → skb_dst(skb)->input(skb)                       │
│    → 根据路由结果分流:                                            │
└──────────┬───────────────────────────┬───────────────────────────┘
           │                           │
     本机包 │                     转发包 │
           ▼                           ▼
┌─────────────────────┐    ┌─────────────────────────┐
│  ip_local_deliver() │    │  ip_forward()           │
│                     │    │                         │
│  1. 分片重组:       │    │  1. TTL 检查 (>1?)      │
│     ip_defrag()     │    │  2. TTL--               │
│                     │    │  3. Netfilter FORWARD   │
│  2. Netfilter:      │    │  4. ip_forward_finish() │
│     NF_INET_LOCAL_IN│    │  5. dst_output()        │
│                     │    │     → ip_output()       │
│  3. ip_local_       │    │     → 发到出接口        │
│     deliver_finish()│    │                         │
└─────────┬───────────┘    └─────────────────────────┘
          │
          ▼
┌──────────────────────────────────────────────────────────────────┐
│  ip_local_deliver_finish() — 交付上层        [ip_input.c:229]    │
│                                                                  │
│  1. __skb_pull(network_header_len) — 剥离 IP 头                  │
│  2. ip_protocol_deliver_rcu() — 按协议号分发                     │
└──────────────────────────────────────────────────────────────────┘
          │
          ▼
┌──────────────────────────────────────────────────────────────────┐
│  ip_protocol_deliver_rcu() — 协议分发        [ip_input.c:189]    │
│                                                                  │
│  1. raw_local_deliver() — 先交给 RAW socket (tcpdump 等)         │
│                                                                  │
│  2. inet_protos[protocol]->handler:                              │
│     ┌─────────────────────────────────────────────────────────┐  │
│     │ protocol == IPPROTO_TCP (6)  → tcp_v4_rcv(skb)          │  │
│     │ protocol == IPPROTO_UDP (17) → udp_rcv(skb)             │  │
│     │ protocol == IPPROTO_ICMP (1) → icmp_rcv(skb)            │  │
│     │ protocol == IPPROTO_IGMP (2) → igmp_rcv(skb)            │  │
│     │ 未注册协议                   → ICMP Protocol Unreachable │  │
│     └─────────────────────────────────────────────────────────┘  │
└──────────────────────────────────────────────────────────────────┘
```

## 三、IPv4 发包完整流程

```
用户空间 send() / sendto() / sendmsg()
    │
    ▼ 系统调用 → socket 层 → 传输层
    │
    │ TCP: tcp_transmit_skb() → ip_queue_xmit()
    │ UDP: udp_sendmsg() → ip_make_skb() → udp_send_skb() → ip_send_skb()
    │ RAW: raw_sendmsg() → ip_push_pending_frames()
    │
    ▼
┌──────────────────────────────────────────────────────────────────┐
│  ip_queue_xmit() / ip_push_pending_frames()                      │
│  → __ip_queue_xmit() — TCP 发包主路径                            │
│                                                                  │
│  1. 路由查找 (如果还没有):                                        │
│     ip_route_output_flow()                                       │
│     → fib_lookup() → 确定出接口和下一跳                          │
│                                                                  │
│  2. 构建 IP 头:                                                  │
│     • version = 4, ihl = 5                                       │
│     • tos, ttl (从 socket 选项)                                  │
│     • protocol (TCP=6, UDP=17)                                   │
│     • saddr, daddr                                               │
│     • id (IP 标识符)                                             │
│     • tot_len                                                    │
│     • 校验和 = 0 (后面填)                                        │
│                                                                  │
│  3. IP 选项 (如果有)                                              │
└───────────────────────────────┬──────────────────────────────────┘
                                │
                                ▼
┌──────────────────────────────────────────────────────────────────┐
│  ip_local_out() — 本地发出                                        │
│                                                                  │
│  1. ip_send_check() — 计算 IP 校验和                              │
│  2. NF_HOOK(NF_INET_LOCAL_OUT) ← Netfilter: iptables OUTPUT      │
│  3. dst_output(skb) → ip_output()                                │
└───────────────────────────────┬──────────────────────────────────┘
                                │
                                ▼
┌──────────────────────────────────────────────────────────────────┐
│  ip_output() — IP 输出                                            │
│                                                                  │
│  1. NF_HOOK(NF_INET_POST_ROUTING) ← Netfilter: iptables POSTROUTING│
│  2. ip_finish_output()                                           │
└───────────────────────────────┬──────────────────────────────────┘
                                │
                                ▼
┌──────────────────────────────────────────────────────────────────┐
│  ip_finish_output() — 分片与发送                                  │
│                                                                  │
│  if (skb->len > mtu)                                             │
│      → ip_fragment() — IP 分片                                   │
│  else                                                            │
│      → ip_finish_output2()                                       │
│          → neigh_output() — 邻居子系统 (ARP 解析)                │
│            → dev_queue_xmit() — 交给设备队列                     │
│              → 网卡驱动 → 发送                                   │
└──────────────────────────────────────────────────────────────────┘
```

## 四、Netfilter 钩子点

```
收包方向:
─────────────────────────────────────────────────────────────

  网卡 → ip_rcv
          │
          ▼
    ┌─────────────┐     ┌─────────────┐     ┌──────────────┐
    │ PRE_ROUTING │────→│  ROUTING    │────→│  LOCAL_IN    │──→ 传输层
    │ (DNAT,      │     │  DECISION   │     │ (filter,     │
    │  mangle)    │     │             │     │  conntrack)  │
    └─────────────┘     └──────┬──────┘     └──────────────┘
                               │
                               │ 转发
                               ▼
                        ┌─────────────┐     ┌──────────────┐
                        │  FORWARD    │────→│ POST_ROUTING │──→ 网卡
                        │ (filter)    │     │ (SNAT,       │
                        │             │     │  masquerade) │
                        └─────────────┘     └──────────────┘

发包方向:
─────────────────────────────────────────────────────────────

  传输层 → ip_local_out
            │
            ▼
      ┌─────────────┐     ┌─────────────┐     ┌──────────────┐
      │ LOCAL_OUT   │────→│  ROUTING    │────→│ POST_ROUTING │──→ 网卡
      │ (DNAT,      │     │  DECISION   │     │ (SNAT,       │
      │  filter)    │     │             │     │  masquerade) │
      └─────────────┘     └─────────────┘     └──────────────┘


对应 iptables 表:
┌───────────────┬────────────────────────────────────────────┐
│ 钩子点         │ 经过的表 (按优先级顺序)                     │
├───────────────┼────────────────────────────────────────────┤
│ PRE_ROUTING   │ raw → conntrack → mangle → nat (DNAT)     │
│ LOCAL_IN      │ mangle → filter → nat (SNAT)              │
│ FORWARD       │ mangle → filter                           │
│ LOCAL_OUT     │ raw → conntrack → mangle → nat → filter   │
│ POST_ROUTING  │ mangle → nat (SNAT/MASQUERADE)            │
└───────────────┴────────────────────────────────────────────┘
```

## 五、IP 分片与重组

```
发送端分片 (ip_fragment):
─────────────────────────────────────────────────────────────

原始包 (3000 bytes, MTU=1500):

┌──────────────────────────────────────────────────────┐
│ IP Header │            Payload (2980 bytes)           │
│  (20 B)   │                                          │
└──────────────────────────────────────────────────────┘
                        │
                        ▼ ip_do_fragment()
                        │
    ┌───────────────────────────┐  ┌───────────────────────────┐
    │ IP Hdr │ Payload (1480 B) │  │ IP Hdr │ Payload (1500 B) │
    │ MF=1   │ offset=0         │  │ MF=0   │ offset=1480      │
    │ id=X   │                  │  │ id=X   │                  │
    └───────────────────────────┘  └───────────────────────────┘
    Fragment 1 (1500 bytes)         Fragment 2 (1520 bytes)


接收端重组 (ip_defrag):
─────────────────────────────────────────────────────────────

ip_local_deliver() 中调用:
  if (ip_is_fragment(iph))
      ip_defrag(net, skb, IP_DEFRAG_LOCAL_DELIVER)

重组逻辑:
  1. 根据 {saddr, daddr, id, protocol} 查找/创建 ipq (队列)
  2. 将分片插入队列 (按 offset 排序)
  3. 检查是否收齐所有分片 (第一片 offset=0, 最后片 MF=0)
  4. 拼接成完整包，继续处理

超时回收:
  分片队列有 30 秒超时 (sysctl: net.ipv4.ipfrag_time)
  超时未收齐 → 丢弃所有分片 → 发送 ICMP Time Exceeded
```

## 六、路由子系统

```
路由查找核心:

  ip_route_input_noref(skb, daddr, saddr, tos, dev)
      │
      ├─ 查找路由缓存 (rt_cache)
      │
      └─ fib_lookup(net, &fl4, &res)  ← FIB (Forwarding Information Base)
           │
           ├─ 查找 local 表 (table 255): 本机地址
           ├─ 查找 main 表 (table 254): 主路由表
           └─ 查找策略路由表 (ip rule)
           │
           ▼ 查找结果
      ┌────────────────────────────────────────────────────┐
      │ RTN_LOCAL     → dst.input = ip_local_deliver       │
      │                  (本机地址，交付上层)                │
      │ RTN_UNICAST   → dst.input = ip_forward             │
      │                  (转发到下一跳)                     │
      │ RTN_BROADCAST → dst.input = ip_local_deliver       │
      │                  (广播，交付上层)                    │
      │ RTN_MULTICAST → dst.input = ip_mr_input            │
      │                  (组播路由)                         │
      │ RTN_UNREACHABLE → ICMP Destination Unreachable     │
      │ RTN_BLACKHOLE   → 静默丢弃                         │
      └────────────────────────────────────────────────────┘


路由表查看:
  $ ip route show
  default via 10.0.2.1 dev eth0
  10.0.2.0/24 dev eth0 scope link

  $ ip route get 8.8.8.8
  8.8.8.8 via 10.0.2.1 dev eth0 src 10.0.2.15
```

## 七、关键数据结构

```
┌─────────────────────────────────────────────────────────────────┐
│  struct iphdr — IP 头部 (20-60 字节)                             │
├─────────────────────────────────────────────────────────────────┤
│  0                   1                   2                   3   │
│  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1│
│ +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+│
│ |Version|  IHL  |    TOS/DSCP   |          Total Length         |│
│ +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+│
│ |         Identification        |Flags|      Fragment Offset    |│
│ +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+│
│ |  Time to Live |    Protocol   |         Header Checksum       |│
│ +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+│
│ |                       Source Address                          |│
│ +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+│
│ |                    Destination Address                        |│
│ +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+│
│ |                    Options (if IHL > 5)                       |│
│ +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+│
└─────────────────────────────────────────────────────────────────┘

内核中的字段访问:
  struct iphdr *iph = ip_hdr(skb);
  iph->version    // 4
  iph->ihl        // 头长度 (单位: 4字节, 通常=5 即 20 字节)
  iph->tos        // 服务类型 / DSCP + ECN
  iph->tot_len    // 总长度 (网络字节序)
  iph->id         // 标识符 (分片重组用)
  iph->frag_off   // 标志 + 分片偏移
  iph->ttl        // 生存时间 (每跳减 1)
  iph->protocol   // 上层协议号 (TCP=6, UDP=17, ICMP=1)
  iph->check      // 头部校验和
  iph->saddr      // 源 IP (网络字节序)
  iph->daddr      // 目的 IP (网络字节序)


┌─────────────────────────────────────────────────────────────────┐
│  struct sk_buff 中 IP 相关字段                                    │
├─────────────────────────────────────────────────────────────────┤
│  skb->network_header    → 指向 IP 头起始                         │
│  skb->transport_header  → 指向 TCP/UDP 头起始                    │
│  skb->pkt_type          → PACKET_HOST / OTHERHOST / BROADCAST   │
│  skb_dst(skb)           → 路由条目 (rtable)                      │
│  IPCB(skb)              → inet_skb_parm (IP 控制块)              │
│    .flags               → IPSKB_FORWARDED / IPSKB_FRAG_COMPLETE │
│    .opt                 → IP 选项解析结果                         │
└─────────────────────────────────────────────────────────────────┘


┌─────────────────────────────────────────────────────────────────┐
│  struct net_protocol — 上层协议注册 (inet_protos[])               │
├─────────────────────────────────────────────────────────────────┤
│  .handler      → 收包处理函数 (tcp_v4_rcv / udp_rcv / icmp_rcv) │
│  .no_policy    → 是否跳过 xfrm 策略检查                          │
│  .netns_ok     → 是否支持网络命名空间                            │
└─────────────────────────────────────────────────────────────────┘
```

## 八、Early Demux 优化

```
传统路径 (无 Early Demux):
  ip_rcv → 路由查找 → ip_local_deliver → 协议分发 → socket 查找

优化路径 (Early Demux):
  ip_rcv → ★ socket 查找 (跳过路由) ★ → ip_local_deliver → 协议分发

原理:
  大部分包属于已建立的连接，socket 上缓存了路由信息。
  在路由查找前先尝试匹配 socket，命中则直接复用缓存的路由。

  tcp_v4_early_demux():
    1. 从 IP+TCP 头提取五元组
    2. __inet_lookup_established() 查找连接表
    3. 如果命中: skb->sk = sk, 复用 sk->sk_rx_dst

控制开关:
  sysctl net.ipv4.ip_early_demux = 1    (总开关)
  sysctl net.ipv4.tcp_early_demux = 1   (TCP)
  sysctl net.ipv4.udp_early_demux = 1   (UDP)
```

## 九、ICMP 处理流程

```
收到 ping 请求:

  ip_rcv → ip_local_deliver → icmp_rcv()
    │
    ├─ icmp_rcv():
    │     解析 ICMP 头
    │     根据 type 分发:
    │       ICMP_ECHO (type=8)      → icmp_echo()
    │       ICMP_ECHOREPLY (type=0) → icmp_unreach() [通知 socket]
    │       ICMP_DEST_UNREACH (3)   → icmp_unreach()
    │       ICMP_TIME_EXCEEDED (11) → icmp_unreach()
    │
    └─ icmp_echo():
          构造回复包 (type=0, code=0)
          ip_send_reply() → ip_output → 发回

发送 ping 请求 (用户空间):
  socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP)
  → sendto() → raw_sendmsg() → ip_push_pending_frames()
    → ip_local_out() → ip_output() → 网卡发送
```

## 十、IPv4 核心源文件

```
net/ipv4/
├── ip_input.c          ← IP 收包 (ip_rcv, ip_local_deliver)
├── ip_output.c         ← IP 发包 (ip_output, ip_queue_xmit)
├── ip_forward.c        ← IP 转发 (ip_forward)
├── ip_fragment.c       ← IP 分片 (ip_do_fragment)
├── ip_options.c        ← IP 选项处理
├── ip_sockglue.c       ← socket 选项 (IP_TTL, IP_TOS 等)
├── route.c             ← 路由缓存和查找
├── fib_frontend.c      ← FIB 前端 (ip route 命令接口)
├── fib_trie.c          ← FIB trie 实现 (路由表数据结构)
├── icmp.c              ← ICMP 协议
├── tcp*.c              ← TCP 协议实现
├── udp.c               ← UDP 协议实现
├── arp.c               ← ARP 协议 (IP→MAC 解析)
├── af_inet.c           ← AF_INET socket 族注册
└── protocol.c          ← 协议注册 (inet_protos[])
```

## 十一、调试断点建议

| 调试目标 | 断点 | 触发方式 |
|----------|------|----------|
| IP 收包入口 | `ip_rcv` | 任何收到的 IP 包 |
| IP 头校验 | `ip_rcv_core` | 同上 |
| 路由决策 | `ip_route_input_noref` | 同上 |
| 本机交付 | `ip_local_deliver` | 目标是本机的包 |
| 协议分发 | `ip_protocol_deliver_rcu` | 同上 |
| TCP 收包 | `tcp_v4_rcv` | TCP 连接数据 |
| UDP 收包 | `udp_rcv` | UDP 数据报 |
| ICMP 收包 | `icmp_rcv` | ping |
| IP 转发 | `ip_forward` | 非本机包 (需开启转发) |
| IP 发包 | `ip_output` | 本机发出的包 |
| IP 分片 | `ip_do_fragment` | 大包超过 MTU |
| ARP 解析 | `arp_rcv` | 新目标首次通信 |

### 在 QEMU 中触发

```sh
# 触发 icmp_rcv
ping 127.0.0.1

# 触发 tcp_v4_rcv (需要网络版 initramfs)
wget http://10.0.2.2

# 触发 ip_forward (需要两个网口 + ip_forward=1)
echo 1 > /proc/sys/net/ipv4/ip_forward
```

## 十二、sysctl 关键参数

| 参数 | 默认值 | 作用 |
|------|--------|------|
| `ip_forward` | 0 | 是否启用 IP 转发 |
| `ip_default_ttl` | 64 | 默认 TTL 值 |
| `ip_early_demux` | 1 | 启用 Early Demux 优化 |
| `ipfrag_time` | 30 | 分片重组超时 (秒) |
| `ipfrag_max_dist` | 64 | 最大乱序分片距离 |
| `conf.all.rp_filter` | 0 | 反向路径过滤 (防欺骗) |
| `conf.all.accept_redirects` | 1 | 是否接受 ICMP 重定向 |
| `conf.all.send_redirects` | 1 | 是否发送 ICMP 重定向 |
| `tcp_early_demux` | 1 | TCP Early Demux |
| `udp_early_demux` | 1 | UDP Early Demux |
