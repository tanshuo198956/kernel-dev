# Linux 中断与 Softirq 架构详解

## 一、中断处理全景图

```
硬件设备产生中断
       │
       ▼
┌──────────────────────────────────────────────────────────────┐
│  CPU 硬件响应                                                 │
│  1. 保存当前寄存器状态                                         │
│  2. 切换到中断栈                                              │
│  3. 跳转到中断向量表 (vectors)                                 │
└──────────────────────┬───────────────────────────────────────┘
                       │
                       ▼
┌──────────────────────────────────────────────────────────────┐
│  上半部 (Top Half / Hardirq)  ← 关中断执行，必须快速完成       │
│                                                              │
│  irq_enter()                                                 │
│    ├─ ct_irq_enter()           通知上下文追踪器               │
│    ├─ __irq_enter_raw()        preempt_count += HARDIRQ_OFFSET│
│    ├─ hrtimer_rearm_deferred() 修复嵌套中断中的 hrtimer        │
│    ├─ tick_irq_enter()         通知 tickless 子系统           │
│    └─ account_hardirq_enter()  统计进入硬中断                 │
│                                                              │
│  → 执行设备驱动的中断处理函数 (ISR)                            │
│    • 读取设备状态、应答中断                                    │
│    • 将耗时工作"标记"到下半部 (raise_softirq 等)               │
│                                                              │
│  irq_exit()                                                  │
│    ├─ account_hardirq_exit()   统计退出硬中断                 │
│    ├─ preempt_count -= HARDIRQ_OFFSET                        │
│    ├─ if (!in_interrupt() && local_softirq_pending())         │
│    │     invoke_softirq() ──→ 触发下半部执行                  │
│    ├─ tick_irq_exit()          通知 tickless                  │
│    ├─ ct_irq_exit()            通知上下文追踪器               │
│    └─ lockdep_hardirq_exit()   lockdep 状态                  │
└──────────────────────┬───────────────────────────────────────┘
                       │
         ┌─────────────┼─────────────┐
         │             │             │
         ▼             ▼             ▼
┌─────────────┐ ┌────────────┐ ┌──────────────┐
│ 直接执行     │ │ 独立栈执行  │ │ 唤醒ksoftirqd │
│ __do_softirq │ │ do_softirq │ │ (线程化)      │
│ (IRQ栈上)    │ │ _own_stack │ │              │
└──────┬──────┘ └─────┬──────┘ └──────┬───────┘
       │               │               │
       └───────────────┼───────────────┘
                       │
                       ▼
┌──────────────────────────────────────────────────────────────┐
│  下半部 (Bottom Half / Softirq)  ← 开中断执行，允许被打断      │
│                                                              │
│  handle_softirqs()  ← 核心处理循环                            │
│    见下方详细流程图                                            │
└──────────────────────────────────────────────────────────────┘
```

## 二、invoke_softirq() 决策逻辑

```
irq_exit() 中检测到 local_softirq_pending() != 0
                    │
                    ▼
            force_irqthreads()?  ← 内核参数 threadirqs
                   │
          ┌────────┴────────┐
          │ NO              │ YES
          ▼                 ▼
  CONFIG_HAVE_IRQ_EXIT    ksoftirqd 存在?
  _ON_IRQ_STACK?              │
     │                  ┌─────┴─────┐
  ┌──┴──┐              │ YES       │ NO
  │YES  │NO            ▼           ▼
  ▼     ▼         wakeup_      __do_softirq()
直接在   切换到     softirqd()   (直接执行)
IRQ栈   独立栈
执行    执行

    __do_softirq()        do_softirq_own_stack()
```

**为什么有三种执行方式？**
- **IRQ 栈直接执行**：中断退出时 IRQ 栈几乎为空，最快
- **独立栈执行**：任务栈可能很深，避免栈溢出
- **ksoftirqd 线程**：强制线程化时使用，可被调度器管理

## 三、handle_softirqs() 核心循环

```
handle_softirqs(bool ksirqd)
       │
       ▼
┌─ 保存状态 ────────────────────────────────────┐
│  end = jiffies + 2ms          (时间上限)      │
│  max_restart = 10             (重启上限)      │
│  current->flags &= ~PF_MEMALLOC              │
│  pending = local_softirq_pending()            │
│  softirq_handle_begin()       (标记进入)      │
└───────────────────────────────────────────────┘
       │
       ▼
┌─ restart: ────────────────────────────────────┐
│  set_softirq_pending(0)   清除待处理位图       │
│  local_irq_enable()       ★ 开中断 ★         │
│                           (允许硬中断嵌套)     │
└───────────────────────────────────────────────┘
       │
       ▼
┌─ while (ffs(pending)) ────────────────────────┐
│                                               │
│  对每个置位的 softirq：                        │
│    ┌─────────────────────────────────────┐    │
│    │  h = &softirq_vec[bit]              │    │
│    │  kstat_incr_softirqs_this_cpu()     │    │
│    │  trace_softirq_entry()              │    │
│    │                                     │    │
│    │  ★ h->action() ★  ← 调用处理函数   │    │
│    │                                     │    │
│    │  trace_softirq_exit()               │    │
│    │  检查 preempt_count 一致性           │    │
│    └─────────────────────────────────────┘    │
│                                               │
└───────────────────────────────────────────────┘
       │
       ▼
┌─ 检查是否需要重启 ────────────────────────────┐
│  local_irq_disable()      ★ 关中断 ★         │
│  pending = local_softirq_pending()            │
│                                               │
│  if (pending) {                               │
│      if (时间未超 2ms                          │
│          && !need_resched()                   │
│          && --max_restart > 0)                │
│          → goto restart    ← 继续处理         │
│      else                                     │
│          → wakeup_softirqd() ← 交给线程      │
│  }                                            │
└───────────────────────────────────────────────┘
       │
       ▼
  恢复状态，返回
```

**关键设计决策：**
- 最多循环 10 次或 2ms → 防止饿死用户态
- 开中断执行 → 允许高优先级硬中断打断
- 超限后唤醒 ksoftirqd → 在进程上下文中继续

## 四、10 种 Softirq 类型及触发路径

```
编号  名称          触发场景                        处理函数
───────────────────────────────────────────────────────────────
 0    HI_SOFTIRQ    高优先级 tasklet               tasklet_hi_action()
 1    TIMER_SOFTIRQ 定时器到期                     run_timer_softirq()
 2    NET_TX_SOFTIRQ 网络发包队列                   net_tx_action()
 3    NET_RX_SOFTIRQ 网卡收包 (NAPI)               net_rx_action()
 4    BLOCK_SOFTIRQ  块设备完成                     blk_done_softirq()
 5    IRQ_POLL_SOFTIRQ IRQ 轮询                    irq_poll_softirq()
 6    TASKLET_SOFTIRQ 普通 tasklet                 tasklet_action()
 7    SCHED_SOFTIRQ  调度器负载均衡                  run_rebalance_domains()
 8    HRTIMER_SOFTIRQ 高精度定时器                  hrtimer_run_softirq()
 9    RCU_SOFTIRQ    RCU 回调处理                   rcu_core_si()
```

**优先级规则：** 编号越小优先级越高（ffs 从低位扫描）

## 五、Softirq 触发流程

```
设备驱动 / 内核子系统
        │
        │ raise_softirq(NET_RX_SOFTIRQ)
        │ 或 raise_softirq_irqoff(nr)
        │ 或 __raise_softirq_irqoff(nr)
        │
        ▼
┌────────────────────────────────────────┐
│  or_softirq_pending(1UL << nr)         │
│  → 设置 per-CPU 的待处理位图           │
└────────────────────┬───────────────────┘
                     │
                     ▼
            当前在中断上下文?
              │           │
              │YES        │NO
              ▼           ▼
         什么都不做    wakeup_softirqd()
         (irq_exit    (确保尽快得到处理)
          时会处理)
```

## 六、ksoftirqd 内核线程

```
每个 CPU 一个: ksoftirqd/0, ksoftirqd/1, ...

spawn_ksoftirqd()  ← early_initcall 启动
       │
       ▼
┌─────────────────────────────────────────────┐
│  ksoftirqd 主循环 (smpboot 框架管理)         │
│                                             │
│  while (!kthread_should_stop()) {           │
│      if (!ksoftirqd_should_run())           │
│          schedule();  ← 睡眠等待唤醒        │
│                                             │
│      run_ksoftirqd():                       │
│          local_irq_disable();               │
│          if (local_softirq_pending())       │
│              handle_softirqs(true);         │
│          local_irq_enable();                │
│          cond_resched();                    │
│  }                                          │
└─────────────────────────────────────────────┘
```

**什么时候用 ksoftirqd？**
1. handle_softirqs() 超过 2ms 或 10 次重启
2. force_irqthreads 模式下所有 softirq
3. local_bh_enable() 时发现待处理且不可抢占

## 七、local_bh_disable / enable 机制

```
task A 执行路径：

    local_bh_disable()
    ┌──────────────────────────────────────┐
    │  preempt_count += SOFTIRQ_DISABLE_OFFSET (= 2*SOFTIRQ_OFFSET)
    │  → softirq_count() != 0             │
    │  → in_softirq() == true             │
    │  → softirq 不会在此 CPU 执行         │
    │                                      │
    │  ... 临界区代码 ...                   │
    │  (保护不被 softirq 处理函数打断)      │
    │                                      │
    └──────────────────────────────────────┘
    local_bh_enable()
        ├─ preempt_count -= SOFTIRQ_DISABLE_OFFSET
        ├─ 检查 local_softirq_pending()
        └─ 如果有待处理 → do_softirq()
```

**为什么 SOFTIRQ_DISABLE_OFFSET = 2 * SOFTIRQ_OFFSET？**
```
preempt_count 布局:
┌────────┬──────────┬───────────┬──────────┐
│PREEMPT │ SOFTIRQ  │  HARDIRQ  │   NMI    │
│ 0-7    │  8-15    │  16-19    │  20      │
└────────┴──────────┴───────────┴──────────┘

SOFTIRQ_OFFSET          = 1 << 8  = 0x100  (正在服务 softirq)
SOFTIRQ_DISABLE_OFFSET  = 2 << 8  = 0x200  (BH 被禁用)

这样可以区分：
  softirq_count() == SOFTIRQ_OFFSET         → 正在执行 softirq
  softirq_count() == SOFTIRQ_DISABLE_OFFSET → 只是禁用了 BH
  softirq_count() == 3 * SOFTIRQ_OFFSET     → 嵌套禁用
```

## 八、完整时序：网卡收包到用户空间

```
时间 ─────────────────────────────────────────────────────→

网卡 DMA 完成，触发中断
  │
  ▼
┌─ Hardirq (关中断) ──────────────────────────────┐
│  网卡驱动 ISR:                                   │
│    napi_schedule()                               │
│      → __raise_softirq_irqoff(NET_RX_SOFTIRQ)   │
│                                                  │
│  耗时: < 几微秒                                   │
└──────────────────────────────────────────────────┘
  │
  ▼ irq_exit() → invoke_softirq()
  │
┌─ Softirq (开中断) ──────────────────────────────┐
│  net_rx_action():                                │
│    napi_poll()                                   │
│      → 驱动的 poll 函数                           │
│        → napi_gro_receive()                      │
│          → netif_receive_skb()                   │
│            → ip_rcv()        ← IP 层             │
│              → tcp_v4_rcv()  ← TCP 层            │
│                → sk_data_ready()                 │
│                  → 唤醒阻塞在 recv() 的进程       │
│                                                  │
│  耗时: 微秒~毫秒级                                │
└──────────────────────────────────────────────────┘
  │
  ▼ 调度器选中用户进程
  │
┌─ 用户空间 ──────────────────────────────────────┐
│  recv() / read() 系统调用返回数据                 │
└──────────────────────────────────────────────────┘
```

## 九、RT vs 非 RT 内核的关键差异

```
                    非 RT 内核                    RT 内核
──────────────────────────────────────────────────────────────
softirq 执行位置    中断退出时直接执行              ksoftirqd 线程中
BH disable 机制     preempt_count                 per-CPU lock + per-task count
可抢占性            softirq 不可被抢占             softirq (在线程中) 可被抢占
local_bh_disable    直接增加 preempt_count         获取本地锁 + migrate_disable
invoke_softirq      直接执行或切栈                 只唤醒 ksoftirqd
延迟特性            不确定性较高                    确定性延迟（适合实时系统）
```

## 十、Tasklet 生命周期

```
┌─────────────────────────────────────────────────────────┐
│  tasklet_setup(&my_tasklet, my_callback)                │
│    state=0, count=0 (已启用), callback=my_callback      │
└────────────────────────┬────────────────────────────────┘
                         │
                         ▼
┌─────────────────────────────────────────────────────────┐
│  tasklet_schedule(&my_tasklet)                          │
│    → 设置 TASKLET_STATE_SCHED                           │
│    → 加入 per-CPU tasklet_vec 链表                      │
│    → raise_softirq_irqoff(TASKLET_SOFTIRQ)             │
└────────────────────────┬────────────────────────────────┘
                         │
                         ▼ softirq 执行时
┌─────────────────────────────────────────────────────────┐
│  tasklet_action() → tasklet_action_common()             │
│                                                         │
│  对链表中每个 tasklet:                                   │
│    tasklet_trylock()   → 设置 TASKLET_STATE_RUN         │
│    检查 count == 0     → 确认已启用                      │
│    tasklet_clear_sched() → 清除 SCHED 状态              │
│    t->callback(t)      → ★ 执行回调 ★                  │
│    tasklet_unlock()    → 清除 RUN 状态                  │
│                                                         │
│  如果 trylock 失败 (另一 CPU 在跑):                      │
│    放回链表尾部，重新触发 softirq                         │
└────────────────────────┬────────────────────────────────┘
                         │
                         ▼
┌─────────────────────────────────────────────────────────┐
│  tasklet_kill(&my_tasklet)                              │
│    → 等待 SCHED 位可获取（不再被调度）                    │
│    → 等待 RUN 位清除（执行完毕）                         │
│    → 清除 SCHED 状态                                    │
└─────────────────────────────────────────────────────────┘
```

**Tasklet 保证：** 同一个 tasklet 不会在多个 CPU 上并发执行（TASKLET_STATE_RUN 锁保证）

## 十一、调试断点建议

| 调试目标 | 建议断点 | 用途 |
|----------|----------|------|
| 观察 softirq 触发 | `raise_softirq` | 谁触发了哪种 softirq |
| 观察 softirq 执行 | `handle_softirqs` | softirq 处理主循环入口 |
| 网络收包入口 | `netif_receive_skb` | 数据包进入协议栈 |
| ICMP 处理 | `icmp_rcv` | ping 包处理 |
| softirq 溢出到线程 | `wakeup_softirqd` | 何时从中断上下文转到线程 |
| tasklet 执行 | `tasklet_action_common` | tasklet 运行时 |
| 中断进入 | `irq_enter_rcu` | 硬中断开始 |
| 中断退出 | `__irq_exit_rcu` | 硬中断结束 + softirq 触发点 |

在 VS Code 中设置断点后，在 QEMU shell 中执行 `ping 127.0.0.1`，
观察调用栈可以完整追踪从硬中断到 softirq 到协议栈的全过程。
