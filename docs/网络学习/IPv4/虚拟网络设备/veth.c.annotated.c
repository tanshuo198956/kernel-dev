/*
 * veth.c 关键函数注释版
 * 源文件: drivers/net/veth.c
 *
 * veth (Virtual Ethernet) 是成对出现的虚拟网络设备。
 * 核心思想: 一端发送的包直接出现在另一端的接收队列中。
 */

#include <linux/netdevice.h>
// ... 省略其他头文件 ...

#define DRV_NAME    "veth"
#define VETH_RING_SIZE  256   // XDP 模式下的环形缓冲区大小

/*
 * veth 私有数据结构 —— 每个 veth 设备都有一份
 * 通过 netdev_priv(dev) 获取
 */
struct veth_priv {
    struct net_device __rcu *peer;    // 指向对端设备 (RCU 保护, 支持并发读)
    atomic64_t              dropped;  // 丢包计数
    struct bpf_prog         *_xdp_prog; // XDP 程序
    struct veth_rq          *rq;      // 接收队列 (XDP/NAPI 用)
    unsigned int            requested_headroom;
};

// ... 省略 ethtool, 统计等辅助函数 ...

/*
 * veth_forward_skb - 将 skb 转发给对端设备
 *
 * 这是数据跨越 veth pair 的核心桥梁:
 * 1. __dev_forward_skb: 清理 skb 的路由缓存, 调用 eth_type_trans 设置协议
 * 2. 如果对端有 XDP 程序: 走 veth_xdp_rx (放入 ptr_ring)
 *    否则: 走 __netif_rx (标准接收路径)
 */
static int veth_forward_skb(struct net_device *dev, struct sk_buff *skb,
                            struct veth_rq *rq, bool xdp)
{
    return __dev_forward_skb(dev, skb) ?: xdp ?
        veth_xdp_rx(rq, skb) :
        __netif_rx(skb);
}

/*
 * ============================================================
 * veth_xmit - veth 设备的发送函数 (ndo_start_xmit)
 * ============================================================
 *
 * 当协议栈从 veth 一端发包时, 此函数被调用。
 * 它做的事情很简单: 找到对端设备, 把包"注入"对端的接收路径。
 *
 * 数据流:
 *   发送端协议栈 → dev_queue_xmit(veth0)
 *       → veth_xmit(skb, veth0)
 *           → 找到 peer = veth1
 *           → veth_forward_skb(veth1, skb)
 *               → __netif_rx(skb)  ← skb 现在属于 veth1 的接收路径
 *       → veth1 的协议栈处理收到的包
 */
static netdev_tx_t veth_xmit(struct sk_buff *skb, struct net_device *dev)
{
    struct veth_priv *rcv_priv, *priv = netdev_priv(dev);
    struct veth_rq *rq = NULL;
    struct net_device *rcv;
    int length = skb->len;
    bool use_napi = false;
    int rxq;

    rcu_read_lock();
    /* 通过 RCU 安全地获取对端设备指针
     * 对端可能正在被删除 (veth_dellink), 所以必须用 RCU */
    rcv = rcu_dereference(priv->peer);
    if (unlikely(!rcv) || !pskb_may_pull(skb, ETH_HLEN)) {
        /* 对端不存在或包太短 → 丢弃 */
        kfree_skb(skb);
        goto drop;
    }

    /* 确定接收队列号, 检查是否启用 NAPI/GRO */
    rcv_priv = netdev_priv(rcv);
    rxq = skb_get_queue_mapping(skb);
    if (rxq < rcv->real_num_rx_queues) {
        rq = &rcv_priv->rq[rxq];
        /* 如果对端挂了 XDP 程序或开启了 GRO, 走 NAPI 路径 */
        use_napi = rcu_access_pointer(rq->napi) &&
                   veth_skb_is_eligible_for_gro(dev, rcv, skb);
    }

    skb_tx_timestamp(skb);  // 记录发送时间戳

    /* 核心: 将 skb 转发给对端设备 rcv
     * veth_forward_skb 内部:
     *   1. __dev_forward_skb → skb_scrub_packet + eth_type_trans
     *      清理 skb 上一跳的路由等信息, 设置 skb->dev = rcv
     *   2. __netif_rx 或 veth_xdp_rx → 送入对端接收处理
     */
    int ret = veth_forward_skb(rcv, skb, rq, use_napi);

    switch (ret) {
    case NET_RX_SUCCESS:
        /* 发送成功, 更新统计 */
        if (!use_napi)
            dev_sw_netstats_tx_add(dev, 1, length);
        else
            __veth_xdp_flush(rq);  // 唤醒 NAPI 处理
        break;
    case NET_RX_DROP:
drop:
        atomic64_inc(&priv->dropped);
        break;
    // ... 省略 NETDEV_TX_BUSY 处理 (qdisc 反压场景) ...
    }
    rcu_read_unlock();
    return ret;
}

// ... 省略 XDP, 统计, ethtool 等函数 ...

/*
 * veth_netdev_ops - veth 设备的操作表
 * 注册给内核, 告诉协议栈 veth 设备支持哪些操作
 */
static const struct net_device_ops veth_netdev_ops = {
    .ndo_init            = veth_dev_init,       // 分配 per-queue 资源
    .ndo_open            = veth_open,           // ip link set up 时调用
    .ndo_stop            = veth_close,          // ip link set down
    .ndo_start_xmit      = veth_xmit,          // ← 发包核心函数
    .ndo_get_stats64     = veth_get_stats64,    // 读取收发统计
    .ndo_set_rx_mode     = veth_set_multicast_list,
    .ndo_set_mac_address = eth_mac_addr,
    .ndo_get_iflink      = veth_get_iflink,     // 返回对端 ifindex
    .ndo_bpf             = veth_xdp,            // XDP 程序挂载
    .ndo_xdp_xmit        = veth_ndo_xdp_xmit,  // XDP 重定向发送
    .ndo_get_peer_dev    = veth_peer_dev,       // 获取对端 net_device
};

/*
 * ============================================================
 * veth_setup - veth 设备初始化 (alloc_netdev 时调用)
 * ============================================================
 *
 * 设置 veth 设备的基本属性。在设备分配时由 rtnl_create_link 调用。
 * 这里不涉及 pair 的关联, 只是单个设备的初始化。
 */
static void veth_setup(struct net_device *dev)
{
    /* 设置以太网默认值: MTU=1500, 广播地址, 头部长度等 */
    ether_setup(dev);

    /* veth 特有的标志位 */
    dev->priv_flags &= ~IFF_TX_SKB_SHARING; // 禁止 skb 共享 (发送后 skb 属于对端)
    dev->priv_flags |= IFF_LIVE_ADDR_CHANGE;// 允许运行时改 MAC
    dev->priv_flags |= IFF_NO_QUEUE;        // 默认无队列 (noqueue qdisc)
    dev->priv_flags |= IFF_PHONY_HEADROOM;  // headroom 由软件管理
    dev->priv_flags |= IFF_DISABLE_NETPOLL; // 不支持 netpoll
    dev->lltx = true;                       // 无锁发送 (lockless tx)

    /* 注册操作表 */
    dev->netdev_ops = &veth_netdev_ops;
    dev->ethtool_ops = &veth_ethtool_ops;

    /* 功能特性: 支持 scatter-gather, 校验和卸载, GSO 等
     * 因为是纯软件设备, 这些"卸载"实际上是告诉协议栈不用做额外处理 */
    dev->features |= VETH_FEATURES;
    dev->hw_features = VETH_FEATURES;
    dev->hw_enc_features = VETH_FEATURES;

    dev->needs_free_netdev = true;          // unregister 时自动释放
    dev->priv_destructor = veth_dev_free;   // 释放 per-queue 资源
    dev->max_mtu = ETH_MAX_MTU;             // 最大 MTU = 65535

    netif_set_tso_max_size(dev, GSO_MAX_SIZE);
}

/*
 * ============================================================
 * veth_newlink - 创建 veth pair (响应 ip link add type veth)
 * ============================================================
 *
 * 用户执行: ip link add veth0 type veth peer name veth1
 * 内核路径: rtnetlink → rtnl_newlink() → veth_link_ops.newlink → 此函数
 *
 * 核心任务:
 * 1. 创建 peer 设备
 * 2. 注册两个设备
 * 3. 互相关联 (priv->peer 指向对方)
 */
static int veth_newlink(struct net_device *dev,
                        struct rtnl_newlink_params *params,
                        struct netlink_ext_ack *extack)
{
    /* peer_net: 对端设备的目标 namespace (可跨 ns 创建) */
    struct net *peer_net = rtnl_newlink_peer_net(params);
    struct nlattr **data = params->data;
    struct nlattr **tb = params->tb;
    struct net_device *peer;
    struct veth_priv *priv;
    char ifname[IFNAMSIZ];
    int err;

    // ... 省略 netlink 属性解析 (获取 peer 的名称、MAC 等配置) ...

    /*
     * 第一步: 创建并注册 peer 设备
     * rtnl_create_link 分配 net_device + 调用 veth_setup
     */
    if (/* 用户指定了 peer 名称 */) {
        nla_strscpy(ifname, tbp[IFLA_IFNAME], IFNAMSIZ);
    } else {
        snprintf(ifname, IFNAMSIZ, DRV_NAME "%%d"); // 自动编号: veth0, veth1...
    }

    peer = rtnl_create_link(peer_net, ifname, name_assign_type,
                            &veth_link_ops, tbp, extack);
    if (IS_ERR(peer))
        return PTR_ERR(peer);

    if (!tbp[IFLA_ADDRESS])
        eth_hw_addr_random(peer);   // 未指定 MAC 则随机生成

    err = register_netdevice(peer); // 注册 peer 到内核
    if (err < 0)
        goto err_register_peer;

    veth_disable_gro(peer);         // 默认关闭 GRO
    netif_carrier_off(peer);        // 初始状态: carrier off

    /*
     * 第二步: 注册 dev 自身
     */
    if (tb[IFLA_ADDRESS] == NULL)
        eth_hw_addr_random(dev);    // dev 也随机 MAC

    err = register_netdevice(dev);
    if (err < 0)
        goto err_register_dev;

    netif_carrier_off(dev);

    /*
     * 第三步: 建立双向关联 ← 这是 veth pair 的核心
     *
     * 两个设备通过 priv->peer 互相指向对方:
     *   veth0->priv->peer = veth1
     *   veth1->priv->peer = veth0
     *
     * 使用 rcu_assign_pointer 因为 veth_xmit 中用 rcu_dereference 读取
     */
    priv = netdev_priv(dev);
    rcu_assign_pointer(priv->peer, peer);   // dev 的 peer 指向 peer
    veth_init_queues(dev, tb);

    priv = netdev_priv(peer);
    rcu_assign_pointer(priv->peer, dev);    // peer 的 peer 指向 dev
    veth_init_queues(peer, tb);

    veth_disable_gro(dev);
    veth_set_xdp_features(dev);
    veth_set_xdp_features(peer);

    return 0;

err_register_dev:
    /* 注册 dev 失败 → 反注册已注册的 peer */
err_configure_peer:
    unregister_netdevice(peer);
    return err;

err_register_peer:
    free_netdev(peer);
    return err;
}

/*
 * rtnl_link_ops 注册 — 告诉内核 "veth" 类型设备如何创建和销毁
 */
static struct rtnl_link_ops veth_link_ops = {
    .kind       = DRV_NAME,              // "veth" — ip link add type veth
    .priv_size  = sizeof(struct veth_priv),
    .setup      = veth_setup,            // 设备初始化
    .validate   = veth_validate,         // 参数校验
    .newlink    = veth_newlink,          // 创建 pair
    .dellink    = veth_dellink,          // 删除 pair (两端同时删)
    .policy     = veth_policy,
    .maxtype    = VETH_INFO_MAX,
    .get_link_net = veth_get_link_net,   // 获取对端 namespace
};

/*
 * 模块初始化: 注册 veth link_ops 到 rtnetlink
 */
static __init int veth_init(void)
{
    return rtnl_link_register(&veth_link_ops);
}
module_init(veth_init);
