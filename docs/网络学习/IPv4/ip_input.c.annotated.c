// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * INET		An implementation of the TCP/IP protocol suite for the LINUX
 *		operating system.  INET is implemented using the  BSD Socket
 *		interface as the means of communication with the user level.
 *
 *		The Internet Protocol (IP) module.
 *		Internet 协议（IP）模块 —— IPv4 数据包接收的核心入口文件。
 *		本文件实现了从网络设备驱动到上层协议（TCP/UDP/ICMP 等）的完整接收路径。
 *
 * Authors:	Ross Biro
 *		Fred N. van Kempen, <waltje@uWalt.NL.Mugnet.ORG>
 *		Donald Becker, <becker@super.org>
 *		Alan Cox, <alan@lxorguk.ukuu.org.uk>
 *		Richard Underwood
 *		Stefan Becker, <stefanb@yello.ping.de>
 *		Jorge Cwik, <jorge@laser.satlink.net>
 *		Arnt Gulbrandsen, <agulbra@nvg.unit.no>
 *
 * 修复历史（略）...
 */

/*
 * ============================================================================
 * 文件概述：IPv4 数据包接收路径
 * ============================================================================
 *
 * 数据包接收的完整调用链：
 *
 *   网卡驱动 -> netif_receive_skb() -> ip_rcv() / ip_list_rcv()
 *       -> NF_HOOK(PRE_ROUTING)         [netfilter PREROUTING 链]
 *       -> ip_rcv_finish()
 *           -> ip_rcv_finish_core()     [路由查找 + early demux]
 *           -> dst_input()              [根据路由结果分发]
 *               -> ip_local_deliver()   [本机目的地]
 *               -> ip_forward()         [转发，定义在 ip_forward.c]
 *
 *   ip_local_deliver()
 *       -> ip_defrag()                  [分片重组]
 *       -> NF_HOOK(LOCAL_IN)            [netfilter INPUT 链]
 *       -> ip_local_deliver_finish()
 *           -> ip_protocol_deliver_rcu() [协议分发：TCP/UDP/ICMP 等]
 *
 * ============================================================================
 */

#define pr_fmt(fmt) "IPv4: " fmt  // 定义打印格式前缀，所有 pr_*() 输出自动带 "IPv4: "

#include <linux/module.h>          // 模块支持
#include <linux/types.h>           // 基本类型定义
#include <linux/kernel.h>          // 内核基础设施
#include <linux/string.h>          // 字符串操作
#include <linux/errno.h>           // 错误码定义
#include <linux/slab.h>            // 内存分配（kmalloc 等）

#include <linux/net.h>             // 网络子系统基础
#include <linux/socket.h>          // socket 接口
#include <linux/sockios.h>         // socket ioctl 命令
#include <linux/in.h>              // Internet 地址族定义（struct sockaddr_in）
#include <linux/inet.h>            // Internet 协议工具函数
#include <linux/inetdevice.h>      // IPv4 网络设备配置（in_device）
#include <linux/netdevice.h>       // 网络设备结构（net_device）
#include <linux/etherdevice.h>     // 以太网设备工具
#include <linux/indirect_call_wrapper.h>  // 间接调用优化包装器（retpoline 缓解）

#include <net/snmp.h>              // SNMP MIB 统计计数器
#include <net/ip.h>                // IP 层核心定义（ip_hdr、IPCB 等）
#include <net/protocol.h>          // 协议注册（inet_protos 表）
#include <net/route.h>             // 路由子系统（rtable、ip_route_input 等）
#include <linux/skbuff.h>          // 套接字缓冲区（sk_buff）—— 网络栈的核心数据结构
#include <net/sock.h>              // socket 层
#include <net/arp.h>               // ARP 协议
#include <net/icmp.h>              // ICMP 协议
#include <net/raw.h>               // RAW socket
#include <net/checksum.h>          // 校验和计算
#include <net/inet_ecn.h>          // ECN（显式拥塞通知）
#include <linux/netfilter_ipv4.h>  // IPv4 netfilter 钩子点定义
#include <net/xfrm.h>              // IPsec/XFRM 安全框架
#include <linux/mroute.h>          // 多播路由
#include <linux/netlink.h>         // Netlink 通信
#include <net/dst_metadata.h>      // 目的地元数据
#include <net/udp.h>               // UDP 协议
#include <net/tcp.h>               // TCP 协议

// ============================================================================
// ip_call_ra_chain - 处理 Router Alert IP 选项（RFC 2113）
// ============================================================================
/*
 * Router Alert 选项用于让路由器检查包含此选项的数据包内容，
 * 典型用途是 RSVP（资源预留协议）和 IGMP。
 * 本函数遍历已注册的 RA 链，将数据包递送给感兴趣的 raw socket。
 */
bool ip_call_ra_chain(struct sk_buff *skb)
{
	struct ip_ra_chain *ra;                     // Router Alert 链节点
	u8 protocol = ip_hdr(skb)->protocol;       // 获取 IP 头中的协议号
	struct sock *last = NULL;                   // 上一个匹配的 socket（用于克隆递送）
	struct net_device *dev = skb->dev;          // 数据包的入站设备
	struct net *net = dev_net(dev);             // 获取网络命名空间

	// 遍历 RA 链（RCU 保护的链表），查找匹配的 raw socket
	for (ra = rcu_dereference(net->ipv4.ra_chain); ra; ra = rcu_dereference(ra->next)) {
		struct sock *sk = ra->sk;

		/* 如果 socket 绑定了特定接口，只处理从该接口收到的包 */
		if (sk && inet_sk(sk)->inet_num == protocol &&
		    (!sk->sk_bound_dev_if ||
		     sk->sk_bound_dev_if == dev->ifindex)) {
			// 如果是分片包，先尝试重组
			if (ip_is_fragment(ip_hdr(skb))) {
				if (ip_defrag(net, skb, IP_DEFRAG_CALL_RA_CHAIN))
					return true;  // 重组未完成，等待更多分片
			}
			// 对前一个匹配的 socket 递送克隆的 skb
			if (last) {
				struct sk_buff *skb2 = skb_clone(skb, GFP_ATOMIC);
				if (skb2)
					raw_rcv(last, skb2);  // 递送给 raw socket
			}
			last = sk;  // 记录当前匹配的 socket
		}
	}

	// 最后一个匹配的 socket 直接消费原始 skb（无需克隆）
	if (last) {
		raw_rcv(last, skb);
		return true;   // 数据包已被 RA 链处理
	}
	return false;      // 没有匹配的 RA socket，继续正常处理
}

// 声明间接调用目标，用于 retpoline 优化
INDIRECT_CALLABLE_DECLARE(int udp_rcv(struct sk_buff *));
INDIRECT_CALLABLE_DECLARE(int tcp_v4_rcv(struct sk_buff *));

// ============================================================================
// ip_protocol_deliver_rcu - 将数据包分发给上层协议处理器
// ============================================================================
/*
 * 这是 IP 层向上递送的核心函数。
 * 根据 IP 头中的 protocol 字段，在 inet_protos[] 表中查找对应的协议处理函数，
 * 然后调用该处理函数（如 tcp_v4_rcv、udp_rcv、icmp_rcv 等）。
 *
 * 调用者必须持有 RCU 读锁。
 */
void ip_protocol_deliver_rcu(struct net *net, struct sk_buff *skb, int protocol)
{
	const struct net_protocol *ipprot;  // 协议处理结构体
	int raw, ret;

resubmit:
	// 先尝试递送给 raw socket（抓包/嗅探器）
	raw = raw_local_deliver(skb, protocol);

	// 在 inet_protos 表中查找协议处理器（TCP=6, UDP=17, ICMP=1 等）
	ipprot = rcu_dereference(inet_protos[protocol]);
	if (ipprot) {
		// 如果协议需要 XFRM/IPsec 策略检查
		if (!ipprot->no_policy) {
			if (!xfrm4_policy_check(NULL, XFRM_POLICY_IN, skb)) {
				kfree_skb_reason(skb,
						 SKB_DROP_REASON_XFRM_POLICY);
				return;  // IPsec 策略拒绝，丢弃
			}
			nf_reset_ct(skb);  // 重置 conntrack 状态
		}
		// ★ 调用协议处理函数 ★
		// INDIRECT_CALL_2 是 retpoline 优化：如果目标是 tcp_v4_rcv 或 udp_rcv，
		// 则直接调用（避免间接跳转的性能损失）
		ret = INDIRECT_CALL_2(ipprot->handler, tcp_v4_rcv, udp_rcv,
				      skb);
		if (ret < 0) {
			// 返回负值表示需要用新协议号重新递送
			// （例如 IPsec 解封装后暴露内层协议）
			protocol = -ret;
			goto resubmit;
		}
		__IP_INC_STATS(net, IPSTATS_MIB_INDELIVERS);  // 统计：成功递送
	} else {
		// 没有注册的协议处理器
		if (!raw) {
			// 也没有 raw socket 接收 —— 真正的未知协议
			if (xfrm4_policy_check(NULL, XFRM_POLICY_IN, skb)) {
				__IP_INC_STATS(net, IPSTATS_MIB_INUNKNOWNPROTOS);
				// 发送 ICMP 协议不可达错误
				icmp_send(skb, ICMP_DEST_UNREACH,
					  ICMP_PROT_UNREACH, 0);
			}
			kfree_skb_reason(skb, SKB_DROP_REASON_IP_NOPROTO);
		} else {
			// 有 raw socket 已经接收了副本，消费原始 skb
			__IP_INC_STATS(net, IPSTATS_MIB_INDELIVERS);
			consume_skb(skb);  // 正常释放（非丢弃）
		}
	}
}

// ============================================================================
// ip_local_deliver_finish - 本地递送的最后一步
// ============================================================================
/*
 * 经过 netfilter LOCAL_IN 链后调用。
 * 剥离 IP 头，然后调用 ip_protocol_deliver_rcu 进行协议分发。
 */
static int ip_local_deliver_finish(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	// 处理 skb 中的碎片页引用（确保可以安全孤立）
	if (unlikely(skb_orphan_frags_rx(skb, GFP_ATOMIC))) {
		__IP_INC_STATS(net, IPSTATS_MIB_INDISCARDS);
		kfree_skb_reason(skb, SKB_DROP_REASON_NOMEM);
		return 0;
	}

	skb_clear_delivery_time(skb);  // 清除递送时间戳（不再需要）

	// ★ 关键操作：将 skb 的 data 指针越过 IP 头，指向传输层头部 ★
	// skb_network_header_len(skb) 返回 IP 头的完整长度（含选项）
	__skb_pull(skb, skb_network_header_len(skb));

	rcu_read_lock();
	// 根据 IP 头中的 protocol 字段分发给对应的传输层协议
	ip_protocol_deliver_rcu(net, skb, ip_hdr(skb)->protocol);
	rcu_read_unlock();

	return 0;
}

// ============================================================================
// ip_local_deliver - 将 IP 数据包递送给上层协议
// ============================================================================
/*
 * 当路由查找确定数据包目的地是本机时，由 dst_input() 调用到此函数。
 * 主要工作：
 * 1. 如果是分片包，进行重组
 * 2. 经过 netfilter INPUT 链
 * 3. 调用 ip_local_deliver_finish 完成协议分发
 */
int ip_local_deliver(struct sk_buff *skb)
{
	/*
	 * 重组 IP 分片
	 */
	struct net *net = dev_net(skb->dev);

	// 检查是否是分片包（MF 位被设或 fragment offset 非零）
	if (ip_is_fragment(ip_hdr(skb))) {
		// ip_defrag 尝试重组；返回非零表示还需要更多分片，暂不递送
		if (ip_defrag(net, skb, IP_DEFRAG_LOCAL_DELIVER))
			return 0;
	}

	// 经过 netfilter 的 NF_INET_LOCAL_IN 钩子点（iptables INPUT 链）
	// 通过后调用 ip_local_deliver_finish
	return NF_HOOK(NFPROTO_IPV4, NF_INET_LOCAL_IN,
		       net, NULL, skb, skb->dev, NULL,
		       ip_local_deliver_finish);
}
EXPORT_SYMBOL(ip_local_deliver);

// ============================================================================
// ip_rcv_options - 处理 IP 头中的选项字段
// ============================================================================
/*
 * 当 IP 头长度 > 5（即 ihl > 5，有选项字段）时调用。
 * 处理源路由（Source Route）等选项。
 */
static inline enum skb_drop_reason
ip_rcv_options(struct sk_buff *skb, struct net_device *dev)
{
	const struct iphdr *iph;
	struct ip_options *opt;

	/* 虽然不是所有 IP 选项都需要修改包内容，
	 * 但这里统一做 COW（Copy-On-Write）处理最简单安全，
	 * 特别是考虑到 IP 选项和抓包器同时存在的情况非常罕见。
	 *                                  --ANK (980813)
	 */
	// skb_cow：确保 skb 的头部空间可写（如果共享则复制）
	if (skb_cow(skb, skb_headroom(skb))) {
		__IP_INC_STATS(dev_net(dev), IPSTATS_MIB_INDISCARDS);
		return SKB_DROP_REASON_NOMEM;
	}

	iph = ip_hdr(skb);
	opt = &(IPCB(skb)->opt);                    // 获取 skb 控制块中的选项结构
	opt->optlen = iph->ihl*4 - sizeof(struct iphdr);  // 选项长度 = IP头总长 - 固定20字节

	// 编译/解析 IP 选项
	if (ip_options_compile(dev_net(dev), opt, skb)) {
		__IP_INC_STATS(dev_net(dev), IPSTATS_MIB_INHDRERRORS);
		return SKB_DROP_REASON_IP_INHDR;
	}

	// 处理源路由选项（Strict/Loose Source Route）
	if (unlikely(opt->srr)) {
		struct in_device *in_dev = __in_dev_get_rcu(dev);

		if (in_dev) {
			// 如果设备配置不接受源路由，丢弃
			if (!IN_DEV_SOURCE_ROUTE(in_dev)) {
				if (IN_DEV_LOG_MARTIANS(in_dev))
					net_info_ratelimited("source route option %pI4 -> %pI4\n",
							     &iph->saddr,
							     &iph->daddr);
				return SKB_DROP_REASON_NOT_SPECIFIED;
			}
		}

		// 处理源路由选项中的下一跳
		if (ip_options_rcv_srr(skb, dev))
			return SKB_DROP_REASON_NOT_SPECIFIED;
	}

	return SKB_NOT_DROPPED_YET;  // 选项处理成功
}

// ============================================================================
// ip_can_use_hint - 判断是否可以复用路由 hint 缓存
// ============================================================================
/*
 * 在批量收包场景中，如果连续的包目的地址和 TOS 相同，
 * 可以复用前一个包的路由查找结果（hint），避免重复查路由表。
 */
static bool ip_can_use_hint(const struct sk_buff *skb, const struct iphdr *iph,
			    const struct sk_buff *hint)
{
	return hint && !skb_dst(skb) && ip_hdr(hint)->daddr == iph->daddr &&
	       ip_hdr(hint)->tos == iph->tos;
}

// ============================================================================
// tcp_v4_early_demux - TCP 早期解复用
// ============================================================================
/*
 * "Early demux"（早期解复用）是一种性能优化：
 * 在路由查找之前，先根据四元组查找已建立的 TCP 连接，
 * 如果找到，直接复用该连接缓存的路由信息，避免昂贵的路由表查找。
 *
 * 这对服务器上大量已建立连接的场景非常有效。
 */
static int tcp_v4_early_demux(struct sk_buff *skb)
{
	struct net *net = dev_net_rcu(skb->dev);
	const struct iphdr *iph;
	const struct tcphdr *th;
	struct sock *sk;

	// 只处理发给本机的包（非混杂模式捕获的其他主机的包）
	if (skb->pkt_type != PACKET_HOST)
		return 0;

	// 确保 skb 中有足够的线性数据包含 TCP 头
	if (!pskb_may_pull(skb, skb_transport_offset(skb) +
				sizeof(struct tcphdr)))
		return 0;

	iph = ip_hdr(skb);
	th = tcp_hdr(skb);

	// TCP 头长度合法性检查
	if (th->doff < sizeof(struct tcphdr) / 4)
		return 0;

	// ★ 核心：在已建立连接的哈希表中查找匹配的 socket ★
	sk = __inet_lookup_established(net, iph->saddr, th->source,
				       iph->daddr, ntohs(th->dest),
				       skb->skb_iif, inet_sdif(skb));
	if (sk) {
		skb->sk = sk;                    // 关联 socket 到 skb
		skb->destructor = sock_edemux;   // 设置析构函数（释放 socket 引用）
		if (sk_fullsock(sk)) {
			// 尝试复用 socket 缓存的接收路由
			struct dst_entry *dst = rcu_dereference(sk->sk_rx_dst);

			if (dst)
				dst = dst_check(dst, 0);  // 验证路由是否仍有效
			if (dst &&
			    sk->sk_rx_dst_ifindex == skb->skb_iif)
				skb_dst_set_noref(skb, dst);  // 设置路由（无引用计数）
		}
	}
	return 0;
}

// ============================================================================
// ip_rcv_finish_core - IP 接收完成的核心逻辑
// ============================================================================
/*
 * 这是 ip_rcv_finish 的核心实现，执行以下关键操作：
 * 1. 路由查找（或复用 hint）—— 决定包的去向（本机/转发/丢弃）
 * 2. Early demux 优化 —— 对 TCP/UDP 尝试早期关联 socket
 * 3. IP 选项处理
 * 4. 统计更新（组播/广播计数）
 * 5. RFC 1122 合规性检查
 */
static int ip_rcv_finish_core(struct net *net,
			      struct sk_buff *skb, struct net_device *dev,
			      const struct sk_buff *hint)
{
	const struct iphdr *iph = ip_hdr(skb);
	struct rtable *rt;
	int drop_reason;

	// 尝试复用路由 hint（批量收包优化，避免重复查路由表）
	if (ip_can_use_hint(skb, iph, hint)) {
		drop_reason = ip_route_use_hint(skb, iph->daddr, iph->saddr,
						ip4h_dscp(iph), dev, hint);
		if (unlikely(drop_reason))
			goto drop_error;
	}

	// ★ Early Demux 优化 ★
	// 条件：sysctl 启用 && 尚无路由 && 尚无关联 socket && 非分片
	if (READ_ONCE(net->ipv4.sysctl_ip_early_demux) &&
	    !skb_dst(skb) &&
	    !skb->sk &&
	    !ip_is_fragment(iph)) {
		switch (iph->protocol) {
		case IPPROTO_TCP:
			if (READ_ONCE(net->ipv4.sysctl_tcp_early_demux)) {
				tcp_v4_early_demux(skb);

				/* 必须重新加载 iph，skb->head 可能已改变 */
				iph = ip_hdr(skb);
			}
			break;
		case IPPROTO_UDP:
			if (READ_ONCE(net->ipv4.sysctl_udp_early_demux)) {
				drop_reason = udp_v4_early_demux(skb);
				if (unlikely(drop_reason))
					goto drop_error;

				/* 必须重新加载 iph，skb->head 可能已改变 */
				iph = ip_hdr(skb);
			}
			break;
		}
	}

	/*
	 * 初始化数据包的虚拟路径缓存。
	 * 路由表项（dst_entry）描述了数据包在 Linux 网络栈内部如何流转。
	 */
	if (!skb_valid_dst(skb)) {
		// ★ 核心路由查找 ★
		// 根据目的 IP、源 IP、DSCP 和入站设备查找路由
		// 结果决定数据包是 local delivery、forward 还是 drop
		drop_reason = ip_route_input_noref(skb, iph->daddr, iph->saddr,
						   ip4h_dscp(iph), dev);
		if (unlikely(drop_reason))
			goto drop_error;
	} else {
		// 路由已存在（来自 early demux），检查 NOPOLICY 标志
		struct in_device *in_dev = __in_dev_get_rcu(dev);

		if (in_dev && IN_DEV_ORCONF(in_dev, NOPOLICY))
			IPCB(skb)->flags |= IPSKB_NOPOLICY;
	}

#ifdef CONFIG_IP_ROUTE_CLASSID
	// 路由分类 ID 统计（用于流量统计/计费）
	if (unlikely(skb_dst(skb)->tclassid)) {
		struct ip_rt_acct *st = this_cpu_ptr(ip_rt_acct);
		u32 idx = skb_dst(skb)->tclassid;
		st[idx&0xFF].o_packets++;
		st[idx&0xFF].o_bytes += skb->len;
		st[(idx>>16)&0xFF].i_packets++;
		st[(idx>>16)&0xFF].i_bytes += skb->len;
	}
#endif

	// 如果 IP 头有选项字段（ihl > 5），进行选项处理
	if (iph->ihl > 5) {
		drop_reason = ip_rcv_options(skb, dev);
		if (drop_reason)
			goto drop;
	}

	// 根据路由类型更新统计计数器
	rt = skb_rtable(skb);  // 获取关联的路由表项
	if (rt->rt_type == RTN_MULTICAST) {
		__IP_UPD_PO_STATS(net, IPSTATS_MIB_INMCAST, skb->len);  // 组播统计
	} else if (rt->rt_type == RTN_BROADCAST) {
		__IP_UPD_PO_STATS(net, IPSTATS_MIB_INBCAST, skb->len);  // 广播统计
	} else if (skb->pkt_type == PACKET_BROADCAST ||
		   skb->pkt_type == PACKET_MULTICAST) {
		struct in_device *in_dev = __in_dev_get_rcu(dev);

		/* RFC 1122 3.3.6:
		 *
		 * 当主机发送数据报到链路层广播地址时，
		 * IP 目的地址必须是合法的 IP 广播或 IP 组播地址。
		 *
		 * 主机应该静默丢弃通过链路层广播收到的、
		 * 但 IP 目的地址不是组播/广播的数据报。
		 *
		 * 这是 802.11 "hole-196" 攻击防护：
		 * 防止跨站点欺骗（用 L2 广播/组播发送 L3 单播）。
		 */
		if (in_dev &&
		    IN_DEV_ORCONF(in_dev, DROP_UNICAST_IN_L2_MULTICAST)) {
			drop_reason = SKB_DROP_REASON_UNICAST_IN_L2_MULTICAST;
			goto drop;
		}
	}

	return NET_RX_SUCCESS;  // 接收处理成功

drop:
	kfree_skb_reason(skb, drop_reason);  // 丢弃并记录原因
	return NET_RX_DROP;

drop_error:
	// 反向路径过滤（RPF）丢弃的特殊统计
	if (drop_reason == SKB_DROP_REASON_IP_RPFILTER)
		__NET_INC_STATS(net, LINUX_MIB_IPRPFILTER);
	goto drop;
}

// ============================================================================
// ip_rcv_finish - 单包接收完成处理
// ============================================================================
/*
 * 经过 netfilter PRE_ROUTING 链后的回调函数。
 * 处理 L3 master 设备，然后执行路由查找和协议分发。
 */
static int ip_rcv_finish(struct net *net, struct sock *sk, struct sk_buff *skb)
{
	struct net_device *dev = skb->dev;
	int ret;

	/* 如果入站设备是 L3 master 设备的从设备，
	 * 将 skb 传递给 master 设备的处理器
	 * （用于 VRF - Virtual Routing and Forwarding）
	 */
	skb = l3mdev_ip_rcv(skb);
	if (!skb)
		return NET_RX_SUCCESS;  // 被 L3 master 设备消费

	// 执行核心处理（路由查找、early demux、选项处理）
	ret = ip_rcv_finish_core(net, skb, dev, NULL);
	if (ret != NET_RX_DROP)
		ret = dst_input(skb);  // ★ 根据路由结果调用 input 函数 ★
		                       // 本地包 -> ip_local_deliver
		                       // 转发包 -> ip_forward
	return ret;
}

// ============================================================================
// ip_rcv_core - IP 接收核心验证
// ============================================================================
/*
 * ★★★ IP 层的主要接收入口（核心验证逻辑）★★★
 *
 * 对收到的每个 IP 数据包执行基本合法性验证：
 * 1. 丢弃不属于本机的包（混杂模式下收到的其他主机的包）
 * 2. 确保 skb 不被共享（COW 语义）
 * 3. 验证 IP 头完整性：版本号、头长度、校验和、总长度
 * 4. 修剪 skb 到实际 IP 包长度（去除链路层填充）
 * 5. 设置传输层头偏移
 * 6. 清理 skb 控制块
 *
 * 返回：处理后的 skb，或 NULL 表示包已被丢弃。
 */
static struct sk_buff *ip_rcv_core(struct sk_buff *skb, struct net *net)
{
	const struct iphdr *iph;
	int drop_reason;
	u32 len;

	/* 当网络接口处于混杂模式时，会收到不属于本机的包，直接丢弃。
	 * 不尝试分析这些包。
	 */
	if (skb->pkt_type == PACKET_OTHERHOST) {
		dev_core_stats_rx_otherhost_dropped_inc(skb->dev);
		drop_reason = SKB_DROP_REASON_OTHERHOST;
		goto drop;
	}

	// 更新 IP 层入站统计（包计数和字节计数）
	__IP_UPD_PO_STATS(net, IPSTATS_MIB_IN, skb->len);

	// 确保 skb 不被共享。如果其他地方还持有引用，则克隆一份。
	// 后续可能需要修改 skb（如选项处理），所以必须独占。
	skb = skb_share_check(skb, GFP_ATOMIC);
	if (!skb) {
		__IP_INC_STATS(net, IPSTATS_MIB_INDISCARDS);
		goto out;  // 克隆失败，内存不足
	}

	drop_reason = SKB_DROP_REASON_NOT_SPECIFIED;
	// 确保线性区域至少包含完整的 IP 固定头（20 字节）
	if (!pskb_may_pull(skb, sizeof(struct iphdr)))
		goto inhdr_error;

	iph = ip_hdr(skb);  // 获取 IP 头指针

	/*
	 * RFC1122: 3.2.1.2 必须静默丢弃校验和失败的 IP 帧。
	 *
	 * 数据报是否可接受？
	 * 1. 长度至少是 IP 头大小
	 * 2. 版本号为 4
	 * 3. 校验和正确 [后续优化：跳过回环接口的校验]
	 * 4. 总长度字段合理
	 */

	// IP 头长度至少 5 个 32 位字（20 字节），版本必须是 4
	if (iph->ihl < 5 || iph->version != 4)
		goto inhdr_error;

	// 编译时断言：确保 ECN 相关的 MIB 计数器编号连续
	BUILD_BUG_ON(IPSTATS_MIB_ECT1PKTS != IPSTATS_MIB_NOECTPKTS + INET_ECN_ECT_1);
	BUILD_BUG_ON(IPSTATS_MIB_ECT0PKTS != IPSTATS_MIB_NOECTPKTS + INET_ECN_ECT_0);
	BUILD_BUG_ON(IPSTATS_MIB_CEPKTS != IPSTATS_MIB_NOECTPKTS + INET_ECN_CE);
	// 按 ECN 码点统计包数量（用于拥塞监控）
	__IP_ADD_STATS(net,
		       IPSTATS_MIB_NOECTPKTS + (iph->tos & INET_ECN_MASK),
		       max_t(unsigned short, 1, skb_shinfo(skb)->gso_segs));

	// 确保线性区域包含完整的 IP 头（含选项）
	if (!pskb_may_pull(skb, iph->ihl*4))
		goto inhdr_error;

	iph = ip_hdr(skb);  // 重新获取（pskb_may_pull 可能移动了数据）

	// ★ IP 头校验和验证 ★
	// ip_fast_csum 返回 0 表示校验和正确
	if (unlikely(ip_fast_csum((u8 *)iph, iph->ihl)))
		goto csum_error;

	// 获取 IP 数据报总长度（从 IP 头的 tot_len 字段）
	len = iph_totlen(skb, iph);
	if (skb->len < len) {
		// skb 实际数据比 IP 头声称的短 —— 包被截断
		drop_reason = SKB_DROP_REASON_PKT_TOO_SMALL;
		__IP_INC_STATS(net, IPSTATS_MIB_INTRUNCATEDPKTS);
		goto drop;
	} else if (len < (iph->ihl*4))
		// IP 总长度甚至小于 IP 头本身 —— 头部错误
		goto inhdr_error;

	/* 传输介质可能对帧进行了填充（如以太网最小 64 字节）。
	 * 现在我们知道这是 IP 包，可以修剪到实际的 IP 包长度。
	 * 修剪后 skb->len == ntohs(iph->tot_len)。
	 */
	if (pskb_trim_rcv(skb, len)) {
		__IP_INC_STATS(net, IPSTATS_MIB_INDISCARDS);
		goto drop;
	}

	iph = ip_hdr(skb);  // 再次重新获取
	// 设置传输层头偏移（network_header + IP 头长度）
	skb->transport_header = skb->network_header + iph->ihl*4;

	/* 清理 socket 控制块中的残留数据 */
	memset(IPCB(skb), 0, sizeof(struct inet_skb_parm));
	IPCB(skb)->iif = skb->skb_iif;  // 记录入站接口索引

	/* 由于 tproxy（透明代理）的需要，必须在此释放 socket 关联。
	 * 除非 socket 是被预取的（early demux 设置的）。
	 */
	if (!skb_sk_is_prefetched(skb))
		skb_orphan(skb);  // 解除 skb 与 socket 的关联

	return skb;  // 验证通过，返回处理好的 skb

csum_error:
	drop_reason = SKB_DROP_REASON_IP_CSUM;
	__IP_INC_STATS(net, IPSTATS_MIB_CSUMERRORS);  // 校验和错误统计
inhdr_error:
	if (drop_reason == SKB_DROP_REASON_NOT_SPECIFIED)
		drop_reason = SKB_DROP_REASON_IP_INHDR;
	__IP_INC_STATS(net, IPSTATS_MIB_INHDRERRORS);  // 头部错误统计
drop:
	kfree_skb_reason(skb, drop_reason);  // 释放 skb 并记录丢弃原因
out:
	return NULL;  // 返回 NULL 表示包已被丢弃
}

// ============================================================================
// ip_rcv - IP 数据包接收入口点（单包路径）
// ============================================================================
/*
 * ★★★ 这是从网络设备驱动层进入 IPv4 协议栈的入口函数 ★★★
 *
 * 由 net_receive_skb -> deliver_skb 调用（通过 packet_type 注册）。
 * 对应 packet_type.func = ip_rcv，注册在 af_inet.c 中。
 *
 * 流程：
 * 1. ip_rcv_core() —— 基本验证
 * 2. NF_HOOK(PRE_ROUTING) —— netfilter PREROUTING 链（iptables -t raw/mangle/nat）
 * 3. ip_rcv_finish() —— 路由查找和后续处理
 */
int ip_rcv(struct sk_buff *skb, struct net_device *dev, struct packet_type *pt,
	   struct net_device *orig_dev)
{
	struct net *net = dev_net(dev);  // 获取网络命名空间

	skb = ip_rcv_core(skb, net);    // 执行 IP 头验证
	if (skb == NULL)
		return NET_RX_DROP;         // 验证失败，包已丢弃

	// 经过 netfilter PRE_ROUTING 钩子点
	// 这是 iptables 的 PREROUTING 链（raw 表、mangle 表、nat 表的 DNAT）
	return NF_HOOK(NFPROTO_IPV4, NF_INET_PRE_ROUTING,
		       net, NULL, skb, dev, NULL,
		       ip_rcv_finish);  // 通过 netfilter 后调用 ip_rcv_finish
}

// ============================================================================
// ip_sublist_rcv_finish - 批量路径：完成子列表中包的递送
// ============================================================================
/*
 * 遍历已经完成路由查找的 skb 子列表，逐个调用 dst_input 进行分发。
 */
static void ip_sublist_rcv_finish(struct list_head *head)
{
	struct sk_buff *skb, *next;

	list_for_each_entry_safe(skb, next, head, list) {
		skb_list_del_init(skb);  // 从列表中移除
		dst_input(skb);          // 根据路由调用 ip_local_deliver 或 ip_forward
	}
}

// ============================================================================
// ip_extract_route_hint - 提取路由 hint（用于批量包的路由复用）
// ============================================================================
/*
 * 判断当前 skb 的路由结果是否可以作为后续包的 hint。
 * 以下情况不能复用 hint：
 * - 有自定义 FIB 规则（策略路由）
 * - 目的是受限广播地址
 * - 目的是零网络地址
 * - 包需要多路径路由
 */
static struct sk_buff *ip_extract_route_hint(const struct net *net,
					     struct sk_buff *skb)
{
	const struct iphdr *iph = ip_hdr(skb);

	if (fib4_has_custom_rules(net) ||
	    ipv4_is_lbcast(iph->daddr) ||
	    ipv4_is_zeronet(iph->daddr) ||
	    IPCB(skb)->flags & IPSKB_MULTIPATH)
		return NULL;

	return skb;  // 可以作为 hint
}

// ============================================================================
// ip_list_rcv_finish - 批量路径：对一组包执行路由查找和递送
// ============================================================================
/*
 * 批量包处理的后半段。对列表中的每个包执行 ip_rcv_finish_core，
 * 然后按目的路由分组，批量调用 dst_input。
 *
 * 按相同 dst 分组的好处是提高缓存局部性。
 */
static void ip_list_rcv_finish(struct net *net, struct list_head *head)
{
	struct sk_buff *skb, *next, *hint = NULL;
	struct dst_entry *curr_dst = NULL;
	LIST_HEAD(sublist);  // 相同 dst 的包组成的子列表

	list_for_each_entry_safe(skb, next, head, list) {
		struct net_device *dev = skb->dev;
		struct dst_entry *dst;

		skb_list_del_init(skb);

		/* 处理 L3 master 设备（VRF） */
		skb = l3mdev_ip_rcv(skb);
		if (!skb)
			continue;

		// 执行核心处理（路由查找、early demux 等）
		if (ip_rcv_finish_core(net, skb, dev, hint) == NET_RX_DROP)
			continue;

		dst = skb_dst(skb);
		if (curr_dst != dst) {
			// 目的路由变了，提取新的 hint
			hint = ip_extract_route_hint(net, skb);

			/* 派发旧的子列表 */
			if (!list_empty(&sublist))
				ip_sublist_rcv_finish(&sublist);
			/* 开始新的子列表 */
			INIT_LIST_HEAD(&sublist);
			curr_dst = dst;
		}
		list_add_tail(&skb->list, &sublist);
	}
	/* 派发最后一个子列表 */
	ip_sublist_rcv_finish(&sublist);
}

// ============================================================================
// ip_sublist_rcv - 批量路径：对子列表执行 netfilter 和路由
// ============================================================================
/*
 * 对同一设备和网络命名空间的一组包，批量经过 netfilter PRE_ROUTING 链，
 * 然后执行路由查找和递送。
 */
static void ip_sublist_rcv(struct list_head *head, struct net_device *dev,
			   struct net *net)
{
	// 批量经过 netfilter PREROUTING（NF_HOOK_LIST 是批量版本的 NF_HOOK）
	NF_HOOK_LIST(NFPROTO_IPV4, NF_INET_PRE_ROUTING, net, NULL,
		     head, dev, NULL, ip_rcv_finish);
	// netfilter 处理后，执行路由查找和递送
	ip_list_rcv_finish(net, head);
}

// ============================================================================
// ip_list_rcv - IP 数据包批量接收入口（GRO/批量收包路径）
// ============================================================================
/*
 * ★★★ 批量收包的 IPv4 入口函数 ★★★
 *
 * 当 NAPI 一次从网卡收到多个包时，通过此函数批量处理，
 * 比逐个调用 ip_rcv 更高效（减少锁操作、提高缓存命中率）。
 *
 * 处理流程：
 * 1. 对每个包调用 ip_rcv_core 进行基本验证
 * 2. 按 (设备, 网络命名空间) 分组
 * 3. 每组包批量经过 netfilter 和路由查找
 */
void ip_list_rcv(struct list_head *head, struct packet_type *pt,
		 struct net_device *orig_dev)
{
	struct net_device *curr_dev = NULL;
	struct net *curr_net = NULL;
	struct sk_buff *skb, *next;
	LIST_HEAD(sublist);  // 同一设备的包组成的子列表

	list_for_each_entry_safe(skb, next, head, list) {
		struct net_device *dev = skb->dev;
		struct net *net = dev_net(dev);

		skb_list_del_init(skb);

		// 对每个包执行基本验证
		skb = ip_rcv_core(skb, net);
		if (skb == NULL)
			continue;  // 验证失败，跳过

		// 按 (设备, 网络命名空间) 分组
		if (curr_dev != dev || curr_net != net) {
			/* 派发旧的子列表（同一设备的包一起处理） */
			if (!list_empty(&sublist))
				ip_sublist_rcv(&sublist, curr_dev, curr_net);
			/* 开始新的子列表 */
			INIT_LIST_HEAD(&sublist);
			curr_dev = dev;
			curr_net = net;
		}
		list_add_tail(&skb->list, &sublist);
	}
	/* 派发最后一个子列表 */
	if (!list_empty(&sublist))
		ip_sublist_rcv(&sublist, curr_dev, curr_net);
}
