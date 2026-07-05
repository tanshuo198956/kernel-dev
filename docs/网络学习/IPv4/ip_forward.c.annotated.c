// SPDX-License-Identifier: GPL-2.0
/*
 * INET		An implementation of the TCP/IP protocol suite for the LINUX
 *		operating system.  INET is implemented using the  BSD Socket
 *		interface as the means of communication with the user level.
 *
 *		The IP forwarding functionality.
 *		IP 转发功能的实现。
 *
 * Authors:	see ip.c
 *
 * 设计说明：
 * 本文件实现了 IPv4 数据包的转发逻辑。当路由器收到一个目的地址不是本机的数据包时，
 * 需要将其转发到下一跳。整个转发路径为：
 *
 *   ip_rcv() -> ip_rcv_finish() -> ip_forward() -> NF_HOOK(FORWARD) -> ip_forward_finish() -> dst_output()
 *
 * ip_forward() 是转发的核心函数，负责：
 *   1. 各种合法性检查（pkt_type、IPsec 策略等）
 *   2. TTL 递减（如果 TTL <= 1 则发送 ICMP Time Exceeded）
 *   3. MTU 检查（如果超过 MTU 且设置了 DF 位，发送 ICMP Fragmentation Needed）
 *   4. 通过 Netfilter FORWARD 链（允许 iptables 过滤转发包）
 *   5. 调用 ip_forward_finish() 将数据包送入输出路径
 */

#include <linux/types.h>           // 基本类型定义
#include <linux/mm.h>              // 内存管理
#include <linux/skbuff.h>          // sk_buff 结构（网络数据包的核心结构）
#include <linux/ip.h>              // IP 头部结构 (struct iphdr)
#include <linux/icmp.h>            // ICMP 协议定义
#include <linux/netdevice.h>       // 网络设备接口
#include <linux/slab.h>            // 内核内存分配 (kmalloc/kfree)
#include <net/sock.h>              // socket 层定义
#include <net/ip.h>                // IP 协议核心函数
#include <net/tcp.h>               // TCP 协议
#include <net/udp.h>               // UDP 协议
#include <net/icmp.h>              // ICMP 发送函数
#include <linux/tcp.h>             // TCP 头部结构
#include <linux/udp.h>             // UDP 头部结构
#include <linux/netfilter_ipv4.h>  // IPv4 Netfilter 钩子定义 (NF_INET_FORWARD 等)
#include <net/checksum.h>          // 校验和计算
#include <linux/route.h>           // 路由相关用户态接口
#include <net/route.h>             // 内核路由表操作 (struct rtable)
#include <net/xfrm.h>              // IPsec/XFRM 框架

// ======================== MTU 超限检查 ========================

/*
 * ip_exceeds_mtu - 判断数据包是否超过了路径 MTU
 *
 * 返回 true 表示包太大且不能分片（需要发送 ICMP Frag Needed）
 * 返回 false 表示可以正常转发（要么不超、要么可以分片、要么是 GSO 包）
 */
static bool ip_exceeds_mtu(const struct sk_buff *skb, unsigned int mtu)
{
	if (skb->len <= mtu)           // 包长度未超过 MTU，没问题
		return false;

	if (unlikely((ip_hdr(skb)->frag_off & htons(IP_DF)) == 0))
		return false;              // DF（Don't Fragment）位未设置，允许分片，不算超限

	/* original fragment exceeds mtu and DF is set */
	/* 原始分片超过 MTU 且 DF 位已设置 */
	if (unlikely(IPCB(skb)->frag_max_size > mtu))
		return true;               // 原始分片的最大尺寸超过 MTU，确实超限

	if (skb->ignore_df)            // 某些情况下忽略 DF 位（如隧道）
		return false;

	// GSO (Generic Segmentation Offload) 包：硬件/软件会在发送时分段
	// 只要每个段不超过 MTU 就没问题
	if (skb_is_gso(skb) && skb_gso_validate_network_len(skb, mtu))
		return false;

	return true;                   // 超过 MTU 且不能分片
}


// ======================== 转发完成：进入输出路径 ========================

/*
 * ip_forward_finish - 转发的最后一步，将数据包交给输出子系统
 *
 * 此函数在 Netfilter FORWARD 链通过后被调用。
 * 它是 ip_forward() 中 NF_HOOK 的回调函数（okfn 参数）。
 *
 * 调用链：ip_forward() -> NF_HOOK(NF_INET_FORWARD, ..., ip_forward_finish)
 *                                                            |
 *                                                            v
 *                                                      dst_output()
 *                                                            |
 *                                                            v
 *                                                      ip_output() -> NF_HOOK(POST_ROUTING) -> ip_finish_output()
 */
static int ip_forward_finish(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	struct ip_options *opt	= &(IPCB(skb)->opt);  // 获取 IP 选项（如源路由、记录路由等）

#ifdef CONFIG_NET_SWITCHDEV
	/*
	 * 如果数据包已经被交换芯片在硬件层完成了三层转发，
	 * 则软件层不需要再处理，直接释放 skb。
	 * offload_l3_fwd_mark 由交换芯片驱动设置。
	 */
	if (skb->offload_l3_fwd_mark) {
		consume_skb(skb);          // 正常消耗 skb（非丢包）
		return 0;
	}
#endif

	if (unlikely(opt->optlen))     // 如果存在 IP 选项
		ip_forward_options(skb);   // 处理转发相关的 IP 选项（如记录路由、时间戳等）

	skb_clear_tstamp(skb);         // 清除时间戳（转发包不应保留接收时的时间戳）

	/*
	 * dst_output() 是路由子系统的通用输出函数。
	 * 对于 IPv4 单播转发，它最终调用 ip_output()，
	 * 后者会经过 Netfilter POST_ROUTING 链，然后调用 ip_finish_output() 发出数据包。
	 *
	 * 这就是转发路径与输出路径的连接点：
	 *   ip_forward -> ip_forward_finish -> dst_output -> ip_output -> 发送到网卡
	 */
	return dst_output(net, sk, skb);
}

// ======================== 核心函数：IP 转发 ========================

/*
 * ip_forward - IPv4 数据包转发的主函数
 *
 * 当 ip_rcv_finish() 通过路由查找确定数据包目的地不是本机时，
 * 路由子系统将 skb->dst->input 设置为 ip_forward，
 * 然后 dst_input(skb) 调用到这里。
 *
 * 整体调用路径：
 *   网卡中断 -> netif_receive_skb -> ip_rcv -> NF_HOOK(PRE_ROUTING)
 *   -> ip_rcv_finish -> 路由查找 -> dst_input -> ip_forward (本函数)
 *   -> NF_HOOK(FORWARD) -> ip_forward_finish -> dst_output -> ip_output
 *   -> NF_HOOK(POST_ROUTING) -> ip_finish_output -> 发送
 */
int ip_forward(struct sk_buff *skb)
{
	u32 mtu;                       // 路径 MTU
	struct iphdr *iph;             // IP 头部指针
	struct rtable *rt;             // 路由表条目（包含下一跳信息）
	struct ip_options *opt	= &(IPCB(skb)->opt);  // IP 选项
	struct net *net;               // 网络命名空间
	SKB_DR(reason);                // 丢包原因（用于 drop_monitor 追踪）

	// ---- 第一阶段：基本合法性检查 ----

	/* that should never happen */
	/* 只转发目的地为本机的包（PACKET_HOST），广播/多播等不走这里 */
	if (skb->pkt_type != PACKET_HOST)
		goto drop;

	/*
	 * 转发的包不应该关联到任何 socket。
	 * 如果有 socket 关联，说明是本地生成的包走错了路径。
	 */
	if (unlikely(skb->sk))
		goto drop;

	/*
	 * LRO (Large Receive Offload) 的包不能转发，
	 * 因为 LRO 合并了多个包的头部信息，转发会导致问题。
	 * 正确的做法是在转发路径上使用 GRO 而非 LRO。
	 */
	if (skb_warn_if_lro(skb))
		goto drop;

	// ---- 第二阶段：IPsec/XFRM 策略检查 ----

	/*
	 * 检查 XFRM (IPsec) 转发策略。
	 * 如果配置了 IPsec 策略要求此包必须加密但未加密，则丢弃。
	 */
	if (!xfrm4_policy_check(NULL, XFRM_POLICY_FWD, skb)) {
		SKB_DR_SET(reason, XFRM_POLICY);
		goto drop;
	}

	/*
	 * Router Alert 选项处理：
	 * 如果 IP 包带有 Router Alert 选项，将其送入注册的 RA 处理链。
	 * 典型用途：IGMP/RSVP 等需要每个路由器处理的协议。
	 */
	if (IPCB(skb)->opt.router_alert && ip_call_ra_chain(skb))
		return NET_RX_SUCCESS;

	// ---- 第三阶段：准备转发 ----

	/*
	 * 标记校验和状态。转发包不需要重新计算完整校验和，
	 * 因为只修改 TTL（有增量更新算法）。
	 */
	skb_forward_csum(skb);

	net = dev_net(skb->dev);       // 获取输入设备所在的网络命名空间

	// ---- 第四阶段：TTL 检查 ----

	/*
	 *	According to the RFC, we must first decrease the TTL field. If
	 *	that reaches zero, we must reply an ICMP control message telling
	 *	that the packet's lifetime expired.
	 *
	 * 根据 RFC 791，转发前必须递减 TTL。
	 * 如果 TTL <= 1（递减后将为 0），则不能转发：
	 *   - 发送 ICMP Time Exceeded (TTL Exceeded in Transit) 给源主机
	 *   - 丢弃此包
	 * 这是防止路由环路的关键机制。
	 */
	if (ip_hdr(skb)->ttl <= 1)
		goto too_many_hops;

	// ---- 第五阶段：XFRM 路由转发（IPsec 隧道查找）----

	/*
	 * 如果需要 IPsec 处理（如隧道模式），这里会更新路由。
	 * 失败则丢弃。
	 */
	if (!xfrm4_route_forward(skb)) {
		SKB_DR_SET(reason, XFRM_POLICY);
		goto drop;
	}

	rt = skb_rtable(skb);          // 获取路由表条目

	// ---- 第六阶段：严格源路由检查 ----

	/*
	 * 如果 IP 选项指定了严格源路由 (Strict Source Route)，
	 * 但实际路由需要经过网关，则违反了严格路由要求，
	 * 必须发送 ICMP Source Route Failed 错误。
	 */
	if (opt->is_strictroute && rt->rt_uses_gateway)
		goto sr_failed;

	// ---- 第七阶段：统计与 MTU 检查 ----

	__IP_INC_STATS(net, IPSTATS_MIB_OUTFORWDATAGRAMS);  // 增加转发数据报统计计数

	IPCB(skb)->flags |= IPSKB_FORWARDED;  // 标记此包为"已转发"（影响后续处理行为）

	/*
	 * 获取转发路径的 MTU。ip_dst_mtu_maybe_forward() 在转发场景下
	 * 可能使用 ip_forward_use_pmtu sysctl 决定是否尊重 PMTU。
	 */
	mtu = ip_dst_mtu_maybe_forward(&rt->dst, true);

	/*
	 * MTU 超限检查：如果包太大且设置了 DF 位（不允许分片），
	 * 必须发送 ICMP Destination Unreachable / Fragmentation Needed，
	 * 并在 ICMP 消息中携带下一跳 MTU，以便源主机调整包大小（PMTUD 机制）。
	 */
	if (ip_exceeds_mtu(skb, mtu)) {
		IP_INC_STATS(net, IPSTATS_MIB_FRAGFAILS);  // 统计分片失败
		icmp_send(skb, ICMP_DEST_UNREACH, ICMP_FRAG_NEEDED,
			  htonl(mtu));                     // 发送 ICMP 消息（携带 MTU 值）
		SKB_DR_SET(reason, PKT_TOO_BIG);
		goto drop;
	}

	// ---- 第八阶段：修改数据包（TTL 递减）----

	/*
	 * We are about to mangle packet. Copy it!
	 * 我们即将修改数据包内容（TTL）。如果 skb 是共享的（如被 tcpdump 抓包引用），
	 * 必须先复制一份（COW: Copy On Write），避免影响其他引用者。
	 * LL_RESERVED_SPACE 预留链路层头部空间，header_len 预留路由所需的额外头部。
	 */
	if (skb_cow(skb, LL_RESERVED_SPACE(rt->dst.dev)+rt->dst.header_len))
		goto drop;
	iph = ip_hdr(skb);             // COW 后重新获取 IP 头部指针（可能已指向新内存）

	/* Decrease ttl after skb cow done */
	/* 在 COW 完成后递减 TTL（同时增量更新 IP 头部校验和） */
	ip_decrease_ttl(iph);

	// ---- 第九阶段：ICMP 重定向 ----

	/*
	 *	We now generate an ICMP HOST REDIRECT giving the route
	 *	we calculated.
	 *
	 * 如果源主机和下一跳都在同一个网段（即源主机可以直接到达目的地，
	 * 不需要经过本路由器），则发送 ICMP Redirect 消息，
	 * 告诉源主机下次直接发给正确的下一跳，以优化路由路径。
	 *
	 * 条件：IPSKB_DOREDIRECT 标记已设置、没有源路由选项、没有 IPsec 路径
	 */
	if (IPCB(skb)->flags & IPSKB_DOREDIRECT && !opt->srr &&
	    !skb_sec_path(skb))
		ip_rt_send_redirect(skb);

	// ---- 第十阶段：QoS 优先级设置 ----

	/*
	 * 如果 sysctl ip_fwd_update_priority 开启，
	 * 根据 IP 头部的 TOS 字段设置 skb 的发送优先级，
	 * 影响出口队列调度（QoS/TC）。
	 */
	if (READ_ONCE(net->ipv4.sysctl_ip_fwd_update_priority))
		skb->priority = rt_tos2priority(iph->tos);

	// ---- 第十一阶段：进入 Netfilter FORWARD 链 ----

	/*
	 * NF_HOOK 是 Netfilter 的核心宏，将数据包送入指定的钩子点。
	 *
	 * 参数说明：
	 *   NFPROTO_IPV4       - 协议族：IPv4
	 *   NF_INET_FORWARD    - 钩子点：FORWARD 链（iptables -t filter -A FORWARD 的规则在此生效）
	 *   net                - 网络命名空间
	 *   NULL               - socket（转发包没有关联 socket）
	 *   skb                - 数据包
	 *   skb->dev           - 输入网络设备
	 *   rt->dst.dev        - 输出网络设备（由路由决定）
	 *   ip_forward_finish  - okfn：如果 Netfilter 允许通过，调用此函数继续处理
	 *
	 * Netfilter 规则可以：
	 *   NF_ACCEPT - 允许通过，调用 ip_forward_finish
	 *   NF_DROP   - 丢弃数据包
	 *   NF_QUEUE  - 送入用户态队列 (NFQUEUE)
	 *
	 * 这是 iptables/nftables 防火墙对转发流量进行过滤的关键挂载点。
	 */
	return NF_HOOK(NFPROTO_IPV4, NF_INET_FORWARD,
		       net, NULL, skb, skb->dev, rt->dst.dev,
		       ip_forward_finish);

// ======================== 错误处理路径 ========================

sr_failed:
	/*
	 *	Strict routing permits no gatewaying
	 * 严格源路由不允许通过网关转发，发送 ICMP 错误
	 */
	 icmp_send(skb, ICMP_DEST_UNREACH, ICMP_SR_FAILED, 0);
	 goto drop;

too_many_hops:
	/* Tell the sender its packet died... */
	/* 告诉发送方：数据包的生存时间已耗尽 */
	__IP_INC_STATS(net, IPSTATS_MIB_INHDRERRORS);    // 统计：输入头部错误
	icmp_send(skb, ICMP_TIME_EXCEEDED, ICMP_EXC_TTL, 0);  // 发送 ICMP TTL 超时
	SKB_DR_SET(reason, IP_INHDR);

drop:
	kfree_skb_reason(skb, reason); // 释放 skb 并记录丢包原因（可通过 drop_monitor 追踪）
	return NET_RX_DROP;            // 返回丢包状态
}

/*
 * ======================== 转发路径总结 ========================
 *
 * 完整的 IPv4 转发数据流：
 *
 *  [网卡收包]
 *       |
 *       v
 *  ip_rcv()                    -- Netfilter PRE_ROUTING 链
 *       |
 *       v
 *  ip_rcv_finish()             -- 路由查找 (fib_lookup)
 *       |                         结果：skb->dst->input = ip_forward
 *       v
 *  dst_input(skb)              -- 调用 skb->dst->input
 *       |
 *       v
 *  ip_forward()                -- 本文件的核心函数
 *       |  检查 pkt_type, XFRM, TTL, MTU
 *       |  递减 TTL, 发送 ICMP Redirect（如需要）
 *       v
 *  NF_HOOK(NF_INET_FORWARD)    -- Netfilter FORWARD 链 (iptables 过滤)
 *       |
 *       v
 *  ip_forward_finish()         -- 处理 IP 选项，调用 dst_output
 *       |
 *       v
 *  dst_output()                -- 调用 skb->dst->output = ip_output
 *       |
 *       v
 *  ip_output()                 -- Netfilter POST_ROUTING 链 (NAT/SNAT 在此生效)
 *       |
 *       v
 *  ip_finish_output()          -- 分片（如需要）、构建链路层头部
 *       |
 *       v
 *  dev_queue_xmit()            -- 进入网卡发送队列
 *       |
 *       v
 *  [网卡发包]
 *
 * 关键设计要点：
 * 1. TTL 是防止路由环路的机制，每经过一个路由器递减 1
 * 2. PMTUD (Path MTU Discovery) 依赖 DF 位 + ICMP Frag Needed
 * 3. Netfilter FORWARD 链是防火墙控制转发流量的核心位置
 * 4. ICMP Redirect 优化同网段通信的路由路径
 * 5. skb_cow() 确保修改 TTL 时不影响其他引用者（如 tcpdump）
 */
