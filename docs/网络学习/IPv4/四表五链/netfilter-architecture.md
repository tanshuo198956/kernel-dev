# Linux Netfilter 四表五链架构详解

## 1. Netfilter 在内核中的位置和设计哲学

Netfilter 是 Linux 内核协议栈中的包过滤框架，核心思想：

- **钩子（Hook）机制**：在协议栈关键路径预埋钩子点，允许内核模块注册回调
- **优先级排序**：同一钩子点可注册多个回调，按优先级数值从小到大执行
- **判决（Verdict）驱动**：每个回调返回判决值决定数据包命运
- **与协议栈解耦**：框架本身不做过滤，具体策略由注册模块实现

### 在内核中的位置

```
┌──────────────────────────────────────────────────────────────────┐
│                        用户空间                                    │
│   iptables / nftables / conntrack-tools / libnetfilter_queue     │
├──────────────────────────────────────────────────────────────────┤
│                   Netlink / (g)setsockopt 接口                    │
├──────────────────────────────────────────────────────────────────┤
│                        内核空间                                    │
│                                                                  │
│  ┌────────────────────────────────────────────────────────────┐  │
│  │                   IPv4 协议栈                                │  │
│  │  ip_rcv ──► [PREROUTING] ──► 路由决策                       │  │
│  │                              ┌────────┴────────┐            │  │
│  │                              ▼                 ▼            │  │
│  │                    ip_local_deliver     ip_forward           │  │
│  │                         [INPUT]          [FORWARD]           │  │
│  │                              │                 │            │  │
│  │                         传输层(TCP/UDP)   ip_output          │  │
│  │                              │            [POSTROUTING]      │  │
│  │                       __ip_local_out          │             │  │
│  │                         [OUTPUT]          网卡驱动           │  │
│  │                              │                              │  │
│  │                         ip_output                           │  │
│  │                        [POSTROUTING]                         │  │
│  │                              │                              │  │
│  │                          网卡驱动                            │  │
│  └────────────────────────────────────────────────────────────┘  │
│                                                                  │
│  ┌────────────────────────────────────────────────────────────┐  │
│  │           Netfilter 框架 (net/netfilter/core.c)             │  │
│  │  - nf_hook() / nf_hook_slow() : 钩子调用引擎               │  │
│  │  - nf_register_net_hook() : 注册钩子                        │  │
│  │  - net->nf.hooks_ipv4[hook] : RCU 保护的钩子数组            │  │
│  └────────────────────────────────────────────────────────────┘  │
│                                                                  │
│  ┌────────────────────────────────────────────────────────────┐  │
│  │  Netfilter 模块: iptable_raw/mangle/nat/filter.c           │  │
│  │  连接追踪: nf_conntrack_*.c  |  NAT: nf_nat_*.c           │  │
│  └────────────────────────────────────────────────────────────┘  │
└──────────────────────────────────────────────────────────────────┘
```

Hook 定义（`include/uapi/linux/netfilter.h`）：

```c
enum nf_inet_hooks {
    NF_INET_PRE_ROUTING,   // 0 - 路由决策之前
    NF_INET_LOCAL_IN,      // 1 - 目的为本机
    NF_INET_FORWARD,       // 2 - 需要转发
    NF_INET_LOCAL_OUT,     // 3 - 本机产生
    NF_INET_POST_ROUTING,  // 4 - 即将离开本机
};
```

---

## 2. 五链详解

### 2.1 PREROUTING 链

**时机**：数据包进入 IP 层后，路由决策之前
**源码**：`net/ipv4/ip_input.c` → `ip_rcv()`

```c
int ip_rcv(struct sk_buff *skb, ...)
{
    return NF_HOOK(NFPROTO_IPV4, NF_INET_PRE_ROUTING,
                   net, NULL, skb, dev, NULL, ip_rcv_finish);
}
```

- `in` 设备已知，`out` 为 NULL（尚未路由）
- DNAT 在此生效，修改目的地址影响后续路由
- 所有入站包都经过此链

### 2.2 INPUT 链

**时机**：路由决策确认目的为本机后
**源码**：`net/ipv4/ip_input.c` → `ip_local_deliver()`

```c
int ip_local_deliver(struct sk_buff *skb)
{
    return NF_HOOK(NFPROTO_IPV4, NF_INET_LOCAL_IN,
                   net, NULL, skb, skb->dev, NULL, ip_local_deliver_finish);
}
```

- 仅处理发往本机的包
- filter 表 INPUT 链是保护本机服务的防线
- `out` 为 NULL

### 2.3 FORWARD 链

**时机**：路由决策确认需要转发后
**源码**：`net/ipv4/ip_forward.c` → `ip_forward()`

```c
int ip_forward(struct sk_buff *skb)
{
    return NF_HOOK(NFPROTO_IPV4, NF_INET_FORWARD,
                   net, NULL, skb, skb->dev, rt->dst.dev, ip_forward_finish);
}
```

- `in` 和 `out` 设备均已确定
- 需要 `net.ipv4.ip_forward = 1`
- TTL 已递减

### 2.4 OUTPUT 链

**时机**：本机产生的包经路由决策后
**源码**：`net/ipv4/ip_output.c` → `__ip_local_out()`

```c
int __ip_local_out(struct net *net, struct sock *sk, struct sk_buff *skb)
{
    return nf_hook(NFPROTO_IPV4, NF_INET_LOCAL_OUT,
                   net, sk, skb, NULL, skb_dst(skb)->dev, dst_output);
}
```

- `in` 为 NULL，`sk` 可用（可按进程/UID 过滤）
- DNAT 在此也可生效

### 2.5 POSTROUTING 链

**时机**：包即将离开本机，发往网卡驱动前
**源码**：`net/ipv4/ip_output.c` → `ip_output()`

```c
int ip_output(struct net *net, struct sock *sk, struct sk_buff *skb)
{
    return NF_HOOK_COND(NFPROTO_IPV4, NF_INET_POST_ROUTING,
                        net, sk, skb, indev, dev,
                        ip_finish_output,
                        !(IPCB(skb)->flags & IPSKB_REROUTED));
}
```

- 转发和本机发出的包均经过此链
- SNAT/MASQUERADE 在此生效
- 使用 NF_HOOK_COND：重新路由时跳过

### 2.6 总览表

| 链 | Hook | 源文件 | 调用函数 | okfn |
|---|---|---|---|---|
| PREROUTING | 0 | ip_input.c | ip_rcv() | ip_rcv_finish |
| INPUT | 1 | ip_input.c | ip_local_deliver() | ip_local_deliver_finish |
| FORWARD | 2 | ip_forward.c | ip_forward() | ip_forward_finish |
| OUTPUT | 3 | ip_output.c | __ip_local_out() | dst_output |
| POSTROUTING | 4 | ip_output.c | ip_output() | ip_finish_output |

---

## 3. 四表详解

### 优先级定义（`include/uapi/linux/netfilter_ipv4.h`）

```c
enum nf_ip_hook_priorities {
    NF_IP_PRI_CONNTRACK_DEFRAG  = -400,  // 分片重组
    NF_IP_PRI_RAW               = -300,  // raw 表
    NF_IP_PRI_CONNTRACK         = -200,  // conntrack
    NF_IP_PRI_MANGLE            = -150,  // mangle 表
    NF_IP_PRI_NAT_DST           = -100,  // DNAT
    NF_IP_PRI_FILTER            = 0,     // filter 表
    NF_IP_PRI_NAT_SRC           = 100,   // SNAT
    NF_IP_PRI_CONNTRACK_CONFIRM = INT_MAX, // conntrack 确认
};
```

数值越小，越先执行。

### 3.1 raw 表（优先级 -300）

- **源码**：`net/ipv4/netfilter/iptable_raw.c`
- **挂载链**：PREROUTING, OUTPUT
- **用途**：标记跳过连接追踪（`-j NOTRACK`），在 conntrack 之前执行

### 3.2 mangle 表（优先级 -150）

- **源码**：`net/ipv4/netfilter/iptable_mangle.c`
- **挂载链**：全部五条链
- **用途**：修改 TTL/TOS/DSCP、设置 mark/connmark、TCPMSS

### 3.3 nat 表（DNAT: -100, SNAT: 100）

- **源码**：`net/ipv4/netfilter/iptable_nat.c`
- **挂载链**：PREROUTING/OUTPUT(DNAT), INPUT/POSTROUTING(SNAT)
- **用途**：DNAT/SNAT/MASQUERADE/REDIRECT
- **关键**：NAT 规则仅对连接首包匹配，后续由 conntrack 自动转换

### 3.4 filter 表（优先级 0）

- **源码**：`net/ipv4/netfilter/iptable_filter.c`
- **挂载链**：INPUT, FORWARD, OUTPUT
- **用途**：包过滤（ACCEPT/DROP/REJECT），iptables 默认表

### 3.5 各链执行顺序

```
优先级:     -300     -200      -150     -100      0       100     INT_MAX
PREROUTING:  raw → conntrack → mangle → DNAT → ─────────────── → confirm
INPUT:       ────── conntrack → mangle → ────── filter → SNAT → confirm
FORWARD:     ────── conntrack → mangle → ────── filter → ────── confirm
OUTPUT:      raw → conntrack → mangle → DNAT → filter → ────── confirm
POSTROUTING: ────── conntrack → mangle → ────── ────── → SNAT → confirm
```

---

## 4. 完整的包处理流程图

### 4.1 总体流程

```
                          网卡收包 (NAPI → netif_receive_skb)
                                       │
                                       ▼
                          ip_rcv() [IP 头校验]
                                       │
                                       ▼
╔══════════════════════════════════════════════════════════════════════╗
║                    PREROUTING 链                                     ║
║  raw(-300) → conntrack(-200) → mangle(-150) → nat/DNAT(-100)       ║
╚══════════════════════════════════╤═══════════════════════════════════╝
                                   │
                                   ▼
                          路由决策 (fib_lookup)
                          ┌────────┴────────┐
                          ▼                 ▼
              ip_local_deliver        ip_forward
                          │                 │
╔═════════════════════════╧═══╗  ╔══════════╧═══════════════════════╗
║        INPUT 链              ║  ║        FORWARD 链                ║
║ conntrack → mangle → filter ║  ║ mangle → filter                  ║
║ → nat/SNAT                  ║  ║                                   ║
╚═════════════╤═══════════════╝  ╚══════════╤══════════════════════╝
              │                              │
              ▼                              │
     传输层 (TCP/UDP)                        │
              │                              │
      __ip_local_out                         │
              │                              │
╔═════════════╧═══════════════╗              │
║        OUTPUT 链             ║              │
║ raw → conntrack → mangle    ║              │
║ → nat/DNAT → filter         ║              │
╚═════════════╤═══════════════╝              │
              │                              │
              ▼                              │
         ip_output() ◄───────────────────────┘
              │
╔═════════════╧══════════════════════════════════════════════════════╗
║                   POSTROUTING 链                                    ║
║  mangle(-150) → nat/SNAT(100) → conntrack_confirm(INT_MAX)        ║
╚═════════════╤══════════════════════════════════════════════════════╝
              │
              ▼
         ip_finish_output → 网卡驱动发送
```

### 4.2 三条路径对比

```
路径一：收包（外部 → 本机）
════════════════════════════════════════════════════════════════
网卡 → ip_rcv → [PREROUTING] → 路由 → [INPUT] → 传输层 → 应用

路径二：发包（本机 → 外部）
════════════════════════════════════════════════════════════════
应用 → 传输层 → __ip_local_out → [OUTPUT] → ip_output → [POSTROUTING] → 网卡

路径三：转发（外部 → 路由 → 外部）
════════════════════════════════════════════════════════════════
网卡 → ip_rcv → [PREROUTING] → 路由 → [FORWARD] → ip_output → [POSTROUTING] → 网卡
```

---

## 5. NF_HOOK 宏的工作原理

### 宏定义（`include/linux/netfilter.h`）

```c
static inline int
NF_HOOK(uint8_t pf, unsigned int hook, struct net *net, struct sock *sk,
        struct sk_buff *skb, struct net_device *in, struct net_device *out,
        int (*okfn)(struct net *, struct sock *, struct sk_buff *))
{
    int ret = nf_hook(pf, hook, net, sk, skb, in, out, okfn);
    if (ret == 1)
        ret = okfn(net, sk, skb);  // 所有钩子 ACCEPT → 继续正常处理
    return ret;
}
```

### nf_hook_slow() 核心遍历（`net/netfilter/core.c`）

```c
int nf_hook_slow(struct sk_buff *skb, struct nf_hook_state *state,
                 const struct nf_hook_entries *e, unsigned int s)
{
    unsigned int verdict;
    for (; s < e->num_hook_entries; s++) {
        verdict = nf_hook_entry_hookfn(&e->hooks[s], skb, state);
        switch (verdict & NF_VERDICT_MASK) {
        case NF_ACCEPT:  break;                          // 继续下一个钩子
        case NF_DROP:    kfree_skb(skb); return -EPERM;  // 丢弃
        case NF_QUEUE:   return nf_queue(skb, state, s, verdict); // 送用户空间
        case NF_STOLEN:  return 0;                       // 钩子接管
        }
    }
    return 1;  // 全部 ACCEPT
}
```

### 判决值（Verdict）

```c
#define NF_DROP   0  // 丢弃并释放 skb
#define NF_ACCEPT 1  // 接受，继续
#define NF_STOLEN 2  // 钩子接管 skb 所有权（框架不再管理）
#define NF_QUEUE  3  // 送用户空间队列（NFQUEUE）
#define NF_REPEAT 4  // 重新执行当前钩子（谨慎，可能死循环）
#define NF_STOP   5  // 停止遍历直接接受（已废弃）
```

---

## 6. conntrack（连接追踪）基本原理

### 6.1 核心概念

conntrack 跟踪所有经过本机的网络连接状态，NAT 依赖 conntrack 工作。

每个连接由双向 tuple（五元组）标识：

```
┌───────────────────────────────────────────────────────────┐
│ nf_conn                                                   │
│                                                           │
│ tuplehash[ORIGINAL]: src=192.168.1.100:12345 → 8.8.8.8:53│
│ tuplehash[REPLY]:    src=8.8.8.8:53 → 192.168.1.100:12345│
│                                                           │
│ status: IPS_CONFIRMED | IPS_SEEN_REPLY                    │
│ timeout: 180s                                             │
└───────────────────────────────────────────────────────────┘
```

### 6.2 哈希表结构

```
nf_conntrack_hash (hlist_nulls_head 数组, Jenkins hash)
┌────────┬────────┬────────┬────────┬────────┐
│bucket 0│bucket 1│bucket 2│bucket 3│  ...   │
└───┬────┴───┬────┴────────┴───┬────┴────────┘
    ▼        ▼                 ▼
 tuple_hash → tuple_hash    tuple_hash → tuple_hash
```

### 6.3 conntrack 在 Hook 中的位置

两个关键注册点：

1. **NF_IP_PRI_CONNTRACK (-200)**：PREROUTING/OUTPUT 链，查找/创建条目，设置 skb->_nfct
2. **NF_IP_PRI_CONNTRACK_CONFIRM (INT_MAX)**：所有链末尾，将 unconfirmed 条目插入哈希表

### 6.4 状态机

```
         第一个包              收到回复
  NEW ──────────────► 等待回复 ──────────► ESTABLISHED
                                              │
                                    由已知连接派生
                                              ▼
                                          RELATED (如 FTP 数据连接)

  INVALID ← 不属于任何已知连接且不合法
```

### 6.5 生命周期

包到达 → 哈希表查找 tuple → 找到则关联已有条目(ESTABLISHED)，未找到则创建 unconfirmed 条目(NEW)。若被 DROP 则释放条目不进哈希表；若到达 confirm(INT_MAX) 则插入哈希表设置 IPS_CONFIRMED。

---

## 7. NAT 实现原理

### 7.1 NAT 与 conntrack 的关系

NAT 完全依赖 conntrack。连接首包匹配 NAT 规则执行转换，conntrack 在 reply tuple 中记录映射，后续包由 conntrack 自动转换不再匹配规则。

```
首包 SNAT: src=192.168.1.100:12345 → 转换为 1.2.3.4:54321
  conntrack: ORIGINAL 192.168.1.100:12345→8.8.8.8:80
             REPLY    8.8.8.8:80→1.2.3.4:54321 (NAT 修改)
回复包: dst=1.2.3.4:54321 → conntrack 匹配 reply，反向转换为 192.168.1.100:12345
```

### 7.2 SNAT/DNAT 执行位置

```
DNAT 位置:
  PREROUTING(-100): 收包路由前修改目的地址
  OUTPUT(-100): 本机发包也可做 DNAT

SNAT 位置:
  POSTROUTING(100): 包离开前修改源地址
  INPUT(100): 发往本机的包也可做 SNAT
```

### 7.3 MASQUERADE vs SNAT

| 特性 | SNAT | MASQUERADE |
|---|---|---|
| 源地址 | 静态指定 --to-source | 动态使用出接口当前 IP |
| 场景 | 固定 IP | DHCP/PPPoE |
| 接口 down | 无动作 | 自动清理 conntrack |
| 性能 | 略高 | 每包查询接口地址 |

---

## 8. iptables vs nftables 的内核实现差异

### 架构对比

```
iptables:
  用户空间 ─── getsockopt/setsockopt ──► 内核
  每表独立模块(iptable_filter.ko等) → ip_tables.c 匹配引擎
  规则: struct ipt_entry，线性遍历

nftables:
  用户空间 ─── Netlink(NFNL_SUBSYS_NFTABLES) ──► 内核
  统一模块 nf_tables.ko → 寄存器式虚拟机
  规则: nft_expr 表达式链，类似 BPF
```

### 核心差异

| 维度 | iptables | nftables |
|---|---|---|
| 规则表示 | ipt_entry（固定格式） | nft_expr 链（表达式序列） |
| 匹配引擎 | O(n) 线性遍历 | 支持 O(1) 集合查找 |
| 规则更新 | 全表替换 | 增量单条增删 |
| 协议族 | 每族独立 (ip/ip6/arp/eb) | 统一框架跨协议族 |
| 集合 | ipset 独立模块 | 内置 set/map/vmap |
| hook 注册 | 表加载即注册 | 按需注册，无规则无开销 |

nftables 将规则编译为表达式链（类似 BPF 虚拟机）：`nft add rule ip filter input tcp dport 80 accept` 编译为 `[payload→reg1] → [cmp TCP?] → [payload→reg1] → [cmp 80?] → ACCEPT`。不匹配则跳到下一条规则。

现代内核中 `iptables-nft` 后端将 iptables 规则翻译为 nftables 字节码执行。

---

## 9. 常见 iptables 规则与内核代码对应关系

### 9.1 DROP 规则

```bash
iptables -A INPUT -s 10.0.0.1 -j DROP
```

内核路径：`ip_local_deliver → NF_HOOK(LOCAL_IN) → nf_hook_slow → iptable_filter_hook → ipt_do_table`

匹配 ipt_entry 中 `ip.src == 10.0.0.1` → 返回 NF_DROP → `kfree_skb()` → 不调用 `ip_local_deliver_finish`

### 9.2 DNAT 端口转发

```bash
iptables -t nat -A PREROUTING -p tcp --dport 80 -j DNAT --to 10.0.0.2:8080
```

内核路径：
1. `nf_conntrack_in(-200)`: 创建 nf_conn, 状态 NEW
2. `iptable_nat_hook(-100)`: 匹配 → `nf_nat_setup_info(ct, MANIP_DST)` 修改 reply tuple
3. `nf_nat_packet()`: 修改 `iph->daddr`、`tcph->dest`、重算校验和
4. `ip_rcv_finish()`: 用新目的地址 10.0.0.2 查路由

### 9.3 MASQUERADE

```bash
iptables -t nat -A POSTROUTING -o eth0 -j MASQUERADE
```

内核路径：`ip_output → NF_HOOK(POST_ROUTING) → iptable_nat_hook(100) → nf_nat_masquerade_ipv4()`
→ 获取 eth0 当前 IP → `nf_nat_setup_info(MANIP_SRC)` → 修改 `iph->saddr` + 分配端口

### 9.4 conntrack 状态匹配

```bash
iptables -A INPUT -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT
```

匹配器 `xt_conntrack_mt()`：从 `skb->_nfct` 获取 ct，检查 ctinfo 是否为 ESTABLISHED/RELATED。

### 9.5 MARK 与策略路由

```bash
iptables -t mangle -A PREROUTING -s 192.168.1.0/24 -j MARK --set-mark 100
ip rule add fwmark 100 table custom
```

`xt_mark_tg()` 设置 `skb->mark = 100` → `ip_rcv_finish` 路由查找时 `flowi4.flowi4_mark = 100` → fib_rules 匹配 fwmark 100 使用 custom 路由表。

---

## 10. 调试断点建议

### GDB/KGDB 断点

```
# 框架核心
b nf_hook_slow                          # 所有 Netfilter 处理
b nf_hook_slow if state->hook == 0      # 仅 PREROUTING

# 各链入口
b ip_rcv                                # PREROUTING
b ip_local_deliver                      # INPUT
b ip_forward                            # FORWARD
b __ip_local_out                        # OUTPUT
b ip_output                             # POSTROUTING

# conntrack
b nf_conntrack_in                       # conntrack 入口
b init_conntrack                        # 新连接创建
b nf_conntrack_confirm                  # 确认条目

# NAT
b nf_nat_packet                         # NAT 转换
b nf_nat_setup_info                     # NAT 规则首次应用

# filter
b ipt_do_table                          # 规则遍历引擎
```

### ftrace / bpftrace

```bash
# TRACE 目标（最详细调试）
iptables -t raw -A PREROUTING -p icmp -j TRACE
iptables -t raw -A OUTPUT -p icmp -j TRACE
dmesg | grep TRACE
# 输出: TRACE: raw:PREROUTING:policy:2 IN=eth0 ...

# bpftrace 追踪丢包
bpftrace -e 'kprobe:kfree_skb_reason { @[arg1] = count(); }'

# kprobe 追踪 conntrack 新建
echo 'p:new_ct init_conntrack' > /sys/kernel/debug/tracing/kprobe_events
```

### /proc 接口

```bash
cat /proc/net/nf_conntrack              # conntrack 表
cat /proc/sys/net/netfilter/nf_conntrack_count  # 当前条目数
cat /proc/sys/net/netfilter/nf_conntrack_max    # 最大条目数
iptables -t filter -L -v -n            # 规则计数器
```

---

## 附录：快速参考

### 优先级速查

```
-400    -300   -200   -150   -100    0     100   INT_MAX
 │       │      │      │      │     │      │       │
 ▼       ▼      ▼      ▼      ▼     ▼      ▼       ▼
defrag  raw  conntrack mangle DNAT filter SNAT  confirm
```

### 各表挂载点

```
         PREROUTING  INPUT  FORWARD  OUTPUT  POSTROUTING
raw         [x]                       [x]
mangle      [x]       [x]    [x]     [x]       [x]
nat(DNAT)   [x]                       [x]
filter                [x]    [x]     [x]
nat(SNAT)            [x]                        [x]
```
