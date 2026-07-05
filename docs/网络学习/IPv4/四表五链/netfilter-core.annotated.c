// SPDX-License-Identifier: GPL-2.0-only
/*
 * Netfilter 核心框架 — 带注释的源码摘录
 *
 * 本文件整合了 Netfilter 子系统两个核心源文件的关键代码：
 *   1. include/linux/netfilter.h — 头文件：数据结构定义与内联接口
 *   2. net/netfilter/core.c      — 实现：钩子注册、遍历、初始化
 *
 * 阅读目标：
 *   - 理解 Netfilter "四表五链" 的底层支撑机制
 *   - 掌握 NF_HOOK 宏如何将数据包送入钩子链
 *   - 了解钩子的注册/注销流程及其 RCU 无锁读保护
 *   - 理解 nf_hook_slow 如何遍历钩子并根据裁决处理数据包
 *
 * 关键概念速查：
 *   NF_ACCEPT  — 允许通过，继续下一个钩子
 *   NF_DROP    — 丢弃数据包
 *   NF_QUEUE   — 将数据包送入用户空间队列
 *   NF_STOLEN  — 钩子函数已接管数据包（调用者不再拥有 skb）
 *   NF_REPEAT  — 重新调用当前钩子（已废弃）
 *
 * 源码版本：Linux 6.x mainline
 */

// ============================================================================
// 第一部分：include/linux/netfilter.h — 数据结构与内联函数
// ============================================================================

/*
 * 设计说明：
 * nf_hook_state 结构体在栈上分配，传递给每个钩子函数，
 * 描述当前数据包所处的"上下文"——从哪个钩子点进入、属于哪个协议族、
 * 进出网络设备是什么、关联的 socket 和网络命名空间等。
 * 这样钩子函数无需访问全局状态即可做出裁决。
 */

// ======================== 钩子状态结构体 ========================

struct nf_hook_state {
	u8 hook;                    // 当前钩子点编号（NF_INET_PRE_ROUTING 等五链之一）
	u8 pf;                      // 协议族（NFPROTO_IPV4, NFPROTO_IPV6, NFPROTO_ARP 等）
	struct net_device *in;      // 数据包进入的网络设备（入方向有效）
	struct net_device *out;     // 数据包离开的网络设备（出方向有效）
	struct sock *sk;            // 关联的 socket（可能为 NULL）
	struct net *net;            // 所属网络命名空间
	int (*okfn)(struct net *, struct sock *, struct sk_buff *);  // 钩子链通过后的"继续处理"回调
};

// ======================== 钩子函数类型定义 ========================

/*
 * nf_hookfn 是所有 Netfilter 钩子函数的统一签名。
 * 返回值为 NF_ACCEPT / NF_DROP / NF_QUEUE / NF_STOLEN 之一。
 * priv 是注册钩子时传入的私有数据指针，用于区分不同规则集。
 */
typedef unsigned int nf_hookfn(void *priv,             // 钩子注册时提供的私有数据
			       struct sk_buff *skb,                // 当前处理的网络数据包
			       const struct nf_hook_state *state); // 钩子上下文状态

// ======================== 钩子操作类型枚举 ========================

enum nf_hook_ops_type {
	NF_HOOK_OP_UNDEFINED,       // 未定义（通用钩子）
	NF_HOOK_OP_NF_TABLES,       // nftables 子系统注册的钩子
	NF_HOOK_OP_BPF,             // BPF 程序注册的钩子
	NF_HOOK_OP_NFT_FT,          // nftables flowtable 注册的钩子
};

// ======================== 钩子操作描述结构体 ========================

/*
 * 设计说明：
 * nf_hook_ops 是"钩子注册请求"的描述——告诉内核：
 *   我想在哪个协议族(pf)、哪个钩子点(hooknum)、以什么优先级(priority)
 *   挂载一个回调函数(hook)。
 * 优先级越小越先执行，例如 conntrack 在 -200，iptables filter 在 0。
 * 这正是"四表五链"中规则执行顺序的底层实现。
 */
struct nf_hook_ops {
	struct list_head	list;           // 链表节点（用于模块内部管理）
	struct rcu_head		rcu;            // RCU 回调头（延迟释放用）
	nf_hookfn		*hook;              // 钩子回调函数指针
	struct net_device	*dev;           // 绑定到特定设备（NULL 表示所有设备）
	void			*priv;              // 传递给 hook 函数的私有数据
	u8			pf;                     // 协议族（NFPROTO_IPV4 等）
	enum nf_hook_ops_type	hook_ops_type:8;  // 钩子类型（nftables/BPF/通用）
	unsigned int		hooknum;        // 钩子点编号（五链：PRE_ROUTING/INPUT/FORWARD/OUTPUT/POST_ROUTING）
	int			priority;               // 优先级（值越小越先执行，决定了表的遍历顺序）
};

// ======================== 钩子条目结构体 ========================

/*
 * 设计说明：
 * nf_hook_entry 是运行时的"精简版"钩子描述——只包含调用所需的最小信息。
 * 这是从 nf_hook_ops 中提取出来的热路径数据，保证缓存友好。
 * 数组紧凑排列在 nf_hook_entries 中，遍历时顺序访问内存。
 */
struct nf_hook_entry {
	nf_hookfn			*hook;  // 钩子回调函数指针（热路径直接访问）
	void				*priv;  // 私有数据指针
};

// ======================== 钩子条目数组容器 ========================

/*
 * 设计说明：
 * nf_hook_entries 是某个协议族某个钩子点上所有已注册钩子的集合。
 * 采用"柔性数组"(flexible array member)设计——结构体末尾的 hooks[]
 * 实际大小在分配时确定。
 *
 * 内存布局（连续分配）：
 *   [nf_hook_entries 头部]
 *   [nf_hook_entry 数组 × num_hook_entries]   ← 热路径遍历
 *   [nf_hook_ops* 数组 × num_hook_entries]    ← 注册/注销时查找用
 *   [nf_hook_entries_rcu_head]                 ← RCU 延迟释放头
 *
 * 这种布局确保热路径（遍历钩子）访问的数据紧凑连续，
 * 而冷路径（注册/注销）的管理数据跟在后面。
 */
struct nf_hook_entries {
	u16				num_hook_entries;   // 当前钩子点上注册的钩子总数
	struct nf_hook_entry		hooks[];    // 柔性数组：按优先级排序的钩子条目
};

// ======================== 钩子调用内联函数 ========================

/*
 * nf_hook_entry_hookfn — 调用单个钩子函数
 * 这是热路径上的最小调用单元，被 nf_hook_slow 循环调用。
 */
static inline int
nf_hook_entry_hookfn(const struct nf_hook_entry *entry, struct sk_buff *skb,
		     struct nf_hook_state *state)
{
	return entry->hook(entry->priv, skb, state);  // 通过函数指针调用实际的钩子处理函数
}

// ======================== 钩子状态初始化 ========================

/*
 * nf_hook_state_init — 在栈上初始化钩子状态
 * 在每次进入钩子链之前调用，将上下文信息填入 state 结构体。
 * 内联以避免函数调用开销（热路径）。
 */
static inline void nf_hook_state_init(struct nf_hook_state *p,
				      unsigned int hook,
				      u_int8_t pf,
				      struct net_device *indev,
				      struct net_device *outdev,
				      struct sock *sk,
				      struct net *net,
				      int (*okfn)(struct net *, struct sock *, struct sk_buff *))
{
	p->hook = hook;     // 设置钩子点编号
	p->pf = pf;        // 设置协议族
	p->in = indev;     // 设置入设备
	p->out = outdev;   // 设置出设备
	p->sk = sk;        // 设置关联 socket
	p->net = net;      // 设置网络命名空间
	p->okfn = okfn;    // 设置"通过后继续"回调
}

// ======================== nf_hook — 核心调度入口 ========================

/*
 * 设计说明：
 * nf_hook() 是协议栈调用 Netfilter 的核心入口。它完成：
 *   1. 快速路径优化：如果编译时常量且无钩子注册，直接返回 1（跳过）
 *   2. RCU 读锁保护下查找对应协议族+钩子点的 entries 数组
 *   3. 如果有钩子注册，初始化状态并调用 nf_hook_slow 遍历
 *
 * 返回值：
 *   1  — 所有钩子都 ACCEPT，调用者应继续处理（调用 okfn）
 *   0  — 数据包被 QUEUE 或 STOLEN
 *   <0 — 数据包被 DROP，返回错误码
 */
static inline int nf_hook(u_int8_t pf, unsigned int hook, struct net *net,
			  struct sock *sk, struct sk_buff *skb,
			  struct net_device *indev, struct net_device *outdev,
			  int (*okfn)(struct net *, struct sock *, struct sk_buff *))
{
	struct nf_hook_entries *hook_head = NULL;  // 指向当前钩子点的 entries 数组
	int ret = 1;                              // 默认返回 1（无钩子时等同 ACCEPT）

#ifdef CONFIG_JUMP_LABEL
	/*
	 * 静态键优化（Jump Label）：
	 * 如果 pf 和 hook 是编译时常量，且该钩子点从未注册过任何钩子，
	 * 则 static_key_false 返回 false，直接返回 1 跳过整个 Netfilter 路径。
	 * 这使得未使用 Netfilter 的系统几乎零开销（一条 NOP 指令）。
	 */
	if (__builtin_constant_p(pf) &&
	    __builtin_constant_p(hook) &&
	    !static_key_false(&nf_hooks_needed[pf][hook]))
		return 1;  // 该钩子点无任何注册，快速跳过
#endif

	rcu_read_lock();  // 进入 RCU 读临界区（保证遍历期间 entries 不被释放）

	// 根据协议族选择对应的钩子数组
	switch (pf) {
	case NFPROTO_IPV4:
		hook_head = rcu_dereference(net->nf.hooks_ipv4[hook]);   // IPv4 钩子数组
		break;
	case NFPROTO_IPV6:
		hook_head = rcu_dereference(net->nf.hooks_ipv6[hook]);   // IPv6 钩子数组
		break;
	case NFPROTO_ARP:
		hook_head = rcu_dereference(net->nf.hooks_arp[hook]);    // ARP 钩子数组
		break;
	case NFPROTO_BRIDGE:
		hook_head = rcu_dereference(net->nf.hooks_bridge[hook]); // 桥接钩子数组
		break;
	default:
		WARN_ON_ONCE(1);  // 不支持的协议族，触发一次警告
		break;
	}

	if (hook_head) {
		// 有钩子注册：初始化状态并进入慢路径遍历
		struct nf_hook_state state;
		nf_hook_state_init(&state, hook, pf, indev, outdev, sk, net, okfn);
		ret = nf_hook_slow(skb, &state, hook_head, 0);  // 从索引 0 开始遍历所有钩子
	}

	rcu_read_unlock();  // 离开 RCU 读临界区

	return ret;
}

// ======================== NF_HOOK 宏 — 协议栈的标准调用接口 ========================

/*
 * 设计说明：
 * NF_HOOK 是协议栈代码中最常见的 Netfilter 调用方式。
 * 它封装了 nf_hook() 并在返回 1（全部 ACCEPT）时自动调用 okfn。
 * 这样协议栈代码只需写一行 NF_HOOK(...)，无需手动检查返回值。
 *
 * 典型调用场景：
 *   ip_rcv()      中 NF_HOOK(NFPROTO_IPV4, NF_INET_PRE_ROUTING, ..., ip_rcv_finish)
 *   ip_forward()  中 NF_HOOK(NFPROTO_IPV4, NF_INET_FORWARD, ..., ip_forward_finish)
 *   ip_output()   中 NF_HOOK(NFPROTO_IPV4, NF_INET_POST_ROUTING, ..., ip_finish_output)
 */
static inline int
NF_HOOK(uint8_t pf, unsigned int hook, struct net *net, struct sock *sk, struct sk_buff *skb,
	struct net_device *in, struct net_device *out,
	int (*okfn)(struct net *, struct sock *, struct sk_buff *))
{
	int ret = nf_hook(pf, hook, net, sk, skb, in, out, okfn);  // 先执行钩子链
	if (ret == 1)           // 返回 1 表示所有钩子都放行
		ret = okfn(net, sk, skb);  // 调用后续处理函数（如 ip_rcv_finish）
	return ret;
}

// ======================== NF_HOOK_COND — 条件版 NF_HOOK ========================

/*
 * NF_HOOK_COND 与 NF_HOOK 类似，但增加了条件判断。
 * 当 cond 为 false 时直接调用 okfn 跳过 Netfilter。
 * 用于某些可选的钩子点（如 IGMP 等场景）。
 */
static inline int
NF_HOOK_COND(uint8_t pf, unsigned int hook, struct net *net, struct sock *sk,
	     struct sk_buff *skb, struct net_device *in, struct net_device *out,
	     int (*okfn)(struct net *, struct sock *, struct sk_buff *),
	     bool cond)
{
	int ret;
	if (!cond ||  // 条件不满足，跳过 Netfilter
	    ((ret = nf_hook(pf, hook, net, sk, skb, in, out, okfn)) == 1))
		ret = okfn(net, sk, skb);  // 条件不满足或全部放行，直接执行后续
	return ret;
}


// ============================================================================
// 第二部分：net/netfilter/core.c — 核心实现
// ============================================================================

/*
 * 设计说明：
 * core.c 实现了 Netfilter 框架的核心机制：
 *   - 钩子的注册与注销（带 RCU 保护的无锁读 + 互斥锁写）
 *   - 钩子链的遍历与裁决处理
 *   - 子系统初始化
 *
 * 并发模型：
 *   读路径（数据包遍历钩子）：RCU 保护，完全无锁
 *   写路径（注册/注销钩子）：nf_hook_mutex 互斥锁串行化
 *   更新策略：写时复制(copy-on-write) — 分配新数组，填充，原子替换指针，
 *            RCU 宽限期后释放旧数组
 */

// ======================== 全局变量与锁 ========================

#ifdef CONFIG_JUMP_LABEL
/*
 * 静态键数组：每个 [协议族][钩子点] 一个键。
 * 当某个钩子点第一次注册钩子时，对应键被激活（NOP → JMP），
 * 使 nf_hook() 中的快速路径检查开始生效。
 * 当最后一个钩子被注销时，键被去激活（JMP → NOP），恢复零开销。
 */
struct static_key nf_hooks_needed[NFPROTO_NUMPROTO][NF_MAX_HOOKS];
EXPORT_SYMBOL(nf_hooks_needed);  // 导出供 nf_hook() 内联函数使用
#endif

static DEFINE_MUTEX(nf_hook_mutex);  // 保护钩子注册/注销的全局互斥锁
#define MAX_HOOK_COUNT		1024     // 单个钩子点允许的最大钩子数量

// ======================== 分配钩子条目数组 ========================

/*
 * allocate_hook_entries_size — 为 num 个钩子条目分配内存
 *
 * 内存布局（单次连续分配）：
 *   sizeof(nf_hook_entries)                  — 头部（含 num_hook_entries 字段）
 *   + sizeof(nf_hook_entry) * num            — 热路径钩子数组
 *   + sizeof(nf_hook_ops *) * num            — 管理用 ops 指针数组
 *   + sizeof(nf_hook_entries_rcu_head)       — RCU 延迟释放头
 */
static struct nf_hook_entries *allocate_hook_entries_size(u16 num)
{
	struct nf_hook_entries *e;
	size_t alloc = sizeof(*e) +                          // 结构体头部
		       sizeof(struct nf_hook_entry) * num +  // 钩子条目数组
		       sizeof(struct nf_hook_ops *) * num +  // ops 指针数组（冷路径）
		       sizeof(struct nf_hook_entries_rcu_head);  // RCU 释放头

	if (num == 0)       // 0 个钩子无需分配
		return NULL;

	e = kvzalloc(alloc, GFP_KERNEL_ACCOUNT);  // 零初始化分配（可能用 vmalloc 大块）
	if (e)
		e->num_hook_entries = num;  // 记录条目数
	return e;
}

// ======================== 钩子数组增长（插入新钩子） ========================

/*
 * nf_hook_entries_grow — 在已有钩子数组中按优先级插入新钩子
 *
 * 策略：写时复制
 *   1. 计算新数组大小（旧有效条目 + 1）
 *   2. 分配新数组
 *   3. 将旧条目和新条目按优先级顺序合并到新数组
 *   4. 返回新数组（调用者负责原子替换和释放旧数组）
 *
 * 注意：dummy_ops 标记的条目（已逻辑删除但尚未物理移除）会被跳过，
 * 相当于在插入时顺便做了压缩。
 */
static struct nf_hook_entries *
nf_hook_entries_grow(const struct nf_hook_entries *old,
		     const struct nf_hook_ops *reg)
{
	unsigned int i, alloc_entries, nhooks, old_entries;
	struct nf_hook_ops **orig_ops = NULL;   // 旧数组的 ops 指针
	struct nf_hook_ops **new_ops;           // 新数组的 ops 指针
	struct nf_hook_entries *new;
	bool inserted = false;                  // 新钩子是否已插入

	alloc_entries = 1;  // 至少为新钩子分配一个位置
	old_entries = old ? old->num_hook_entries : 0;  // 旧数组的条目数

	if (old) {
		orig_ops = nf_hook_entries_get_hook_ops(old);  // 获取旧数组的 ops 指针区
		for (i = 0; i < old_entries; i++) {
			if (orig_ops[i] != &dummy_ops)  // 跳过已标记删除的条目
				alloc_entries++;            // 计数有效条目
			// BPF 钩子不允许同优先级重复注册
			if (reg->priority == orig_ops[i]->priority &&
			    reg->hook_ops_type == NF_HOOK_OP_BPF)
				return ERR_PTR(-EBUSY);  // 冲突，返回忙错误
		}
	}

	if (alloc_entries > MAX_HOOK_COUNT)  // 超过单钩子点最大限制
		return ERR_PTR(-E2BIG);

	new = allocate_hook_entries_size(alloc_entries);  // 分配新数组
	if (!new)
		return ERR_PTR(-ENOMEM);  // 内存不足

	new_ops = nf_hook_entries_get_hook_ops(new);  // 获取新数组的 ops 指针区

	i = 0;          // 旧数组遍历索引
	nhooks = 0;     // 新数组填充索引
	while (i < old_entries) {
		if (orig_ops[i] == &dummy_ops) {  // 跳过已逻辑删除的条目
			++i;
			continue;
		}
		/*
		 * 按优先级有序插入：
		 * - 如果新钩子已插入，或旧条目优先级更高（数值更小），复制旧条目
		 * - 否则插入新钩子（优先级值越小越先执行）
		 */
		if (inserted || reg->priority > orig_ops[i]->priority) {
			new_ops[nhooks] = (void *)orig_ops[i];      // 复制旧 ops 指针
			new->hooks[nhooks] = old->hooks[i];         // 复制旧钩子条目
			i++;
		} else {
			new_ops[nhooks] = (void *)reg;              // 放入新注册的 ops
			new->hooks[nhooks].hook = reg->hook;        // 设置回调函数
			new->hooks[nhooks].priv = reg->priv;        // 设置私有数据
			inserted = true;                            // 标记已插入
		}
		nhooks++;
	}

	if (!inserted) {
		// 新钩子优先级最大（数值最大），追加到末尾
		new_ops[nhooks] = (void *)reg;
		new->hooks[nhooks].hook = reg->hook;
		new->hooks[nhooks].priv = reg->priv;
	}

	return new;  // 返回新分配的数组
}

// ======================== 内部注册函数 ========================

/*
 * __nf_register_net_hook — 将钩子注册到指定网络命名空间的指定钩子点
 *
 * 流程：
 *   1. 获取目标钩子点的 entries 指针的地址（二级指针）
 *   2. 加锁 → 读取旧 entries → 调用 grow 生成新 entries → 原子替换 → 解锁
 *   3. 激活静态键（使快速路径检查生效）
 *   4. 释放旧 entries（RCU 宽限期后）
 */
static int __nf_register_net_hook(struct net *net, int pf,
				  const struct nf_hook_ops *reg)
{
	struct nf_hook_entries *p, *new_hooks;
	struct nf_hook_entries __rcu **pp;   // 指向 RCU 保护指针的指针
	int err;

	// 获取 net->nf.hooks_xxx[hooknum] 的地址
	pp = nf_hook_entry_head(net, pf, reg->hooknum, reg->dev);
	if (!pp)
		return -EINVAL;  // 无效的协议族/钩子点组合

	mutex_lock(&nf_hook_mutex);  // 写路径加锁

	p = nf_entry_dereference(*pp);  // 读取当前的 entries（锁保护下可直接解引用）
	new_hooks = nf_hook_entries_grow(p, reg);  // 生成包含新钩子的数组

	if (!IS_ERR(new_hooks)) {
		hooks_validate(new_hooks);              // 调试：验证新数组的一致性
		rcu_assign_pointer(*pp, new_hooks);     // 原子发布新数组（对读者可见）
	}

	mutex_unlock(&nf_hook_mutex);  // 释放锁

	if (IS_ERR(new_hooks))
		return PTR_ERR(new_hooks);  // 返回错误码

	nf_static_key_inc(reg, pf);  // 增加静态键引用计数（首次注册时激活快速路径）

	BUG_ON(p == new_hooks);          // 新旧数组不应相同（写时复制保证）
	nf_hook_entries_free(p);         // RCU 宽限期后释放旧数组
	return 0;
}

// ======================== 注销钩子（逻辑删除） ========================

/*
 * nf_remove_net_hook — 从钩子数组中逻辑删除指定钩子
 *
 * 策略：就地标记删除（非物理移除）
 *   - 将 hook 函数替换为 accept_all（对正在遍历的读者安全）
 *   - 将 ops 指针替换为 dummy_ops（标记为已删除）
 *   - 下次 grow 时会跳过 dummy_ops 条目，完成物理压缩
 *
 * 使用 WRITE_ONCE 确保对并发读者的原子性（单字写入）。
 * 这是 RCU 友好的删除方式——读者看到的要么是旧函数，要么是 accept_all，
 * 不会看到中间状态。
 */
static bool nf_remove_net_hook(struct nf_hook_entries *old,
			       const struct nf_hook_ops *unreg)
{
	struct nf_hook_ops **orig_ops;
	unsigned int i;

	orig_ops = nf_hook_entries_get_hook_ops(old);  // 获取 ops 指针数组
	for (i = 0; i < old->num_hook_entries; i++) {
		if (orig_ops[i] != unreg)   // 不是要删除的钩子，跳过
			continue;
		// 找到目标钩子：
		WRITE_ONCE(old->hooks[i].hook, accept_all);     // 替换为放行函数（对读者安全）
		WRITE_ONCE(orig_ops[i], (void *)&dummy_ops);    // 标记为已删除
		return true;  // 删除成功
	}

	return false;  // 未找到目标钩子
}

// ======================== nf_hook_slow — 钩子链遍历（慢路径） ========================

/*
 * 设计说明：
 * nf_hook_slow 是数据包通过 Netfilter 的核心路径。
 * "慢路径"是相对于 Jump Label 快速跳过而言的——实际上对于有规则的系统，
 * 这就是正常路径。
 *
 * 遍历逻辑：
 *   依次调用数组中每个钩子，根据裁决决定：
 *   - NF_ACCEPT：继续下一个钩子
 *   - NF_DROP：释放数据包，返回错误码
 *   - NF_QUEUE：送入用户空间队列（nfqueue）
 *   - NF_STOLEN：钩子已接管数据包，直接返回
 *
 * 参数 s 允许从中间位置开始遍历（QUEUE 返回后恢复执行用）。
 */
int nf_hook_slow(struct sk_buff *skb, struct nf_hook_state *state,
		 const struct nf_hook_entries *e, unsigned int s)
{
	unsigned int verdict;   // 单个钩子的裁决
	int ret;

	for (; s < e->num_hook_entries; s++) {
		// 调用第 s 个钩子函数
		verdict = nf_hook_entry_hookfn(&e->hooks[s], skb, state);

		switch (verdict & NF_VERDICT_MASK) {  // 取裁决的低位（掩码去除高位标志）
		case NF_ACCEPT:
			break;  // 放行，继续遍历下一个钩子

		case NF_DROP:
			// 丢弃数据包
			kfree_skb_reason(skb, SKB_DROP_REASON_NETFILTER_DROP);  // 释放 skb 并记录原因
			ret = NF_DROP_GETERR(verdict);  // 从高位提取错误码
			if (ret == 0)
				ret = -EPERM;  // 默认错误码：操作不允许
			return ret;

		case NF_QUEUE:
			// 将数据包送入用户空间队列（如 NFQUEUE target）
			ret = nf_queue(skb, state, s, verdict);  // s 用于记录恢复位置
			if (ret == 1)
				continue;  // 队列满或同步模式，继续遍历
			return ret;

		case NF_STOLEN:
			// 钩子已接管数据包所有权（如 NAT 重新注入）
			return NF_DROP_GETERR(verdict);  // 返回（调用者不再拥有 skb）

		default:
			WARN_ON_ONCE(1);  // 未知裁决，触发警告
			return 0;
		}
	}

	return 1;  // 所有钩子都 ACCEPT，返回 1 告知调用者可以继续
}

// ======================== 公共注册接口 ========================

/*
 * nf_register_net_hook — Netfilter 钩子注册的公共 API
 *
 * 特殊处理 NFPROTO_INET（互联网协议族）：
 *   - NF_INET_INGRESS：仅注册为 INET
 *   - 其他钩子点：同时注册到 IPv4 和 IPv6（双栈支持）
 *     如果 IPv6 注册失败，回滚 IPv4 的注册
 *
 * 这是 iptables/nftables 等用户空间工具最终调用的内核接口。
 */
int nf_register_net_hook(struct net *net, const struct nf_hook_ops *reg)
{
	int err;

	if (reg->pf == NFPROTO_INET) {
		// INET 协议族：需要特殊处理
		if (reg->hooknum == NF_INET_INGRESS) {
			// INGRESS 钩子点：直接注册为 INET
			err = __nf_register_net_hook(net, NFPROTO_INET, reg);
		} else {
			// 其他钩子点：同时注册 IPv4 和 IPv6（双栈）
			err = __nf_register_net_hook(net, NFPROTO_IPV4, reg);
			if (err < 0)
				return err;
			err = __nf_register_net_hook(net, NFPROTO_IPV6, reg);
			if (err < 0) {
				// IPv6 失败，回滚 IPv4 注册
				__nf_unregister_net_hook(net, NFPROTO_IPV4, reg);
				return err;
			}
		}
	} else {
		// 非 INET：直接注册到指定协议族
		err = __nf_register_net_hook(net, reg->pf, reg);
	}
	return 0;
}

// ======================== 子系统初始化 ========================

/*
 * netfilter_init — Netfilter 子系统初始化入口
 *
 * 在内核启动早期调用（__init 标记），完成：
 *   1. 注册 per-net 子系统操作（为每个网络命名空间初始化钩子数组）
 *   2. 初始化日志子系统
 *
 * 失败时逐步回滚（goto 错误处理链）。
 */
int __init netfilter_init(void)
{
	int ret;

	// 注册 per-net 操作：每个 netns 创建/销毁时调用 init/exit
	ret = register_pernet_subsys(&netfilter_net_ops);
	if (ret < 0)
		goto err;

	// 初始化 Netfilter 日志框架（nf_log）
	ret = netfilter_log_init();
	if (ret < 0)
		goto err_log_pernet;

	return 0;

err_log_pernet:
	unregister_pernet_subsys(&netfilter_net_ops);  // 回滚 per-net 注册
err:
	return ret;
}
