// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * linux/net/ipv4/arp.c - ARP 协议核心实现（注释精简版）
 *
 * ====================== ARP 工作流程概览 ======================
 *
 * ARP (Address Resolution Protocol) 将 IP 地址解析为链路层 MAC 地址。
 *
 * 【发送方向】IP 需要 MAC 地址时：
 *
 *   IP 层发包 → neigh_resolve_output() 发现邻居表项无 MAC
 *     → neigh_event_send() 触发地址解析
 *       → arp_solicit()              ← 邻居子系统回调
 *         → arp_send_dst()
 *           → arp_create()           ← 构造 ARP 请求包
 *             → arp_xmit()           ← 发送到网络
 *
 * 【接收方向】收到 ARP 包时：
 *
 *   网卡收包 → netif_receive_skb() → arp_rcv()    ← 协议分发入口
 *     → NF_HOOK → arp_process()                    ← 核心处理
 *       ├─ 收到 ARP Request（别人问我的 MAC）：
 *       │    → neigh_event_ns() 更新邻居缓存（记住对方）
 *       │    → arp_send_dst(ARPOP_REPLY) 发送应答
 *       └─ 收到 ARP Reply（别人告诉我 MAC）：
 *            → neigh_update() 更新邻居缓存
 *              → 邻居状态变为 NUD_REACHABLE
 *                → 之前排队的包可以发送了
 *
 * 【邻居表项生命周期】：
 *
 *   创建 → arp_constructor() 初始化（设置 ops、状态）
 *   解析 → arp_solicit() 发送请求，收到回复后 neigh_update()
 *   老化 → 超时后变为 NUD_STALE → 再次使用时重新探测
 *   删除 → GC 回收不再使用的表项
 *
 * =============================================================
 */

#include <linux/module.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/kernel.h>
#include <linux/socket.h>
#include <linux/sockios.h>
#include <linux/errno.h>
#include <linux/in.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/skbuff.h>
#include <linux/init.h>
#include <linux/net.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>

#include <net/net_namespace.h>
#include <net/ip.h>
#include <net/route.h>
#include <net/arp.h>
#include <net/ip_tunnels.h>

#include <linux/netfilter_arp.h>

/*
 * ======================== 邻居表操作集 ========================
 *
 * arp_tbl 是 IPv4 的邻居表（即 ARP 缓存），注册到邻居子系统。
 * 邻居子系统通过这些回调来：
 *   .constructor  - 创建新邻居表项时初始化
 *   .solicit      - 需要解析地址时发送 ARP 请求
 *   .error_report - 解析失败时报告错误
 */

static const struct neigh_ops arp_generic_ops = {
	.family =		AF_INET,
	.solicit =		arp_solicit,           // 发送 ARP 请求
	.error_report =		arp_error_report,      // 解析失败通知
	.output =		neigh_resolve_output,  // 需要解析时的输出函数
	.connected_output =	neigh_connected_output, // 已解析时的快速输出
};

// ARP 邻居表：整个 IPv4 ARP 缓存的核心数据结构
struct neigh_table arp_tbl = {
	.family		= AF_INET,
	.key_len	= 4,                       // IPv4 地址 4 字节
	.protocol	= cpu_to_be16(ETH_P_IP),
	.hash		= arp_hash,
	.key_eq		= arp_key_eq,
	.constructor	= arp_constructor,         // 新建表项时的初始化函数
	.proxy_redo	= parp_redo,
	.is_multicast	= arp_is_multicast,
	.id		= "arp_cache",
	.parms		= {
		.tbl			= &arp_tbl,
		.reachable_time		= 30 * HZ,        // 可达状态持续 30 秒
		.data	= {
			[NEIGH_VAR_MCAST_PROBES] = 3,      // 组播探测次数
			[NEIGH_VAR_UCAST_PROBES] = 3,      // 单播探测次数
			[NEIGH_VAR_RETRANS_TIME] = 1 * HZ, // 重传间隔 1 秒
			[NEIGH_VAR_BASE_REACHABLE_TIME] = 30 * HZ,
			[NEIGH_VAR_DELAY_PROBE_TIME] = 5 * HZ,
			[NEIGH_VAR_GC_STALETIME] = 60 * HZ, // 过期时间 60 秒
			[NEIGH_VAR_QUEUE_LEN_BYTES] = SK_WMEM_DEFAULT,
		},
	},
	.gc_interval	= 30 * HZ,    // GC 扫描间隔
	.gc_thresh1	= 128,         // 低于此值不 GC
	.gc_thresh2	= 512,         // 超过此值 5 秒后可 GC
	.gc_thresh3	= 1024,        // 超过此值立即 GC
};
EXPORT_SYMBOL(arp_tbl);

// ... 省略 arp_hash(), arp_key_eq() 等辅助函数 ...

// ======================== 邻居表项初始化 ========================

/**
 * arp_constructor - 新建 ARP 邻居表项时的初始化回调
 * @neigh: 待初始化的邻居表项
 *
 * 当邻居子系统为某个 IP 地址创建新的邻居表项时调用。
 * 根据设备类型和地址类型设置：
 *   - 邻居状态（是否需要 ARP 解析）
 *   - 操作函数集（arp_generic_ops / arp_direct_ops）
 *   - 输出函数（connected_output 或需要解析的 output）
 */
static int arp_constructor(struct neighbour *neigh)
{
	__be32 addr;
	struct net_device *dev = neigh->dev;
	struct in_device *in_dev;
	struct neigh_parms *parms;
	u32 inaddr_any = INADDR_ANY;

	// 回环/点对点设备：不需要真正的地址解析
	if (dev->flags & (IFF_LOOPBACK | IFF_POINTOPOINT))
		memcpy(neigh->primary_key, &inaddr_any, arp_tbl.key_len);

	addr = *(__be32 *)neigh->primary_key;
	rcu_read_lock();
	in_dev = __in_dev_get_rcu(dev);
	if (!in_dev) {
		rcu_read_unlock();
		return -EINVAL;            // 设备没有 IPv4 配置
	}

	// 判断地址类型：本地、广播、组播、单播
	neigh->type = inet_addr_type_dev_table(dev_net(dev), dev, addr);

	// 克隆设备的 ARP 参数（超时、重试次数等）
	parms = in_dev->arp_parms;
	__neigh_parms_put(neigh->parms);
	neigh->parms = neigh_parms_clone(parms);
	rcu_read_unlock();

	if (!dev->header_ops) {
		// 无链路层头的设备（如隧道）：不需要 ARP
		neigh->nud_state = NUD_NOARP;
		neigh->ops = &arp_direct_ops;
		neigh->output = neigh_direct_output;
	} else {
		/*
		 * 有链路层头的设备（如以太网）：
		 * 根据地址类型决定是否需要 ARP 解析
		 */
		if (neigh->type == RTN_MULTICAST) {
			// 组播：通过算法映射，不需要 ARP
			neigh->nud_state = NUD_NOARP;
			arp_mc_map(addr, neigh->ha, dev, 1);
		} else if (dev->flags & (IFF_NOARP | IFF_LOOPBACK)) {
			// NOARP 设备：直接用设备自己的地址
			neigh->nud_state = NUD_NOARP;
			memcpy(neigh->ha, dev->dev_addr, dev->addr_len);
		} else if (neigh->type == RTN_BROADCAST ||
			   (dev->flags & IFF_POINTOPOINT)) {
			// 广播/点对点：用广播地址
			neigh->nud_state = NUD_NOARP;
			memcpy(neigh->ha, dev->broadcast, dev->addr_len);
		}

		// 选择操作函数集
		if (dev->header_ops->cache)
			neigh->ops = &arp_hh_ops;      // 支持硬件头缓存
		else
			neigh->ops = &arp_generic_ops;  // 通用操作

		// 根据状态选择输出函数
		if (neigh->nud_state & NUD_VALID)
			neigh->output = neigh->ops->connected_output;  // 已知 MAC，快速路径
		else
			neigh->output = neigh->ops->output;  // 需要解析，慢速路径
	}
	return 0;
}

// ... 省略 arp_error_report() ...

// ======================== 构造并发送 ARP 包 ========================

/**
 * arp_send_dst - 创建并发送一个 ARP 包
 * @type:    ARPOP_REQUEST 或 ARPOP_REPLY
 * @ptype:   协议类型（ETH_P_ARP）
 * @dest_ip: 目标 IP
 * @dev:     发送设备
 * @src_ip:  源 IP
 * @dest_hw: 目标 MAC（NULL 则用广播）
 * @src_hw:  源 MAC（NULL 则用设备 MAC）
 * @target_hw: ARP 载荷中的目标硬件地址
 * @dst:     路由缓存项
 */
static void arp_send_dst(int type, int ptype, __be32 dest_ip,
			 struct net_device *dev, __be32 src_ip,
			 const unsigned char *dest_hw,
			 const unsigned char *src_hw,
			 const unsigned char *target_hw,
			 struct dst_entry *dst)
{
	struct sk_buff *skb;

	// 如果设备禁用了 ARP，直接返回
	if (dev->flags & IFF_NOARP)
		return;

	// 构造 ARP 包
	skb = arp_create(type, ptype, dest_ip, dev, src_ip,
			 dest_hw, src_hw, target_hw);
	if (!skb)
		return;

	skb_dst_set(skb, dst_clone(dst));  // 设置路由信息
	arp_xmit(skb);                     // 发送（经过 netfilter）
}

/**
 * arp_create - 构造一个 ARP 包（不发送）
 * @type:    操作类型 (ARPOP_REQUEST / ARPOP_REPLY)
 * @ptype:   以太网协议类型 (ETH_P_ARP)
 * @dest_ip: 目标 IP 地址（ARP 载荷中的 target protocol address）
 * @dev:     网络设备
 * @src_ip:  源 IP 地址（ARP 载荷中的 sender protocol address）
 * @dest_hw: 以太网帧目标 MAC（NULL = 广播）
 * @src_hw:  以太网帧源 MAC（NULL = 设备 MAC）
 * @target_hw: ARP 载荷中的 target hardware address（请求时为 NULL/全零）
 *
 * 返回构造好的 sk_buff，调用者负责发送或释放。
 *
 * ARP 包结构：
 *   [以太网帧头][ARP 头][sender MAC][sender IP][target MAC][target IP]
 */
struct sk_buff *arp_create(int type, int ptype, __be32 dest_ip,
			   struct net_device *dev, __be32 src_ip,
			   const unsigned char *dest_hw,
			   const unsigned char *src_hw,
			   const unsigned char *target_hw)
{
	struct sk_buff *skb;
	struct arphdr *arp;
	unsigned char *arp_ptr;
	int hlen = LL_RESERVED_SPACE(dev);    // 链路层头部预留空间
	int tlen = dev->needed_tailroom;

	// 分配 skb：ARP 头 + 链路层头 + 尾部
	skb = alloc_skb(arp_hdr_len(dev) + hlen + tlen, GFP_ATOMIC);
	if (!skb)
		return NULL;

	skb_reserve(skb, hlen);               // 预留链路层头部空间
	skb_reset_network_header(skb);        // 标记网络层头起始
	skb_put(skb, arp_hdr_len(dev));       // 扩展数据区域
	skb->dev = dev;
	skb->protocol = htons(ETH_P_ARP);

	// 默认值：源 MAC 用设备地址，目标 MAC 用广播
	if (!src_hw)
		src_hw = dev->dev_addr;
	if (!dest_hw)
		dest_hw = dev->broadcast;

	// 填充以太网帧头（目标 MAC、源 MAC、类型）
	if (dev_hard_header(skb, dev, ptype, dest_hw, src_hw, skb->len) < 0)
		goto out;

	/*
	 * 填充 ARP 协议头
	 */
	arp = arp_hdr(skb);

	switch (dev->type) {
	default:
		arp->ar_hrd = htons(dev->type);    // 硬件类型
		arp->ar_pro = htons(ETH_P_IP);     // 协议类型（IPv4）
		break;
#if IS_ENABLED(CONFIG_FDDI)
	case ARPHRD_FDDI:
		arp->ar_hrd = htons(ARPHRD_ETHER); // FDDI 按 RFC 1390 填以太网类型
		arp->ar_pro = htons(ETH_P_IP);
		break;
#endif
	}

	arp->ar_hln = dev->addr_len;           // 硬件地址长度（以太网 = 6）
	arp->ar_pln = 4;                       // 协议地址长度（IPv4 = 4）
	arp->ar_op = htons(type);              // 操作码：请求/应答

	/*
	 * 填充 ARP 载荷：
	 *   [sender hardware addr][sender protocol addr]
	 *   [target hardware addr][target protocol addr]
	 */
	arp_ptr = (unsigned char *)(arp + 1);

	memcpy(arp_ptr, src_hw, dev->addr_len);    // sender MAC
	arp_ptr += dev->addr_len;
	memcpy(arp_ptr, &src_ip, 4);               // sender IP
	arp_ptr += 4;

	if (target_hw)
		memcpy(arp_ptr, target_hw, dev->addr_len);  // target MAC
	else
		memset(arp_ptr, 0, dev->addr_len);          // 请求时填零
	arp_ptr += dev->addr_len;

	memcpy(arp_ptr, &dest_ip, 4);              // target IP

	return skb;

out:
	kfree_skb(skb);
	return NULL;
}
EXPORT_SYMBOL(arp_create);

// ... 省略 arp_xmit_finish() ...

// ARP 包发送（经过 netfilter ARP 钩子）
void arp_xmit(struct sk_buff *skb)
{
	rcu_read_lock();
	NF_HOOK(NFPROTO_ARP, NF_ARP_OUT,
		dev_net_rcu(skb->dev), NULL, skb, NULL, skb->dev,
		arp_xmit_finish);       // 最终调用 dev_queue_xmit() 发送
	rcu_read_unlock();
}
EXPORT_SYMBOL(arp_xmit);

// ======================== 邻居子系统触发 ARP 请求 ========================

/**
 * arp_solicit - 邻居子系统的地址解析回调
 * @neigh: 需要解析的邻居表项
 * @skb:   触发解析的数据包（可能为 NULL）
 *
 * 当邻居子系统需要为某个 IP 获取 MAC 地址时调用此函数。
 * 调用链：neigh_resolve_output → neigh_event_send → neigh_probe → arp_solicit
 *
 * 关键逻辑：
 * 1. 根据 arp_announce 配置选择源 IP 地址
 * 2. 判断是单播探测还是广播探测（已有旧 MAC 时用单播）
 * 3. 调用 arp_send_dst() 发送 ARP REQUEST
 */
static void arp_solicit(struct neighbour *neigh, struct sk_buff *skb)
{
	__be32 saddr = 0;
	u8 dst_ha[MAX_ADDR_LEN], *dst_hw = NULL;
	struct net_device *dev = neigh->dev;
	__be32 target = *(__be32 *)neigh->primary_key;  // 要解析的目标 IP
	int probes = atomic_read(&neigh->probes);       // 已发送的探测次数
	struct in_device *in_dev;
	struct dst_entry *dst = NULL;

	rcu_read_lock();
	in_dev = __in_dev_get_rcu(dev);
	if (!in_dev) {
		rcu_read_unlock();
		return;
	}

	/*
	 * 根据 arp_announce 级别选择源 IP：
	 *   0 - 使用触发包的源 IP（默认）
	 *   1 - 优先使用同子网的地址
	 *   2 - 使用设备的主 IP（避免暴露其他 IP）
	 */
	switch (IN_DEV_ARP_ANNOUNCE(in_dev)) {
	default:
	case 0:		/* 默认：使用触发包的源地址 */
		if (skb && inet_addr_type_dev_table(dev_net(dev), dev,
					  ip_hdr(skb)->saddr) == RTN_LOCAL)
			saddr = ip_hdr(skb)->saddr;
		break;
	case 1:		/* 限制为同子网地址 */
		if (!skb)
			break;
		saddr = ip_hdr(skb)->saddr;
		if (inet_addr_type_dev_table(dev_net(dev), dev,
					     saddr) == RTN_LOCAL) {
			if (inet_addr_onlink(in_dev, target, saddr))
				break;
		}
		saddr = 0;
		break;
	case 2:		/* 使用主地址 */
		break;
	}
	rcu_read_unlock();

	// 如果没选到源地址，自动选一个合适的
	if (!saddr)
		saddr = inet_select_addr(dev, target, RT_SCOPE_LINK);

	/*
	 * 探测策略：
	 * - 前 UCAST_PROBES 次：如果有旧的 MAC，用单播探测（更高效）
	 * - 之后用广播探测（确保能到达）
	 */
	probes -= NEIGH_VAR(neigh->parms, UCAST_PROBES);
	if (probes < 0) {
		// 单播探测阶段：用已知的旧 MAC 作为目标
		if (!(READ_ONCE(neigh->nud_state) & NUD_VALID))
			pr_debug("trying to ucast probe in NUD_INVALID\n");
		neigh_ha_snapshot(dst_ha, neigh, dev);
		dst_hw = dst_ha;       // 单播：目标 MAC = 旧的已知 MAC
	} else {
		probes -= NEIGH_VAR(neigh->parms, APP_PROBES);
		if (probes < 0) {
			neigh_app_ns(neigh);   // 通知用户空间守护进程
			return;
		}
		// dst_hw = NULL → arp_send_dst 会用广播
	}

	if (skb && !(dev->priv_flags & IFF_XMIT_DST_RELEASE))
		dst = skb_dst(skb);

	// 发送 ARP REQUEST
	arp_send_dst(ARPOP_REQUEST, ETH_P_ARP, target, dev, saddr,
		     dst_hw, dev->dev_addr, NULL, dst);
	//            ^目标MAC    ^源MAC       ^target_hw=NULL(请求时未知)
}

// ... 省略 arp_ignore(), arp_accept(), arp_filter() 等辅助函数 ...
// ... 省略 arp_fwd_proxy(), arp_fwd_pvlan() 代理 ARP 函数 ...
// ... 省略 arp_is_garp() 免费 ARP 检测 ...

// ======================== ARP 核心处理逻辑 ========================

/**
 * arp_process - ARP 包的核心处理函数
 * @net:  网络命名空间
 * @sk:   socket（通常为 NULL）
 * @skb:  收到的 ARP 包
 *
 * 由 arp_rcv() 经过 netfilter 后调用。
 * 处理两种 ARP 消息：
 *
 * 【ARP REQUEST 处理】：
 *   1. 验证 ARP 头格式
 *   2. 提取 sender IP/MAC 和 target IP
 *   3. 如果 target IP 是本机：
 *      - neigh_event_ns() 记住对方的 IP→MAC 映射
 *      - arp_send_dst(REPLY) 回复自己的 MAC
 *   4. 如果启用了代理 ARP 且 target 可达：
 *      - 代为回复
 *
 * 【ARP REPLY 处理】：
 *   1. 查找发送者的邻居表项
 *   2. neigh_update() 更新 MAC 地址
 *   3. 邻居状态变为 NUD_REACHABLE
 *   4. 之前因等待地址解析而排队的包现在可以发送了
 */
static int arp_process(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	struct net_device *dev = skb->dev;
	struct in_device *in_dev = __in_dev_get_rcu(dev);
	struct arphdr *arp;
	unsigned char *arp_ptr;
	struct rtable *rt;
	unsigned char *sha;            // sender hardware address（对方 MAC）
	unsigned char *tha = NULL;     // target hardware address
	__be32 sip, tip;               // sender IP, target IP
	u16 dev_type = dev->type;
	int addr_type;
	struct neighbour *n;
	struct dst_entry *reply_dst = NULL;
	bool is_garp = false;

	if (!in_dev)
		goto out_free_skb;

	arp = arp_hdr(skb);

	/*
	 * 验证 ARP 头部：硬件类型和协议类型必须匹配设备
	 */
	switch (dev_type) {
	default:
		if (arp->ar_pro != htons(ETH_P_IP) ||
		    htons(dev_type) != arp->ar_hrd)
			goto out_free_skb;
		break;
	case ARPHRD_ETHER:
	case ARPHRD_FDDI:
	case ARPHRD_IEEE802:
		// 以太网类设备接受 hw_type = 1 (Ethernet) 或 6 (IEEE 802.2)
		if ((arp->ar_hrd != htons(ARPHRD_ETHER) &&
		     arp->ar_hrd != htons(ARPHRD_IEEE802)) ||
		    arp->ar_pro != htons(ETH_P_IP))
			goto out_free_skb;
		break;
	}

	// 只处理 REQUEST 和 REPLY
	if (arp->ar_op != htons(ARPOP_REPLY) &&
	    arp->ar_op != htons(ARPOP_REQUEST))
		goto out_free_skb;

	/*
	 * 提取 ARP 载荷字段
	 */
	arp_ptr = (unsigned char *)(arp + 1);
	sha	= arp_ptr;                    // sender MAC
	arp_ptr += dev->addr_len;
	memcpy(&sip, arp_ptr, 4);             // sender IP
	arp_ptr += 4;
	tha = arp_ptr;                         // target MAC
	arp_ptr += dev->addr_len;
	memcpy(&tip, arp_ptr, 4);             // target IP

	// 过滤非法地址：组播、环回
	if (ipv4_is_multicast(tip) ||
	    (!IN_DEV_ROUTE_LOCALNET(in_dev) && ipv4_is_loopback(tip)))
		goto out_free_skb;

	// 丢弃免费 ARP（如果配置了 DROP_GRATUITOUS_ARP）
	if (sip == tip && IN_DEV_ORCONF(in_dev, DROP_GRATUITOUS_ARP))
		goto out_free_skb;

	/*
	 * ====== 处理 ARP REQUEST ======
	 *
	 * 核心逻辑：
	 *   如果别人问的 IP 是我的 → 回复我的 MAC
	 *   如果我是代理 → 代为回复
	 *   无论哪种情况 → 都记住对方的 IP→MAC（减少后续查询）
	 */

	// DAD 特殊情况：sender IP = 0 的地址冲突检测
	if (sip == 0) {
		if (arp->ar_op == htons(ARPOP_REQUEST) &&
		    inet_addr_type_dev_table(net, dev, tip) == RTN_LOCAL &&
		    !arp_ignore(in_dev, sip, tip))
			arp_send_dst(ARPOP_REPLY, ETH_P_ARP, sip, dev, tip,
				     sha, dev->dev_addr, sha, reply_dst);
		goto out_consume_skb;
	}

	if (arp->ar_op == htons(ARPOP_REQUEST) &&
	    ip_route_input_noref(skb, tip, sip, 0, dev) == 0) {

		rt = skb_rtable(skb);
		addr_type = rt->rt_type;

		if (addr_type == RTN_LOCAL) {
			// ★ target IP 是本机地址 → 回复 ★
			int dont_send;

			dont_send = arp_ignore(in_dev, sip, tip);
			if (!dont_send && IN_DEV_ARPFILTER(in_dev))
				dont_send = arp_filter(sip, tip, dev);
			if (!dont_send) {
				// 记住对方（sender）的 IP→MAC 映射
				n = neigh_event_ns(&arp_tbl, sha, &sip, dev);
				if (n) {
					// 发送 ARP REPLY：告诉对方我的 MAC
					arp_send_dst(ARPOP_REPLY, ETH_P_ARP,
						     sip, dev, tip, sha,
						     dev->dev_addr, sha,
						     reply_dst);
					neigh_release(n);
				}
			}
			goto out_consume_skb;
		} else if (IN_DEV_FORWARD(in_dev)) {
			// 代理 ARP：本机可路由到 target，代为回复
			if (addr_type == RTN_UNICAST &&
			    (arp_fwd_proxy(in_dev, dev, rt) ||
			     arp_fwd_pvlan(in_dev, dev, rt, sip, tip) ||
			     (rt->dst.dev != dev &&
			      pneigh_lookup(&arp_tbl, net, &tip, dev)))) {
				n = neigh_event_ns(&arp_tbl, sha, &sip, dev);
				if (n)
					neigh_release(n);

				if (NEIGH_CB(skb)->flags & LOCALLY_ENQUEUED ||
				    skb->pkt_type == PACKET_HOST ||
				    NEIGH_VAR(in_dev->arp_parms, PROXY_DELAY) == 0) {
					arp_send_dst(ARPOP_REPLY, ETH_P_ARP,
						     sip, dev, tip, sha,
						     dev->dev_addr, sha,
						     reply_dst);
				} else {
					// 延迟回复（防止多代理冲突）
					pneigh_enqueue(&arp_tbl,
						       in_dev->arp_parms, skb);
					goto out_free_dst;
				}
				goto out_consume_skb;
			}
		}
	}

	/*
	 * ====== 更新邻居缓存（处理 ARP REPLY 和学习） ======
	 *
	 * 到达这里的情况：
	 *   - ARP REPLY（对方回复了我们的请求）
	 *   - ARP REQUEST 但 target 不是本机（可以学习 sender 信息）
	 */

	n = __neigh_lookup(&arp_tbl, &sip, dev, 0);  // 查找 sender 的邻居表项

	addr_type = -1;
	if (n || arp_accept(in_dev, sip)) {
		is_garp = arp_is_garp(net, dev, &addr_type, arp->ar_op,
				      sip, tip, sha, tha);
	}

	if (arp_accept(in_dev, sip)) {
		// 是否接受未请求的 ARP（免费 ARP 等）
		if (!n &&
		    (is_garp ||
		     (arp->ar_op == htons(ARPOP_REPLY) &&
		      (addr_type == RTN_UNICAST ||
		       (addr_type < 0 &&
			inet_addr_type_dev_table(net, dev, sip) ==
				RTN_UNICAST)))))
			n = __neigh_lookup(&arp_tbl, &sip, dev, 1);  // 创建新表项
	}

	if (n) {
		int state = NUD_REACHABLE;     // 默认标记为可达
		int override;

		// 防止 ARP 抖动：短时间内多次回复只采用第一个
		override = time_after(jiffies,
				      n->updated +
				      NEIGH_VAR(n->parms, LOCKTIME)) ||
			   is_garp;

		// 广播包和请求包不能确认可达性（只有单播回复才能）
		if (arp->ar_op != htons(ARPOP_REPLY) ||
		    skb->pkt_type != PACKET_HOST)
			state = NUD_STALE;

		// ★ 核心：更新邻居表项的 MAC 地址和状态 ★
		// 这会触发排队包的发送（如果状态从 INCOMPLETE → REACHABLE）
		neigh_update(n, sha, state,
			     override ? NEIGH_UPDATE_F_OVERRIDE : 0, 0);
		neigh_release(n);
	}

out_consume_skb:
	consume_skb(skb);

out_free_dst:
	dst_release(reply_dst);
	return NET_RX_SUCCESS;

out_free_skb:
	kfree_skb(skb);
	return NET_RX_DROP;
}

// ... 省略 parp_redo(), arp_is_multicast() ...

// ======================== ARP 收包入口 ========================

/**
 * arp_rcv - ARP 协议的收包入口
 * @skb:      收到的 ARP 包
 * @dev:      收包设备
 * @pt:       packet_type 结构（注册时指定 ETH_P_ARP）
 * @orig_dev: 原始设备（VLAN 等场景下可能不同）
 *
 * 由网络协议分发层调用（netif_receive_skb → deliver_skb → arp_rcv）。
 * 注册方式：arp_packet_type = { .type = htons(ETH_P_ARP), .func = arp_rcv }
 *
 * 职责：
 * 1. 基本过滤（设备禁用 ARP、非本机包）
 * 2. 验证 ARP 头长度和格式
 * 3. 通过 NF_HOOK 进入 netfilter ARP 链
 * 4. 最终调用 arp_process() 处理
 */
static int arp_rcv(struct sk_buff *skb, struct net_device *dev,
		   struct packet_type *pt, struct net_device *orig_dev)
{
	enum skb_drop_reason drop_reason;
	const struct arphdr *arp;

	// 快速过滤：禁用 ARP 的设备、发给其他主机的包、环回包
	if (dev->flags & IFF_NOARP ||
	    skb->pkt_type == PACKET_OTHERHOST ||
	    skb->pkt_type == PACKET_LOOPBACK)
		goto consumeskb;

	// 确保 skb 不被共享（可能需要修改）
	skb = skb_share_check(skb, GFP_ATOMIC);
	if (!skb)
		goto out_of_mem;

	// 确保 skb 线性区域包含完整 ARP 头 + 地址字段
	// ARP 头 (8B) + 2 * MAC地址 + 2 * IP地址 = 8 + 2*6 + 2*4 = 28B (以太网)
	drop_reason = pskb_may_pull_reason(skb, arp_hdr_len(dev));
	if (drop_reason != SKB_NOT_DROPPED_YET)
		goto freeskb;

	arp = arp_hdr(skb);
	// 验证：硬件地址长度必须匹配设备，协议地址长度必须为 4 (IPv4)
	if (arp->ar_hln != dev->addr_len || arp->ar_pln != 4) {
		drop_reason = SKB_DROP_REASON_NOT_SPECIFIED;
		goto freeskb;
	}

	memset(NEIGH_CB(skb), 0, sizeof(struct neighbour_cb));

	// 经过 netfilter NF_ARP_IN 链后调用 arp_process()
	return NF_HOOK(NFPROTO_ARP, NF_ARP_IN,
		       dev_net(dev), NULL, skb, dev, NULL,
		       arp_process);

consumeskb:
	consume_skb(skb);
	return NET_RX_SUCCESS;
freeskb:
	kfree_skb_reason(skb, drop_reason);
out_of_mem:
	return NET_RX_DROP;
}

// ... 省略 arp_ioctl(), /proc/net/arp seq_file 实现等 ...

// ======================== ARP 子系统初始化 ========================

// 协议类型注册：告诉网络栈 ETH_P_ARP 类型的包交给 arp_rcv 处理
static struct packet_type arp_packet_type __read_mostly = {
	.type =	cpu_to_be16(ETH_P_ARP),
	.func =	arp_rcv,       // ← 收包回调
};

// ARP 子系统初始化（内核启动时调用）
void __init arp_init(void)
{
	neigh_table_init(NEIGH_ARP_TABLE, &arp_tbl);  // 注册 ARP 邻居表
	dev_add_pack(&arp_packet_type);               // 注册协议处理函数
	// 注册 /proc/net/arp 和 netdev 事件通知等
}
