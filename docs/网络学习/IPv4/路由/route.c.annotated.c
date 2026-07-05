// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   linux/net/ipv4/route.c
 *
 *   ROUTE - IP 路由器的实现
 *   这是 IPv4 路由子系统的核心文件，负责：
 *   - 收包路由查找 (ip_route_input_noref)
 *   - 发包路由查找 (ip_route_output_key_hash)
 *   - 路由缓存管理 (rtable / dst_entry)
 *   - 路由表初始化
 *
 *   Authors: Ross Biro, Fred N. van Kempen, Alan Cox, Linus Torvalds,
 *            Alexey Kuznetsov (重写为基于 trie 的路由)
 */

#define pr_fmt(fmt) "IPv4: " fmt       // 日志前缀，所有 pr_xxx 输出自动加 "IPv4: "

#include <linux/module.h>              // 模块支持
#include <linux/bitops.h>              // 位操作
#include <linux/kernel.h>              // 内核基础设施
#include <linux/mm.h>                  // 内存管理
#include <linux/memblock.h>            // 早期内存分配
#include <linux/socket.h>              // socket 定义
#include <linux/errno.h>               // 错误码
#include <linux/in.h>                  // Internet 地址定义
#include <linux/inet.h>                // Internet 工具函数
#include <linux/netdevice.h>           // 网络设备
#include <linux/proc_fs.h>             // /proc 文件系统
#include <linux/init.h>                // __init 宏
#include <linux/skbuff.h>              // sk_buff 结构
#include <linux/inetdevice.h>          // in_device 结构 (IPv4 设备配置)
#include <linux/igmp.h>                // IGMP 多播
#include <linux/pkt_sched.h>           // 包调度
#include <linux/mroute.h>              // 多播路由
#include <linux/netfilter_ipv4.h>      // IPv4 netfilter
#include <linux/random.h>              // 随机数
#include <linux/rcupdate.h>            // RCU 同步机制
#include <linux/slab.h>                // SLAB 内存分配器
#include <linux/jhash.h>               // Jenkins hash
#include <net/dst.h>                   // dst_entry 目标缓存
#include <net/dst_metadata.h>          // 目标元数据 (隧道等)
#include <net/flow.h>                  // 流信息 (flowi4)
#include <net/inet_dscp.h>             // DSCP 定义
#include <net/net_namespace.h>         // 网络命名空间
#include <net/ip.h>                    // IP 协议核心
#include <net/route.h>                 // 路由定义 (rtable)
#include <net/inetpeer.h>              // Internet 对端信息
#include <net/sock.h>                  // socket 通用
#include <net/ip_fib.h>                // FIB (转发信息库)
#include <net/nexthop.h>               // 下一跳对象
#include <net/tcp.h>                   // TCP (用于 MSS 等)
#include <net/icmp.h>                  // ICMP
#include <net/xfrm.h>                  // IPsec 变换
#include <net/lwtunnel.h>              // 轻量级隧道
#include <net/netevent.h>              // 网络事件通知
#include <net/rtnetlink.h>             // Routing Netlink
#include <net/secure_seq.h>            // 安全序列号
#include <net/ip_tunnels.h>            // IP 隧道

#include "fib_lookup.h"                // FIB 内部定义 (fib_alias 等)

// ======================== 全局参数与 dst_ops ========================

#define RT_GC_TIMEOUT (300*HZ)            // 路由缓存 GC 超时: 300秒
#define DEFAULT_MIN_PMTU (512 + 20 + 20)  // 最小路径 MTU = 552 字节
#define DEFAULT_MTU_EXPIRES (10 * 60 * HZ) // MTU 缓存过期: 10分钟
#define DEFAULT_MIN_ADVMSS 256             // 最小通告 MSS

static int ip_rt_max_size;                // 路由条目上限
static int ip_rt_redirect_number __read_mostly = 9;       // redirect 消息上限
static int ip_rt_redirect_load __read_mostly = HZ / 50;   // redirect 发送速率限制
static int ip_rt_redirect_silence __read_mostly = ((HZ / 50) << (9 + 1)); // 静默期

/*
 * ipv4_dst_ops: IPv4 目标缓存操作函数表
 * 提供 dst_entry 的生命周期管理和路由特定操作
 */
static struct dst_ops ipv4_dst_ops = {
    .family =           AF_INET,
    .check =            ipv4_dst_check,       // 检查缓存是否仍有效
    .default_advmss =   ipv4_default_advmss,  // 计算默认通告 MSS
    .mtu =              ipv4_mtu,             // 获取路径 MTU
    .cow_metrics =      ipv4_cow_metrics,     // 写时复制指标 (已废弃)
    .destroy =          ipv4_dst_destroy,     // 释放 dst_entry
    .negative_advice =  ipv4_negative_advice, // 负面建议 (连接失败)
    .link_failure =     ipv4_link_failure,    // 链路失败处理
    .update_pmtu =      ip_rt_update_pmtu,    // 更新路径 MTU
    .redirect =         ip_do_redirect,       // 处理 ICMP redirect
    .local_out =        __ip_local_out,       // 本地输出 (经过 LOCAL_OUT hook)
    .neigh_lookup =     ipv4_neigh_lookup,    // 邻居查找 (ARP)
    .confirm_neigh =    ipv4_confirm_neigh,   // 确认邻居可达
};

// ======================== 收包路由查找入口 ========================

/*
 * ip_route_input_noref - 收包路由查找主入口
 *
 * 在 ip_rcv_finish() 中调用，为收到的 IP 包找到正确的路由。
 * 结果以 noref 方式设置在 skb->_skb_refdst 上（不增加引用计数，
 * 依赖 RCU 保护）。
 *
 * @skb:  收到的数据包
 * @daddr: 目标 IP 地址 (来自 IP 头)
 * @saddr: 源 IP 地址 (来自 IP 头)
 * @dscp:  DSCP 值 (来自 IP 头 TOS 字段)
 * @dev:   收包的网络设备
 *
 * 返回: SKB_NOT_DROPPED_YET 表示成功，其他值为丢包原因
 */
enum skb_drop_reason ip_route_input_noref(struct sk_buff *skb, __be32 daddr,
					  __be32 saddr, dscp_t dscp,
					  struct net_device *dev)
{
	enum skb_drop_reason reason;
	struct fib_result res;

	rcu_read_lock();                           // 进入 RCU 读临界区 (保护路由表)
	reason = ip_route_input_rcu(skb, daddr, saddr, dscp, dev, &res);
	rcu_read_unlock();                         // 离开 RCU 读临界区

	return reason;
}
EXPORT_SYMBOL(ip_route_input_noref);

// ======================== 收包路由 RCU 路径 ========================

/*
 * ip_route_input_rcu - RCU 保护下的收包路由查找
 *
 * 区分多播和单播两条路径：
 * - 多播地址 -> ip_route_input_mc()
 * - 单播地址 -> ip_route_input_slow()
 *
 * 必须在 rcu_read_lock() 内调用
 */
static enum skb_drop_reason
ip_route_input_rcu(struct sk_buff *skb, __be32 daddr, __be32 saddr,
		   dscp_t dscp, struct net_device *dev,
		   struct fib_result *res)
{
	/* 多播识别：
	 * 过去在路由缓存中处理，现在移到这里。
	 * 原因是很多网卡的硬件多播过滤有问题/缺失，
	 * 导致主机收到大量无用的多播包产生无用的路由缓存条目。
	 * 现在改用软件过滤，只要哈希组织合理就不会比路由缓存慢。
	 */
	if (ipv4_is_multicast(daddr)) {            // ★ 目标是多播地址 ★
		enum skb_drop_reason reason = SKB_DROP_REASON_NOT_SPECIFIED;
		struct in_device *in_dev = __in_dev_get_rcu(dev);
		int our = 0;

		if (!in_dev)
			return reason;

		// 检查本机是否加入了该多播组
		our = ip_check_mc_rcu(in_dev, daddr, saddr,
				      ip_hdr(skb)->protocol);

		/* 检查 L3 master 设备 (如 VRF) */
		if (!our && netif_is_l3_slave(dev)) {
			struct in_device *l3_in_dev;

			l3_in_dev = __in_dev_get_rcu(skb->dev);
			if (l3_in_dev)
				our = ip_check_mc_rcu(l3_in_dev, daddr, saddr,
						      ip_hdr(skb)->protocol);
		}

		if (our
#ifdef CONFIG_IP_MROUTE
			||
		    (!ipv4_is_local_multicast(daddr) &&
		     IN_DEV_MFORWARD(in_dev))         // 多播路由转发已启用
#endif
		   ) {
			reason = ip_route_input_mc(skb, daddr, saddr, dscp,
						   dev, our);
		}
		return reason;
	}

	// ★ 单播路径：进入慢路径处理 ★
	return ip_route_input_slow(skb, daddr, saddr, dscp, dev, res);
}

// ======================== 收包路由慢路径 ========================

/*
 * ip_route_input_slow - 收包路由查找慢路径
 *
 * 这是收包路由的核心决策函数。完成以下工作：
 * 1. 火星地址检测 (源/目标地址合法性)
 * 2. FIB 查找
 * 3. 根据查找结果分派到不同处理路径
 * 4. 创建 rtable 并关联到 skb
 *
 * 注意：丢弃所有本地源地址的包，因为正确的环回包
 * 必须在输出时就已经设置了正确的目标路由。
 * 这解决了两个问题：
 * 1. 非单工设备的正确处理
 * 2. 100% 过滤 IP 欺骗
 *
 * 必须在 rcu_read_lock() 内调用
 */
static enum skb_drop_reason
ip_route_input_slow(struct sk_buff *skb, __be32 daddr, __be32 saddr,
		    dscp_t dscp, struct net_device *dev,
		    struct fib_result *res)
{
	enum skb_drop_reason reason = SKB_DROP_REASON_NOT_SPECIFIED;
	struct in_device *in_dev = __in_dev_get_rcu(dev);  // 获取设备的 IPv4 配置
	struct flow_keys *flkeys = NULL, _flkeys;
	struct net    *net = dev_net(dev);                  // 获取网络命名空间
	struct ip_tunnel_info *tun_info;
	int		err = -EINVAL;
	unsigned int	flags = 0;
	u32		itag = 0;
	struct rtable	*rth;
	struct flowi4	fl4;
	bool do_cache = true;

	/* 设备上的 IP 已禁用 */
	if (!in_dev)
		goto out;

	// ===== 第一阶段: 火星地址检测 =====
	// 检测那些 fib_lookup 无法检测到的异常地址

	tun_info = skb_tunnel_info(skb);
	if (tun_info && !(tun_info->mode & IP_TUNNEL_INFO_TX))
		fl4.flowi4_tun_key.tun_id = tun_info->key.tun_id;  // 隧道 ID
	else
		fl4.flowi4_tun_key.tun_id = 0;
	skb_dst_drop(skb);                      // 释放旧的 dst (如果有)

	if (ipv4_is_multicast(saddr) || ipv4_is_lbcast(saddr)) {
		reason = SKB_DROP_REASON_IP_INVALID_SOURCE;     // 源地址是多播/广播: 非法
		goto martian_source;
	}

	res->fi = NULL;
	res->table = NULL;
	if (ipv4_is_lbcast(daddr) || (saddr == 0 && daddr == 0))
		goto brd_input;                 // 目标是受限广播 或 0.0.0.0->0.0.0.0: DHCP

	/* 零网段源地址只允许用于受限广播 */
	if (ipv4_is_zeronet(saddr)) {
		reason = SKB_DROP_REASON_IP_INVALID_SOURCE;
		goto martian_source;
	}

	if (ipv4_is_zeronet(daddr)) {
		reason = SKB_DROP_REASON_IP_INVALID_DEST;
		goto martian_destination;
	}

	/* 环回地址出现在非 lo 设备上需要检查 route_localnet */
	if (ipv4_is_loopback(daddr)) {
		if (!IN_DEV_NET_ROUTE_LOCALNET(in_dev, net)) {
			reason = SKB_DROP_REASON_IP_LOCALNET;
			goto martian_destination;
		}
	} else if (ipv4_is_loopback(saddr)) {
		if (!IN_DEV_NET_ROUTE_LOCALNET(in_dev, net)) {
			reason = SKB_DROP_REASON_IP_LOCALNET;
			goto martian_source;
		}
	}

	// ===== 第二阶段: 构建流信息并查找 FIB =====

	fl4.flowi4_l3mdev = 0;
	fl4.flowi4_oif = 0;
	fl4.flowi4_iif = dev->ifindex;          // 入接口
	fl4.flowi4_mark = skb->mark;            // fwmark (策略路由用)
	fl4.flowi4_dscp = dscp;                 // DSCP/TOS
	fl4.flowi4_scope = RT_SCOPE_UNIVERSE;   // 最大作用域
	fl4.flowi4_flags = 0;
	fl4.daddr = daddr;                      // 目标地址
	fl4.saddr = saddr;                      // 源地址
	fl4.flowi4_uid = sock_net_uid(net, NULL);
	fl4.flowi4_multipath_hash = 0;

	// 策略路由可能需要 L4 信息 (端口等) 进行匹配
	if (fib4_rules_early_flow_dissect(net, skb, &fl4, &_flkeys)) {
		flkeys = &_flkeys;
	} else {
		fl4.flowi4_proto = 0;
		fl4.fl4_sport = 0;
		fl4.fl4_dport = 0;
	}

	// ★ 核心: FIB 查找 ★
	// 通过策略路由规则 -> LC-Trie 查找，填充 res
	err = fib_lookup(net, &fl4, res, 0);
	if (err != 0) {
		if (!IN_DEV_FORWARD(in_dev))       // 转发未启用
			err = -EHOSTUNREACH;
		goto no_route;
	}

	// ===== 第三阶段: 根据查找结果分派 =====

	if (res->type == RTN_BROADCAST) {       // ★ 广播路由 ★
		if (IN_DEV_BFORWARD(in_dev))
			goto make_route;            // 广播转发已启用: 创建转发路由
		if (IPV4_DEVCONF_ALL_RO(net, BC_FORWARDING))
			do_cache = false;
		goto brd_input;                     // 作为广播本地接收
	}

	err = -EINVAL;
	if (res->type == RTN_LOCAL) {           // ★ 本地路由 (目标是本机地址) ★
		reason = fib_validate_source_reason(skb, saddr, daddr, dscp,
						    0, dev, in_dev, &itag);
		if (reason)
			goto martian_source;        // 反向路径验证失败
		goto local_input;                   // 走本地接收路径
	}

	if (!IN_DEV_FORWARD(in_dev)) {          // 转发未启用
		err = -EHOSTUNREACH;
		goto no_route;
	}
	if (res->type != RTN_UNICAST) {         // 非单播 (如 RTN_UNREACHABLE)
		reason = SKB_DROP_REASON_IP_INVALID_DEST;
		goto martian_destination;
	}

make_route:
	// ★ 创建转发路由条目 ★
	reason = ip_mkroute_input(skb, res, in_dev, daddr, saddr, dscp,
				  flkeys);

out:
	return reason;

// ===== 广播本地接收 =====
brd_input:
	if (skb->protocol != htons(ETH_P_IP)) {
		reason = SKB_DROP_REASON_INVALID_PROTO;
		goto out;
	}

	if (!ipv4_is_zeronet(saddr)) {
		reason = fib_validate_source_reason(skb, saddr, 0, dscp, 0,
						    dev, in_dev, &itag);
		if (reason)
			goto martian_source;
	}
	flags |= RTCF_BROADCAST;
	res->type = RTN_BROADCAST;
	RT_CACHE_STAT_INC(in_brd);             // 统计: 广播输入

// ===== 本地接收公共路径 =====
local_input:
	if (IN_DEV_ORCONF(in_dev, NOPOLICY))
		IPCB(skb)->flags |= IPSKB_NOPOLICY;  // 跳过 IPsec 策略检查

	do_cache &= res->fi && !itag;
	if (do_cache) {
		struct fib_nh_common *nhc = FIB_RES_NHC(*res);

		// 尝试复用缓存的输入路由
		rth = rcu_dereference(nhc->nhc_rth_input);
		if (rt_cache_valid(rth)) {
			skb_dst_set_noref(skb, &rth->dst);   // ★ 缓存命中! ★
			reason = SKB_NOT_DROPPED_YET;
			goto out;
		}
	}

	// 缓存未命中，分配新的 rtable
	rth = rt_dst_alloc(ip_rt_get_dev(net, res),
			   flags | RTCF_LOCAL, res->type, false);
	if (!rth)
		goto e_nobufs;

	rth->dst.output = ip_rt_bug;              // 本地输入路由不应有输出
#ifdef CONFIG_IP_ROUTE_CLASSID
	rth->dst.tclassid = itag;
#endif
	rth->rt_is_input = 1;                     // 标记为输入路由

	RT_CACHE_STAT_INC(in_slow_tot);           // 统计: 慢路径总数
	if (res->type == RTN_UNREACHABLE) {
		rth->dst.input = ip_error;            // 不可达: 回复 ICMP 错误
		rth->dst.error = -err;
		rth->rt_flags &= ~RTCF_LOCAL;
	}

	if (do_cache) {
		struct fib_nh_common *nhc = FIB_RES_NHC(*res);

		rth->dst.lwtstate = lwtstate_get(nhc->nhc_lwtstate);
		if (lwtunnel_input_redirect(rth->dst.lwtstate)) {
			WARN_ON(rth->dst.input == lwtunnel_input);
			rth->dst.lwtstate->orig_input = rth->dst.input;
			rth->dst.input = lwtunnel_input;  // 轻量级隧道重定向
		}

		if (unlikely(!rt_cache_route(nhc, rth)))
			rt_add_uncached_list(rth);        // 缓存失败，加入未缓存列表
	}
	skb_dst_set(skb, &rth->dst);              // ★ 设置 skb 的目标路由 ★
	reason = SKB_NOT_DROPPED_YET;
	goto out;

no_route:
	RT_CACHE_STAT_INC(in_no_route);           // 统计: 无路由
	res->type = RTN_UNREACHABLE;
	res->fi = NULL;
	res->table = NULL;
	goto local_input;                          // 走本地接收来生成 ICMP 不可达

martian_destination:
	RT_CACHE_STAT_INC(in_martian_dst);        // 统计: 火星目标地址
#ifdef CONFIG_IP_ROUTE_VERBOSE
	if (IN_DEV_LOG_MARTIANS(in_dev))
		net_warn_ratelimited("martian destination (src=%pI4, dst=%pI4, dev=%s)\n",
				     &saddr, &daddr, dev->name);
#endif
	goto out;

e_nobufs:
	reason = SKB_DROP_REASON_NOMEM;
	goto out;

martian_source:
	ip_handle_martian_source(dev, in_dev, skb, daddr, saddr);
	goto out;
}

// ======================== 创建收包转发路由条目 ========================

/*
 * __mkroute_input - 为需要转发的包创建路由条目
 *
 * 当 FIB 查找结果为 RTN_UNICAST 且需要转发时调用。
 * 主要工作:
 * 1. 反向路径验证 (fib_validate_source)
 * 2. 判断是否需要 ICMP redirect
 * 3. 查找或创建缓存的 rtable
 * 4. 设置 dst.input = ip_forward
 *
 * @skb:    收到的数据包
 * @res:    FIB 查找结果
 * @in_dev: 入接口的 in_device
 * @daddr:  目标地址
 * @saddr:  源地址
 * @dscp:   DSCP 值
 */
__mkroute_input(struct sk_buff *skb, const struct fib_result *res,
		struct in_device *in_dev, __be32 daddr,
		__be32 saddr, dscp_t dscp)
{
	enum skb_drop_reason reason = SKB_DROP_REASON_NOT_SPECIFIED;
	struct fib_nh_common *nhc = FIB_RES_NHC(*res);     // 获取选中的下一跳
	struct net_device *dev = nhc->nhc_dev;              // 出接口设备
	struct fib_nh_exception *fnhe;
	struct rtable *rth;
	int err;
	struct in_device *out_dev;
	bool do_cache;
	u32 itag = 0;

	/* 获取出接口的 IPv4 配置 */
	out_dev = __in_dev_get_rcu(dev);
	if (!out_dev) {
		net_crit_ratelimited("Bug in ip_route_input_slow(). Please report.\n");
		return reason;
	}

	// ★ 反向路径验证 (rp_filter) ★
	// 验证源地址是否可以从入接口到达
	err = fib_validate_source(skb, saddr, daddr, dscp, FIB_RES_OIF(*res),
				  in_dev->dev, in_dev, &itag);
	if (err < 0) {
		reason = -err;
		ip_handle_martian_source(in_dev->dev, in_dev, skb, daddr,
					 saddr);
		goto cleanup;
	}

	do_cache = res->fi && !itag;

	// 判断是否需要发送 ICMP redirect:
	// 当入接口和出接口相同，且源地址在同一子网时
	if (out_dev == in_dev && err && IN_DEV_TX_REDIRECTS(out_dev) &&
	    skb->protocol == htons(ETH_P_IP)) {
		__be32 gw;

		gw = nhc->nhc_gw_family == AF_INET ? nhc->nhc_gw.ipv4 : 0;
		if (IN_DEV_SHARED_MEDIA(out_dev) ||
		    inet_addr_onlink(out_dev, saddr, gw))
			IPCB(skb)->flags |= IPSKB_DOREDIRECT;  // 标记需要 redirect
	}

	if (skb->protocol != htons(ETH_P_IP)) {
		/* 非 IP 协议 (如 ARP)，检查代理 ARP 规则 */
		if (out_dev == in_dev &&
		    IN_DEV_PROXY_ARP_PVLAN(in_dev) == 0) {
			reason = SKB_DROP_REASON_ARP_PVLAN_DISABLE;
			goto cleanup;
		}
	}

	if (IN_DEV_ORCONF(in_dev, NOPOLICY))
		IPCB(skb)->flags |= IPSKB_NOPOLICY;  // 跳过 xfrm 策略

	// 查找异常条目 (PMTU/redirect 缓存)
	fnhe = find_exception(nhc, daddr);

	// 尝试使用缓存
	if (do_cache) {
		if (fnhe)
			rth = rcu_dereference(fnhe->fnhe_rth_input);
		else
			rth = rcu_dereference(nhc->nhc_rth_input);
		if (rt_cache_valid(rth)) {
			skb_dst_set_noref(skb, &rth->dst);  // ★ 缓存命中! ★
			goto out;
		}
	}

	// 缓存未命中: 分配新的 rtable
	rth = rt_dst_alloc(out_dev->dev, 0, res->type,
			   IN_DEV_ORCONF(out_dev, NOXFRM));
	if (!rth) {
		reason = SKB_DROP_REASON_NOMEM;
		goto cleanup;
	}

	rth->rt_is_input = 1;                    // 标记为输入路由
	RT_CACHE_STAT_INC(in_slow_tot);          // 统计: 慢路径

	rth->dst.input = ip_forward;             // ★ 设置输入处理函数为 ip_forward ★

	// 设置下一跳信息 (网关地址、出接口等)
	rt_set_nexthop(rth, daddr, res, fnhe, res->fi, res->type, itag,
		       do_cache);
	lwtunnel_set_redirect(&rth->dst);        // 轻量级隧道 redirect 设置
	skb_dst_set(skb, &rth->dst);             // ★ 关联路由到 skb ★
out:
	reason = SKB_NOT_DROPPED_YET;
cleanup:
	return reason;
}

// ======================== ECMP 多路径输入处理 ========================

/*
 * ip_mkroute_input - 创建输入路由 (带 ECMP 支持)
 *
 * 在调用 __mkroute_input 之前，如果路由有多个下一跳，
 * 先通过哈希选择一个路径。
 */
ip_mkroute_input(struct sk_buff *skb, struct fib_result *res,
		 struct in_device *in_dev, __be32 daddr,
		 __be32 saddr, dscp_t dscp, struct flow_keys *hkeys)
{
#ifdef CONFIG_IP_ROUTE_MULTIPATH
	if (res->fi && fib_info_num_path(res->fi) > 1) {
		// 多路径: 计算哈希选择下一跳
		int h = fib_multipath_hash(res->fi->fib_net, NULL, skb, hkeys);

		fib_select_multipath(res, h, NULL);   // ★ 根据哈希选择下一跳 ★
		IPCB(skb)->flags |= IPSKB_MULTIPATH;
	}
#endif

	/* 创建路由缓存条目 */
	return __mkroute_input(skb, res, in_dev, daddr, saddr, dscp);
}

// ======================== 发包路由查找入口 ========================

/*
 * ip_route_output_key_hash - 发包路由查找主入口
 *
 * 这是发包路径的核心路由查找函数。传输层 (TCP/UDP) 在发包时
 * 通过 ip_route_output_flow -> __ip_route_output_key 调用到这里。
 *
 * @net: 网络命名空间
 * @fl4: 流信息 (包含源/目标地址、协议、端口等)
 * @skb: 相关的 skb (可为 NULL)
 *
 * 返回: rtable 指针 (成功) 或 ERR_PTR (失败)
 */
struct rtable *ip_route_output_key_hash(struct net *net, struct flowi4 *fl4,
					const struct sk_buff *skb)
{
	struct fib_result res = {
		.type		= RTN_UNSPEC,
		.fi		= NULL,
		.table		= NULL,
		.tclassid	= 0,
	};
	struct rtable *rth;

	fl4->flowi4_iif = LOOPBACK_IFINDEX;       // 发包的入接口总是 loopback

	rcu_read_lock();                           // RCU 读锁保护路由表
	rth = ip_route_output_key_hash_rcu(net, fl4, &res, skb);
	rcu_read_unlock();

	return rth;
}
EXPORT_SYMBOL_GPL(ip_route_output_key_hash);

// ======================== 发包路由查找核心逻辑 ========================

/*
 * ip_route_output_key_hash_rcu - 发包路由查找核心 (RCU 版)
 *
 * 主要路由解析器。处理所有发包方向的路由查找逻辑：
 * 1. 源地址合法性验证
 * 2. 特殊地址处理 (多播、广播、零地址)
 * 3. 指定出接口时的处理
 * 4. FIB 查找
 * 5. 路径选择 (ECMP)
 * 6. 创建输出路由条目
 *
 * 必须在 rcu_read_lock() 内调用
 */
struct rtable *ip_route_output_key_hash_rcu(struct net *net, struct flowi4 *fl4,
					    struct fib_result *res,
					    const struct sk_buff *skb)
{
	struct net_device *dev_out = NULL;
	int orig_oif = fl4->flowi4_oif;           // 保存原始出接口
	unsigned int flags = 0;
	struct rtable *rth;
	int err;

	// ===== 源地址验证 =====
	if (fl4->saddr) {
		if (ipv4_is_multicast(fl4->saddr) ||
		    ipv4_is_lbcast(fl4->saddr)) {
			rth = ERR_PTR(-EINVAL);       // 源地址不能是多播/广播
			goto out;
		}

		rth = ERR_PTR(-ENETUNREACH);

		/* 多播/广播目标且未指定出接口: 找源地址对应的设备 */
		if (fl4->flowi4_oif == 0 &&
		    (ipv4_is_multicast(fl4->daddr) ||
		     ipv4_is_lbcast(fl4->daddr))) {
			dev_out = __ip_dev_find(net, fl4->saddr, false);
			if (!dev_out)
				goto out;

			/* 特殊处理: 允许绑定 loopback 且 TTL=0 的多播应用
			 * (如 vic, vat 等) 正常工作 */
			fl4->flowi4_oif = dev_out->ifindex;
			goto make_route;
		}

		if (!(fl4->flowi4_flags & FLOWI_FLAG_ANYSRC)) {
			/* 验证源地址确实属于本机 */
			if (!__ip_dev_find(net, fl4->saddr, false))
				goto out;
		}
	}

	// ===== 指定出接口时的处理 =====
	if (fl4->flowi4_oif) {
		dev_out = dev_get_by_index_rcu(net, fl4->flowi4_oif);
		rth = ERR_PTR(-ENODEV);
		if (!dev_out)
			goto out;

		/* 检查设备是否 UP 且有 IPv4 配置 */
		if (!(dev_out->flags & IFF_UP) || !__in_dev_get_rcu(dev_out)) {
			rth = ERR_PTR(-ENETUNREACH);
			goto out;
		}
		// 本地多播/广播/IGMP: 选择链路级源地址
		if (ipv4_is_local_multicast(fl4->daddr) ||
		    ipv4_is_lbcast(fl4->daddr) ||
		    fl4->flowi4_proto == IPPROTO_IGMP) {
			if (!fl4->saddr)
				fl4->saddr = inet_select_addr(dev_out, 0,
							      RT_SCOPE_LINK);
			goto make_route;
		}
		// 未指定源地址时自动选择
		if (!fl4->saddr) {
			if (ipv4_is_multicast(fl4->daddr))
				fl4->saddr = inet_select_addr(dev_out, 0,
							      fl4->flowi4_scope);
			else if (!fl4->daddr)
				fl4->saddr = inet_select_addr(dev_out, 0,
							      RT_SCOPE_HOST);
		}
	}

	// ===== 目标地址为 0 的特殊处理 =====
	if (!fl4->daddr) {
		fl4->daddr = fl4->saddr;
		if (!fl4->daddr)
			fl4->daddr = fl4->saddr = htonl(INADDR_LOOPBACK);  // 127.0.0.1
		dev_out = net->loopback_dev;
		fl4->flowi4_oif = LOOPBACK_IFINDEX;
		res->type = RTN_LOCAL;
		flags |= RTCF_LOCAL;
		goto make_route;
	}

	// ===== 核心: FIB 查找 =====
	// ★ 通过策略路由规则 + LC-Trie 查找最长前缀匹配 ★
	err = fib_lookup(net, fl4, res, 0);
	if (err) {
		res->fi = NULL;
		res->table = NULL;
		if (fl4->flowi4_oif &&
		    (ipv4_is_multicast(fl4->daddr) || !fl4->flowi4_l3mdev)) {
			/* 路由表中没找到，但指定了出接口:
			 * 假设目标在直连链路上 (on-link)。
			 * 这允许在没有路由表项的情况下发包到指定接口，
			 * 特别是 MSG_DONTROUTE 的场景。
			 */
			if (fl4->saddr == 0)
				fl4->saddr = inet_select_addr(dev_out, 0,
							      RT_SCOPE_LINK);
			res->type = RTN_UNICAST;
			goto make_route;
		}
		rth = ERR_PTR(err);
		goto out;
	}

	// ===== 根据 FIB 结果处理 =====
	if (res->type == RTN_LOCAL) {
		// 目标是本机地址: 使用 loopback 设备
		if (!fl4->saddr) {
			if (res->fi->fib_prefsrc)
				fl4->saddr = res->fi->fib_prefsrc;   // 首选源
			else
				fl4->saddr = fl4->daddr;             // 源=目标
		}

		/* L3 master 设备 (VRF) 是该域的 loopback */
		dev_out = l3mdev_master_dev_rcu(FIB_RES_DEV(*res)) ? :
			net->loopback_dev;

		/* 确保 orig_oif 指向 FIB 结果设备 */
		orig_oif = FIB_RES_OIF(*res);

		fl4->flowi4_oif = dev_out->ifindex;
		flags |= RTCF_LOCAL;
		goto make_route;
	}

	// ★ ECMP 路径选择 ★
	fib_select_path(net, res, fl4, skb);

	dev_out = FIB_RES_DEV(*res);              // 获取选中路径的出接口

make_route:
	// ★ 创建输出路由条目 ★
	rth = __mkroute_output(res, fl4, orig_oif, dev_out, flags);

out:
	return rth;
}

// ======================== 创建发包路由条目 ========================

/*
 * __mkroute_output - 创建输出方向的路由条目
 *
 * 根据 FIB 查找结果创建 rtable，设置输出处理函数。
 * 处理广播、多播、本地等不同类型的输出路由。
 * 尝试复用 per-CPU 缓存或 fnhe 缓存的路由。
 *
 * @res:      FIB 查找结果
 * @fl4:      流信息
 * @orig_oif: 原始出接口索引
 * @dev_out:  出接口设备
 * @flags:    路由标志
 *
 * 返回: rtable 指针 (成功) 或 ERR_PTR (失败)
 */
static struct rtable *__mkroute_output(const struct fib_result *res,
				       const struct flowi4 *fl4, int orig_oif,
				       struct net_device *dev_out,
				       unsigned int flags)
{
	struct fib_info *fi = res->fi;
	struct fib_nh_exception *fnhe;
	struct in_device *in_dev;
	u16 type = res->type;
	struct rtable *rth;
	bool do_cache;

	in_dev = __in_dev_get_rcu(dev_out);
	if (!in_dev)
		return ERR_PTR(-EINVAL);

	// 安全检查: loopback 源地址不应出现在非 loopback 设备上
	if (likely(!IN_DEV_ROUTE_LOCALNET(in_dev)))
		if (ipv4_is_loopback(fl4->saddr) &&
		    !(dev_out->flags & IFF_LOOPBACK) &&
		    !netif_is_l3_master(dev_out))
			return ERR_PTR(-EINVAL);

	// 确定路由类型
	if (ipv4_is_lbcast(fl4->daddr)) {
		type = RTN_BROADCAST;
		fi = NULL;                            // 广播不走网关
	} else if (ipv4_is_multicast(fl4->daddr)) {
		type = RTN_MULTICAST;
	} else if (ipv4_is_zeronet(fl4->daddr)) {
		return ERR_PTR(-EINVAL);
	}

	if (dev_out->flags & IFF_LOOPBACK)
		flags |= RTCF_LOCAL;

	// 设置路由标志
	do_cache = true;
	if (type == RTN_BROADCAST) {
		flags |= RTCF_BROADCAST | RTCF_LOCAL;
	} else if (type == RTN_MULTICAST) {
		flags |= RTCF_MULTICAST | RTCF_LOCAL;
		if (!ip_check_mc_rcu(in_dev, fl4->daddr, fl4->saddr,
				     fl4->flowi4_proto))
			flags &= ~RTCF_LOCAL;         // 非本地多播组成员
		else
			do_cache = false;             // 多播本地接收不缓存
		if (fi && res->prefixlen < 4)
			fi = NULL;                    // 多播默认路由不走网关
	} else if ((type == RTN_LOCAL) && (orig_oif != 0) &&
		   (orig_oif != dev_out->ifindex)) {
		/* 本地路由指定了不同的出接口: 不缓存
		 * (避免多 IP 场景下的 ipi_ifindex 错误) */
		do_cache = false;
	}

	// ===== 尝试复用缓存 =====
	fnhe = NULL;
	do_cache &= fi != NULL;
	if (fi) {
		struct fib_nh_common *nhc = FIB_RES_NHC(*res);
		struct rtable __rcu **prth;

		fnhe = find_exception(nhc, fl4->daddr);  // 查找 PMTU/redirect 异常
		if (!do_cache)
			goto add;
		if (fnhe) {
			prth = &fnhe->fnhe_rth_output;    // 异常条目的输出缓存
		} else {
			if (unlikely(fl4->flowi4_flags &
				     FLOWI_FLAG_KNOWN_NH &&
				     !(nhc->nhc_gw_family &&
				       nhc->nhc_scope == RT_SCOPE_LINK))) {
				do_cache = false;
				goto add;
			}
			prth = raw_cpu_ptr(nhc->nhc_pcpu_rth_output);  // per-CPU 输出缓存
		}
		rth = rcu_dereference(*prth);
		if (rt_cache_valid(rth) && dst_hold_safe(&rth->dst))
			return rth;                       // ★ 缓存命中! 直接返回 ★
	}

add:
	// ===== 缓存未命中: 分配新的 rtable =====
	rth = rt_dst_alloc(dev_out, flags, type,
			   IN_DEV_ORCONF(in_dev, NOXFRM));
	if (!rth)
		return ERR_PTR(-ENOBUFS);

	rth->rt_iif = orig_oif;                  // 记录原始出接口

	RT_CACHE_STAT_INC(out_slow_tot);          // 统计: 输出慢路径

	// 设置输出处理函数
	if (flags & (RTCF_BROADCAST | RTCF_MULTICAST)) {
		if (flags & RTCF_LOCAL &&
		    !(dev_out->flags & IFF_LOOPBACK)) {
			rth->dst.output = ip_mc_output;   // 多播/广播输出
			RT_CACHE_STAT_INC(out_slow_mc);
		}
#ifdef CONFIG_IP_MROUTE
		if (type == RTN_MULTICAST) {
			if (IN_DEV_MFORWARD(in_dev) &&
			    !ipv4_is_local_multicast(fl4->daddr)) {
				rth->dst.input = ip_mr_input;    // 多播路由输入
				rth->dst.output = ip_mr_output;  // 多播路由输出
			}
		}
#endif
	}

	// ★ 设置下一跳 (网关地址、出接口等) ★
	rt_set_nexthop(rth, fl4->daddr, res, fnhe, fi, type, 0, do_cache);
	lwtunnel_set_redirect(&rth->dst);

	return rth;
}

// ======================== 发包路由 + IPsec ========================

/*
 * ip_route_output_flow - 发包路由查找 (含 IPsec)
 *
 * 在基本路由查找之上叠加 IPsec/xfrm 策略查找。
 * 这是大多数传输层调用的最终入口。
 *
 * 调用链: ip_route_output_flow -> __ip_route_output_key -> ip_route_output_key_hash
 */
struct rtable *ip_route_output_flow(struct net *net, struct flowi4 *flp4,
				    const struct sock *sk)
{
	struct rtable *rt = __ip_route_output_key(net, flp4);  // 基本路由查找

	if (IS_ERR(rt))
		return rt;

	if (flp4->flowi4_proto) {
		flp4->flowi4_oif = rt->dst.dev->ifindex;
		// ★ IPsec 策略查找 ★
		// 可能替换路由为 IPsec 隧道路由
		rt = dst_rtable(xfrm_lookup_route(net, &rt->dst,
						  flowi4_to_flowi(flp4),
						  sk, 0));
	}

	return rt;
}
EXPORT_SYMBOL_GPL(ip_route_output_flow);

// ======================== 路由子系统初始化 ========================

/*
 * ip_rt_init - IPv4 路由子系统初始化
 *
 * 在内核启动早期调用 (通过 ip_init -> ip_rt_init)。
 * 初始化路由子系统的核心数据结构:
 * - IP 标识符哈希表
 * - per-CPU 未缓存路由列表
 * - dst_ops 的 SLAB 缓存
 * - 调用 devinet_init() 和 ip_fib_init() 初始化子组件
 * - 注册 Netlink 消息处理器
 * - 注册 sysctl 和 per-net 子系统
 */
int __init ip_rt_init(void)
{
	void *idents_hash;
	int cpu;

	/* 对于现代主机，这将使用约 2 MB 内存 */
	idents_hash = alloc_large_system_hash("IP idents",
					      sizeof(*ip_idents) + sizeof(*ip_tstamps),
					      0,
					      16, /* 每 64 KB 一个桶 */
					      HASH_ZERO,
					      NULL,
					      &ip_idents_mask,
					      2048,
					      256*1024);

	ip_idents = idents_hash;                  // IP 标识符数组 (用于 IP 头 ID 字段)

	// 随机初始化 IP 标识符 (安全: 防止 ID 预测攻击)
	get_random_bytes(ip_idents, (ip_idents_mask + 1) * sizeof(*ip_idents));

	// IP 时间戳数组紧跟在标识符数组之后
	ip_tstamps = idents_hash + (ip_idents_mask + 1) * sizeof(*ip_idents);

	// 初始化每 CPU 的未缓存路由列表
	for_each_possible_cpu(cpu) {
		struct uncached_list *ul = &per_cpu(rt_uncached_list, cpu);

		INIT_LIST_HEAD(&ul->head);
		spin_lock_init(&ul->lock);
	}

#ifdef CONFIG_IP_ROUTE_CLASSID
	// 路由分类器统计 (per-CPU)
	ip_rt_acct = __alloc_percpu(256 * sizeof(struct ip_rt_acct),
				    __alignof__(struct ip_rt_acct));
	if (!ip_rt_acct)
		panic("IP: failed to allocate ip_rt_acct\n");
#endif

	// ★ 创建 rtable 的 SLAB 缓存 ★
	// 所有路由条目都从这个缓存分配
	ipv4_dst_ops.kmem_cachep = KMEM_CACHE(rtable,
					      SLAB_HWCACHE_ALIGN | SLAB_PANIC);

	ipv4_dst_blackhole_ops.kmem_cachep = ipv4_dst_ops.kmem_cachep;

	// 初始化 dst 条目计数器
	if (dst_entries_init(&ipv4_dst_ops) < 0)
		panic("IP: failed to allocate ipv4_dst_ops counter\n");

	if (dst_entries_init(&ipv4_dst_blackhole_ops) < 0)
		panic("IP: failed to allocate ipv4_dst_blackhole_ops counter\n");

	ipv4_dst_ops.gc_thresh = ~0;              // 禁用 GC 阈值 (不再需要)
	ip_rt_max_size = INT_MAX;                 // 路由缓存无上限

	devinet_init();                            // ★ 初始化 IP 设备地址管理 ★
	ip_fib_init();                             // ★ 初始化 FIB (路由表、Trie) ★

	if (ip_rt_proc_init())
		pr_err("Unable to create route proc files\n");  // /proc/net/route

#ifdef CONFIG_XFRM
	xfrm_init();                              // IPsec 框架初始化
	xfrm4_init();                             // IPv4 IPsec 初始化
#endif

	// 注册 Netlink 路由消息处理器 (RTM_GETROUTE 等)
	rtnl_register_many(ip_rt_rtnl_msg_handlers);

#ifdef CONFIG_SYSCTL
	register_pernet_subsys(&sysctl_route_ops);  // sysctl 路由参数
#endif
	register_pernet_subsys(&ip_rt_ops);         // per-net 路由操作
	register_pernet_subsys(&rt_genid_ops);      // per-net 路由代管理
	register_pernet_subsys(&ipv4_inetpeer_ops); // per-net 对端信息
	return 0;
}
