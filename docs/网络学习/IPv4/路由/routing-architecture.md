# Linux IPv4 路由子系统架构

## 路由子系统在网络栈中的位置

```
+------------------------------------------------------------------+
|                        用户空间                                    |
|   ip route add/del/show    |    socket connect/send/recv          |
+------------------------------------------------------------------+
|                        Netlink / ioctl                            |
+------------------------------------------------------------------+
|                        路由子系统                                  |
|  +------------------------------------------------------------+  |
|  |  策略路由 (ip rule)  -->  FIB 查找  -->  路由缓存 (dst)     |  |
|  +------------------------------------------------------------+  |
+------------------------------------------------------------------+
|                                                                    |
|   收包路径:                        发包路径:                       |
|   NIC -> ip_rcv -> ip_rcv_finish   socket -> ip_queue_xmit        |
|        -> ip_route_input_noref          -> ip_route_output_flow   |
|        -> ip_local_deliver             -> ip_output               |
|           或 ip_forward                -> dev_queue_xmit          |
|                                                                    |
+------------------------------------------------------------------+
|                     L2 (网络设备层)                                |
+------------------------------------------------------------------+
```

路由子系统是 IP 层的核心决策引擎，负责回答一个根本问题：**收到的包该送往哪里？要发的包该走哪个接口出去？**

路由决策发生在两个关键时机：
1. **收包路径** (`ip_route_input_noref`)：在 `ip_rcv_finish` 中调用，决定包是本地接收、转发还是丢弃
2. **发包路径** (`ip_route_output_flow`)：在传输层准备发包时调用，决定出接口和下一跳


## FIB (Forwarding Information Base) 架构

FIB 是路由子系统的核心数据库，存储所有路由条目。

### 整体数据结构关系

```
struct net (网络命名空间)
  |
  +-- ipv4.fib_table_hash[]       哈希表，索引到各路由表
  |     |
  |     +-- struct fib_table (table 255 = local)
  |     |     +-- tb_id = 255
  |     |     +-- tb_data -> struct trie (LC-Trie)
  |     |
  |     +-- struct fib_table (table 254 = main)
  |     |     +-- tb_id = 254
  |     |     +-- tb_data -> struct trie (LC-Trie)
  |     |
  |     +-- struct fib_table (table 253 = default)
  |           +-- tb_id = 253
  |           +-- tb_data -> struct trie (LC-Trie)
  |
  +-- ipv4.fib_main            快捷指针 -> main 表
  +-- ipv4.fib_default         快捷指针 -> default 表
  +-- ipv4.fib_has_custom_rules   是否有自定义策略规则
```

### struct fib_table

```c
struct fib_table {
    struct hlist_node  tb_hlist;      // 链入 fib_table_hash
    u32                tb_id;         // 表 ID (255=local, 254=main, 253=default)
    int                tb_num_default; // 默认路由计数
    struct rcu_head    rcu;           // RCU 释放
    unsigned long     *tb_data;       // 指向 struct trie
    unsigned long      __data[];      // trie 数据内嵌于此
};
```

### LC-Trie (Level Compressed Trie) 数据结构

LC-Trie 是路由查找的核心数据结构，基于论文：
- "An experimental study of compression methods for dynamic tries" (Nilsson & Tikkanen, 2002)
- "IP-address lookup using LC-tries" (Nilsson & Karlsson, IEEE JSAC, 1999)

```
struct trie
  |
  +-- kv[0] (根 key_vector, pos=32, bits=1)
        |
        +-- tnode[0] -> key_vector (内部节点 或 叶子)
              |
              +-- 如果是叶子 (bits=0):
              |     leaf -> fib_alias 链表
              |
              +-- 如果是内部节点 (bits>0):
                    tnode[0..2^bits-1] -> 子 key_vector
```

#### struct key_vector (统一的节点表示)

```c
struct key_vector {
    t_key key;              // 节点的前缀键值 (32位，网络字节序转主机序)
    unsigned char pos;      // 子节点索引从 key 的第 pos 位开始
    unsigned char bits;     // 子节点数组有 2^bits 个槽位 (0=叶子)
    unsigned char slen;     // 后缀长度 (suffix length)
    union {
        struct hlist_head leaf;              // 叶子：fib_alias 链表
        struct key_vector __rcu *tnode[];    // 内部节点：子节点数组
    };
};
```

#### LC-Trie 节点类型判断

```c
#define IS_TRIE(n)   ((n)->pos >= KEYLENGTH)    // 根节点 (pos >= 32)
#define IS_TNODE(n)  ((n)->bits)                 // 内部节点 (bits > 0)
#define IS_LEAF(n)   (!(n)->bits)                // 叶子节点 (bits == 0)
```

#### LC-Trie 压缩原理示意

```
未压缩的二叉 Trie (每次检查 1 bit):

          root
         /    \
        0      1
       / \    / \
      00  01 10  11
      |       |   |
   192.168  10.0 172.16

LC-Trie 压缩后 (跳过相同的前缀位，一次检查多位):

          root (pos=30, bits=2)
         /    |    \
    [00]   [10]   [11]
     |       |      |
  192.168  10.0  172.16

pos: 从 key 的第 pos 位开始取索引
bits: 取 bits 位作为子节点数组的索引
key:  节点代表的前缀值
slen: 记录该子树中最长前缀的后缀长度
```

### struct fib_alias (路由条目)

叶子节点通过 `leaf` 链表挂载多个 fib_alias，每个代表一条路由规则：

```c
struct fib_alias {
    struct hlist_node  fa_list;    // 链入叶子的 leaf 链表
    struct fib_info   *fa_info;   // 共享的路由信息 (下一跳等)
    dscp_t             fa_dscp;   // DSCP/TOS 匹配条件
    u8                 fa_type;   // 路由类型 (RTN_UNICAST等)
    u8                 fa_state;  // 状态标志
    u8                 fa_slen;   // 后缀长度 (32 - prefixlen)
    u32                tb_id;     // 所属路由表 ID
    s16                fa_default; // 默认路由标记
};
```

### struct fib_info (共享路由信息)

多条路由可以共享同一个 fib_info（相同下一跳、相同指标）：

```c
struct fib_info {
    struct net       *fib_net;       // 网络命名空间
    unsigned int      fib_flags;     // 路由标志
    unsigned char     fib_protocol;  // 路由来源协议 (RTPROT_KERNEL等)
    unsigned char     fib_scope;     // 作用域 (link/host/universe)
    unsigned char     fib_type;      // 路由类型
    __be32            fib_prefsrc;   // 首选源地址
    u32               fib_priority;  // 路由优先级 (metric)
    int               fib_nhs;       // 下一跳数量 (ECMP)
    struct nexthop   *nh;            // nexthop 对象 (新式)
    struct fib_nh     fib_nh[];      // 下一跳数组 (经典)
};
```

### struct fib_nh (下一跳)

```c
struct fib_nh {
    struct fib_nh_common  nh_common;    // 通用下一跳信息
    struct fib_info      *nh_parent;    // 所属 fib_info
    __be32                nh_saddr;     // 计算的源地址
};

struct fib_nh_common {
    struct net_device  *nhc_dev;        // 出接口设备
    int                 nhc_oif;        // 出接口索引
    unsigned char       nhc_scope;      // 作用域
    u8                  nhc_gw_family;  // 网关地址族 (AF_INET/AF_INET6)
    union {
        __be32          ipv4;           // IPv4 网关地址
        struct in6_addr ipv6;           // IPv6 网关地址
    } nhc_gw;
    int                 nhc_weight;     // ECMP 权重
    struct rtable __rcu * __percpu *nhc_pcpu_rth_output;  // per-CPU 输出路由缓存
    struct rtable __rcu *nhc_rth_input;                    // 输入路由缓存
    struct fnhe_hash_bucket __rcu *nhc_exceptions;         // 异常哈希表 (PMTU等)
};
```


## 路由查找算法流程 (fib_table_lookup)

`fib_table_lookup` 在 LC-Trie 中查找最长前缀匹配：

```
输入: fib_table *tb, flowi4 *flp (包含目标地址)
输出: fib_result *res

算法步骤:

Step 1: 向下遍历到最长前缀匹配
=========================================
  key = ntohl(flp->daddr)       // 目标地址转为主机序
  从根节点 t->kv 开始
  
  for (;;) {
      index = get_cindex(key, n)   // 计算子节点索引
      
      if (index >= 2^n->bits)      // 前缀不匹配
          break                     // 转入 Step 2
      
      if (IS_LEAF(n))              // 到达叶子
          goto found               // 转入 Step 3
      
      if (n->slen > n->pos)       // 记录回溯点
          记录 pn, cindex
      
      n = get_child_rcu(n, index)  // 继续向下
      if (!n) goto backtrace       // 空节点，回溯
  }

Step 2: 回溯寻找更短前缀
=========================================
  当 Step 1 无法继续向下时，进行回溯:
  - prefix_mismatch 检查前缀是否匹配
  - 向上回溯到 parent 节点
  - 尝试相邻的子树

Step 3: 叶子节点语义匹配
=========================================
  found:
  遍历叶子的 fib_alias 链表:
    - 检查前缀长度是否匹配 (fa_slen)
    - 检查 DSCP/TOS 是否匹配
    - 检查 fib_info 是否有效 (非 dead)
    - 检查 scope 是否合适
    - 检查下一跳是否可用 (nhc_dev UP 等)
    
  匹配成功: 填充 fib_result 并返回
  匹配失败: 继续回溯 (goto backtrace)
```

### 查找过程图示

```
目标地址: 192.168.1.100 = 0xC0A80164

Trie 结构:
                 root (pos=32, bits=1)
                  |
          [0] key_vector (pos=16, bits=2)
           /          |          \
     [00]          [10]         [11]
  0.0.0.0/0     10.0.0.0/8   172.16.0.0/12
      |
  key_vector (pos=8, bits=1)
     /        \
  [0]          [1]
  ...      192.168.0.0/16 (叶子)
                |
           fib_alias 链表:
           [192.168.1.0/24, RTN_UNICAST, via 10.0.0.1]
           [192.168.0.0/16, RTN_UNICAST, via 10.0.0.2]

查找 192.168.1.100:
1. 在 pos=16 取 bits=2: index = (0xC0A80164 ^ key) >> 16 的高位
2. 向下走到包含 192.168.x.x 的子树
3. 到达叶子节点, 遍历 fib_alias:
   - 192.168.1.0/24 (slen=8): 检查 index < 2^8, 匹配!
   - 返回 RTN_UNICAST, nhc 指向 10.0.0.1 的出接口
```


## 路由查找完整流程

### 收包路由查找

```
ip_rcv_finish()
  |
  +-> ip_route_input_noref(skb, daddr, saddr, dscp, dev)
        |
        +-> rcu_read_lock()
        +-> ip_route_input_rcu()
              |
              +-- 多播地址? --> ip_route_input_mc()
              |
              +-- 单播 --> ip_route_input_slow()
                    |
                    1. 火星地址检测 (源地址=多播/广播? 拒绝)
                    2. 目标=广播? --> brd_input
                    3. 源地址=0且目标=0? --> brd_input
                    4. 目标是环回地址? 检查 route_localnet
                    |
                    5. 构建 flowi4:
                    |    .flowi4_iif = dev->ifindex
                    |    .daddr = daddr
                    |    .saddr = saddr
                    |    .flowi4_dscp = dscp
                    |
                    6. fib_lookup(net, &fl4, res, 0)
                    |    --> fib_rules 策略路由 (如果有)
                    |    --> fib_table_lookup() (LC-Trie 查找)
                    |
                    7. 根据 res->type 分派:
                    |    RTN_BROADCAST  --> brd_input  (广播输入)
                    |    RTN_LOCAL      --> local_input (本机接收)
                    |    RTN_UNICAST    --> make_route  (转发)
                    |    其他           --> martian_destination
                    |
                    8. make_route:
                    |    ip_mkroute_input() -> __mkroute_input()
                    |      - fib_validate_source() 反向路径验证
                    |      - 检查是否需要 ICMP redirect
                    |      - 查找/创建缓存的 rtable
                    |      - rt_dst_alloc() 分配新的 rtable
                    |      - rth->dst.input = ip_forward
                    |      - rt_set_nexthop() 设置下一跳
                    |      - skb_dst_set(skb, &rth->dst)
                    |
                    9. local_input:
                         - rt_dst_alloc(flags | RTCF_LOCAL)
                         - rth->dst.input = ip_local_deliver (隐含)
                         - skb_dst_set(skb, &rth->dst)
```

### 发包路由查找

```
传输层 (TCP/UDP)
  |
  +-> ip_route_output_flow(net, fl4, sk)
        |
        +-> __ip_route_output_key(net, fl4)
        |     |
        |     +-> ip_route_output_key_hash(net, fl4, skb)
        |           |
        |           +-> fl4->flowi4_iif = LOOPBACK_IFINDEX
        |           +-> rcu_read_lock()
        |           +-> ip_route_output_key_hash_rcu(net, fl4, res, skb)
        |                 |
        |                 1. 源地址合法性检查
        |                 |   (不能是多播/广播作为源)
        |                 |
        |                 2. 特殊情况处理:
        |                 |   - 目标是多播/广播且无oif:
        |                 |     找源地址对应设备
        |                 |   - 指定了 oif:
        |                 |     获取出接口, 选择源地址
        |                 |   - 目标地址=0:
        |                 |     设为源地址, 使用 loopback
        |                 |
        |                 3. fib_lookup(net, fl4, res, 0)
        |                 |   (核心 FIB 查找)
        |                 |
        |                 4. 根据 res->type:
        |                 |   RTN_LOCAL: 设 loopback 为出接口
        |                 |   其他: fib_select_path() 选路径(ECMP)
        |                 |
        |                 5. __mkroute_output(res, fl4, orig_oif, dev_out, flags)
        |                      - 处理广播/多播/本地类型
        |                      - 查找缓存 (per-CPU 或 fnhe)
        |                      - rt_dst_alloc() 分配 rtable
        |                      - 设置 dst.output (ip_output/ip_mc_output)
        |                      - rt_set_nexthop() 设置下一跳信息
        |                      - 返回 rtable
        |
        +-> xfrm_lookup_route() (IPsec 策略查找, 如果需要)
        +-> 返回最终的 rtable
```

### 路由缓存 (dst_entry)

路由查找结果缓存在 `struct rtable` 中，通过以下方式复用：

```
缓存位置:
  1. nhc_pcpu_rth_output (per-CPU 输出缓存)
     - 位于 fib_nh_common 中
     - 每个 CPU 独立缓存，无锁访问
     - 发包路径优先检查此缓存
  
  2. nhc_rth_input (输入路由缓存)
     - 位于 fib_nh_common 中
     - 收包路径优先检查此缓存
  
  3. fnhe (fib_nh_exception)
     - 存储 PMTU、redirect 等异常信息
     - 通过哈希表按目标地址索引

缓存命中判断 (rt_cache_valid):
  - rt 非 NULL
  - rt->rt_genid == rt_genid_ipv4(net)  (路由表未更新)
  - dst 未过期

缓存失效:
  - 路由表变更时 rt_genid 递增
  - 所有旧缓存在下次查找时自动失效
  - 无需遍历清除 (惰性失效)
```

### FIB 规则 (策略路由)

当编译了 `CONFIG_IP_MULTIPLE_TABLES` 时，支持策略路由：

```
ip rule 列表 (优先级从小到大):
  +-- priority 0:    from all lookup local     (表 255)
  +-- priority 32766: from all lookup main     (表 254)  
  +-- priority 32767: from all lookup default  (表 253)
  +-- 用户添加的规则...

fib_lookup() 逻辑:
  if (无自定义规则) {
      // 快速路径: 直接查 main 表，不走规则引擎
      fib_table_lookup(fib_main, ...)
      if (not found)
          fib_table_lookup(fib_default, ...)
  } else {
      // 慢速路径: 遍历 fib_rules 链表
      __fib_lookup(net, flp, res, flags)
        --> fib_rules_lookup()
            遍历每条规则:
              匹配条件 (源/目标/标记/入接口/dscp等)
              --> fib_table_lookup(rule对应的表)
              --> 匹配成功则返回
  }

策略规则匹配条件:
  - 源地址/源前缀
  - 目标地址/目标前缀
  - 入接口 (iif)
  - fwmark (skb->mark)
  - DSCP/TOS
  - UID 范围
  - IP protocol
  - 源/目标端口范围
```


## 路由表管理

### 路由表类型

| 表 ID | 名称 | 用途 |
|--------|------|------|
| 255 | local | 本地地址和广播地址路由（内核自动维护） |
| 254 | main | 主路由表（`ip route` 默认操作的表） |
| 253 | default | 默认路由表（通常不用） |
| 1-252 | 自定义 | 用户通过策略路由使用 |

### local 表 (table 255)

由内核在配置 IP 地址时自动管理：

```
# 当执行 ip addr add 192.168.1.1/24 dev eth0 时，内核自动添加:
local 192.168.1.1 dev eth0 proto kernel scope host src 192.168.1.1
broadcast 192.168.1.255 dev eth0 proto kernel scope link src 192.168.1.1
broadcast 192.168.1.0 dev eth0 proto kernel scope link src 192.168.1.1

查看: ip route show table local
```

local 表的路由类型:
- `RTN_LOCAL`: 目标是本机地址，走 `ip_local_deliver`
- `RTN_BROADCAST`: 目标是广播地址

### main 表 (table 254)

用户和路由守护进程管理的主路由表：

```
# 添加路由
ip route add 10.0.0.0/8 via 192.168.1.1 dev eth0

# 添加默认路由
ip route add default via 192.168.1.1

# 查看
ip route show  (等同于 ip route show table main)
```

### 自定义表

```
# 创建并使用自定义表
ip route add default via 10.0.0.1 table 100
ip rule add from 192.168.2.0/24 lookup 100

# /etc/iproute2/rt_tables 可定义表名
```


## 核心数据结构关系

### struct rtable / struct dst_entry / struct fib_result

```
+------------------+
| struct rtable    |  路由查找的最终结果，附着在 skb 上
|  +-------------+ |
|  | dst_entry   | |  通用目标缓存条目 (所有协议族共用)
|  |  .input     | |  --> ip_local_deliver / ip_forward / ip_error
|  |  .output    | |  --> ip_output / ip_mc_output
|  |  .dev       | |  --> 出接口 net_device
|  |  .expires   | |  --> 过期时间
|  |  .error     | |  --> 错误码 (UNREACHABLE时)
|  +-------------+ |
|  rt_genid        |  路由代 (缓存失效检测)
|  rt_flags        |  RTCF_LOCAL / RTCF_BROADCAST 等
|  rt_type         |  RTN_UNICAST / RTN_LOCAL 等
|  rt_is_input     |  1=收包路由, 0=发包路由
|  rt_uses_gateway |  是否使用网关
|  rt_iif          |  输入接口索引
|  rt_gw4/rt_gw6   |  网关地址
|  rt_pmtu         |  路径 MTU
+------------------+

+------------------+
| struct fib_result|  FIB 查找的中间结果
|  prefix          |  匹配的前缀 (网络字节序)
|  prefixlen       |  前缀长度
|  nh_sel          |  选中的下一跳索引 (ECMP)
|  type            |  RTN_UNICAST / RTN_LOCAL 等
|  scope           |  作用域
|  nhc             |  --> 选中的 fib_nh_common
|  fi              |  --> 关联的 fib_info
|  table           |  --> 匹配的 fib_table
+------------------+

关系链:
  skb->_skb_refdst --> rtable.dst
  rtable 由 fib_result 创建:
    rtable.rt_type   = fib_result.type
    rtable.rt_gw4    = fib_result.nhc->nhc_gw.ipv4
    rtable.dst.dev   = fib_result.nhc->nhc_dev
```

### 从查找到使用的完整数据流

```
1. 构建 flowi4 (查找键)
     |
2. fib_lookup() 查找 FIB
     |
3. 得到 fib_result (中间结果)
     |
4. __mkroute_input/output() 创建 rtable
     |
5. skb_dst_set(skb, &rtable->dst) 关联到 skb
     |
6. 后续处理通过 dst_input(skb) / dst_output(skb) 调用:
     dst->input(skb)  或  dst->output(net, sk, skb)
```


## ip route 命令与内核数据结构的对应

```
ip route add 10.0.0.0/8 via 192.168.1.1 dev eth0 metric 100 proto static

对应关系:
  10.0.0.0/8          --> fib_alias.key = 0x0A000000
                          fib_alias.fa_slen = 32-8 = 24
  via 192.168.1.1     --> fib_nh.nhc_gw.ipv4 = 0xC0A80101
                          fib_nh.nhc_gw_family = AF_INET
  dev eth0            --> fib_nh.nhc_dev = eth0 的 net_device
                          fib_nh.nhc_oif = eth0 的 ifindex
  metric 100          --> fib_info.fib_priority = 100
  proto static        --> fib_info.fib_protocol = RTPROT_STATIC
  scope global (默认)  --> fib_info.fib_scope = RT_SCOPE_UNIVERSE
  type unicast (默认)  --> fib_alias.fa_type = RTN_UNICAST

ip route add blackhole 10.1.0.0/16
  type blackhole      --> fib_alias.fa_type = RTN_BLACKHOLE
                          (查找命中时返回 -EINVAL)

ip route add unreachable 10.2.0.0/16
  type unreachable    --> fib_alias.fa_type = RTN_UNREACHABLE
                          (查找命中时返回 -EHOSTUNREACH)
```


## 路由决策结果类型

| 类型 | 值 | 含义 | dst.input | dst.output |
|------|-----|------|-----------|------------|
| RTN_UNICAST | 1 | 单播转发 | ip_forward | ip_output |
| RTN_LOCAL | 2 | 本地接收 | ip_local_deliver | ip_rt_bug |
| RTN_BROADCAST | 3 | 广播 | ip_local_deliver | ip_output/ip_mc_output |
| RTN_MULTICAST | 5 | 多播 | ip_local_deliver/ip_mr_input | ip_mr_output |
| RTN_BLACKHOLE | 6 | 黑洞(静默丢弃) | dst_discard | dst_discard_out |
| RTN_UNREACHABLE | 7 | 不可达(回ICMP) | ip_error | ip_rt_bug |
| RTN_PROHIBIT | 8 | 禁止(回ICMP) | ip_error | ip_rt_bug |
| RTN_THROW | 9 | 策略路由:继续下一规则 | - | - |

### 路由标志 (rt_flags)

```
RTCF_LOCAL       0x80000000   目标是本地地址
RTCF_BROADCAST   0x10000000   目标是广播地址
RTCF_MULTICAST   0x20000000   目标是多播地址
RTCF_DOREDIRECT  0x01000000   需要发送 ICMP redirect
```


## ECMP (等价多路径路由)

当一条路由有多个下一跳时，内核通过哈希选择路径：

```
# 添加 ECMP 路由
ip route add 10.0.0.0/8 \
    nexthop via 192.168.1.1 weight 1 \
    nexthop via 192.168.1.2 weight 2

# 内核数据结构:
fib_info.fib_nhs = 2
fib_info.fib_nh[0] = { gw=192.168.1.1, weight=1 }
fib_info.fib_nh[1] = { gw=192.168.1.2, weight=2 }
```

### ECMP 路径选择流程

```
ip_route_output_key_hash_rcu()
  |
  +-> fib_lookup() 找到多路径路由
  |
  +-> fib_select_path(net, res, fl4, skb)
        |
        +-> fib_multipath_hash() 计算哈希
        |     默认哈希字段: 源IP + 目标IP + 协议号
        |     可配置: sysctl net.ipv4.fib_multipath_hash_policy
        |       0 = L3 (源IP+目标IP+协议)
        |       1 = L4 (源IP+目标IP+协议+源端口+目标端口)
        |       2 = L3/inner (用于隧道封装)
        |       3 = 自定义字段 (fib_multipath_hash_fields)
        |
        +-> fib_select_multipath(res, hash, fl4)
              根据 hash 和权重选择 nhsel:
              - upper_bound[i] = weight[i] / total_weight * 2^31
              - 选第一个 hash <= upper_bound[i] 的下一跳
              - 设置 res->nh_sel = nhsel
              - 设置 res->nhc = 对应的 fib_nh_common
```

### 相关 sysctl

```
net.ipv4.fib_multipath_hash_policy  = 0|1|2|3
net.ipv4.fib_multipath_hash_fields  = 位图 (policy=3时)
  BIT(0) = SRC_IP
  BIT(1) = DST_IP
  BIT(2) = IP_PROTO
  BIT(3) = FLOWLABEL
  BIT(4) = SRC_PORT
  BIT(5) = DST_PORT
```


## 调试断点建议

### 收包路由查找断点

```
# 收包路由入口 - 最常用的入口断点
b ip_route_input_noref

# 收包慢路径 - 查看完整决策过程
b ip_route_input_slow

# 创建转发路由条目
b __mkroute_input

# FIB 查找 - 核心 Trie 搜索
b fib_table_lookup

# 反向路径验证 (rp_filter)
b fib_validate_source
```

### 发包路由查找断点

```
# 发包路由入口
b ip_route_output_key_hash

# 发包 RCU 版本 - 查看完整决策
b ip_route_output_key_hash_rcu

# 创建输出路由条目
b __mkroute_output

# IPsec 策略应用
b ip_route_output_flow

# ECMP 路径选择
b fib_select_path
```

### 路由表操作断点

```
# 路由添加
b fib_table_insert

# 路由删除
b fib_table_delete

# 路由缓存刷新
b rt_cache_flush

# Netlink 路由消息处理
b inet_rtm_newroute
b inet_rtm_delroute
```

### 使用 ftrace 动态追踪

```bash
# 追踪路由查找
echo fib_table_lookup > /sys/kernel/debug/tracing/set_ftrace_filter
echo function > /sys/kernel/debug/tracing/current_tracer
echo 1 > /sys/kernel/debug/tracing/tracing_on

# 查看 fib_table_lookup 的 tracepoint
echo 1 > /sys/kernel/debug/tracing/events/fib/fib_table_lookup/enable
cat /sys/kernel/debug/tracing/trace_pipe
```

### 使用 bpftrace

```bash
# 追踪所有路由查找
bpftrace -e 'kprobe:fib_table_lookup { 
    printf("pid=%d comm=%s\n", pid, comm); 
}'

# 追踪路由查找结果
bpftrace -e 'kretprobe:fib_table_lookup /retval == 0/ {
    printf("lookup success pid=%d\n", pid);
}'
```


## 相关 sysctl 参数

### 路由行为

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `net.ipv4.ip_forward` | 0 | 是否启用 IP 转发 |
| `net.ipv4.conf.all.rp_filter` | 0 | 反向路径过滤 (0=关, 1=严格, 2=宽松) |
| `net.ipv4.conf.all.accept_local` | 0 | 是否接受源为本机地址的包 |
| `net.ipv4.conf.all.route_localnet` | 0 | 是否允许 127.x.x.x 出现在非 lo 设备 |
| `net.ipv4.conf.all.send_redirects` | 1 | 是否发送 ICMP redirect |
| `net.ipv4.conf.all.accept_redirects` | 1 | 是否接受 ICMP redirect |
| `net.ipv4.conf.all.log_martians` | 0 | 是否记录火星包 (非法源/目标) |

### 路由缓存与性能

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `net.ipv4.route.max_size` | INT_MAX | 路由缓存最大条目数 |
| `net.ipv4.route.gc_thresh` | ~0 | GC 阈值 (已废弃) |
| `net.ipv4.route.mtu_expires` | 600 | PMTU 缓存过期时间(秒) |
| `net.ipv4.route.min_pmtu` | 552 | 最小路径 MTU |
| `net.ipv4.route.min_adv_mss` | 256 | 最小通告 MSS |
| `net.ipv4.route.redirect_number` | 9 | redirect 消息上限 |
| `net.ipv4.route.redirect_silence` | (2^31)/HZ | redirect 静默时间 |

### ECMP 相关

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `net.ipv4.fib_multipath_hash_policy` | 0 | 多路径哈希策略 (0=L3, 1=L4, 2=L3/inner, 3=custom) |
| `net.ipv4.fib_multipath_hash_fields` | 0x7 | 自定义哈希字段位图 |
| `net.ipv4.fib_multipath_use_neigh` | 0 | 是否考虑邻居可达性选路 |

### FIB 相关

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `net.ipv4.fib_sync_mem` | 524288 | Trie 脏内存触发同步的阈值(字节) |


## 重要源文件索引

| 文件 | 职责 |
|------|------|
| `net/ipv4/route.c` | 路由查找主逻辑 (输入/输出路由、缓存) |
| `net/ipv4/fib_trie.c` | LC-Trie 实现 (插入/删除/查找) |
| `net/ipv4/fib_frontend.c` | FIB 前端 (Netlink 接口、地址事件) |
| `net/ipv4/fib_semantics.c` | FIB 语义 (fib_info 管理、下一跳验证) |
| `net/ipv4/fib_rules.c` | 策略路由规则 |
| `include/net/route.h` | struct rtable 定义 |
| `include/net/ip_fib.h` | struct fib_table/fib_info/fib_result 定义 |
| `include/net/dst.h` | struct dst_entry 定义 |
| `net/ipv4/fib_lookup.h` | struct fib_alias 定义 (内部头文件) |
