// SPDX-License-Identifier: GPL-2.0-only
/*
 * linux/net/ipv4/ip_output.c — IPv4 数据包发送路径（精注版）
 *
 * ======================== 发送路径调用链总览 ========================
 *
 * TCP 发送路径：
 *   tcp_transmit_skb()
 *     → __ip_queue_xmit()         // TCP 发送入口：查路由、构建 IP 头
 *       → ip_local_out()          // 本地发出总入口
 *         → __ip_local_out()      // 设置总长度、校验和，过 LOCAL_OUT netfilter
 *           → nf_hook(NF_INET_LOCAL_OUT) → dst_output()
 *             → ip_output()       // 过 POST_ROUTING netfilter
 *               → ip_finish_output()    // BPF egress 检查
 *                 → __ip_finish_output() // 判断是否需要分片/GSO
 *                   → ip_fragment() / ip_do_fragment()  // 分片（如需要）
 *                   → ip_finish_output2()  // 查邻居表，交给链路层
 *                     → neigh_output()     // ARP 解析 + dev_queue_xmit
 *
 * UDP 发送路径：
 *   udp_sendmsg() → ip_make_skb() → ip_send_skb()
 *     → ip_local_out() → ... (同上)
 *
 * ====================================================================
 */

#include <linux/uaccess.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/highmem.h>
#include <linux/slab.h>

#include <linux/socket.h>
#include <linux/sockios.h>
#include <linux/in.h>
#include <linux/inet.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/proc_fs.h>
#include <linux/stat.h>
#include <linux/init.h>

#include <net/flow.h>
#include <net/snmp.h>
#include <net/ip.h>
#include <net/protocol.h>
#include <net/route.h>
#include <net/xfrm.h>
#include <linux/skbuff.h>
#include <net/sock.h>
#include <net/arp.h>
#include <net/icmp.h>
#include <net/checksum.h>
#include <net/gso.h>
#include <net/inetpeer.h>
#include <net/lwtunnel.h>
#include <net/inet_dscp.h>
#include <linux/bpf-cgroup.h>
#include <linux/igmp.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_bridge.h>
#include <linux/netlink.h>
#include <linux/tcp.h>
#include <net/psp.h>

// ... 省略 ip_send_check() 等辅助函数 ...

// ======================== 本地发出核心路径 ========================

/**
 * __ip_local_out - IP 本地发出（底层）
 *
 * 设置 IP 头的总长度和校验和，然后过 NF_INET_LOCAL_OUT 钩子。
 * 如果 netfilter 放行（返回 1），由调用者继续调用 dst_output()。
 *
 * 所有本地产生的 IP 包（TCP/UDP/ICMP 等）都经过这里。
 */
int __ip_local_out(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	struct iphdr *iph = ip_hdr(skb);

	IP_INC_STATS(net, IPSTATS_MIB_OUTREQUESTS);  // 统计：出站请求数 +1

	iph_set_totlen(iph, skb->len);   // 设置 IP 头 total length 字段
	ip_send_check(iph);              // 计算 IP 头校验和

	/* 如果出口设备属于 L3 master（如 VRF），交给其处理 */
	skb = l3mdev_ip_out(sk, skb);
	if (unlikely(!skb))
		return 0;

	skb->protocol = htons(ETH_P_IP);  // 标记协议为 IPv4

	// 过 NF_INET_LOCAL_OUT 链（iptables OUTPUT 链）
	// 如果放行，okfn = dst_output → 最终调用 ip_output()
	return nf_hook(NFPROTO_IPV4, NF_INET_LOCAL_OUT,
		       net, sk, skb, NULL, skb_dst_dev(skb),
		       dst_output);
}

/**
 * ip_local_out - IP 本地发出（上层封装）
 *
 * 调用 __ip_local_out()，如果 netfilter 返回 1（放行且未消费），
 * 则手动调用 dst_output() 继续发送。
 */
int ip_local_out(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	int err;

	err = __ip_local_out(net, sk, skb);
	if (likely(err == 1))
		err = dst_output(net, sk, skb);  // → ip_output()

	return err;
}
EXPORT_SYMBOL_GPL(ip_local_out);

// ... 省略 ip_select_ttl(), ip_build_and_send_pkt() ...

// ======================== 发送完成路径 ========================

/**
 * ip_finish_output2 - 发送完成：交给邻居子系统
 *
 * 这是 IP 层最后一步，完成后数据包离开 IP 层进入链路层：
 * 1. 更新 SNMP 统计（组播/广播/出站字节数）
 * 2. 确保 skb 有足够的 headroom 给链路层头
 * 3. 查找邻居（ARP 表项），调用 neigh_output() 发送
 *
 * neigh_output() 内部会：
 *   - 如果有缓存的链路层头（hh_cache），直接拷贝头部并调用 dev_queue_xmit()
 *   - 否则调用 neigh->output()（通常是 neigh_resolve_output），触发 ARP
 */
static int ip_finish_output2(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	struct dst_entry *dst = skb_dst(skb);
	struct rtable *rt = dst_rtable(dst);
	struct net_device *dev = dst_dev(dst);
	unsigned int hh_len = LL_RESERVED_SPACE(dev);  // 链路层需要的头部空间
	struct neighbour *neigh;
	bool is_v6gw = false;

	// 统计：组播/广播包计数
	if (rt->rt_type == RTN_MULTICAST) {
		IP_UPD_PO_STATS(net, IPSTATS_MIB_OUTMCAST, skb->len);
	} else if (rt->rt_type == RTN_BROADCAST)
		IP_UPD_PO_STATS(net, IPSTATS_MIB_OUTBCAST, skb->len);

	/* 分片后才统计 OUTOCTETS（避免重复计数） */
	IP_UPD_PO_STATS(net, IPSTATS_MIB_OUT, skb->len);

	// 确保 headroom 足够放链路层头（以太网头 14 字节等）
	if (unlikely(skb_headroom(skb) < hh_len && dev->header_ops)) {
		skb = skb_expand_head(skb, hh_len);
		if (!skb)
			return -ENOMEM;
	}

	// 轻量级隧道重定向检查
	if (lwtunnel_xmit_redirect(dst->lwtstate)) {
		int res = lwtunnel_xmit(skb);

		if (res != LWTUNNEL_XMIT_CONTINUE)
			return res;
	}

	rcu_read_lock();
	neigh = ip_neigh_for_gw(rt, skb, &is_v6gw);  // 根据网关查找邻居表项
	if (!IS_ERR(neigh)) {
		int res;

		sock_confirm_neigh(skb, neigh);
		/* 如果跨协议（IPv6 网关），不能使用缓存头 */
		res = neigh_output(neigh, skb, is_v6gw);  // ★ 交给邻居子系统 → 链路层 ★
		rcu_read_unlock();
		return res;
	}
	rcu_read_unlock();

	net_dbg_ratelimited("%s: No header cache and no neighbour!\n",
			    __func__);
	kfree_skb_reason(skb, SKB_DROP_REASON_NEIGH_CREATEFAIL);
	return PTR_ERR(neigh);
}

// ... 省略 ip_finish_output_gso() ...

/**
 * __ip_finish_output - 发送完成的核心决策
 *
 * 决定数据包的最终去向：
 * 1. 如果需要 IPsec (xfrm) 重路由 → dst_output() 重新走一遍
 * 2. 如果是 GSO 包 → ip_finish_output_gso() 分段后逐个发送
 * 3. 如果包长度超过 MTU → ip_fragment() 分片
 * 4. 否则直接 → ip_finish_output2() 交给邻居子系统
 */
static int __ip_finish_output(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	unsigned int mtu;

#if defined(CONFIG_NETFILTER) && defined(CONFIG_XFRM)
	/* SNAT 后策略查找产生了新策略，需要重路由 */
	if (skb_dst(skb)->xfrm) {
		IPCB(skb)->flags |= IPSKB_REROUTED;
		return dst_output(net, sk, skb);
	}
#endif
	mtu = ip_skb_dst_mtu(sk, skb);           // 获取路径 MTU
	if (skb_is_gso(skb))                     // GSO 大包
		return ip_finish_output_gso(net, sk, skb, mtu);

	if (skb->len > mtu || IPCB(skb)->frag_max_size)  // 需要分片
		return ip_fragment(net, sk, skb, mtu, ip_finish_output2);

	return ip_finish_output2(net, sk, skb);   // 正常小包直接发
}

/**
 * ip_finish_output - BPF cgroup egress 检查后调用 __ip_finish_output
 *
 * 在实际输出前运行 BPF cgroup egress 程序：
 * - 返回 SUCCESS：正常输出
 * - 返回 CN（拥塞通知）：正常输出但保留 CN 返回值
 * - 其他：丢包
 */
static int ip_finish_output(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	int ret;

	ret = BPF_CGROUP_RUN_PROG_INET_EGRESS(sk, skb);
	switch (ret) {
	case NET_XMIT_SUCCESS:
		return __ip_finish_output(net, sk, skb);
	case NET_XMIT_CN:
		return __ip_finish_output(net, sk, skb) ? : ret;
	default:
		kfree_skb_reason(skb, SKB_DROP_REASON_BPF_CGROUP_EGRESS);
		return ret;
	}
}

// ... 省略 ip_mc_finish_output() 等组播相关 ...

// ======================== ip_output: POST_ROUTING 钩子 ========================

/**
 * ip_output - IP 发送：过 NF_INET_POST_ROUTING 钩子
 *
 * 设置出口设备和协议字段，然后过 netfilter POST_ROUTING 链
 * （iptables 的 POSTROUTING 链，SNAT 在此执行）。
 * 放行后的 okfn = ip_finish_output。
 *
 * 调用链位置：
 *   dst_output() → rt->dst.output() = ip_output()
 */
int ip_output(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	struct net_device *dev, *indev = skb->dev;
	int ret_val;

	rcu_read_lock();
	dev = skb_dst_dev_rcu(skb);
	skb->dev = dev;                          // 设置出口设备
	skb->protocol = htons(ETH_P_IP);        // 协议 = IPv4

	// 过 NF_INET_POST_ROUTING（SNAT/MASQUERADE 在这里执行）
	// 放行后调用 ip_finish_output()
	ret_val = NF_HOOK_COND(NFPROTO_IPV4, NF_INET_POST_ROUTING,
				net, sk, skb, indev, dev,
				ip_finish_output,
				!(IPCB(skb)->flags & IPSKB_REROUTED));
	rcu_read_unlock();
	return ret_val;
}
EXPORT_SYMBOL(ip_output);

// ... 省略 ip_copy_addrs(), ip_copy_metadata() ...

// ======================== TCP 发送入口 ========================

/**
 * __ip_queue_xmit - TCP 发送路径的 IP 层入口
 *
 * 这是 TCP 段离开传输层、进入 IP 层的关键函数。
 * 职责：
 * 1. 路由查找（优先使用缓存路由，失败则重新查找）
 * 2. 构建 IP 头（version/ihl/tos/ttl/protocol/地址等）
 * 3. 设置 DF 标志和 IP identification
 * 4. 调用 ip_local_out() 进入公共发送路径
 *
 * 调用链：
 *   tcp_transmit_skb() → __tcp_transmit_skb()
 *     → icsk->icsk_af_ops->queue_xmit() = ip_queue_xmit()
 *       → __ip_queue_xmit()
 */
/* Note: skb->sk can be different from sk, in case of tunnels */
int __ip_queue_xmit(struct sock *sk, struct sk_buff *skb, struct flowi *fl,
		    __u8 tos)
{
	struct inet_sock *inet = inet_sk(sk);
	struct net *net = sock_net(sk);
	struct ip_options_rcu *inet_opt;
	struct flowi4 *fl4;
	struct rtable *rt;
	struct iphdr *iph;
	int res;

	/* 如果 skb 已经路由好了（如 SCTP），跳过路由查找 */
	rcu_read_lock();
	inet_opt = rcu_dereference(inet->inet_opt);
	fl4 = &fl->u.ip4;
	rt = skb_rtable(skb);
	if (rt)
		goto packet_routed;

	/* 路由查找：先查缓存，缓存失效则查路由表 */
	rt = dst_rtable(__sk_dst_check(sk, 0));
	if (!rt) {
		inet_sk_init_flowi4(inet, fl4);
		fl4->flowi4_dscp = inet_dsfield_to_dscp(tos);

		/*
		 * 如果路由查找失败，传输层的重传机制会持续重试，
		 * 直到路由恢复或连接超时。
		 */
		rt = ip_route_output_flow(net, fl4, sk);
		if (IS_ERR(rt))
			goto no_route;
		sk_setup_caps(sk, &rt->dst);  // 缓存路由到 socket
	}
	skb_dst_set_noref(skb, &rt->dst);  // 将路由绑定到 skb（无引用计数）

packet_routed:
	// 严格源路由检查
	if (inet_opt && inet_opt->opt.is_strictroute && rt->rt_uses_gateway)
		goto no_route;

	/* 构建 IP 头 */
	skb_push(skb, sizeof(struct iphdr) + (inet_opt ? inet_opt->opt.optlen : 0));
	skb_reset_network_header(skb);
	iph = ip_hdr(skb);
	*((__be16 *)iph) = htons((4 << 12) | (5 << 8) | (tos & 0xff));
	// 上面一行巧妙地同时设置了 version=4, ihl=5, tos

	if (ip_dont_fragment(sk, &rt->dst) && !skb->ignore_df)
		iph->frag_off = htons(IP_DF);  // 设置 Don't Fragment 标志
	else
		iph->frag_off = 0;
	iph->ttl      = ip_select_ttl(inet, &rt->dst);  // TTL
	iph->protocol = sk->sk_protocol;                 // 上层协议号（TCP=6）
	ip_copy_addrs(iph, fl4);                         // 源/目的 IP 地址

	/* 传输层自己设置了 skb 的传输层头指针 */

	// IP 选项处理
	if (inet_opt && inet_opt->opt.optlen) {
		iph->ihl += inet_opt->opt.optlen >> 2;
		ip_options_build(skb, &inet_opt->opt, inet->inet_daddr, rt);
	}

	// 设置 IP identification（用于分片重组识别）
	ip_select_ident_segs(net, skb, sk,
			     skb_shinfo(skb)->gso_segs ?: 1);

	/* 设置优先级和 mark（用于 QoS 和策略路由） */
	skb->priority = READ_ONCE(sk->sk_priority);
	skb->mark = READ_ONCE(sk->sk_mark);

	res = ip_local_out(net, sk, skb);  // ★ 进入公共发送路径 ★
	rcu_read_unlock();
	return res;

no_route:
	rcu_read_unlock();
	IP_INC_STATS(net, IPSTATS_MIB_OUTNOROUTES);
	kfree_skb_reason(skb, SKB_DROP_REASON_IP_OUTNOROUTES);
	return -EHOSTUNREACH;
}
EXPORT_SYMBOL(__ip_queue_xmit);

// ip_queue_xmit 是 __ip_queue_xmit 的简单封装，自动取 socket 的 TOS 值
int ip_queue_xmit(struct sock *sk, struct sk_buff *skb, struct flowi *fl)
{
	return __ip_queue_xmit(sk, skb, fl, READ_ONCE(inet_sk(sk)->tos));
}
EXPORT_SYMBOL(ip_queue_xmit);

// ... 省略 ip_copy_metadata() ...

// ======================== IP 分片 ========================

/**
 * ip_do_fragment - IP 数据报分片
 *
 * 当包长度超过路径 MTU 且未设置 DF 标志时执行。
 * 将一个大的 IP 数据报拆分成多个不超过 MTU 的片段。
 *
 * 两种分片策略：
 *
 * 【快速路径】如果 skb 已有 frag_list（如 UDP cork 模式产生的）：
 *   直接利用现有的 frag_list，每个 frag 加上 IP 头后独立发出。
 *   条件严格：首片对齐、无 clone、headroom 足够等。
 *
 * 【慢速路径】通用分片：
 *   循环拷贝原始数据到新分配的 skb，每片大小 = MTU - IP头长度，
 *   并按 8 字节对齐。设置 MF 标志和 fragment offset。
 *
 * 每个片段通过 output() 回调发出（通常是 ip_finish_output2）。
 */
int ip_do_fragment(struct net *net, struct sock *sk, struct sk_buff *skb,
		   int (*output)(struct net *, struct sock *, struct sk_buff *))
{
	struct iphdr *iph;
	struct sk_buff *skb2;
	u8 tstamp_type = skb->tstamp_type;
	struct rtable *rt = skb_rtable(skb);
	unsigned int mtu, hlen, ll_rs;
	struct ip_fraglist_iter iter;
	ktime_t tstamp = skb->tstamp;
	struct ip_frag_state state;
	int err = 0;

	/* 对于硬件校验和卸载的包，分片前必须先计算完校验和 */
	if (skb->ip_summed == CHECKSUM_PARTIAL &&
	    (err = skb_checksum_help(skb)))
		goto fail;

	iph = ip_hdr(skb);

	mtu = ip_skb_dst_mtu(sk, skb);
	if (IPCB(skb)->frag_max_size && IPCB(skb)->frag_max_size < mtu)
		mtu = IPCB(skb)->frag_max_size;

	hlen = iph->ihl * 4;        // IP 头长度（含选项）
	mtu = mtu - hlen;           // 每片可携带的数据大小
	IPCB(skb)->flags |= IPSKB_FRAG_COMPLETE;
	ll_rs = LL_RESERVED_SPACE(rt->dst.dev);  // 链路层预留空间

	/*
	 * 【快速路径】：利用现有的 frag_list 分片
	 * 条件：skb 有 frag_list，且所有 frag 满足对齐/大小/headroom 要求
	 */
	if (skb_has_frag_list(skb)) {
		struct sk_buff *frag, *frag2;
		unsigned int first_len = skb_pagelen(skb);

		// 验证快速路径条件
		if (first_len - hlen > mtu ||
		    ((first_len - hlen) & 7) ||
		    ip_is_fragment(iph) ||
		    skb_cloned(skb) ||
		    skb_headroom(skb) < ll_rs)
			goto slow_path;

		skb_walk_frags(skb, frag) {
			if (frag->len > mtu ||
			    ((frag->len & 7) && frag->next) ||
			    skb_headroom(frag) < hlen + ll_rs)
				goto slow_path_clean;

			if (skb_shared(frag))
				goto slow_path_clean;

			BUG_ON(frag->sk);
			if (skb->sk) {
				frag->sk = skb->sk;
				frag->destructor = sock_wfree;
			}
			skb->truesize -= frag->truesize;
		}

		/* 快速路径：逐片发出 */
		ip_fraglist_init(skb, iph, hlen, &iter);

		for (;;) {
			if (iter.frag) {
				bool first_frag = (iter.offset == 0);

				IPCB(iter.frag)->flags = IPCB(skb)->flags;
				ip_fraglist_prepare(skb, &iter);
				if (first_frag && IPCB(skb)->opt.optlen) {
					IPCB(iter.frag)->opt.optlen =
						IPCB(skb)->opt.optlen;
					ip_options_fragment(iter.frag);
					ip_send_check(iter.iph);
				}
			}

			skb_set_delivery_time(skb, tstamp, tstamp_type);
			err = output(net, sk, skb);  // 发出一个片段

			if (!err)
				IP_INC_STATS(net, IPSTATS_MIB_FRAGCREATES);
			if (err || !iter.frag)
				break;

			skb = ip_fraglist_next(&iter);  // 取下一个片段
		}

		if (err == 0) {
			IP_INC_STATS(net, IPSTATS_MIB_FRAGOKS);
			return 0;
		}

		kfree_skb_list(iter.frag);
		IP_INC_STATS(net, IPSTATS_MIB_FRAGFAILS);
		return err;

slow_path_clean:
		skb_walk_frags(skb, frag2) {
			if (frag2 == frag)
				break;
			frag2->sk = NULL;
			frag2->destructor = NULL;
			skb->truesize += frag2->truesize;
		}
	}

slow_path:
	/*
	 * 【慢速路径】：通用分片，循环拷贝数据到新 skb
	 *
	 * ip_frag_init() 初始化分片状态（偏移、剩余长度等）
	 * ip_frag_next() 分配新 skb 并拷贝一片数据
	 */
	ip_frag_init(skb, hlen, ll_rs, mtu, IPCB(skb)->flags & IPSKB_FRAG_PMTU,
		     &state);

	/* 循环：每次取出 MTU 大小的数据块，封装成独立的 IP 片段 */
	while (state.left > 0) {
		bool first_frag = (state.offset == 0);

		skb2 = ip_frag_next(skb, &state);  // 分配新 skb + 拷贝数据
		if (IS_ERR(skb2)) {
			err = PTR_ERR(skb2);
			goto fail;
		}
		ip_frag_ipcb(skb, skb2, first_frag);  // 拷贝 IPCB 控制信息

		/* 发出这一个片段 */
		skb_set_delivery_time(skb2, tstamp, tstamp_type);
		err = output(net, sk, skb2);  // → ip_finish_output2()
		if (err)
			goto fail;

		IP_INC_STATS(net, IPSTATS_MIB_FRAGCREATES);
	}
	consume_skb(skb);  // 释放原始大包
	IP_INC_STATS(net, IPSTATS_MIB_FRAGOKS);
	return err;

fail:
	kfree_skb(skb);
	IP_INC_STATS(net, IPSTATS_MIB_FRAGFAILS);
	return err;
}
EXPORT_SYMBOL(ip_do_fragment);

// ... 省略 ip_generic_getfrag(), __ip_append_data(), ip_append_data() 等 ...
// ... 省略 ip_append_page(), ip_make_skb(), __ip_make_skb() 等 ...

// ======================== UDP/RAW 发送入口 ========================

/**
 * ip_send_skb - UDP/RAW socket 的发送入口
 *
 * 调用 ip_local_out() 将包送入公共发送路径。
 * 如果发送失败，增加 OUTDISCARDS 统计。
 *
 * 调用链：
 *   udp_sendmsg() → ip_make_skb() + ip_send_skb()
 *   ip_push_pending_frames() → ip_send_skb()
 */
int ip_send_skb(struct net *net, struct sk_buff *skb)
{
	int err;

	err = ip_local_out(net, skb->sk, skb);  // 进入公共发送路径
	if (err) {
		if (err > 0)
			err = net_xmit_errno(err);  // 将正值错误码转为负值
		if (err)
			IP_INC_STATS(net, IPSTATS_MIB_OUTDISCARDS);
	}

	return err;
}

// ... 省略 ip_push_pending_frames(), ip_flush_pending_frames() 等 ...
