// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ====================================================================
 * net/ipv4/icmp.c —— ICMP 协议层实现（带中文注解，仅保留关键函数）
 * ====================================================================
 *
 * 【整体概述】
 *
 * ICMP (Internet Control Message Protocol) 是 IP 层的辅助协议，用于：
 *   1. 差错报告：目的不可达、超时、参数错误等
 *   2. 信息查询：ping (echo request/reply)、时间戳等
 *
 * 【ping 工作流程 (端到端)】
 *
 *   发送端 (ping 命令):
 *     用户空间 ping → socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP)
 *       → ping_sendmsg() → ip_append_data() + ip_push_pending_frames()
 *       → 构造 ICMP_ECHO (type=8) 报文 → IP 层发送
 *
 *   接收端 (内核处理):
 *     网卡收包 → IP 层 → ip_local_deliver() → 协议分发
 *       → icmp_rcv()                          ← ICMP 收包总入口
 *         → icmp_pointers[ICMP_ECHO].handler  ← 查分发表
 *           = icmp_echo()                     ← 处理 echo request
 *             → icmp_reply()                  ← 构造并发送 echo reply
 *
 *   发送端收到回复:
 *     icmp_rcv() → 识别 ICMP_ECHOREPLY (type=0)
 *       → ping_rcv() → 送到用户空间 socket
 *
 * 【ICMP 类型分发机制】
 *
 *   icmp_pointers[] 数组是核心分发表，以 ICMP type 为索引：
 *     - type 0 (ECHOREPLY)    → ping_rcv        (送到 ping socket)
 *     - type 3 (DEST_UNREACH) → icmp_unreach    (通知传输层)
 *     - type 5 (REDIRECT)     → icmp_redirect   (更新路由)
 *     - type 8 (ECHO)         → icmp_echo       (回复 ping)
 *     - type 11 (TIME_EXCEED) → icmp_unreach    (通知传输层)
 *     - 其他未知类型           → icmp_discard    (静默丢弃)
 *
 * 【发送 ICMP 差错报文】
 *
 *   当 IP/TCP/UDP 处理出错时：
 *     协议栈各层 → icmp_send() / __icmp_send()
 *       → 限速检查 (全局 + 每目的地)
 *       → 路由查找
 *       → 构造 ICMP 错误报文 (携带原始报文头)
 *       → icmp_push_reply() → ip_push_pending_frames()
 *
 * 【关键限速机制】
 *
 *   - icmpv4_global_allow(): 全局令牌桶，sysctl_icmp_msgs_per_sec
 *   - icmpv4_xrlim_allow(): 每目的地限速，防止 ICMP 风暴
 *   - 避免对 ICMP 错误报文回复 ICMP 错误（防止无限循环）
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/types.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/fcntl.h>
#include <linux/nospec.h>
#include <linux/socket.h>
#include <linux/in.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/netdevice.h>
#include <linux/string.h>
#include <linux/netfilter_ipv4.h>
#include <linux/slab.h>
#include <net/flow.h>
#include <net/snmp.h>
#include <net/ip.h>
#include <net/route.h>
#include <net/protocol.h>
#include <net/icmp.h>
#include <net/tcp.h>
#include <net/udp.h>
#include <net/raw.h>
#include <net/ping.h>
#include <linux/skbuff.h>
#include <net/sock.h>
#include <linux/errno.h>
#include <linux/timer.h>
#include <linux/init.h>
#include <linux/uaccess.h>
#include <net/checksum.h>
#include <net/xfrm.h>
#include <net/inet_common.h>
#include <net/ip_fib.h>
#include <net/l3mdev.h>
#include <net/addrconf.h>
#include <net/inet_dscp.h>

// ======================== 数据结构定义 ========================

/*
 * ICMP 报文构建参数块
 * 用于在 icmp_echo/icmp_send 等函数中传递构建 ICMP 报文所需的信息
 */
struct icmp_bxm {
	struct sk_buff *skb;       // 关联的 skb（原始报文或要发送的报文）
	int offset;                // 数据在 skb 中的偏移
	int data_len;              // 数据长度

	struct {
		struct icmphdr icmph;  // ICMP 头部（type, code, checksum 等）
		__be32	       times[3]; // 时间戳（用于 ICMP_TIMESTAMP）
	} data;
	int head_len;              // ICMP 头部长度

	/* 回复选项（IP Options），flexible-array 必须放最后 */
	struct ip_options_rcu replyopts;
};

/*
 * ICMP 目的不可达的 errno 映射表
 * 将 ICMP 不可达子码映射为 socket 层 errno，供传输层报告给应用
 */
const struct icmp_err icmp_err_convert[] = {
	{ .errno = ENETUNREACH,   .fatal = 0, },  /* ICMP_NET_UNREACH */
	{ .errno = EHOSTUNREACH,  .fatal = 0, },  /* ICMP_HOST_UNREACH */
	{ .errno = ENOPROTOOPT,   .fatal = 1, },  /* ICMP_PROT_UNREACH */
	{ .errno = ECONNREFUSED,  .fatal = 1, },  /* ICMP_PORT_UNREACH */
	{ .errno = EMSGSIZE,      .fatal = 0, },  /* ICMP_FRAG_NEEDED */
	{ .errno = EOPNOTSUPP,    .fatal = 0, },  /* ICMP_SR_FAILED */
	{ .errno = ENETUNREACH,   .fatal = 1, },  /* ICMP_NET_UNKNOWN */
	{ .errno = EHOSTDOWN,     .fatal = 1, },  /* ICMP_HOST_UNKNOWN */
	{ .errno = ENONET,        .fatal = 1, },  /* ICMP_HOST_ISOLATED */
	{ .errno = ENETUNREACH,   .fatal = 1, },  /* ICMP_NET_ANO */
	{ .errno = EHOSTUNREACH,  .fatal = 1, },  /* ICMP_HOST_ANO */
	{ .errno = ENETUNREACH,   .fatal = 0, },  /* ICMP_NET_UNR_TOS */
	{ .errno = EHOSTUNREACH,  .fatal = 0, },  /* ICMP_HOST_UNR_TOS */
	{ .errno = EHOSTUNREACH,  .fatal = 1, },  /* ICMP_PKT_FILTERED */
	{ .errno = EHOSTUNREACH,  .fatal = 1, },  /* ICMP_PREC_VIOLATION */
	{ .errno = EHOSTUNREACH,  .fatal = 1, },  /* ICMP_PREC_CUTOFF */
};

/*
 * ICMP 控制结构——分发表的元素类型
 */
struct icmp_control {
	enum skb_drop_reason (*handler)(struct sk_buff *skb);  // 处理函数
	short   error;  // 是否为错误类报文（1=错误类，不能对其再回复错误）
};

// 前向声明分发表（定义在文件末尾）
static const struct icmp_control icmp_pointers[NR_ICMP_TYPES+1];

// 每 CPU 一个 ICMP 发送 socket（避免锁竞争）
static DEFINE_PER_CPU(struct sock *, ipv4_icmp_sk);

// ... 省略: icmp_xmit_lock/unlock, 限速函数, icmp_out_count, icmp_glue_bits ...

// ======================== icmp_reply: 发送 ICMP 回复 ========================

/**
 * icmp_reply - 发送 ICMP 回复报文
 * @icmp_param: ICMP 报文构建参数（已填好 type/code/data）
 * @skb:        触发回复的入站报文
 *
 * 用于 icmp_echo() 和 icmp_timestamp() 等需要回复的场景。
 * 流程：检查限速 → 获取发送 socket → 路由查找 → 发送
 *
 * 与 __icmp_send() 的区别：
 *   - icmp_reply() 用于回复请求（如 ping reply），目的地址是请求者
 *   - __icmp_send() 用于主动报告错误，目的地址是原始报文的源地址
 */
static void icmp_reply(struct icmp_bxm *icmp_param, struct sk_buff *skb)
{
	struct rtable *rt = skb_rtable(skb);
	struct net *net = dev_net_rcu(rt->dst.dev);
	bool apply_ratelimit = false;
	struct ipcm_cookie ipc;
	struct flowi4 fl4;
	struct sock *sk;
	__be32 daddr, saddr;
	u32 mark = IP4_REPLY_MARK(net, skb->mark);
	int type = icmp_param->data.icmph.type;
	int code = icmp_param->data.icmph.code;

	// 复制原始报文的 IP 选项到回复中
	if (ip_options_echo(net, &icmp_param->replyopts.opt, skb))
		return;

	/* 禁用软中断：限速和 socket 锁都需要 */
	local_bh_disable();

	/* 全局限速检查：icmp_msgs_per_sec 是否耗尽 */
	if (!icmpv4_global_allow(net, type, code, &apply_ratelimit))
		goto out_bh_enable;

	// 获取当前 CPU 的 ICMP 发送 socket
	sk = icmp_xmit_lock(net);
	if (!sk)
		goto out_bh_enable;

	icmp_param->data.icmph.checksum = 0;

	// 设置 IP 层参数
	ipcm_init(&ipc);
	ipc.tos = ip_hdr(skb)->tos;           // 保持原始 TOS
	ipc.sockc.mark = mark;
	daddr = ipc.addr = ip_hdr(skb)->saddr; // 目的地址 = 请求者的源地址
	saddr = fib_compute_spec_dst(skb);      // 源地址 = 本机最合适的地址

	// 处理 IP 源路由选项
	if (icmp_param->replyopts.opt.optlen) {
		ipc.opt = &icmp_param->replyopts;
		if (ipc.opt->opt.srr)
			daddr = icmp_param->replyopts.opt.faddr;
	}

	// 构建流信息，查找路由
	memset(&fl4, 0, sizeof(fl4));
	fl4.daddr = daddr;
	fl4.saddr = saddr;
	fl4.flowi4_mark = mark;
	fl4.flowi4_uid = sock_net_uid(net, NULL);
	fl4.flowi4_dscp = ip4h_dscp(ip_hdr(skb));
	fl4.flowi4_proto = IPPROTO_ICMP;
	fl4.flowi4_oif = l3mdev_master_ifindex(skb->dev);
	security_skb_classify_flow(skb, flowi4_to_flowi_common(&fl4));
	rt = ip_route_output_key(net, &fl4);
	if (IS_ERR(rt))
		goto out_unlock;

	// 通过每目的地限速检查后，真正发送回复
	if (icmpv4_xrlim_allow(net, rt, &fl4, type, code, apply_ratelimit))
		icmp_push_reply(sk, icmp_param, &fl4, &ipc, &rt);
	ip_rt_put(rt);
out_unlock:
	icmp_xmit_unlock(sk);
out_bh_enable:
	local_bh_enable();
}

// ... 省略: icmp_get_route_lookup_dev, icmp_route_lookup ...
// ... 省略: ICMP 扩展对象相关函数 (RFC 4884) ...

// ======================== __icmp_send: 发送 ICMP 错误报文 ========================

/**
 * __icmp_send - 发送 ICMP 错误报文的核心函数
 * @skb_in: 触发错误的原始报文
 * @type:   ICMP 类型（如 ICMP_DEST_UNREACH）
 * @code:   ICMP 子码（如 ICMP_PORT_UNREACH）
 * @info:   额外信息（如 FRAG_NEEDED 时为 MTU）
 * @parm:   IP 层参数
 *
 * 当协议栈处理报文出错时调用此函数通知对端。
 * 典型调用者：
 *   - ip_forward(): 转发失败 → DEST_UNREACH
 *   - tcp_v4_err(): 连接被拒 → PORT_UNREACH
 *   - ip_expire(): 分片超时 → TIME_EXCEEDED
 *
 * 关键安全规则：
 *   1. 不对广播/多播报文回复错误
 *   2. 不对 ICMP 错误报文回复错误（防循环）
 *   3. 只对第一个分片回复错误
 *   4. 全局 + 每目的地双重限速
 *   5. RFC 1812: 错误报文最大 576 字节
 */
void __icmp_send(struct sk_buff *skb_in, int type, int code, __be32 info,
		 const struct inet_skb_parm *parm)
{
	DEFINE_RAW_FLEX(struct icmp_bxm, icmp_param, replyopts.opt.__data,
			IP_OPTIONS_DATA_FIXED_SIZE);
	struct iphdr *iph;
	int room;
	struct rtable *rt = skb_rtable(skb_in);
	bool apply_ratelimit = false;
	struct sk_buff *ext_skb;
	struct ipcm_cookie ipc;
	struct flowi4 fl4;
	__be32 saddr;
	u8  tos;
	u32 mark;
	struct net *net;
	struct sock *sk;

	if (!rt)
		return;

	rcu_read_lock();

	if (rt->dst.dev)
		net = dev_net_rcu(rt->dst.dev);
	else if (skb_in->dev)
		net = dev_net_rcu(skb_in->dev);
	else
		goto out;

	/*
	 * 找到原始 IP 头并验证合法性
	 */
	iph = ip_hdr(skb_in);

	if ((u8 *)iph < skb_in->head ||
	    (skb_network_header(skb_in) + sizeof(*iph)) >
	    skb_tail_pointer(skb_in))
		goto out;

	/* 规则1: 不对物理广播/多播回复 */
	if (skb_in->pkt_type != PACKET_HOST)
		goto out;

	/* 规则1: 不对路由层面的广播/多播回复 */
	if (rt->rt_flags & (RTCF_BROADCAST | RTCF_MULTICAST))
		goto out;

	/* 规则3: 只对第一个分片回复（非零偏移的分片不回复） */
	if (iph->frag_off & htons(IP_OFFSET))
		goto out;

	/*
	 * 规则2: 不对 ICMP 错误报文回复 ICMP 错误
	 * 如果当前要发的是错误类型，检查原始报文是否也是 ICMP 错误
	 */
	if (icmp_pointers[type].error) {
		if (iph->protocol == IPPROTO_ICMP) {
			u8 _inner_type, *itp;

			itp = skb_header_pointer(skb_in,
						 skb_network_header(skb_in) +
						 (iph->ihl << 2) +
						 offsetof(struct icmphdr, type) -
						 skb_in->data,
						 sizeof(_inner_type),
						 &_inner_type);
			if (!itp)
				goto out;

			/* 未知 ICMP 类型视为错误类型 */
			if (*itp > NR_ICMP_TYPES ||
			    icmp_pointers[*itp].error)
				goto out;  // 原始是错误报文，不再回复
		}
	}

	/* 规则4: 全局限速（回环设备除外） */
	local_bh_disable();
	if (!(skb_in->dev && (skb_in->dev->flags&IFF_LOOPBACK)) &&
	      !icmpv4_global_allow(net, type, code, &apply_ratelimit))
		goto out_bh_enable;

	sk = icmp_xmit_lock(net);
	if (!sk)
		goto out_bh_enable;

	/*
	 * 确定源地址：
	 *   - 如果报文是发给本机的(RTCF_LOCAL)，用目的地址
	 *   - 否则根据 sysctl 决定用入接口地址还是出接口地址
	 */
	saddr = iph->daddr;
	if (!(rt->rt_flags & RTCF_LOCAL)) {
		struct net_device *dev = NULL;

		rcu_read_lock();
		if (rt_is_input_route(rt) &&
		    READ_ONCE(net->ipv4.sysctl_icmp_errors_use_inbound_ifaddr))
			dev = dev_get_by_index_rcu(net, parm->iif ? parm->iif :
						   inet_iif(skb_in));

		if (dev)
			saddr = inet_select_addr(dev, iph->saddr, RT_SCOPE_LINK);
		else
			saddr = 0;
		rcu_read_unlock();
	}

	// 错误报文使用原始 TOS + 网际控制优先级
	tos = icmp_pointers[type].error ? (RT_TOS(iph->tos) |
					   IPTOS_PREC_INTERNETCONTROL) :
					   iph->tos;
	mark = IP4_REPLY_MARK(net, skb_in->mark);

	if (__ip_options_echo(net, &icmp_param->replyopts.opt, skb_in,
			      &parm->opt))
		goto out_unlock;

	/*
	 * 构造 ICMP 头部
	 */
	icmp_param->data.icmph.type	 = type;
	icmp_param->data.icmph.code	 = code;
	icmp_param->data.icmph.un.gateway = info;  // 对于 FRAG_NEEDED，这里是 MTU
	icmp_param->data.icmph.checksum	 = 0;
	icmp_param->skb	  = skb_in;
	icmp_param->offset = skb_network_offset(skb_in);
	ipcm_init(&ipc);
	ipc.tos = tos;
	ipc.addr = iph->saddr;  // 发回给原始报文的发送者
	ipc.opt = &icmp_param->replyopts;
	ipc.sockc.mark = mark;

	// 路由查找
	rt = icmp_route_lookup(net, &fl4, skb_in, iph, saddr,
			       inet_dsfield_to_dscp(tos), mark, type, code,
			       icmp_param);
	if (IS_ERR(rt))
		goto out_unlock;

	if (rt->rt_flags & (RTCF_BROADCAST | RTCF_MULTICAST))
		goto ende;

	/* 规则4: 每目的地限速 */
	if (!icmpv4_xrlim_allow(net, rt, &fl4, type, code, apply_ratelimit))
		goto ende;

	/*
	 * RFC 规则5: 错误报文不超过 576 字节
	 * 包含尽可能多的原始报文数据（至少包含原始 IP 头）
	 */
	room = dst4_mtu(&rt->dst);
	if (room > 576)
		room = 576;
	room -= sizeof(struct iphdr) + icmp_param->replyopts.opt.optlen;
	room -= sizeof(struct icmphdr);
	if (room <= (int)sizeof(struct iphdr))
		goto ende;

	// RFC 4884 扩展对象（如接口信息）
	ext_skb = icmp_ext_append(net, skb_in, &icmp_param->data.icmph, room,
				  parm->iif);
	if (ext_skb)
		icmp_param->skb = ext_skb;

	icmp_param->data_len = icmp_param->skb->len - icmp_param->offset;
	if (icmp_param->data_len > room)
		icmp_param->data_len = room;
	icmp_param->head_len = sizeof(struct icmphdr);

	// 确保有源地址（避免 0.0.0.0）
	if (!fl4.saddr)
		fl4.saddr = htonl(INADDR_DUMMY);

	trace_icmp_send(skb_in, type, code);

	// 发送！
	icmp_push_reply(sk, icmp_param, &fl4, &ipc, &rt);

	if (ext_skb)
		consume_skb(ext_skb);
ende:
	ip_rt_put(rt);
out_unlock:
	icmp_xmit_unlock(sk);
out_bh_enable:
	local_bh_enable();
out:
	rcu_read_unlock();
}
EXPORT_SYMBOL(__icmp_send);

// ... 省略: icmp_ndo_send (NAT 场景下的 ICMP 发送封装) ...

// ======================== icmp_socket_deliver: 将错误通知传输层 ========================

/**
 * icmp_socket_deliver - 将 ICMP 错误信息传递给上层协议
 * @skb:  ICMP 报文（data 指向原始 IP 头）
 * @info: 错误信息（如 MTU 值）
 *
 * 从 ICMP 错误报文中提取原始报文的协议号，
 * 然后调用对应传输层协议的 err_handler：
 *   - TCP: tcp_v4_err() → 通知 socket 连接出错
 *   - UDP: udp_err() → 通知 socket 目的不可达
 */
static void icmp_socket_deliver(struct sk_buff *skb, u32 info)
{
	const struct iphdr *iph = (const struct iphdr *)skb->data;
	const struct net_protocol *ipprot;
	int protocol = iph->protocol;

	// 确保能读到 IP 头 + 8 字节传输层头（端口号等）
	if (!pskb_may_pull(skb, iph->ihl * 4 + 8))
		goto out;

	if (protocol == IPPROTO_RAW)
		goto out;

	// 先通知 RAW socket
	raw_icmp_error(skb, protocol, info);

	// 再通知传输层协议的错误处理函数
	ipprot = rcu_dereference(inet_protos[protocol]);
	if (ipprot && ipprot->err_handler)
		ipprot->err_handler(skb, info);
	return;

out:
	__ICMP_INC_STATS(dev_net_rcu(skb->dev), ICMP_MIB_INERRORS);
}

// ======================== icmp_unreach: 处理不可达/超时/参数错误 ========================

/*
 * 处理 ICMP_DEST_UNREACH, ICMP_TIME_EXCEEDED, ICMP_QUENCH, ICMP_PARAMETERPROB
 *
 * 这些都是"错误通知"类 ICMP，内部携带引起错误的原始报文头。
 * 处理逻辑：解析子码 → 统计 → 通过 icmp_socket_deliver() 通知传输层。
 */
static enum skb_drop_reason icmp_unreach(struct sk_buff *skb)
{
	enum skb_drop_reason reason = SKB_NOT_DROPPED_YET;
	const struct iphdr *iph;
	struct icmphdr *icmph;
	struct net *net;
	u32 info = 0;

	net = skb_dst_dev_net_rcu(skb);

	/* 检查报文是否包含完整的原始 IP 头 */
	if (!pskb_may_pull(skb, sizeof(struct iphdr)))
		goto out_err;

	icmph = icmp_hdr(skb);
	iph   = (const struct iphdr *)skb->data;  // 指向被嵌入的原始 IP 头

	if (iph->ihl < 5) {  /* 畸形头部，丢弃 */
		reason = SKB_DROP_REASON_IP_INHDR;
		goto out_err;
	}

	switch (icmph->type) {
	case ICMP_DEST_UNREACH:
		switch (icmph->code & 15) {
		case ICMP_NET_UNREACH:
		case ICMP_HOST_UNREACH:
		case ICMP_PROT_UNREACH:
		case ICMP_PORT_UNREACH:
			break;
		case ICMP_FRAG_NEEDED:
			/*
			 * 路径 MTU 发现（PMTUD）的关键消息
			 * 对端返回"需要分片但设了 DF"，携带下一跳 MTU
			 */
			switch (READ_ONCE(net->ipv4.sysctl_ip_no_pmtu_disc)) {
			default:
				net_dbg_ratelimited("%pI4: fragmentation needed and DF set\n",
						    &iph->daddr);
				break;
			case 2:
				goto out;  // 忽略 PMTU 消息
			case 3:
				if (!icmp_tag_validation(iph->protocol))
					goto out;
				fallthrough;
			case 0:
				info = ntohs(icmph->un.frag.mtu);  // 提取 MTU 值
			}
			break;
		case ICMP_SR_FAILED:
			net_dbg_ratelimited("%pI4: Source Route Failed\n",
					    &iph->daddr);
			break;
		default:
			break;
		}
		if (icmph->code > NR_ICMP_UNREACH)
			goto out;
		break;
	case ICMP_PARAMETERPROB:
		info = ntohl(icmph->un.gateway) >> 24;  // 提取出错参数位置
		break;
	case ICMP_TIME_EXCEEDED:
		__ICMP_INC_STATS(net, ICMP_MIB_INTIMEEXCDS);
		if (icmph->code == ICMP_EXC_FRAGTIME)
			goto out;  // 分片重组超时，不通知传输层
		break;
	}

	/*
	 * RFC 1122: 必须将不可达/超时消息传递给传输层
	 */

	/* 检查是否是伪造的对广播地址的错误通知 */
	if (!READ_ONCE(net->ipv4.sysctl_icmp_ignore_bogus_error_responses) &&
	    inet_addr_type_dev_table(net, skb->dev, iph->daddr) == RTN_BROADCAST) {
		net_warn_ratelimited("%pI4 sent an invalid ICMP type %u, code %u error to a broadcast: %pI4 on %s\n",
				     &ip_hdr(skb)->saddr,
				     icmph->type, icmph->code,
				     &iph->daddr, skb->dev->name);
		goto out;
	}

	// 将错误信息传递给传输层协议（TCP/UDP 等）
	icmp_socket_deliver(skb, info);

out:
	return reason;
out_err:
	__ICMP_INC_STATS(net, ICMP_MIB_INERRORS);
	return reason ?: SKB_DROP_REASON_NOT_SPECIFIED;
}

// ... 省略: icmp_redirect (处理路由重定向) ...

// ======================== icmp_echo: 处理 ping 请求 ========================

/*
 * 处理 ICMP_ECHO ("ping") 和 ICMP_EXT_ECHO ("PROBE") 请求
 *
 * RFC 1122: 3.2.2.6 必须有 echo 服务回复 ICMP echo 请求
 * RFC 1122: 3.2.2.6 请求中的数据必须原样包含在回复中
 * RFC 1812: 4.3.3.6 应有配置选项静默忽略 echo 请求
 *
 * 这是 ping 的核心：收到 type=8 (ECHO)，回复 type=0 (ECHOREPLY)
 */
static enum skb_drop_reason icmp_echo(struct sk_buff *skb)
{
	DEFINE_RAW_FLEX(struct icmp_bxm, icmp_param, replyopts.opt.__data,
			IP_OPTIONS_DATA_FIXED_SIZE);
	struct net *net;

	net = skb_dst_dev_net_rcu(skb);

	// sysctl: net.ipv4.icmp_echo_ignore_all = 1 时忽略所有 ping
	if (READ_ONCE(net->ipv4.sysctl_icmp_echo_ignore_all))
		return SKB_NOT_DROPPED_YET;

	// 构建回复参数：复制原始 ICMP 头和数据
	icmp_param->data.icmph	   = *icmp_hdr(skb);
	icmp_param->skb		   = skb;
	icmp_param->offset	   = 0;
	icmp_param->data_len	   = skb->len;      // 保留请求中的全部数据
	icmp_param->head_len	   = sizeof(struct icmphdr);

	// 关键：将 type 从 ECHO(8) 改为 ECHOREPLY(0)
	if (icmp_param->data.icmph.type == ICMP_ECHO)
		icmp_param->data.icmph.type = ICMP_ECHOREPLY;
	else if (!icmp_build_probe(skb, &icmp_param->data.icmph))
		return SKB_NOT_DROPPED_YET;  // PROBE 构建失败

	// 发送回复
	icmp_reply(icmp_param, skb);
	return SKB_NOT_DROPPED_YET;
}

// ... 省略: icmp_build_probe (RFC 8335 Extended Echo), icmp_timestamp ...

// ======================== icmp_rcv: ICMP 收包总入口 ========================

/**
 * icmp_rcv - ICMP 协议收包入口
 * @skb: 收到的 ICMP 报文
 *
 * 由 IP 层 ip_local_deliver_finish() 通过 inet_protos[IPPROTO_ICMP] 分发调用。
 *
 * 处理流程：
 *   1. IPsec 策略检查
 *   2. 校验和验证
 *   3. 剥离 ICMP 头部
 *   4. 特殊处理：ECHOREPLY → ping_rcv() 直接送用户空间
 *   5. 通用分发：icmp_pointers[type].handler(skb)
 *
 * 这个函数是所有入站 ICMP 报文的第一站。
 */
int icmp_rcv(struct sk_buff *skb)
{
	enum skb_drop_reason reason = SKB_DROP_REASON_NOT_SPECIFIED;
	struct rtable *rt = skb_rtable(skb);
	struct net *net = dev_net_rcu(rt->dst.dev);
	struct icmphdr *icmph;

	// IPsec/XFRM 策略检查
	if (!xfrm4_policy_check(NULL, XFRM_POLICY_IN, skb)) {
		struct sec_path *sp = skb_sec_path(skb);
		int nh;

		if (!(sp && sp->xvec[sp->len - 1]->props.flags &
				 XFRM_STATE_ICMP)) {
			reason = SKB_DROP_REASON_XFRM_POLICY;
			goto drop;
		}

		if (!pskb_may_pull(skb, sizeof(*icmph) + sizeof(struct iphdr)))
			goto drop;

		nh = skb_network_offset(skb);
		skb_set_network_header(skb, sizeof(*icmph));

		if (!xfrm4_policy_check_reverse(NULL, XFRM_POLICY_IN, skb)) {
			reason = SKB_DROP_REASON_XFRM_POLICY;
			goto drop;
		}

		skb_set_network_header(skb, nh);
	}

	// 统计：收到的 ICMP 报文总数
	__ICMP_INC_STATS(net, ICMP_MIB_INMSGS);

	// 校验和验证
	if (skb_checksum_simple_validate(skb))
		goto csum_error;

	// 剥离 ICMP 头部，skb->data 现在指向 ICMP payload
	if (!pskb_pull(skb, sizeof(*icmph)))
		goto error;

	icmph = icmp_hdr(skb);

	// 按类型统计
	ICMPMSGIN_INC_STATS(net, icmph->type);

	/* 特殊处理：ICMP Extended Echo (type=42)，不在分发表范围内 */
	if (icmph->type == ICMP_EXT_ECHO) {
		reason = icmp_echo(skb);
		goto reason_check;
	}

	/*
	 * 广播/多播处理：
	 * - ECHO/TIMESTAMP 到广播地址可通过 sysctl 忽略
	 * - 其他错误类 ICMP 不应发到广播地址
	 */
	if (rt->rt_flags & (RTCF_BROADCAST | RTCF_MULTICAST)) {
		if ((icmph->type == ICMP_ECHO ||
		     icmph->type == ICMP_TIMESTAMP) &&
		    READ_ONCE(net->ipv4.sysctl_icmp_echo_ignore_broadcasts)) {
			reason = SKB_DROP_REASON_INVALID_PROTO;
			goto error;
		}
		if (icmph->type != ICMP_ECHO &&
		    icmph->type != ICMP_TIMESTAMP &&
		    icmph->type != ICMP_ADDRESS &&
		    icmph->type != ICMP_ADDRESSREPLY) {
			reason = SKB_DROP_REASON_INVALID_PROTO;
			goto error;
		}
	}

	/*
	 * ECHOREPLY (type=0): ping 的回复
	 * 直接送到 ping socket，不走分发表
	 */
	if (icmph->type == ICMP_EXT_ECHOREPLY ||
	    icmph->type == ICMP_ECHOREPLY) {
		reason = ping_rcv(skb);
		return reason ? NET_RX_DROP : NET_RX_SUCCESS;
	}

	/*
	 * RFC 1122: 未知 ICMP 类型必须静默丢弃
	 * NR_ICMP_TYPES = 18（最高已知类型号）
	 */
	if (icmph->type > NR_ICMP_TYPES) {
		reason = SKB_DROP_REASON_UNHANDLED_PROTO;
		goto error;
	}

	/*
	 * ★ 核心分发：根据 ICMP type 调用对应的处理函数 ★
	 * 例如 type=8(ECHO) → icmp_echo()
	 *      type=3(DEST_UNREACH) → icmp_unreach()
	 */
	reason = icmp_pointers[icmph->type].handler(skb);

reason_check:
	if (!reason)  {
		consume_skb(skb);
		return NET_RX_SUCCESS;
	}

drop:
	kfree_skb_reason(skb, reason);
	return NET_RX_DROP;
csum_error:
	reason = SKB_DROP_REASON_ICMP_CSUM;
	__ICMP_INC_STATS(net, ICMP_MIB_CSUMERRORS);
error:
	__ICMP_INC_STATS(net, ICMP_MIB_INERRORS);
	goto drop;
}

// ... 省略: ip_icmp_error_rfc4884_validate, ip_icmp_error_rfc4884, icmp_err ...

// ======================== icmp_pointers[]: ICMP 类型分发表 ========================

/*
 * ICMP 控制数组——核心分发表
 * 以 ICMP type 为索引，决定每种 ICMP 报文的处理方式。
 *
 * .handler: 处理函数指针
 * .error:   标记为错误类报文（不能对错误类 ICMP 再回复错误 ICMP）
 *
 * 常见 ICMP 类型:
 *   Type 0  = Echo Reply        (ping 回复)
 *   Type 3  = Destination Unreachable (目的不可达)
 *   Type 4  = Source Quench     (源抑制，已废弃)
 *   Type 5  = Redirect          (路由重定向)
 *   Type 8  = Echo Request      (ping 请求)
 *   Type 11 = Time Exceeded     (TTL 超时 / 分片超时)
 *   Type 12 = Parameter Problem (参数错误)
 *   Type 13 = Timestamp Request (时间戳请求)
 */
static const struct icmp_control icmp_pointers[NR_ICMP_TYPES + 1] = {
	[ICMP_ECHOREPLY] = {         // Type 0: ping 回复 → 送到 ping socket
		.handler = ping_rcv,
	},
	[1] = {                      // Type 1: 保留（未分配）
		.handler = icmp_discard,
		.error = 1,
	},
	[2] = {                      // Type 2: 保留（未分配）
		.handler = icmp_discard,
		.error = 1,
	},
	[ICMP_DEST_UNREACH] = {      // Type 3: 目的不可达 → 通知传输层
		.handler = icmp_unreach,
		.error = 1,
	},
	[ICMP_SOURCE_QUENCH] = {     // Type 4: 源抑制（已废弃，但仍需处理）
		.handler = icmp_unreach,
		.error = 1,
	},
	[ICMP_REDIRECT] = {          // Type 5: 路由重定向 → 更新路由缓存
		.handler = icmp_redirect,
		.error = 1,
	},
	[6] = {                      // Type 6: 保留
		.handler = icmp_discard,
		.error = 1,
	},
	[7] = {                      // Type 7: 保留
		.handler = icmp_discard,
		.error = 1,
	},
	[ICMP_ECHO] = {              // Type 8: ping 请求 → 回复 echo reply
		.handler = icmp_echo,
	},
	[9] = {                      // Type 9: Router Advertisement
		.handler = icmp_discard,
		.error = 1,
	},
	[10] = {                     // Type 10: Router Solicitation
		.handler = icmp_discard,
		.error = 1,
	},
	[ICMP_TIME_EXCEEDED] = {     // Type 11: TTL 超时 → 通知传输层
		.handler = icmp_unreach,
		.error = 1,
	},
	[ICMP_PARAMETERPROB] = {     // Type 12: 参数错误 → 通知传输层
		.handler = icmp_unreach,
		.error = 1,
	},
	[ICMP_TIMESTAMP] = {         // Type 13: 时间戳请求 → 回复时间戳
		.handler = icmp_timestamp,
	},
	[ICMP_TIMESTAMPREPLY] = {    // Type 14: 时间戳回复
		.handler = icmp_discard,
	},
	[ICMP_INFO_REQUEST] = {      // Type 15: 信息请求（已废弃）
		.handler = icmp_discard,
	},
	[ICMP_INFO_REPLY] = {        // Type 16: 信息回复（已废弃）
		.handler = icmp_discard,
	},
	[ICMP_ADDRESS] = {           // Type 17: 地址掩码请求（已废弃）
		.handler = icmp_discard,
	},
	[ICMP_ADDRESSREPLY] = {      // Type 18: 地址掩码回复（已废弃）
		.handler = icmp_discard,
	},
};

// ======================== 初始化 ========================

static int __net_init icmp_sk_init(struct net *net)
{
	/* ICMP 行为控制参数（均可通过 sysctl 调整） */
	net->ipv4.sysctl_icmp_echo_ignore_all = 0;        // 是否忽略所有 ping
	net->ipv4.sysctl_icmp_echo_enable_probe = 0;      // 是否启用 Extended Echo
	net->ipv4.sysctl_icmp_echo_ignore_broadcasts = 1; // 忽略广播 ping

	net->ipv4.sysctl_icmp_ignore_bogus_error_responses = 1; // 忽略伪造错误

	/*
	 * 全局限速配置：
	 *   ratelimit: 令牌桶间隔
	 *   ratemask:  哪些类型受限速（bit 位图）
	 *     默认限速: type 3(不可达), 4(源抑制), 11(超时), 12(参数错误)
	 *     0x1818 = bit3 + bit4 + bit11 + bit12
	 */
	net->ipv4.sysctl_icmp_ratelimit = 1 * HZ;
	net->ipv4.sysctl_icmp_ratemask = 0x1818;
	net->ipv4.sysctl_icmp_errors_use_inbound_ifaddr = 0;
	net->ipv4.sysctl_icmp_msgs_per_sec = 10000;
	net->ipv4.sysctl_icmp_msgs_burst = 10000;

	return 0;
}
