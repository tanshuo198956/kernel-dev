// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 1992, 1998-2006 Linus Torvalds, Ingo Molnar
 * Copyright (C) 2005-2006 Thomas Gleixner
 *
 * 此文件包含驱动程序到 IRQ 子系统的 API。
 * 核心函数：request_irq / request_threaded_irq / free_irq
 *
 * 本文件提取了 manage.c 中最核心的中断注册/释放逻辑并加以注释。
 * 完整源码位于 linux/kernel/irq/manage.c（约 2700 行）
 */

// ======================== 关键数据结构说明 ========================

/*
 * struct irq_desc - 中断描述符（每个中断号一个）
 *
 * ┌─────────────────────────────────────────────────┐
 * │ irq_desc                                        │
 * ├─────────────────────────────────────────────────┤
 * │ irq_data        → 中断号、硬件信息、chip 指针   │
 * │ action          → irqaction 链表头（共享中断）   │
 * │ handle_irq      → 中断流处理函数                 │
 * │ depth           → 嵌套禁用计数                   │
 * │ lock            → 保护此描述符的自旋锁           │
 * │ threads_active  → 活跃的中断线程计数             │
 * │ wait_for_threads→ synchronize_irq 等待队列       │
 * └─────────────────────────────────────────────────┘
 *
 * struct irqaction - 中断动作（驱动注册的处理信息）
 *
 * ┌─────────────────────────────────────────────────┐
 * │ irqaction                                       │
 * ├─────────────────────────────────────────────────┤
 * │ handler     → 硬中断处理函数（上半部）           │
 * │ thread_fn   → 线程化处理函数（下半部）           │
 * │ flags       → IRQF_SHARED / IRQF_ONESHOT 等    │
 * │ name        → 设备名（/proc/interrupts 显示）   │
 * │ dev_id      → 设备标识（共享中断时区分来源）     │
 * │ thread      → 中断线程 task_struct 指针         │
 * │ thread_mask → oneshot 掩码位                    │
 * │ next        → 下一个动作（共享中断链表）         │
 * └─────────────────────────────────────────────────┘
 */

// ======================== 中断同步 ========================

/**
 * synchronize_hardirq - 等待硬中断处理完成
 * @irq: 中断号
 *
 * 等待指定中断的硬中断处理函数在其他 CPU 上执行完毕。
 * 不等待线程化处理函数。
 *
 * 注意：如果你持有 IRQ 处理函数需要的资源并调用此函数，会死锁！
 */
bool synchronize_hardirq(unsigned int irq)
{
	struct irq_desc *desc = irq_to_desc(irq);  // 中断号转描述符

	if (desc) {
		// 自旋等待 IRQD_IRQ_INPROGRESS 标志清除
		// 即等到硬中断处理函数返回
		__synchronize_hardirq(desc, false);
		return !atomic_read(&desc->threads_active);  // 返回线程是否也完成
	}

	return true;
}

/**
 * synchronize_irq - 等待中断完全处理完毕（含线程）
 * @irq: 中断号
 *
 * 等待硬中断处理和线程化处理全部完成。
 * 可能会睡眠（等待线程完成），不可在中断上下文调用。
 *
 * 典型用途：驱动卸载前确保中断处理不再执行。
 */
void synchronize_irq(unsigned int irq)
{
	struct irq_desc *desc = irq_to_desc(irq);

	if (desc) {
		synchronize_irqwork(desc);        // 等待 redirect 工作完成
		__synchronize_hardirq(desc, true); // 等待硬中断完成（含芯片检查）
		// 等待所有中断线程完成
		wait_event(desc->wait_for_threads, !atomic_read(&desc->threads_active));
	}
}

// ======================== 核心 API：注册中断 ========================

/**
 * request_threaded_irq - 分配并注册中断处理函数
 * @irq:        中断号
 * @handler:    硬中断处理函数（上半部）
 *              如果为 NULL 且 thread_fn != NULL，使用默认处理函数
 * @thread_fn:  线程化处理函数（下半部，在内核线程中执行，可睡眠）
 *              如果为 NULL，不创建中断线程
 * @irqflags:   标志位
 * @devname:    设备名（出现在 /proc/interrupts）
 * @dev_id:     设备标识（传给 handler 的 cookie，共享中断必须非 NULL）
 *
 * 返回值：0 成功，负值失败
 *
 * ┌──────────────────────────────────────────────────────────────────┐
 * │ 使用模式                                                         │
 * ├──────────────────────────────────────────────────────────────────┤
 * │ 1. 纯硬中断:  handler=my_isr,  thread_fn=NULL                   │
 * │    → 所有处理在硬中断上下文完成                                   │
 * │                                                                  │
 * │ 2. 线程化:    handler=my_quick, thread_fn=my_work                │
 * │    → handler 快速确认，返回 IRQ_WAKE_THREAD                      │
 * │    → my_work 在 irq/%d-name 线程中执行                           │
 * │                                                                  │
 * │ 3. 纯线程化:  handler=NULL,     thread_fn=my_work                │
 * │    → 使用默认 handler（直接返回 IRQ_WAKE_THREAD）                │
 * │    → 所有处理在线程中完成                                        │
 * └──────────────────────────────────────────────────────────────────┘
 *
 * 常用标志位：
 *   IRQF_SHARED       - 共享中断（多设备共用一个中断线）
 *   IRQF_ONESHOT      - 保持中断屏蔽直到线程函数执行完毕
 *   IRQF_NO_THREAD    - 禁止被线程化（即使 force_irqthreads）
 *   IRQF_TRIGGER_*    - 指定触发方式（上升沿/下降沿/高电平/低电平）
 *   IRQF_NO_AUTOEN    - 注册后不自动启用中断
 */
int request_threaded_irq(unsigned int irq, irq_handler_t handler,
			 irq_handler_t thread_fn, unsigned long irqflags,
			 const char *devname, void *dev_id)
{
	struct irqaction *action;
	struct irq_desc *desc;
	int retval;

	// 检查中断号是否有效
	if (irq == IRQ_NOTCONNECTED)
		return -ENOTCONN;

	/*
	 * 合法性检查：
	 * - 共享中断必须有非空 dev_id（否则 free_irq 时无法区分）
	 * - 共享中断不能与 NO_AUTOEN 同时使用（会导致永远等待）
	 * - COND_SUSPEND 只对共享中断有意义
	 * - NO_SUSPEND 和 COND_SUSPEND 不能同时使用
	 */
	if (((irqflags & IRQF_SHARED) && !dev_id) ||
	    ((irqflags & IRQF_SHARED) && (irqflags & IRQF_NO_AUTOEN)) ||
	    (!(irqflags & IRQF_SHARED) && (irqflags & IRQF_COND_SUSPEND)) ||
	    ((irqflags & IRQF_NO_SUSPEND) && (irqflags & IRQF_COND_SUSPEND)))
		return -EINVAL;

	desc = irq_to_desc(irq);  // 中断号 → 描述符
	if (!desc)
		return -EINVAL;

	// 检查此中断是否允许被请求
	if (!irq_settings_can_request(desc) ||
	    WARN_ON(irq_settings_is_per_cpu_devid(desc)))
		return -EINVAL;

	// 如果没有提供 handler 但有 thread_fn，使用默认 handler
	// 默认 handler 直接返回 IRQ_WAKE_THREAD
	if (!handler) {
		if (!thread_fn)
			return -EINVAL;  // handler 和 thread_fn 不能都为 NULL
		handler = irq_default_primary_handler;
	}

	// 分配 irqaction 结构
	action = kzalloc_obj(struct irqaction);
	if (!action)
		return -ENOMEM;

	// 填充 irqaction 字段
	action->handler = handler;       // 硬中断处理函数
	action->thread_fn = thread_fn;   // 线程化处理函数
	action->flags = irqflags;        // 标志
	action->name = devname;          // 设备名
	action->dev_id = dev_id;         // 设备标识

	// 中断控制器电源管理：确保 chip 上电
	retval = irq_chip_pm_get(&desc->irq_data);
	if (retval < 0) {
		kfree(action);
		return retval;
	}

	// ★ 核心：将 action 安装到 desc 上 ★
	// __setup_irq 会：
	//   1. 创建中断线程（如果 thread_fn != NULL）
	//   2. 将 action 加入 desc->action 链表
	//   3. 启用中断（除非 IRQF_NO_AUTOEN）
	//   4. 注册 /proc/irq/N/ 文件
	retval = __setup_irq(irq, desc, action);

	if (retval) {
		irq_chip_pm_put(&desc->irq_data);
		kfree(action->secondary);
		kfree(action);
	}

	return retval;
}
EXPORT_SYMBOL(request_threaded_irq);

// ======================== 便捷宏：request_irq ========================

/*
 * request_irq 实际上是 request_threaded_irq 的简单封装：
 *
 * static inline int request_irq(unsigned int irq, irq_handler_t handler,
 *                               unsigned long flags, const char *name, void *dev)
 * {
 *     return request_threaded_irq(irq, handler, NULL, flags, name, dev);
 * }
 *
 * 即 thread_fn = NULL，纯硬中断模式。
 */

// ======================== 核心 API：释放中断 ========================

/**
 * free_irq - 释放中断
 * @irq:    中断号
 * @dev_id: 与 request_irq 时相同的设备标识
 *
 * 移除该中断上对应 dev_id 的处理函数。
 * 如果是该中断的最后一个处理函数，则禁用并释放中断。
 *
 * 此函数会等待正在执行的中断处理函数完成（调用 synchronize_irq）。
 * 不可在中断上下文调用。
 *
 * 返回：设备名字符串（或 NULL）
 */
const void *free_irq(unsigned int irq, void *dev_id)
{
	struct irq_desc *desc = irq_to_desc(irq);
	struct irqaction *action;
	const char *devname;

	if (!desc || WARN_ON(irq_settings_is_per_cpu_devid(desc)))
		return NULL;

	// __free_irq 会：
	//   1. 从 desc->action 链表中找到匹配 dev_id 的 action
	//   2. 等待正在执行的处理完成
	//   3. 停止中断线程
	//   4. 如果是最后一个 action，禁用中断
	action = __free_irq(desc, dev_id);

	if (!action)
		return NULL;

	devname = action->name;
	kfree(action);       // 释放 irqaction 内存
	return devname;      // 返回设备名
}
EXPORT_SYMBOL(free_irq);

// ======================== 强制线程化支持 ========================

/*
 * 内核启动参数 "threadirqs" 会强制所有可线程化的中断使用线程模式。
 *
 * 效果：
 *   - 所有中断处理函数变成 RT 可调度的内核线程
 *   - 减少硬中断上下文的时间，提高实时性
 *   - 中断线程名格式：irq/%d-%s (中断号-设备名)
 *
 * 例外（不会被线程化的中断）：
 *   - 标记了 IRQF_NO_THREAD 的
 *   - 标记了 IRQF_PERCPU 的（per-CPU 中断如 timer）
 *   - 标记了 IRQF_ONESHOT 的（已经是线程化的）
 */

#if defined(CONFIG_IRQ_FORCED_THREADING) && !defined(CONFIG_PREEMPT_RT)
// 静态分支 key：控制 force_irqthreads 是否生效
DEFINE_STATIC_KEY_FALSE(force_irqthreads_key);

static int __init setup_forced_irqthreads(char *arg)
{
	static_branch_enable(&force_irqthreads_key);  // 启用强制线程化
	return 0;
}
early_param("threadirqs", setup_forced_irqthreads);  // 注册启动参数
#endif

// ======================== 中断注册完整流程图 ========================

/*
 * 驱动调用 request_irq() 的完整流程：
 *
 *  驱动代码:
 *    ret = request_irq(irq, my_handler, IRQF_SHARED, "my_dev", dev);
 *         │
 *         ▼
 *  request_threaded_irq(irq, my_handler, NULL, flags, name, dev_id)
 *         │
 *         ├─ 参数合法性检查
 *         ├─ irq_to_desc(irq)              获取中断描述符
 *         ├─ kzalloc(irqaction)            分配动作结构
 *         ├─ 填充 action 字段
 *         │
 *         └─ __setup_irq(irq, desc, action)
 *               │
 *               ├─ 如果 thread_fn != NULL:
 *               │     创建内核线程 "irq/%d-%s"
 *               │     线程函数: irq_thread()
 *               │
 *               ├─ 获取 desc->lock
 *               │
 *               ├─ 如果是第一个 action:
 *               │     设置触发类型
 *               │     调用 irq_startup() 启用中断
 *               │
 *               ├─ 如果是共享中断 (已有 action):
 *               │     检查标志兼容性
 *               │     加入链表尾部
 *               │
 *               ├─ 释放 desc->lock
 *               │
 *               └─ 注册 /proc/irq/N/name
 *
 *
 * 中断触发时的调用链：
 *
 *  硬件中断
 *    → CPU 异常向量 (arch/arm64/kernel/entry.S)
 *      → generic_handle_arch_irq()
 *        → irq_enter()
 *        → handle_arch_irq()  [= gic_handle_irq]
 *          → 读取 GIC IAR 寄存器获取中断号
 *          → generic_handle_domain_irq()
 *            → irq_to_desc(irq)
 *            → desc->handle_irq(desc)  [= handle_fasteoi_irq 等]
 *              → handle_irq_event(desc)
 *                → handle_irq_event_percpu(desc)
 *                  → __handle_irq_event_percpu(desc)
 *                    → for_each_action:
 *                        action->handler(irq, dev_id)  ★ 驱动代码 ★
 *                          │
 *                          ├─ 返回 IRQ_HANDLED  → 处理完毕
 *                          ├─ 返回 IRQ_NONE     → 不是我的中断
 *                          └─ 返回 IRQ_WAKE_THREAD → 唤醒中断线程
 *                               → __irq_wake_thread()
 *                                 → wake_up_state(thread)
 *                                   → 中断线程执行 thread_fn()
 *        → irq_exit()
 *          → 可能触发 softirq
 */
