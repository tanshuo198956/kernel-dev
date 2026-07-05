// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 1992, 1998-2006 Linus Torvalds, Ingo Molnar
 * Copyright (C) 2005-2006, Thomas Gleixner, Russell King
 *
 * 此文件包含核心中断处理代码。
 * 详细信息见 Documentation/core-api/genericirq.rst
 */

#include <linux/irq.h>              // 中断子系统核心定义
#include <linux/random.h>           // 随机数（中断时间作为熵源）
#include <linux/sched.h>            // 调度器
#include <linux/interrupt.h>        // 中断 API (request_irq 等)
#include <linux/kernel_stat.h>      // 内核统计 (/proc/stat 中断计数)

#include <asm/irq_regs.h>           // 中断时的寄存器快照

#include <trace/events/irq.h>       // tracepoint: irq_handler_entry/exit

#include "internals.h"              // IRQ 子系统内部头文件

#ifdef CONFIG_GENERIC_IRQ_MULTI_HANDLER
// 架构级中断入口函数指针（初始化后只读）
// ARM64 在启动时通过 set_handle_irq() 设置为 gic_handle_irq
void (*handle_arch_irq)(struct pt_regs *) __ro_after_init;
#endif

// ======================== 异常中断处理 ========================

/**
 * handle_bad_irq - 处理虚假和未注册的中断
 * @desc: 中断描述符
 *
 * 当收到一个没有正确处理函数的中断时调用。
 * 打印调试信息并确认（ack）该中断以防止中断风暴。
 */
void handle_bad_irq(struct irq_desc *desc)
{
	unsigned int irq = irq_desc_get_irq(desc);  // 从描述符获取中断号

	print_irq_desc(irq, desc);          // 打印中断描述信息（调试用）
	kstat_incr_irqs_this_cpu(desc);     // 增加本 CPU 中断计数
	ack_bad_irq(irq);                   // 确认中断（防止持续触发）
}
EXPORT_SYMBOL_GPL(handle_bad_irq);

/*
 * 特殊的空中断处理函数：
 * 用于不需要任何处理的中断（如级联中断控制器的父中断）
 */
irqreturn_t no_action(int cpl, void *dev_id)
{
	return IRQ_NONE;  // 返回"未处理"
}
EXPORT_SYMBOL_GPL(no_action);

// ======================== 线程化中断支持 ========================

// 警告：驱动返回了 IRQ_WAKE_THREAD 但没有设置线程函数
static void warn_no_thread(unsigned int irq, struct irqaction *action)
{
	// 只警告一次（通过 IRQTF_WARNED 标志）
	if (test_and_set_bit(IRQTF_WARNED, &action->thread_flags))
		return;

	printk(KERN_WARNING "IRQ %d device %s returned IRQ_WAKE_THREAD "
	       "but no thread function available.", irq, action->name);
}

/**
 * __irq_wake_thread - 唤醒中断线程
 * @desc:   中断描述符
 * @action: 中断动作（包含线程信息）
 *
 * 当硬中断处理函数返回 IRQ_WAKE_THREAD 时调用，
 * 唤醒对应的内核线程来执行耗时的中断处理工作。
 *
 * 这是"线程化中断"机制的核心——将中断处理分为：
 *   上半部（hardirq handler）：快速确认，返回 IRQ_WAKE_THREAD
 *   下半部（thread_fn）：在内核线程中执行，可以睡眠
 */
void __irq_wake_thread(struct irq_desc *desc, struct irqaction *action)
{
	/*
	 * 如果线程已崩溃被杀死，假装我们已处理了中断。
	 * 硬中断处理函数已经禁用了设备中断，不会有中断风暴。
	 */
	if (action->thread->flags & PF_EXITING)
		return;

	/*
	 * 唤醒此动作的处理线程。
	 * 如果 RUNTHREAD 位已设置，说明线程还没处理完上一次，无需重复唤醒。
	 */
	if (test_and_set_bit(IRQTF_RUNTHREAD, &action->thread_flags))
		return;

	/*
	 * 设置 oneshot 掩码。
	 *
	 * 在 oneshot 模式下，中断在硬中断处理后保持屏蔽状态，
	 * 直到线程函数执行完毕才重新启用。这防止了在线程处理期间
	 * 中断再次触发导致的问题。
	 *
	 * 无锁 OR 操作是安全的，因为：
	 * - 此代码在硬中断上下文，不会在两个 CPU 并行执行
	 * - 中断线程通过 desc->lock 和 IRQS_INPROGRESS 与此代码串行化
	 */
	desc->threads_oneshot |= action->thread_mask;

	/*
	 * 增加活跃线程计数。
	 * synchronize_irq() 会等待此计数归零。
	 * 线程完成后会递减此计数并唤醒 synchronize_irq() 的等待者。
	 */
	atomic_inc(&desc->threads_active);

	/*
	 * 唤醒线程。
	 * 即使线程还没到 wait_for_interrupt() 也没关系，
	 * 因为线程保证在睡眠前会检查 RUNTHREAD 标志。
	 */
	wake_up_state(action->thread, TASK_INTERRUPTIBLE);
}

// ======================== 中断处理时长检查 ========================

// 静态分支 key：控制是否启用中断处理时长检查
static DEFINE_STATIC_KEY_FALSE(irqhandler_duration_check_enabled);
// 阈值（纳秒），超过此时间发出警告
static u64 irqhandler_duration_threshold_ns __ro_after_init;

// 内核启动参数处理：irqhandler.duration_warn_us=<微秒数>
static int __init irqhandler_duration_check_setup(char *arg)
{
	unsigned long val;
	int ret;

	ret = kstrtoul(arg, 0, &val);  // 字符串转无符号长整数
	if (ret) {
		pr_err("Unable to parse irqhandler.duration_warn_us setting: ret=%d\n", ret);
		return 0;
	}

	if (!val) {
		pr_err("Invalid irqhandler.duration_warn_us setting, must be > 0\n");
		return 0;
	}

	irqhandler_duration_threshold_ns = val * 1000;  // 微秒转纳秒
	static_branch_enable(&irqhandler_duration_check_enabled);  // 启用检查

	return 1;
}
__setup("irqhandler.duration_warn_us=", irqhandler_duration_check_setup);

// 检查中断处理函数是否执行过久
static inline void irqhandler_duration_check(u64 ts_start, unsigned int irq,
					     const struct irqaction *action)
{
	u64 delta_ns = local_clock() - ts_start;  // 计算耗时

	if (unlikely(delta_ns > irqhandler_duration_threshold_ns)) {
		// 限频打印警告：哪个 CPU、哪个 IRQ、哪个处理函数、耗时多少
		pr_warn_ratelimited("[CPU%u] long duration of IRQ[%u:%ps], took: %llu us\n",
				    smp_processor_id(), irq, action->handler,
				    div_u64(delta_ns, NSEC_PER_USEC));
	}
}

// ======================== 核心：中断事件处理 ========================

/**
 * __handle_irq_event_percpu - 每 CPU 中断事件处理核心
 * @desc: 中断描述符
 *
 * 遍历该中断上注册的所有处理函数（共享中断可能有多个），
 * 依次调用每个处理函数。
 *
 * 这是整个中断处理的最核心函数——真正调用驱动注册的 handler。
 *
 * 调用链：
 *   硬件中断 → GIC → handle_arch_irq → handle_fasteoi_irq
 *     → handle_irq_event → handle_irq_event_percpu
 *       → ★ __handle_irq_event_percpu ★
 */
irqreturn_t __handle_irq_event_percpu(struct irq_desc *desc)
{
	irqreturn_t retval = IRQ_NONE;           // 默认返回"未处理"
	unsigned int irq = desc->irq_data.irq;   // 中断号
	struct irqaction *action;                 // 中断动作链表遍历指针

	// 遍历该 IRQ 的所有注册处理函数（共享中断时有多个）
	for_each_action_of_desc(desc, action) {
		irqreturn_t res;

		/*
		 * 如果此 IRQ 在 force_irqthreads 模式下会被线程化，
		 * 通知 lockdep 标记。
		 */
		if (irq_settings_can_thread(desc) &&
		    !(action->flags & (IRQF_NO_THREAD | IRQF_PERCPU | IRQF_ONESHOT)))
			lockdep_hardirq_threaded();

		trace_irq_handler_entry(irq, action);  // tracepoint：进入处理函数

		// 如果启用了处理时长检查
		if (static_branch_unlikely(&irqhandler_duration_check_enabled)) {
			u64 ts_start = local_clock();  // 记录开始时间

			res = action->handler(irq, action->dev_id);  // ★ 调用驱动的中断处理函数 ★

			irqhandler_duration_check(ts_start, irq, action);  // 检查耗时
		} else {
			res = action->handler(irq, action->dev_id);  // ★ 调用驱动的中断处理函数 ★
		}

		trace_irq_handler_exit(irq, action, res);  // tracepoint：退出处理函数

		// 如果处理函数错误地启用了中断，发出警告并重新禁用
		if (WARN_ONCE(!irqs_disabled(),"irq %u handler %pS enabled interrupts\n",
			      irq, action->handler))
			local_irq_disable();

		// 根据处理函数返回值决定后续行为
		switch (res) {
		case IRQ_WAKE_THREAD:
			/*
			 * 驱动返回 IRQ_WAKE_THREAD：需要唤醒中断线程
			 * 检查是否正确设置了 thread_fn
			 */
			if (unlikely(!action->thread_fn)) {
				warn_no_thread(irq, action);
				break;
			}

			__irq_wake_thread(desc, action);  // 唤醒中断线程
			break;

		default:
			break;
		}

		retval |= res;  // 累积所有处理函数的返回值
	}

	return retval;
}

/**
 * handle_irq_event_percpu - 每 CPU 中断事件处理（带后处理）
 * @desc: 中断描述符
 *
 * 调用核心处理函数后，执行额外工作：
 * - 收集中断时间作为随机数熵源
 * - 检测虚假中断（note_interrupt）
 */
irqreturn_t handle_irq_event_percpu(struct irq_desc *desc)
{
	irqreturn_t retval;

	retval = __handle_irq_event_percpu(desc);  // 调用核心处理

	add_interrupt_randomness(desc->irq_data.irq);  // 中断时间加入熵池（/dev/random）

	if (!irq_settings_no_debug(desc))
		note_interrupt(desc, retval);  // 检测虚假中断（连续 IRQ_NONE 会禁用该 IRQ）
	return retval;
}

/**
 * handle_irq_event - 处理中断事件（带锁管理）
 * @desc: 中断描述符
 *
 * 这是中断流处理函数（如 handle_fasteoi_irq）调用的入口。
 * 负责：
 * 1. 清除 PENDING 标志
 * 2. 设置 INPROGRESS 标志
 * 3. 释放 desc->lock（允许其他 CPU 处理不同中断）
 * 4. 调用实际处理函数
 * 5. 重新获取 desc->lock
 * 6. 清除 INPROGRESS 标志
 */
irqreturn_t handle_irq_event(struct irq_desc *desc)
{
	irqreturn_t ret;

	desc->istate &= ~IRQS_PENDING;                         // 清除待处理标志
	irqd_set(&desc->irq_data, IRQD_IRQ_INPROGRESS);        // 标记正在处理
	raw_spin_unlock(&desc->lock);                           // 释放锁（允许中断嵌套）

	ret = handle_irq_event_percpu(desc);                    // 执行处理

	raw_spin_lock(&desc->lock);                             // 重新获取锁
	irqd_clear(&desc->irq_data, IRQD_IRQ_INPROGRESS);      // 清除正在处理标志
	return ret;
}

// ======================== 架构级中断入口 ========================

#ifdef CONFIG_GENERIC_IRQ_MULTI_HANDLER
/**
 * set_handle_irq - 设置架构级中断处理函数
 * @handle_irq: 中断处理函数指针
 *
 * 由中断控制器驱动在初始化时调用。
 * 例如 ARM64 GICv3 驱动调用 set_handle_irq(gic_handle_irq)。
 * 只能设置一次。
 */
int __init set_handle_irq(void (*handle_irq)(struct pt_regs *))
{
	if (handle_arch_irq)
		return -EBUSY;  // 已经设置过了

	handle_arch_irq = handle_irq;  // 设置全局中断入口
	return 0;
}

/**
 * generic_handle_arch_irq - 通用架构中断入口
 * @regs: 中断时保存的寄存器状态
 *
 * 对于不自己做中断进入/退出统计的架构，提供通用实现。
 *
 * 完整调用链：
 *   CPU 异常向量 → el1_irq (汇编)
 *     → generic_handle_arch_irq
 *       → irq_enter()           进入中断上下文
 *       → handle_arch_irq(regs) 调用 GIC 的处理函数
 *         → gic_handle_irq
 *           → handle_domain_irq
 *             → generic_handle_irq_desc
 *               → handle_fasteoi_irq (或其他流处理函数)
 *                 → handle_irq_event
 *                   → action->handler()  ★ 驱动的中断处理函数 ★
 *       → irq_exit()            退出中断上下文 → 可能触发 softirq
 */
asmlinkage void noinstr generic_handle_arch_irq(struct pt_regs *regs)
{
	struct pt_regs *old_regs;

	irq_enter();                      // 进入中断上下文（增加 hardirq 计数等）
	old_regs = set_irq_regs(regs);    // 保存旧的寄存器指针，设置当前的
	handle_arch_irq(regs);            // ★ 调用架构特定的中断处理（如 GIC）★
	set_irq_regs(old_regs);           // 恢复旧的寄存器指针
	irq_exit();                       // 退出中断上下文（可能触发 softirq）
}
#endif
