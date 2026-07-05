# sk_buff (skb) 生命周期详解

## 一、skb 是什么

`struct sk_buff` 是 Linux 网络栈中最核心的数据结构，代表一个网络数据包。
每个在内核中流转的包（无论收发）都以 skb 形式存在。

```
┌─────────────────────────────────────────────────────────────────┐
│  struct sk_buff                                                  │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  控制信息:                                                        │
│  ├─ struct net_device *dev      → 关联的网络设备                 │
│  ├─ struct sock *sk             → 关联的 socket                  │
│  ├─ struct dst_entry *_skb_dst  → 路由信息                       │
│  ├─ __u8 pkt_type              → 包类型 (HOST/BROADCAST/...)    │
│  ├─ __u16 protocol             → L3 协议 (ETH_P_IP=0x0800)     │
│  ├─ unsigned int len           → 数据总长度                      │
│  ├─ unsigned int data_len      → 分页数据长度                    │
│  └─ ...                                                         │
│                                                                  │
│  数据指针:                                                        │
│  ├─ sk_buff_data_t transport_header  → L4 头偏移                 │
│  ├─ sk_buff_data_t network_header    → L3 头偏移 (IP)            │
│  ├─ sk_buff_data_t mac_header        → L2 头偏移 (Ethernet)     │
│  ├─ unsigned char *head              → 缓冲区起始               │
│  ├─ unsigned char *data              → 有效数据起始             │
│  ├─ unsigned char *tail              → 有效数据结尾             │
│  └─ unsigned char *end               → 缓冲区结尾              │
│                                                                  │
└─────────────────────────────────────────────────────────────────┘

内存布局:

  head                data              tail               end
   │                   │                 │                  │
   ▼                   ▼                 ▼                  ▼
   ┌───────────────────┬─────────────────┬─────────────────┐
   │    headroom       │   有效数据       │    tailroom     │
   │  (预留给头部)      │  (包内容)       │  (预留给追加)    │
   └───────────────────┴─────────────────┴─────────────────┘

收包时各 header 指针:
   head          mac_header    network_header  transport_header  tail
    │               │              │                │             │
    ▼               ▼              ▼                ▼             ▼
    ┌───────────────┬──────────────┬────────────────┬────────────┐
    │   headroom    │  Eth Header  │   IP Header    │  TCP/UDP   │
    │               │  (14 bytes)  │  (20+ bytes)   │  + payload │
    └───────────────┴──────────────┴────────────────┴────────────┘
```

## 二、收包路径：skb 从哪里来

```
网卡 DMA 将数据写入内存
       │
       ▼
┌──────────────────────────────────────────────────────────────────┐
│  阶段 1: 驱动预分配 skb                                           │
│                                                                  │
│  网卡驱动在初始化时预分配 ring buffer:                             │
│                                                                  │
│  napi_alloc_skb(napi, length)                                    │
│    或                                                            │
│  netdev_alloc_skb(dev, length)                                   │
│    │                                                             │
│    ├─ kmem_cache_alloc(skbuff_cache) — 分配 sk_buff 结构体       │
│    ├─ __alloc_page() 或 kmalloc() — 分配数据缓冲区              │
│    ├─ skb->head = skb->data = buf                                │
│    ├─ skb->tail = skb->data                                      │
│    ├─ skb->end = buf + size                                      │
│    └─ 预留 headroom (NET_SKB_PAD, 通常 64 字节)                  │
│                                                                  │
│  然后将 DMA 地址告诉网卡:                                         │
│    dma_addr = dma_map_single(dev, skb->data, len, DMA_FROM_DEVICE)│
│    写入网卡的 RX descriptor ring                                  │
└──────────────────────────────────────────────────────────────────┘
       │
       │ 网卡收到包，DMA 写入缓冲区，触发中断
       ▼
┌──────────────────────────────────────────────────────────────────┐
│  阶段 2: 驱动 NAPI poll 处理                                      │
│                                                                  │
│  驱动的 poll 函数 (如 virtio_net_poll):                           │
│                                                                  │
│  while (quota--) {                                               │
│      // 从 RX ring 取出已完成的 descriptor                        │
│      skb = ring->skb[idx];                                       │
│      len = descriptor->length;                                   │
│                                                                  │
│      // 解除 DMA 映射                                             │
│      dma_unmap_single(dev, dma_addr, len, DMA_FROM_DEVICE);      │
│                                                                  │
│      // 更新 skb 长度信息                                         │
│      skb_put(skb, len);          // tail += len, skb->len = len  │
│                                                                  │
│      // 设置协议类型 (从 Ethernet 头解析)                          │
│      skb->protocol = eth_type_trans(skb, dev);                   │
│        // → 设置 skb->pkt_type (HOST/BROADCAST/MULTICAST)        │
│        // → 设置 skb->protocol (ETH_P_IP / ETH_P_IPV6)          │
│        // → 推进 skb->data 跳过 Ethernet 头                      │
│        // → 设置 mac_header                                      │
│                                                                  │
│      // 校验和提示 (硬件 offload)                                  │
│      skb->ip_summed = CHECKSUM_UNNECESSARY; // 或 CHECKSUM_NONE  │
│                                                                  │
│      // ★ 交给协议栈 ★                                           │
│      napi_gro_receive(napi, skb);                                │
│        → GRO 合并尝试                                            │
│        → netif_receive_skb() → 进入协议栈                        │
│  }                                                               │
└──────────────────────────────────────────────────────────────────┘
       │
       ▼
┌──────────────────────────────────────────────────────────────────┐
│  阶段 3: 协议栈分发                                               │
│                                                                  │
│  __netif_receive_skb_core():                                     │
│    1. ptype_all 处理 (tcpdump/AF_PACKET 抓包)                    │
│    2. 根据 skb->protocol 查找 ptype_base[] 哈希表                │
│       ETH_P_IP (0x0800) → ip_rcv                                 │
│       ETH_P_IPV6 (0x86DD) → ipv6_rcv                            │
│       ETH_P_ARP (0x0806) → arp_rcv                               │
│    3. 调用注册的 packet_type->func()                              │
│       → ip_rcv(skb, dev, pt, orig_dev)                           │
│                                                                  │
│  此时 skb 的状态:                                                 │
│    skb->data 指向 IP 头                                           │
│    skb->network_header 尚未设置 (ip_rcv_core 中设置)              │
│    skb->protocol = ETH_P_IP                                      │
│    skb->pkt_type = PACKET_HOST                                   │
│    skb->dev = 收包网络设备                                        │
└──────────────────────────────────────────────────────────────────┘
```

## 三、发包路径：skb 如何创建

```
┌──────────────────────────────────────────────────────────────────┐
│  TCP 发包: skb 在传输层创建                                        │
│                                                                  │
│  tcp_sendmsg() → tcp_sendmsg_locked():                           │
│    // 从 socket 发送缓冲区分配 skb                                │
│    skb = tcp_stream_alloc_skb(sk, sk->sk_allocation, ...)        │
│      → alloc_skb_fclone(size, priority)                          │
│         分配 sk_buff + 数据缓冲区                                 │
│                                                                  │
│    // 用户数据拷贝到 skb                                          │
│    skb_copy_to_page_nocache(sk, msg, skb, ...)                   │
│    或 skb_add_data_nocache(sk, skb, msg, copy)                   │
│                                                                  │
│  tcp_write_xmit() → tcp_transmit_skb():                          │
│    // 构建 TCP 头                                                 │
│    skb_push(skb, tcp_header_size)  → data 指针前移               │
│    skb_reset_transport_header(skb)                               │
│    填充 TCP 头字段                                                │
│                                                                  │
│  → __ip_queue_xmit(skb):                                         │
│    // 构建 IP 头                                                  │
│    skb_push(skb, sizeof(struct iphdr))                            │
│    skb_reset_network_header(skb)                                 │
│    填充 IP 头字段                                                 │
└──────────────────────────────────────────────────────────────────┘

┌──────────────────────────────────────────────────────────────────┐
│  UDP 发包: skb 在 IP 层创建                                        │
│                                                                  │
│  udp_sendmsg():                                                  │
│    // 路由查找                                                    │
│    ip_route_output_flow(...)                                     │
│                                                                  │
│    // 创建 skb 并拷贝用户数据                                     │
│    ip_make_skb(sk, &fl4, getfrag, msg, ...)                      │
│      → __ip_append_data():                                       │
│          alloc_skb(alloclen, sk->sk_allocation)                  │
│          // 预留 IP 头和链路层头的空间                              │
│          skb_reserve(skb, hh_len + sizeof(struct iphdr))         │
│          // 设置 transport_header                                 │
│          skb_reset_transport_header(skb)                         │
│          // 拷贝用户数据                                          │
│          getfrag(from, data, offset, copy, ...)                  │
│                                                                  │
│    // 发送                                                        │
│    udp_send_skb(skb, &fl4, ...)                                  │
│      → 填充 UDP 头                                                │
│      → ip_send_skb(skb)                                          │
│        → __ip_local_out(skb)                                     │
│          → 填充 IP 头                                             │
│          → ip_output()                                           │
└──────────────────────────────────────────────────────────────────┘
```

## 四、skb 操作函数

```
数据指针操作:
──────────────────────────────────────────────────────────

skb_put(skb, len):    tail 后移 len，增加 skb->len
  用途: 收包时告诉内核"又收了 len 字节数据"

  Before:  data─────────────────tail        end
  After:   data─────────────────────────tail end
                                ├───len───┤

skb_push(skb, len):   data 前移 len，增加 skb->len
  用途: 发包时添加协议头（IP 头、TCP 头）

  Before:       data────────────────────tail
  After:   data─────────────────────────tail
           ├len─┤

skb_pull(skb, len):   data 后移 len，减少 skb->len
  用途: 收包时剥离已处理的协议头

  Before:  data────────────────────────tail
  After:        data───────────────────tail
           ├len─┤

skb_reserve(skb, len): data 和 tail 同时后移 len
  用途: 分配后预留头部空间

  Before:  head/data/tail                   end
  After:   head    data/tail                end
                ├─len─┤


Header 指针设置:
──────────────────────────────────────────────────────────

skb_reset_mac_header(skb):
  skb->mac_header = skb->data - skb->head

skb_reset_network_header(skb):
  skb->network_header = skb->data - skb->head

skb_reset_transport_header(skb):
  skb->transport_header = skb->data - skb->head

skb_set_network_header(skb, offset):
  skb->network_header = skb->data - skb->head + offset


Header 访问宏:
──────────────────────────────────────────────────────────

ip_hdr(skb)   → (struct iphdr *)(skb->head + skb->network_header)
tcp_hdr(skb)  → (struct tcphdr *)(skb->head + skb->transport_header)
udp_hdr(skb)  → (struct udphdr *)(skb->head + skb->transport_header)
eth_hdr(skb)  → (struct ethhdr *)(skb->head + skb->mac_header)
```

## 五、skb 收包时的变化过程

```
阶段 1: 驱动分配后
┌─────────────────────────────────────────────────┐
│ head          data/tail                    end   │
│  │             │                            │   │
│  ▼             ▼                            ▼   │
│  ┌─────────────┬────────────────────────────┐   │
│  │  headroom   │         (空)               │   │
│  └─────────────┴────────────────────────────┘   │
│  len = 0                                        │
└─────────────────────────────────────────────────┘

阶段 2: DMA 写入后，驱动调用 skb_put(skb, pkt_len)
┌─────────────────────────────────────────────────┐
│ head          data                    tail  end  │
│  │             │                       │     │  │
│  ▼             ▼                       ▼     ▼  │
│  ┌─────────────┬───────────────────────┬─────┐  │
│  │  headroom   │ Eth|IP|TCP|Payload    │tail │  │
│  └─────────────┴───────────────────────┴─────┘  │
│  len = pkt_len                                   │
└─────────────────────────────────────────────────┘

阶段 3: eth_type_trans() 剥离 Ethernet 头
┌─────────────────────────────────────────────────┐
│ head     mac_hdr    data                tail end │
│  │         │         │                   │    │ │
│  ▼         ▼         ▼                   ▼    ▼ │
│  ┌─────────┬─────────┬──────────────────┬────┐  │
│  │headroom │Eth (14B)│ IP|TCP|Payload   │tail│  │
│  └─────────┴─────────┴──────────────────┴────┘  │
│  len = pkt_len - 14                              │
│  protocol = ETH_P_IP                             │
└─────────────────────────────────────────────────┘

阶段 4: ip_rcv_core() 设置 network_header
┌─────────────────────────────────────────────────┐
│ head  mac  net_hdr/data             tail    end  │
│  │     │      │                      │      │  │
│  ▼     ▼      ▼                      ▼      ▼  │
│  ┌─────┬──────┬──────────────────────┬──────┐  │
│  │hroom│ Eth  │ IP | TCP | Payload   │ tail │  │
│  └─────┴──────┴──────────────────────┴──────┘  │
│  transport_header = network_header + ihl*4      │
└─────────────────────────────────────────────────┘

阶段 5: ip_local_deliver_finish() 剥离 IP 头
┌─────────────────────────────────────────────────┐
│ head  mac  net_hdr  trans/data       tail   end  │
│  │     │      │        │              │      │  │
│  ▼     ▼      ▼        ▼              ▼      ▼  │
│  ┌─────┬──────┬────────┬─────────────┬──────┐  │
│  │hroom│ Eth  │ IP Hdr │TCP|Payload  │ tail │  │
│  └─────┴──────┴────────┴─────────────┴──────┘  │
│  __skb_pull(skb, ip_hdr_len)                    │
│  data 现在指向 TCP/UDP 头                        │
└─────────────────────────────────────────────────┘
```

## 六、skb 发包时的构建过程

```
阶段 1: 分配并预留空间
  alloc_skb(size)
  skb_reserve(skb, MAX_HEADER)  // 预留 L2+L3+L4 头空间

┌─────────────────────────────────────────────────┐
│ head                    data/tail           end  │
│  │                       │                  │   │
│  ▼                       ▼                  ▼   │
│  ┌───────────────────────┬──────────────────┐   │
│  │    MAX_HEADER 预留     │     (空)         │   │
│  └───────────────────────┴──────────────────┘   │
└─────────────────────────────────────────────────┘

阶段 2: 写入用户数据 (payload)
  skb_put(skb, payload_len)
  copy_from_user(skb->data, user_buf, payload_len)

┌─────────────────────────────────────────────────┐
│ head                    data        tail    end  │
│  │                       │           │      │   │
│  ▼                       ▼           ▼      ▼   │
│  ┌───────────────────────┬───────────┬──────┐   │
│  │    预留空间            │ Payload   │ free │   │
│  └───────────────────────┴───────────┴──────┘   │
└─────────────────────────────────────────────────┘

阶段 3: 添加 TCP 头 (skb_push)
  skb_push(skb, tcp_hdr_size)
  skb_reset_transport_header(skb)

┌─────────────────────────────────────────────────┐
│ head              trans/data        tail    end  │
│  │                   │               │      │   │
│  ▼                   ▼               ▼      ▼   │
│  ┌───────────────────┬───┬───────────┬──────┐   │
│  │    预留            │TCP│ Payload   │ free │   │
│  └───────────────────┴───┴───────────┴──────┘   │
└─────────────────────────────────────────────────┘

阶段 4: 添加 IP 头 (skb_push)
  skb_push(skb, ip_hdr_size)
  skb_reset_network_header(skb)

┌─────────────────────────────────────────────────┐
│ head        net/data              tail      end  │
│  │             │                   │        │   │
│  ▼             ▼                   ▼        ▼   │
│  ┌─────────────┬───┬───┬──────────┬────────┐   │
│  │  预留(L2)   │ IP│TCP│ Payload  │  free  │   │
│  └─────────────┴───┴───┴──────────┴────────┘   │
└─────────────────────────────────────────────────┘

阶段 5: 添加 Ethernet 头 (dev_hard_header)
  在 neigh_output → dev_hard_header() 中完成

┌─────────────────────────────────────────────────┐
│ head  mac/data                    tail      end  │
│  │      │                          │        │   │
│  ▼      ▼                          ▼        ▼   │
│  ┌──────┬───┬───┬───┬─────────────┬────────┐   │
│  │hroom │Eth│ IP│TCP│  Payload    │  free  │   │
│  └──────┴───┴───┴───┴─────────────┴────────┘   │
│  完整的网络包，交给网卡 DMA 发送                  │
└─────────────────────────────────────────────────┘
```

## 七、skb 引用计数与释放

```
skb->users (引用计数):
  分配时 = 1
  skb_get(skb)     → users++
  kfree_skb(skb)   → users--, 如果归零则释放
  consume_skb(skb) → 同上（语义：正常消费）

释放路径:
  kfree_skb(skb)
    → skb_release_all(skb)
      → skb_release_head_state(skb)  释放关联状态
      → skb_release_data(skb)        释放数据缓冲区
    → kmem_cache_free(skb)           释放 sk_buff 结构体

skb_clone(skb):
  创建一个共享数据缓冲区的新 skb
  → 两个 sk_buff 结构体指向同一块数据
  → 适用于多路分发（如 tcpdump + 协议栈同时需要）

skb_copy(skb):
  完整复制（结构体 + 数据缓冲区）
  → 需要修改数据时使用

pskb_copy(skb):
  部分复制（结构体 + 线性数据，共享分页数据）
```

## 八、调试 skb 的 GDB 技巧

```
在 VS Code Debug Console 中:

# 查看 skb 基本信息
-exec print *skb

# 查看 IP 头
-exec print *(struct iphdr *)(skb->head + skb->network_header)

# 查看源/目的 IP (网络字节序转主机字节序)
-exec print/x ((struct iphdr *)(skb->head + skb->network_header))->saddr
-exec print/x ((struct iphdr *)(skb->head + skb->network_header))->daddr

# 查看 skb 长度和数据指针
-exec printf "len=%d, data_len=%d\n", skb->len, skb->data_len
-exec printf "head=%p, data=%p, tail=%d, end=%d\n", skb->head, skb->data, skb->tail, skb->end

# 查看包类型
-exec print skb->pkt_type

# 查看 skb 关联的网络设备
-exec print skb->dev->name

# 十六进制 dump 数据前 64 字节
-exec x/64xb skb->data
```
