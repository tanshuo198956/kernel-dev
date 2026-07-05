// SPDX-License-Identifier: GPL-2.0-only
/*
 *	linux/kernel/softirq.c
 *
 *	Copyright (C) 1992 Linus Torvalds
 *
 *	Rewritten. Old one was good in 2.2, but in 2.3 it was immoral. --ANK (990903)
 *	重写版本。旧版在 2.2 内核中表现良好，但在 2.3 中已不可接受。--ANK (990903)
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt  // 定义打印格式前缀，输出时自动加模块名

#include <linux/export.h>          // EXPORT_SYMBOL 宏，导出符号供模块使用
#include <linux/kernel_stat.h>     // 内核统计信息（CPU 使用率等）
#include <linux/interrupt.h>       // 中断相关定义（softirq、tasklet、IRQ）
#include <linux/init.h>            // __init 等初始化宏
#include <linux/local_lock.h>      // 本地锁（per-CPU 锁）
#include <linux/mm.h>              // 内存管理
#include <linux/notifier.h>        // 通知链机制
#include <linux/percpu.h>          // per-CPU 变量定义
#include <linux/cpu.h>             // CPU 热插拔相关
#include <linux/freezer.h>         // 进程冻结（休眠/挂起）
#include <linux/kthread.h>         // 内核线程
#include <linux/rcupdate.h>        // RCU (Read-Copy-Update) 机制
#include <linux/ftrace.h>          // 函数追踪
#include <linux/smp.h>             // SMP（多处理器）支持
#include <linux/smpboot.h>         // SMP 启动辅助
#include <linux/tick.h>            // 时钟滴答管理
#include <linux/irq.h>             // 硬件中断
#include <linux/wait_bit.h>        // 基于位的等待队列
#include <linux/workqueue.h>       // 工作队列

#include <asm/softirq_stack.h>     // 架构相关的 softirq 栈定义

#define CREATE_TRACE_POINTS        // 创建 tracepoint（追踪点）定义
#include <trace/events/irq.h>      // IRQ 相关的追踪事件

/*
 * 设计说明：
 * - 没有共享变量，所有数据都是 CPU 本地的
 * - 如果 softirq 需要串行化，让它用自己的自旋锁来实现
 * - 即使 softirq 是串行化的，也只标记本地 CPU 来执行
 *   因此我们得到一种弱 CPU 绑定的效果
 *   尽管还不清楚这是否会带来更好的局部性
 *
 * 举例：
 * - NET RX softirq：多线程的，不需要全局串行化
 * - NET TX softirq：踢动软件网络设备队列，逻辑上按设备串行化，
 *   但这种串行化对公共代码不可见
 * - Tasklets：相对于自身串行化
 */

#ifndef __ARCH_IRQ_STAT
DEFINE_PER_CPU_ALIGNED(irq_cpustat_t, irq_stat);  // 定义每 CPU 对齐的中断统计结构
EXPORT_PER_CPU_SYMBOL(irq_stat);                   // 导出符号供模块使用
#endif

// softirq 动作向量表，每种 softirq 类型一个条目，SMP 缓存行对齐以避免伪共享
static struct softirq_action softirq_vec[NR_SOFTIRQS] __cacheline_aligned_in_smp;

// 每 CPU 的 ksoftirqd 内核线程指针
DEFINE_PER_CPU(struct task_struct *, ksoftirqd);

// softirq 编号到名称的映射表，用于调试输出
const char * const softirq_to_name[NR_SOFTIRQS] = {
	"HI",       // 0: 高优先级 tasklet
	"TIMER",    // 1: 定时器
	"NET_TX",   // 2: 网络发送
	"NET_RX",   // 3: 网络接收
	"BLOCK",    // 4: 块设备
	"IRQ_POLL", // 5: IRQ 轮询
	"TASKLET",  // 6: 普通 tasklet
	"SCHED",    // 7: 调度器
	"HRTIMER",  // 8: 高精度定时器
	"RCU"       // 9: RCU 回调处理
};

/*
 * 我们不能在这里无限循环以避免饿死用户空间，
 * 但也不想引入最坏情况 1/HZ 的延迟给待处理事件，
 * 所以让调度器来平衡 softirq 的负载。
 */
static void wakeup_softirqd(void)
{
	// 中断已禁用：不需要停止抢占
	struct task_struct *tsk = __this_cpu_read(ksoftirqd);  // 读取当前 CPU 的 ksoftirqd 线程指针

	if (tsk)                    // 如果线程存在
		wake_up_process(tsk);   // 唤醒 ksoftirqd 线程
}

#ifdef CONFIG_TRACE_IRQFLAGS
DEFINE_PER_CPU(int, hardirqs_enabled);            // 每 CPU 硬中断启用状态标志
DEFINE_PER_CPU(int, hardirq_context);             // 每 CPU 硬中断上下文计数
EXPORT_PER_CPU_SYMBOL_GPL(hardirqs_enabled);      // GPL 导出
EXPORT_PER_CPU_SYMBOL_GPL(hardirq_context);       // GPL 导出
#endif

/*
 * SOFTIRQ_OFFSET 用法说明：
 *
 * 在非 RT 内核上 'count' 是抢占计数器；
 * 在 RT 内核上这同时适用于每 CPU 计数器和 task::softirqs_disabled_cnt。
 *
 * - 进入或离开 softirq 处理时，count 变化 SOFTIRQ_OFFSET
 * - local_bh_disable 或 local_bh_enable 时，count 变化 SOFTIRQ_DISABLE_OFFSET (= 2 * SOFTIRQ_OFFSET)
 *
 * 这让我们能区分：当前是否正在处理 softirq，还是只是禁用了 BH（下半部）
 */

#ifdef CONFIG_PREEMPT_RT  // ========== 实时抢占内核的实现 ==========

/*
 * RT 内核在 task::softirqs_disabled_cnt 和每 CPU 的 softirq_ctrl::cnt 中
 * 记录 BH 禁用区段。这是必要的，以便允许在 softirq 禁用区段中的任务被抢占。
 *
 * 每任务计数器用于 softirq_count()、in_softirq() 和 in_serving_softirqs()，
 * 因为这些计数只在持有 softirq_ctrl::lock 的任务正在运行时有效。
 *
 * 每 CPU 计数器防止在持有 softirq 禁用区段的任务被抢占或阻塞时
 * 无意义地唤醒 ksoftirqd。
 */
struct softirq_ctrl {
	local_lock_t	lock;  // 本地锁，保护 softirq 控制状态
	int		cnt;           // BH 禁用计数
};

// 每 CPU 的 softirq 控制结构，初始化本地锁
static DEFINE_PER_CPU(struct softirq_ctrl, softirq_ctrl) = {
	.lock	= INIT_LOCAL_LOCK(softirq_ctrl.lock),
};

#ifdef CONFIG_DEBUG_LOCK_ALLOC
// lockdep 锁类定义，用于死锁检测
static struct lock_class_key bh_lock_key;
struct lockdep_map bh_lock_map = {
	.name			= "local_bh",                // 锁名称
	.key			= &bh_lock_key,              // 锁类 key
	.wait_type_outer	= LD_WAIT_FREE,          // 外层等待类型：无等待
	.wait_type_inner	= LD_WAIT_CONFIG,        // 内层等待类型：PREEMPT_RT 使 BH 可抢占
	.lock_type		= LD_LOCK_PERCPU,            // 锁类型：per-CPU
};
EXPORT_SYMBOL_GPL(bh_lock_map);
#endif

/**
 * local_bh_blocked() - 在空闲时检查 BH 处理是否被阻塞
 *
 * 如果每 CPU softirq::cnt 为 0 返回 false，否则返回 true。
 *
 * 这从空闲任务调用，防止 softirq 待处理的假阳性警告，
 * 当持有 softirq_ctrl::lock 的任务是 CPU 上唯一运行的任务
 * 并且阻塞在其他锁上时会出现这种情况。
 */
bool local_bh_blocked(void)
{
	return __this_cpu_read(softirq_ctrl.cnt) != 0;  // 检查当前 CPU 的 BH 禁用计数
}

// 禁用本地下半部（BH），RT 版本
void __local_bh_disable_ip(unsigned long ip, unsigned int cnt)
{
	unsigned long flags;   // 保存中断标志
	int newcnt;            // 新的计数值

	WARN_ON_ONCE(in_hardirq());  // 在硬中断中调用是 BUG，发出警告

	lock_map_acquire_read(&bh_lock_map);  // lockdep：标记获取 BH 锁（读模式）

	/* 任务首次进入 BH 禁用区段？ */
	if (!current->softirq_disable_cnt) {
		if (preemptible()) {  // 如果当前可抢占
			if (IS_ENABLED(CONFIG_PREEMPT_RT_NEEDS_BH_LOCK))
				local_lock(&softirq_ctrl.lock);  // 获取本地锁
			else
				migrate_disable();  // 禁止 CPU 迁移

			/* 满足 RCU 下半部需求 */
			rcu_read_lock();  // 进入 RCU 读侧临界区
		} else {
			// 不可抢占时，softirq_ctrl.cnt 应该为 0
			DEBUG_LOCKS_WARN_ON(this_cpu_read(softirq_ctrl.cnt));
		}
	}

	/*
	 * 追踪每 CPU 的 softirq 禁用状态。
	 * 在 RT 上这是每 CPU 状态，允许 BH 禁用区段被抢占。
	 */
	if (IS_ENABLED(CONFIG_PREEMPT_RT_NEEDS_BH_LOCK)) {
		newcnt = this_cpu_add_return(softirq_ctrl.cnt, cnt);  // 原子加并返回新值
		/*
		 * 将结果反映到任务状态，防止本地锁递归，
		 * 并使 softirq_count() 等函数正常工作。
		 */
		current->softirq_disable_cnt = newcnt;

		// 如果是首次禁用，通知 lockdep
		if (IS_ENABLED(CONFIG_TRACE_IRQFLAGS) && newcnt == cnt) {
			raw_local_irq_save(flags);       // 保存并禁用中断
			lockdep_softirqs_off(ip);        // 通知 lockdep softirq 关闭
			raw_local_irq_restore(flags);    // 恢复中断
		}
	} else {
		bool sirq_dis = false;

		if (!current->softirq_disable_cnt)
			sirq_dis = true;  // 标记这是首次禁用

		this_cpu_add(softirq_ctrl.cnt, cnt);       // 增加每 CPU 计数
		current->softirq_disable_cnt += cnt;       // 增加每任务计数
		WARN_ON_ONCE(current->softirq_disable_cnt < 0);  // 溢出检查

		if (IS_ENABLED(CONFIG_TRACE_IRQFLAGS) && sirq_dis) {
			raw_local_irq_save(flags);
			lockdep_softirqs_off(ip);
			raw_local_irq_restore(flags);
		}
	}
}
EXPORT_SYMBOL(__local_bh_disable_ip);  // 导出供模块使用

// 启用本地下半部（内部辅助函数），RT 版本
static void __local_bh_enable(unsigned int cnt, bool unlock)
{
	unsigned long flags;
	bool sirq_en = false;   // 标记是否完全重新启用 softirq
	int newcnt;

	if (IS_ENABLED(CONFIG_PREEMPT_RT_NEEDS_BH_LOCK)) {
		// 一致性检查：任务计数应等于 CPU 计数
		DEBUG_LOCKS_WARN_ON(current->softirq_disable_cnt !=
				    this_cpu_read(softirq_ctrl.cnt));
		if (softirq_count() == cnt)
			sirq_en = true;  // 即将完全启用 softirq
	} else {
		if (current->softirq_disable_cnt == cnt)
			sirq_en = true;
	}

	// 如果完全重新启用，通知 lockdep
	if (IS_ENABLED(CONFIG_TRACE_IRQFLAGS) && sirq_en) {
		raw_local_irq_save(flags);
		lockdep_softirqs_on(_RET_IP_);   // 通知 lockdep softirq 开启
		raw_local_irq_restore(flags);
	}

	if (IS_ENABLED(CONFIG_PREEMPT_RT_NEEDS_BH_LOCK)) {
		newcnt = this_cpu_sub_return(softirq_ctrl.cnt, cnt);  // 原子减并返回
		current->softirq_disable_cnt = newcnt;

		if (!newcnt && unlock) {          // 计数归零且需要解锁
			rcu_read_unlock();            // 离开 RCU 读侧临界区
			local_unlock(&softirq_ctrl.lock);  // 释放本地锁
		}
	} else {
		current->softirq_disable_cnt -= cnt;
		this_cpu_sub(softirq_ctrl.cnt, cnt);
		if (unlock && !current->softirq_disable_cnt) {
			migrate_enable();   // 允许 CPU 迁移
			rcu_read_unlock();  // 离开 RCU 临界区
		} else {
			WARN_ON_ONCE(current->softirq_disable_cnt < 0);
		}
	}
}

// 启用本地下半部（外部接口），RT 版本
void __local_bh_enable_ip(unsigned long ip, unsigned int cnt)
{
	bool preempt_on = preemptible();  // 记录当前是否可抢占
	unsigned long flags;
	u32 pending;
	int curcnt;

	WARN_ON_ONCE(in_hardirq());       // 不应在硬中断中调用
	lockdep_assert_irqs_enabled();    // 断言中断已启用

	lock_map_release(&bh_lock_map);   // lockdep：标记释放 BH 锁

	local_irq_save(flags);            // 保存并禁用中断
	if (IS_ENABLED(CONFIG_PREEMPT_RT_NEEDS_BH_LOCK))
		curcnt = this_cpu_read(softirq_ctrl.cnt);
	else
		curcnt = current->softirq_disable_cnt;

	/*
	 * 如果这不是重新启用软中断（嵌套禁用），
	 * 没必要尝试运行待处理的 softirq。
	 */
	if (curcnt != cnt)
		goto out;

	pending = local_softirq_pending();  // 读取待处理的 softirq 位图
	if (!pending)
		goto out;  // 没有待处理的 softirq

	/*
	 * 如果从非可抢占上下文调用，唤醒 softirq 守护线程。
	 */
	if (!preempt_on) {
		wakeup_softirqd();  // 唤醒 ksoftirqd
		goto out;
	}

	/*
	 * 调整 softirq 计数到 SOFTIRQ_OFFSET，
	 * 使 in_serving_softirq() 返回 true。
	 */
	cnt = SOFTIRQ_OFFSET;
	__local_bh_enable(cnt, false);  // 先启用 BH（不解锁）
	__do_softirq();                 // 执行 softirq 处理

out:
	__local_bh_enable(cnt, preempt_on);  // 完成启用
	local_irq_restore(flags);            // 恢复中断
}
EXPORT_SYMBOL(__local_bh_enable_ip);

/*
 * 从 ksoftirqd_run() 中在中断禁用区段外部调用，
 * 获取每 CPU 本地锁以实现重入保护。
 */
static inline void ksoftirqd_run_begin(void)
{
	__local_bh_disable_ip(_RET_IP_, SOFTIRQ_OFFSET);  // 禁用 BH
	local_irq_disable();                               // 禁用中断
}

/* ksoftirqd_run_begin() 的对应操作 */
static inline void ksoftirqd_run_end(void)
{
	/* 与 ksoftirqd_run_begin() 中的 lock_map_acquire_read() 配对 */
	lock_map_release(&bh_lock_map);            // 释放 lockdep 映射
	__local_bh_enable(SOFTIRQ_OFFSET, true);   // 启用 BH
	WARN_ON_ONCE(in_interrupt());              // 不应仍在中断上下文
	local_irq_enable();                        // 启用中断
}

// RT 内核的 softirq_handle_begin/end 为空操作（由 ksoftirqd_run 处理）
static inline void softirq_handle_begin(void) { }
static inline void softirq_handle_end(void) { }

// 判断是否应该唤醒 ksoftirqd
static inline bool should_wake_ksoftirqd(void)
{
	return !this_cpu_read(softirq_ctrl.cnt);  // 只有 BH 未被禁用时才唤醒
}

// RT 内核的 invoke_softirq：只唤醒 ksoftirqd，不直接执行
static inline void invoke_softirq(void)
{
	if (should_wake_ksoftirqd())
		wakeup_softirqd();
}

#define SCHED_SOFTIRQ_MASK	BIT(SCHED_SOFTIRQ)  // 调度 softirq 的位掩码

/*
 * flush_smp_call_function_queue() 可以在函数调用中触发软中断。
 * 在 RT 内核上这是不希望的，已知的功能在块层（RT 上已禁用）
 * 和调度器的空闲负载均衡中。
 * 如果触发了之前未挂起的软中断，对非 SCHED_SOFTIRQ 的情况发出警告。
 */
void do_softirq_post_smp_call_flush(unsigned int was_pending)
{
	unsigned int is_pending = local_softirq_pending();  // 当前待处理的 softirq

	if (unlikely(was_pending != is_pending)) {  // 如果有新的 softirq 被触发
		// 只允许新增 SCHED_SOFTIRQ，其他的发出警告
		WARN_ON_ONCE(was_pending != (is_pending & ~SCHED_SOFTIRQ_MASK));
		invoke_softirq();
	}
}

#else /* CONFIG_PREEMPT_RT */  // ========== 非 RT 内核的实现 ==========

/*
 * 这是 softirq.c 内部使用的版本，
 * 硬中断被合法禁用时使用。
 */
#ifdef CONFIG_TRACE_IRQFLAGS
// 禁用本地下半部，非 RT 版本（带 irqflags 追踪）
void __local_bh_disable_ip(unsigned long ip, unsigned int cnt)
{
	unsigned long flags;

	WARN_ON_ONCE(in_hardirq());  // 不应在硬中断中调用

	raw_local_irq_save(flags);   // 保存并禁用中断
	/*
	 * 抢占追踪器钩入 preempt_count_add 并会破坏 lockdep，
	 * 因为它在设置 SOFTIRQ_OFFSET 之后、清除 current->softirq_enabled 之前
	 * 回调到 lockdep。
	 * 我们必须在这里手动增加 preempt_count，
	 * 之后手动调用 trace_preempt_off。
	 */
	__preempt_count_add(cnt);    // 直接增加抢占计数（绕过追踪）
	/*
	 * 上面是否刚关闭了 softirq：
	 */
	if (softirq_count() == (cnt & SOFTIRQ_MASK))
		lockdep_softirqs_off(ip);  // 通知 lockdep softirq 关闭
	raw_local_irq_restore(flags);  // 恢复中断

	if (preempt_count() == cnt) {  // 如果这是第一次禁用抢占
#ifdef CONFIG_DEBUG_PREEMPT
		current->preempt_disable_ip = get_lock_parent_ip();  // 记录禁用位置
#endif
		trace_preempt_off(CALLER_ADDR0, get_lock_parent_ip());  // 追踪抢占关闭
	}
}
EXPORT_SYMBOL(__local_bh_disable_ip);
#endif /* CONFIG_TRACE_IRQFLAGS */

// 内部 BH 启用辅助函数，非 RT 版本
static void __local_bh_enable(unsigned int cnt)
{
	lockdep_assert_irqs_disabled();  // 断言中断已禁用

	if (preempt_count() == cnt)
		trace_preempt_on(CALLER_ADDR0, get_lock_parent_ip());  // 追踪抢占开启

	if (softirq_count() == (cnt & SOFTIRQ_MASK))
		lockdep_softirqs_on(_RET_IP_);  // 通知 lockdep softirq 开启

	__preempt_count_sub(cnt);  // 直接减少抢占计数
}

/*
 * 特殊情况 - __do_softirq() 可以安全地启用 softirq，
 * 而不处理仍待处理的 softirq：
 */
void _local_bh_enable(void)
{
	WARN_ON_ONCE(in_hardirq());                     // 不应在硬中断中
	__local_bh_enable(SOFTIRQ_DISABLE_OFFSET);      // 启用 BH
}
EXPORT_SYMBOL(_local_bh_enable);

// 启用本地下半部（外部接口），非 RT 版本
void __local_bh_enable_ip(unsigned long ip, unsigned int cnt)
{
	WARN_ON_ONCE(in_hardirq());       // 不应在硬中断中
	lockdep_assert_irqs_enabled();    // 断言中断已启用
#ifdef CONFIG_TRACE_IRQFLAGS
	local_irq_disable();              // 禁用中断（为了 lockdep）
#endif
	/*
	 * 软中断是否即将被重新开启：
	 */
	if (softirq_count() == SOFTIRQ_DISABLE_OFFSET)
		lockdep_softirqs_on(ip);      // 通知 lockdep
	/*
	 * 保持抢占禁用直到 softirq 处理完毕：
	 */
	__preempt_count_sub(cnt - 1);     // 减到只剩 1（保持不可抢占）

	if (unlikely(!in_interrupt() && local_softirq_pending())) {
		/*
		 * 如果有待处理的 softirq 就运行。
		 * 在自己的栈上执行，因为此时可能已经在任务栈的深处。
		 */
		do_softirq();
	}

	preempt_count_dec();              // 最终减少抢占计数
#ifdef CONFIG_TRACE_IRQFLAGS
	local_irq_enable();               // 重新启用中断
#endif
	preempt_check_resched();          // 检查是否需要重新调度
}
EXPORT_SYMBOL(__local_bh_enable_ip);

// softirq 处理开始：标记进入 softirq 上下文
static inline void softirq_handle_begin(void)
{
	__local_bh_disable_ip(_RET_IP_, SOFTIRQ_OFFSET);  // 增加 softirq 计数
}

// softirq 处理结束：离开 softirq 上下文
static inline void softirq_handle_end(void)
{
	__local_bh_enable(SOFTIRQ_OFFSET);    // 减少 softirq 计数
	WARN_ON_ONCE(in_interrupt());         // 确认已离开中断上下文
}

// ksoftirqd 运行前：禁用中断
static inline void ksoftirqd_run_begin(void)
{
	local_irq_disable();
}

// ksoftirqd 运行后：启用中断
static inline void ksoftirqd_run_end(void)
{
	local_irq_enable();
}

// 非 RT 内核总是应该唤醒 ksoftirqd
static inline bool should_wake_ksoftirqd(void)
{
	return true;
}

// 触发 softirq 执行
static inline void invoke_softirq(void)
{
	// 如果没有强制线程化 IRQ，或者 ksoftirqd 还没创建
	if (!force_irqthreads() || !__this_cpu_read(ksoftirqd)) {
#ifdef CONFIG_HAVE_IRQ_EXIT_ON_IRQ_STACK
		/*
		 * 如果当前在 IRQ 栈上，可以安全地直接执行 softirq，
		 * 因为此时 IRQ 栈应该几乎为空。
		 */
		__do_softirq();
#else
		/*
		 * 否则，irq_exit() 在任务栈上调用，
		 * 任务栈可能已经很深了。
		 * 所以在自己的栈上调用 softirq 以防止溢出。
		 */
		do_softirq_own_stack();
#endif
	} else {
		wakeup_softirqd();  // 强制线程化时唤醒 ksoftirqd
	}
}

// do_softirq：检查并在独立栈上执行待处理的 softirq
asmlinkage __visible void do_softirq(void)
{
	__u32 pending;
	unsigned long flags;

	if (in_interrupt())    // 如果在中断上下文中，直接返回（避免嵌套）
		return;

	local_irq_save(flags);         // 保存并禁用中断

	pending = local_softirq_pending();  // 获取待处理的 softirq 位图

	if (pending)                   // 如果有待处理的 softirq
		do_softirq_own_stack();    // 在独立栈上执行

	local_irq_restore(flags);      // 恢复中断
}

#endif /* !CONFIG_PREEMPT_RT */  // ========== 通用代码（RT 和非 RT 共用）==========

/*
 * 我们最多重启 softirq 处理 MAX_SOFTIRQ_RESTART 次，
 * 但如果 need_resched() 被设置或超过 2ms 就跳出循环。
 * MAX_SOFTIRQ_TIME 在大多数情况下提供了一个好的上界，
 * 但在某些情况下（如 stop_machine()），jiffies 可能停止增长，
 * 所以我们也需要 MAX_SOFTIRQ_RESTART 限制来确保最终能返回。
 *
 * 这些限制通过实验确定。
 * 需要平衡的两个因素是延迟和公平性——
 * 我们希望尽快处理 softirq，但它们不应能锁住整个系统。
 */
#define MAX_SOFTIRQ_TIME  msecs_to_jiffies(2)  // 最大处理时间：2毫秒
#define MAX_SOFTIRQ_RESTART 10                 // 最大重启次数：10次

#ifdef CONFIG_TRACE_IRQFLAGS
/*
 * 当我们从 irq_exit() 在硬中断栈上运行 softirq 时，
 * 需要尽可能紧密地维护 lockdep IRQ 上下文追踪，
 * 以避免错误判断锁上下文和遗漏可能的死锁。
 */

// 开始 softirq 处理时的 lockdep 状态转换
static inline bool lockdep_softirq_start(void)
{
	bool in_hardirq = false;

	if (lockdep_hardirq_context()) {  // 如果当前在硬中断上下文
		in_hardirq = true;
		lockdep_hardirq_exit();       // 退出硬中断上下文（lockdep 层面）
	}

	lockdep_softirq_enter();          // 进入软中断上下文（lockdep 层面）

	return in_hardirq;                // 返回是否之前在硬中断中
}

// 结束 softirq 处理时的 lockdep 状态恢复
static inline void lockdep_softirq_end(bool in_hardirq)
{
	lockdep_softirq_exit();           // 退出软中断上下文

	if (in_hardirq)
		lockdep_hardirq_enter();      // 如果之前在硬中断中，恢复
}
#else
// 无 TRACE_IRQFLAGS 时为空操作
static inline bool lockdep_softirq_start(void) { return false; }
static inline void lockdep_softirq_end(bool in_hardirq) { }
#endif

// ======================== 核心函数：softirq 处理主循环 ========================
static void handle_softirqs(bool ksirqd)
{
	unsigned long end = jiffies + MAX_SOFTIRQ_TIME;  // 计算截止时间
	unsigned long old_flags = current->flags;         // 保存当前进程标志
	int max_restart = MAX_SOFTIRQ_RESTART;            // 最大重启计数
	struct softirq_action *h;                         // softirq 动作指针
	bool in_hardirq;                                  // lockdep 状态
	__u32 pending;                                    // 待处理的 softirq 位图
	int softirq_bit;                                  // 当前处理的 softirq 位

	/*
	 * 屏蔽 PF_MEMALLOC，因为当前任务上下文被 softirq 借用。
	 * softirq 处理器（如网络 RX）可能会再次设置 PF_MEMALLOC，
	 * 如果 socket 与交换相关。
	 */
	current->flags &= ~PF_MEMALLOC;

	pending = local_softirq_pending();  // 获取待处理的 softirq 位图

	softirq_handle_begin();             // 标记进入 softirq 处理
	in_hardirq = lockdep_softirq_start();  // lockdep 状态转换
	account_softirq_enter(current);     // 统计：进入 softirq

restart:  // 重启标签：处理新产生的 softirq
	/* 在启用中断前重置待处理位图 */
	set_softirq_pending(0);

	local_irq_enable();  // 启用中断（允许硬中断打断 softirq 处理）

	h = softirq_vec;     // 指向 softirq 向量表起始

	// 遍历所有待处理的 softirq 位
	while ((softirq_bit = ffs(pending))) {  // ffs: 找到第一个设置的位
		unsigned int vec_nr;   // softirq 向量编号
		int prev_count;        // 保存抢占计数

		h += softirq_bit - 1;  // 移动到对应的 softirq 动作

		vec_nr = h - softirq_vec;        // 计算向量编号
		prev_count = preempt_count();    // 保存当前抢占计数

		kstat_incr_softirqs_this_cpu(vec_nr);  // 增加本 CPU softirq 统计

		trace_softirq_entry(vec_nr);     // tracepoint：进入 softirq
		h->action();                     // ★ 调用实际的 softirq 处理函数 ★
		trace_softirq_exit(vec_nr);      // tracepoint：退出 softirq

		// 检查处理函数是否搞乱了抢占计数
		if (unlikely(prev_count != preempt_count())) {
			pr_err("huh, entered softirq %u %s %p with preempt_count %08x, exited with %08x?\n",
			       vec_nr, softirq_to_name[vec_nr], h->action,
			       prev_count, preempt_count());
			preempt_count_set(prev_count);  // 强制恢复
		}
		h++;                             // 下一个动作条目
		pending >>= softirq_bit;         // 右移已处理的位
	}

	// 非 RT 内核在 ksoftirqd 中执行 RCU 静止状态
	if (!IS_ENABLED(CONFIG_PREEMPT_RT) && ksirqd)
		rcu_softirq_qs();

	local_irq_disable();  // 禁用中断（检查新的待处理 softirq）

	pending = local_softirq_pending();   // 再次检查是否有新的待处理 softirq
	if (pending) {
		// 如果未超时、不需要调度、且未超过重启次数，继续处理
		if (time_before(jiffies, end) && !need_resched() &&
		    --max_restart)
			goto restart;  // 回到重启标签

		wakeup_softirqd();  // 超出限制，唤醒 ksoftirqd 接管剩余工作
	}

	account_softirq_exit(current);            // 统计：退出 softirq
	lockdep_softirq_end(in_hardirq);          // 恢复 lockdep 状态
	softirq_handle_end();                     // 标记离开 softirq 处理
	current_restore_flags(old_flags, PF_MEMALLOC);  // 恢复进程标志
}

// __do_softirq：从中断退出路径直接调用的入口
asmlinkage __visible void __softirq_entry __do_softirq(void)
{
	handle_softirqs(false);  // false 表示不是从 ksoftirqd 调用
}

// ======================== 中断进入/退出 ========================

/**
 * irq_enter_rcu - 进入中断上下文（RCU 已在监视中）
 */
void irq_enter_rcu(void)
{
	__irq_enter_raw();  // 增加硬中断计数

	/*
	 * 如果这是嵌套中断，命中了 exit_to_user_mode_loop 中
	 * 已启用中断但尚未执行 schedule() 的位置，
	 * hrtimer 可能处于未定义状态。在这里修复。
	 */
	hrtimer_rearm_deferred();

	// 全 tickless CPU 或空闲任务首次中断时，进入 tick 中断处理
	if (tick_nohz_full_cpu(smp_processor_id()) ||
	    (is_idle_task(current) && (irq_count() == HARDIRQ_OFFSET)))
		tick_irq_enter();

	account_hardirq_enter(current);  // 统计：进入硬中断
}

/**
 * irq_enter - 进入中断上下文（包含 RCU 更新）
 */
void irq_enter(void)
{
	ct_irq_enter();     // 通知上下文追踪器进入中断
	irq_enter_rcu();    // 执行实际的中断进入操作
}

// tick 中断退出处理
static inline void tick_irq_exit(void)
{
#ifdef CONFIG_NO_HZ_COMMON
	int cpu = smp_processor_id();

	/* 确保定时器轮更新被传播 */
	if ((sched_core_idle_cpu(cpu) && !need_resched()) || tick_nohz_full_cpu(cpu)) {
		if (!in_hardirq())
			tick_nohz_irq_exit();  // 通知 tickless 子系统中断退出
	}
#endif
}

#ifdef CONFIG_IRQ_FORCED_THREADING
// 每 CPU 的 ktimerd 线程指针（强制线程化时处理定时器 softirq）
DEFINE_PER_CPU(struct task_struct *, ktimerd);
// 每 CPU 的待处理定时器 softirq 位图
DEFINE_PER_CPU(unsigned long, pending_timer_softirq);

// 唤醒 ktimerd 线程
static void wake_timersd(void)
{
	struct task_struct *tsk = __this_cpu_read(ktimerd);

	if (tsk)
		wake_up_process(tsk);
}

#else

static inline void wake_timersd(void) { }  // 非强制线程化时为空操作

#endif

// 中断退出的核心实现
static inline void __irq_exit_rcu(void)
{
#ifndef __ARCH_IRQ_EXIT_IRQS_DISABLED
	local_irq_disable();                  // 禁用中断
#else
	lockdep_assert_irqs_disabled();       // 断言中断已禁用
#endif
	account_hardirq_exit(current);        // 统计：退出硬中断
	preempt_count_sub(HARDIRQ_OFFSET);    // 减少硬中断计数

	// 如果不在中断中且有待处理的 softirq
	if (!in_interrupt() && local_softirq_pending()) {
		/*
		 * 如果 hrtimer 未武装，确保现在武装它们，
		 * 在启用中断运行 softirq 之前。
		 */
		hrtimer_rearm_deferred();
		invoke_softirq();  // 触发 softirq 处理
	}

	// 强制线程化时，如果有待处理的定时器 softirq，唤醒 ktimerd
	if (IS_ENABLED(CONFIG_IRQ_FORCED_THREADING) && force_irqthreads() &&
	    local_timers_pending_force_th() && !(in_nmi() | in_hardirq()))
		wake_timersd();

	tick_irq_exit();  // tick 中断退出处理
}

/**
 * irq_exit_rcu() - 退出中断上下文（不更新 RCU）
 *
 * 如果需要且可能，也处理 softirq。
 */
void irq_exit_rcu(void)
{
	__irq_exit_rcu();
	 /* 必须最后执行！ */
	lockdep_hardirq_exit();  // lockdep：退出硬中断上下文
}

/**
 * irq_exit - 退出中断上下文，更新 RCU 和 lockdep
 *
 * 如果需要且可能，也处理 softirq。
 */
void irq_exit(void)
{
	__irq_exit_rcu();
	ct_irq_exit();            // 通知上下文追踪器退出中断
	 /* 必须最后执行！ */
	lockdep_hardirq_exit();   // lockdep：退出硬中断上下文
}

// ======================== 触发 softirq ========================

/*
 * 此函数必须在中断禁用时运行！
 */
inline void raise_softirq_irqoff(unsigned int nr)
{
	__raise_softirq_irqoff(nr);  // 设置 softirq 待处理位

	/*
	 * 如果我们在中断或 softirq 中，就完成了
	 * （这也涵盖了 softirq 被禁用的代码）。
	 * 当我们从中断或 softirq 返回时，会实际运行 softirq。
	 *
	 * 否则我们唤醒 ksoftirqd 确保尽快调度 softirq。
	 */
	if (!in_interrupt() && should_wake_ksoftirqd())
		wakeup_softirqd();
}

// 触发 softirq（自动保存/恢复中断状态）
void raise_softirq(unsigned int nr)
{
	unsigned long flags;

	local_irq_save(flags);       // 保存并禁用中断
	raise_softirq_irqoff(nr);    // 触发 softirq
	local_irq_restore(flags);    // 恢复中断
}

// 底层触发 softirq（设置位图）
void __raise_softirq_irqoff(unsigned int nr)
{
	lockdep_assert_irqs_disabled();     // 断言中断已禁用
	trace_softirq_raise(nr);            // tracepoint：softirq 被触发
	or_softirq_pending(1UL << nr);      // 设置对应的待处理位
}

// 注册 softirq 处理函数
void open_softirq(int nr, void (*action)(void))
{
	softirq_vec[nr].action = action;    // 将处理函数写入向量表
}

// ======================== Tasklet 实现 ========================

/*
 * Tasklets — 基于 softirq 的延迟执行机制
 */
struct tasklet_head {
	struct tasklet_struct *head;         // 链表头
	struct tasklet_struct **tail;        // 指向最后一个节点的 next 指针
};

// 每 CPU 的普通优先级 tasklet 链表
static DEFINE_PER_CPU(struct tasklet_head, tasklet_vec);
// 每 CPU 的高优先级 tasklet 链表
static DEFINE_PER_CPU(struct tasklet_head, tasklet_hi_vec);

// tasklet 调度的公共实现
static void __tasklet_schedule_common(struct tasklet_struct *t,
				      struct tasklet_head __percpu *headp,
				      unsigned int softirq_nr)
{
	struct tasklet_head *head;
	unsigned long flags;

	local_irq_save(flags);                 // 保存并禁用中断
	head = this_cpu_ptr(headp);            // 获取当前 CPU 的链表头
	t->next = NULL;                        // 新节点的 next 为空
	*head->tail = t;                       // 添加到链表尾部
	head->tail = &(t->next);              // 更新尾指针
	raise_softirq_irqoff(softirq_nr);     // 触发对应的 softirq
	local_irq_restore(flags);             // 恢复中断
}

// 调度普通优先级 tasklet
void __tasklet_schedule(struct tasklet_struct *t)
{
	__tasklet_schedule_common(t, &tasklet_vec,
				  TASKLET_SOFTIRQ);  // 使用 TASKLET_SOFTIRQ
}
EXPORT_SYMBOL(__tasklet_schedule);

// 调度高优先级 tasklet
void __tasklet_hi_schedule(struct tasklet_struct *t)
{
	__tasklet_schedule_common(t, &tasklet_hi_vec,
				  HI_SOFTIRQ);       // 使用 HI_SOFTIRQ
}
EXPORT_SYMBOL(__tasklet_hi_schedule);

// 清除 tasklet 的 SCHED 状态并唤醒等待者
static bool tasklet_clear_sched(struct tasklet_struct *t)
{
	if (test_and_clear_wake_up_bit(TASKLET_STATE_SCHED, &t->state))
		return true;  // 成功清除

	// SCHED 状态异常，发出警告
	WARN_ONCE(1, "tasklet SCHED state not set: %s %pS\n",
		  t->use_callback ? "callback" : "func",
		  t->use_callback ? (void *)t->callback : (void *)t->func);

	return false;
}

#ifdef CONFIG_PREEMPT_RT
// RT 内核的 tasklet 同步回调结构
struct tasklet_sync_callback {
	spinlock_t	cb_lock;      // 回调锁
	atomic_t	cb_waiters;   // 等待者计数
};

// 每 CPU 的 tasklet 同步回调实例
static DEFINE_PER_CPU(struct tasklet_sync_callback, tasklet_sync_callback) = {
	.cb_lock	= __SPIN_LOCK_UNLOCKED(tasklet_sync_callback.cb_lock),
	.cb_waiters	= ATOMIC_INIT(0),
};

// 获取 tasklet 回调锁
static void tasklet_lock_callback(void)
{
	spin_lock(this_cpu_ptr(&tasklet_sync_callback.cb_lock));
}

// 释放 tasklet 回调锁
static void tasklet_unlock_callback(void)
{
	spin_unlock(this_cpu_ptr(&tasklet_sync_callback.cb_lock));
}

// 取消等待正在运行的 tasklet 回调
static void tasklet_callback_cancel_wait_running(void)
{
	struct tasklet_sync_callback *sync_cb = this_cpu_ptr(&tasklet_sync_callback);

	atomic_inc(&sync_cb->cb_waiters);     // 增加等待者
	spin_lock(&sync_cb->cb_lock);         // 等待回调完成
	atomic_dec(&sync_cb->cb_waiters);     // 减少等待者
	spin_unlock(&sync_cb->cb_lock);       // 释放锁
}

// 同步等待正在运行的 tasklet 回调
static void tasklet_callback_sync_wait_running(void)
{
	struct tasklet_sync_callback *sync_cb = this_cpu_ptr(&tasklet_sync_callback);

	if (atomic_read(&sync_cb->cb_waiters)) {  // 如果有等待者
		spin_unlock(&sync_cb->cb_lock);       // 先释放锁让等待者获取
		spin_lock(&sync_cb->cb_lock);         // 重新获取锁
	}
}

#else /* !CONFIG_PREEMPT_RT: */

// 非 RT 内核：这些函数为空操作
static void tasklet_lock_callback(void) { }
static void tasklet_unlock_callback(void) { }
static void tasklet_callback_sync_wait_running(void) { }

#ifdef CONFIG_SMP
static void tasklet_callback_cancel_wait_running(void) { }
#endif
#endif /* !CONFIG_PREEMPT_RT */

// tasklet 执行的核心实现
static void tasklet_action_common(struct tasklet_head *tl_head,
				  unsigned int softirq_nr)
{
	struct tasklet_struct *list;

	local_irq_disable();                   // 禁用中断
	list = tl_head->head;                  // 获取整个 tasklet 链表
	tl_head->head = NULL;                  // 清空链表
	tl_head->tail = &tl_head->head;        // 重置尾指针
	local_irq_enable();                    // 启用中断

	tasklet_lock_callback();               // 获取回调锁（RT 内核）
	while (list) {                         // 遍历所有 tasklet
		struct tasklet_struct *t = list;

		list = list->next;                 // 移动到下一个

		if (tasklet_trylock(t)) {          // 尝试获取 tasklet 运行锁
			if (!atomic_read(&t->count)) { // count 为 0 表示 tasklet 已启用
				if (tasklet_clear_sched(t)) {  // 清除调度状态
					if (t->use_callback) {     // 新式回调接口
						trace_tasklet_entry(t, t->callback);
						t->callback(t);        // ★ 执行 tasklet 回调 ★
						trace_tasklet_exit(t, t->callback);
					} else {                   // 旧式函数接口
						trace_tasklet_entry(t, t->func);
						t->func(t->data);      // ★ 执行 tasklet 函数 ★
						trace_tasklet_exit(t, t->func);
					}
				}
				tasklet_unlock(t);             // 释放运行锁
				tasklet_callback_sync_wait_running();  // 同步等待（RT）
				continue;
			}
			tasklet_unlock(t);                 // count != 0，tasklet 被禁用，释放锁
		}

		// tasklet 忙或被禁用，放回链表等下次执行
		local_irq_disable();
		t->next = NULL;
		*tl_head->tail = t;                   // 放回链表尾部
		tl_head->tail = &t->next;
		__raise_softirq_irqoff(softirq_nr);   // 重新触发 softirq
		local_irq_enable();
	}
	tasklet_unlock_callback();                // 释放回调锁（RT）
}

// TASKLET_SOFTIRQ 的处理函数
static __latent_entropy void tasklet_action(void)
{
	workqueue_softirq_action(false);          // 先处理工作队列相关
	tasklet_action_common(this_cpu_ptr(&tasklet_vec), TASKLET_SOFTIRQ);
}

// HI_SOFTIRQ 的处理函数（高优先级 tasklet）
static __latent_entropy void tasklet_hi_action(void)
{
	workqueue_softirq_action(true);           // 先处理高优先级工作队列相关
	tasklet_action_common(this_cpu_ptr(&tasklet_hi_vec), HI_SOFTIRQ);
}

// 初始化 tasklet（新式回调接口）
void tasklet_setup(struct tasklet_struct *t,
		   void (*callback)(struct tasklet_struct *))
{
	t->next = NULL;                // 链表指针清空
	t->state = 0;                  // 状态清零
	atomic_set(&t->count, 0);      // count=0 表示已启用
	t->callback = callback;        // 设置回调函数
	t->use_callback = true;        // 标记使用新式接口
	t->data = 0;                   // data 不使用
}
EXPORT_SYMBOL(tasklet_setup);

// 初始化 tasklet（旧式函数接口，不推荐新代码使用）
void tasklet_init(struct tasklet_struct *t,
		  void (*func)(unsigned long), unsigned long data)
{
	t->next = NULL;
	t->state = 0;
	atomic_set(&t->count, 0);
	t->func = func;               // 设置处理函数
	t->use_callback = false;       // 标记使用旧式接口
	t->data = data;                // 传递给函数的数据
}
EXPORT_SYMBOL(tasklet_init);

#if defined(CONFIG_SMP) || defined(CONFIG_PREEMPT_RT)
/*
 * 不要在新代码中使用。在原子上下文中等待 tasklet 是
 * 容易出错的，应当避免。
 */
void tasklet_unlock_spin_wait(struct tasklet_struct *t)
{
	// 自旋等待 tasklet 的 RUN 状态被清除
	while (test_bit(TASKLET_STATE_RUN, &(t)->state)) {
		if (IS_ENABLED(CONFIG_PREEMPT_RT)) {
			/*
			 * 防止活锁：当前任务抢占了软中断处理
			 * 或阻止了 ksoftirqd 运行。
			 */
			tasklet_callback_cancel_wait_running();
		} else {
			cpu_relax();  // 放松 CPU（降低总线争用）
		}
	}
}
EXPORT_SYMBOL(tasklet_unlock_spin_wait);
#endif

// 杀死一个 tasklet（等待其完成并移除调度）
void tasklet_kill(struct tasklet_struct *t)
{
	if (in_interrupt())
		pr_notice("Attempt to kill tasklet from interrupt\n");  // 中断中杀 tasklet 是不对的

	// 等待获取 SCHED 位（确保 tasklet 不会被再次调度）
	wait_on_bit_lock(&t->state, TASKLET_STATE_SCHED, TASK_UNINTERRUPTIBLE);

	tasklet_unlock_wait(t);    // 等待 tasklet 执行完毕
	tasklet_clear_sched(t);    // 清除 SCHED 状态
}
EXPORT_SYMBOL(tasklet_kill);

#if defined(CONFIG_SMP) || defined(CONFIG_PREEMPT_RT)
// 解锁 tasklet（清除 RUN 位并唤醒等待者）
void tasklet_unlock(struct tasklet_struct *t)
{
	clear_and_wake_up_bit(TASKLET_STATE_RUN, &t->state);
}
EXPORT_SYMBOL_GPL(tasklet_unlock);

// 等待 tasklet 解锁
void tasklet_unlock_wait(struct tasklet_struct *t)
{
	wait_on_bit(&t->state, TASKLET_STATE_RUN, TASK_UNINTERRUPTIBLE);
}
EXPORT_SYMBOL_GPL(tasklet_unlock_wait);
#endif

// ======================== 初始化 ========================

// softirq 子系统初始化
void __init softirq_init(void)
{
	int cpu;

	// 初始化每个 CPU 的 tasklet 链表
	for_each_possible_cpu(cpu) {
		per_cpu(tasklet_vec, cpu).tail =
			&per_cpu(tasklet_vec, cpu).head;        // 普通优先级
		per_cpu(tasklet_hi_vec, cpu).tail =
			&per_cpu(tasklet_hi_vec, cpu).head;     // 高优先级
	}

	// 注册 tasklet 的 softirq 处理函数
	open_softirq(TASKLET_SOFTIRQ, tasklet_action);     // 普通 tasklet
	open_softirq(HI_SOFTIRQ, tasklet_hi_action);       // 高优先级 tasklet
}

// ======================== ksoftirqd 内核线程 ========================

// 判断 ksoftirqd 是否应该运行
static int ksoftirqd_should_run(unsigned int cpu)
{
	return local_softirq_pending();  // 有待处理的 softirq 就运行
}

// ksoftirqd 的主循环函数
static void run_ksoftirqd(unsigned int cpu)
{
	ksoftirqd_run_begin();          // 禁用中断/BH
	if (local_softirq_pending()) {
		/*
		 * 可以安全地在内联栈上运行 softirq，
		 * 因为此时我们不在任务栈的深处。
		 */
		handle_softirqs(true);      // true 表示从 ksoftirqd 调用
		ksoftirqd_run_end();        // 启用中断/BH
		cond_resched();             // 条件重调度（让出 CPU）
		return;
	}
	ksoftirqd_run_end();            // 没有待处理的 softirq
}

// ======================== CPU 热插拔 ========================

#ifdef CONFIG_HOTPLUG_CPU
// CPU 下线时接管其 tasklet
static int takeover_tasklets(unsigned int cpu)
{
	workqueue_softirq_dead(cpu);    // 通知工作队列 CPU 已死

	/* CPU 已死，不需要锁 */
	local_irq_disable();

	/* 找到尾部，将下线 CPU 的 tasklet 链表追加到当前 CPU */
	if (&per_cpu(tasklet_vec, cpu).head != per_cpu(tasklet_vec, cpu).tail) {
		// 将下线 CPU 的普通 tasklet 追加到本 CPU
		*__this_cpu_read(tasklet_vec.tail) = per_cpu(tasklet_vec, cpu).head;
		__this_cpu_write(tasklet_vec.tail, per_cpu(tasklet_vec, cpu).tail);
		per_cpu(tasklet_vec, cpu).head = NULL;
		per_cpu(tasklet_vec, cpu).tail = &per_cpu(tasklet_vec, cpu).head;
	}
	raise_softirq_irqoff(TASKLET_SOFTIRQ);  // 触发 TASKLET softirq

	// 同样处理高优先级 tasklet
	if (&per_cpu(tasklet_hi_vec, cpu).head != per_cpu(tasklet_hi_vec, cpu).tail) {
		*__this_cpu_read(tasklet_hi_vec.tail) = per_cpu(tasklet_hi_vec, cpu).head;
		__this_cpu_write(tasklet_hi_vec.tail, per_cpu(tasklet_hi_vec, cpu).tail);
		per_cpu(tasklet_hi_vec, cpu).head = NULL;
		per_cpu(tasklet_hi_vec, cpu).tail = &per_cpu(tasklet_hi_vec, cpu).head;
	}
	raise_softirq_irqoff(HI_SOFTIRQ);  // 触发 HI softirq

	local_irq_enable();
	return 0;
}
#else
#define takeover_tasklets	NULL  // 无热插拔时为空
#endif /* CONFIG_HOTPLUG_CPU */

// ksoftirqd 的 SMP 热插拔线程描述符
static struct smp_hotplug_thread softirq_threads = {
	.store			= &ksoftirqd,              // 存储线程指针的位置
	.thread_should_run	= ksoftirqd_should_run,    // 判断是否该运行
	.thread_fn		= run_ksoftirqd,           // 线程主函数
	.thread_comm		= "ksoftirqd/%u",         // 线程名称格式
};

// ======================== 强制线程化定时器 ========================

#ifdef CONFIG_IRQ_FORCED_THREADING
// ktimerd 线程初始化：设置为低优先级 FIFO（高于普通进程）
static void ktimerd_setup(unsigned int cpu)
{
	/* 高于 SCHED_NORMAL 以在普通任务之前处理定时器 */
	sched_set_fifo_low(current);
}

// 判断 ktimerd 是否应该运行
static int ktimerd_should_run(unsigned int cpu)
{
	return local_timers_pending_force_th();  // 有待处理的定时器 softirq
}

// 触发定时器线程的 softirq
void raise_ktimers_thread(unsigned int nr)
{
	trace_softirq_raise(nr);                            // tracepoint
	__this_cpu_or(pending_timer_softirq, BIT(nr));      // 设置待处理位
}

// ktimerd 的主循环函数
static void run_ktimerd(unsigned int cpu)
{
	unsigned int timer_si;

	ksoftirqd_run_begin();  // 禁用中断/BH

	timer_si = local_timers_pending_force_th();   // 获取待处理的定时器 softirq
	__this_cpu_write(pending_timer_softirq, 0);   // 清除待处理标志
	or_softirq_pending(timer_si);                 // 合并到全局 softirq 待处理位图

	__do_softirq();         // 执行 softirq 处理

	ksoftirqd_run_end();    // 启用中断/BH
}

// ktimerd 的 SMP 热插拔线程描述符
static struct smp_hotplug_thread timer_thread = {
	.store			= &ktimerd,
	.setup			= ktimerd_setup,           // 线程初始化回调
	.thread_should_run	= ktimerd_should_run,
	.thread_fn		= run_ktimerd,
	.thread_comm		= "ktimers/%u",           // 线程名称格式
};
#endif

// ======================== 系统启动 ========================

// 创建 ksoftirqd 内核线程（早期初始化调用）
static __init int spawn_ksoftirqd(void)
{
	// 注册 CPU 热插拔回调（CPU 下线时接管 tasklet）
	cpuhp_setup_state_nocalls(CPUHP_SOFTIRQ_DEAD, "softirq:dead", NULL,
				  takeover_tasklets);
	// 注册并启动每 CPU 的 ksoftirqd 线程
	BUG_ON(smpboot_register_percpu_thread(&softirq_threads));
#ifdef CONFIG_IRQ_FORCED_THREADING
	// 如果强制线程化，也注册 ktimerd 线程
	if (force_irqthreads())
		BUG_ON(smpboot_register_percpu_thread(&timer_thread));
#endif
	return 0;
}
early_initcall(spawn_ksoftirqd);  // 标记为早期初始化调用

// ======================== 弱符号默认实现 ========================

/*
 * 这些 __weak 别名放在单独的编译单元中，
 * 以防止 GCC 错误地内联它们。
 */

// 早期 IRQ 初始化（架构可覆盖）
int __init __weak early_irq_init(void)
{
	return 0;
}

// 探测 IRQ 数量（架构可覆盖）
int __init __weak arch_probe_nr_irqs(void)
{
	return NR_IRQS_LEGACY;  // 返回传统 IRQ 数量
}

// 架构早期 IRQ 初始化（架构可覆盖）
int __init __weak arch_early_irq_init(void)
{
	return 0;
}

// 动态 IRQ 编号下界（架构可覆盖）
unsigned int __weak arch_dynirq_lower_bound(unsigned int from)
{
	return from;  // 默认直接返回传入值
}
