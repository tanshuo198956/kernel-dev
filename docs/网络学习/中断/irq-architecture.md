# Linux 硬中断 (IRQ) 架构详解

## 一、硬件到内核的中断传递全景

```
┌─────────────────────────────────────────────────────────────────────┐
│                        硬件层                                        │
│                                                                     │
│  ┌──────┐  ┌──────┐  ┌──────┐  ┌──────┐  ┌──────┐                 │
│  │网卡   │  │磁盘   │  │USB   │  │Timer │  │GPIO  │  ...            │
│  └──┬───┘  └──┬───┘  └──┬───┘  └──┬───┘  └──┬───┘                 │
│     │         │         │         │         │                       │
│     └─────────┴────┬────┴─────────┴─────────┘                      │
│                    │ IRQ 线（电平/边沿信号）                          │
│                    ▼                                                 │
│  ┌─────────────────────────────────────────────────────────────┐    │
│  │           中断控制器 (GIC / APIC / PLIC)                     │    │
│  │                                                             │    │
│  │  功能：                                                     │    │
│  │  • 收集多个设备的中断信号                                    │    │
│  │  • 优先级仲裁（多个同时触发时选最高优先级）                   │    │
│  │  • 分发到目标 CPU（亲和性路由）                              │    │
│  │  • 屏蔽/启用控制                                            │    │
│  │                                                             │    │
│  │  ARM64: GICv3 (Generic Interrupt Controller v3)              │    │
│  │  x86:   APIC (Advanced Programmable Interrupt Controller)   │    │
│  │  RISC-V: PLIC (Platform-Level Interrupt Controller)         │    │
│  └────────────────────────────┬────────────────────────────────┘    │
│                               │ 中断信号发送到 CPU                   │
└───────────────────────────────┼─────────────────────────────────────┘
                                │
                                ▼
┌───────────────────────────────────────────────────────────────────────┐
│                        CPU 硬件响应                                    │
│                                                                       │
│  1. 完成当前指令                                                       │
│  2. 保存 PC (程序计数器) 和 PSTATE (处理器状态)                         │
│  3. 切换到 EL1 (内核态，ARM64) 或 Ring 0 (x86)                        │
│  4. 禁用中断 (PSTATE.I = 1)                                           │
│  5. 跳转到异常向量表对应条目                                            │
└───────────────────────────────┬───────────────────────────────────────┘
                                │
                                ▼
┌───────────────────────────────────────────────────────────────────────┐
│                   内核异常向量入口 (汇编)                               │
│                                                                       │
│  arch/arm64/kernel/entry.S:                                           │
│                                                                       │
│    el1h_64_irq_handler:                                               │
│      ├─ 保存所有通用寄存器到栈 (struct pt_regs)                        │
│      ├─ 切换到 IRQ 栈 (每 CPU 独立的中断栈)                           │
│      └─ 调用 C 函数 ──→ generic_handle_arch_irq(regs)                 │
└───────────────────────────────┬───────────────────────────────────────┘
                                │
                                ▼
                      进入 C 语言中断处理
```

## 二、内核中断处理分层架构

```
┌────────────────────────────────────────────────────────────────────┐
│  Layer 0: 架构入口                                                  │
│  generic_handle_arch_irq(regs)                                     │
│    → irq_enter()                                                   │
│    → handle_arch_irq(regs)    [函数指针，启动时设置]                │
│    → irq_exit()                                                    │
└───────────────────────────────┬────────────────────────────────────┘
                                │
                                ▼
┌────────────────────────────────────────────────────────────────────┐
│  Layer 1: 中断控制器驱动 (以 GICv3 为例)                            │
│  gic_handle_irq(regs)                                              │
│    ├─ 读取 ICC_IAR1_EL1 寄存器 → 获取硬件中断号 (INTID)            │
│    ├─ 中断号转换: hwirq → Linux virq (通过 irq_domain)             │
│    └─ generic_handle_domain_irq(domain, hwirq)                     │
│         → irq_to_desc(virq)                                        │
│         → generic_handle_irq_desc(desc)                            │
│              → desc->handle_irq(desc)  [中断流处理函数]             │
└───────────────────────────────┬────────────────────────────────────┘
                                │
                                ▼
┌────────────────────────────────────────────────────────────────────┐
│  Layer 2: 中断流处理 (Flow Handler)                                 │
│                                                                    │
│  根据中断类型选择不同的流处理函数：                                  │
│                                                                    │
│  ┌────────────────────────┬───────────────────────────────────┐    │
│  │ 流处理函数              │ 适用场景                          │    │
│  ├────────────────────────┼───────────────────────────────────┤    │
│  │ handle_fasteoi_irq     │ 现代中断控制器 (GIC/APIC)         │    │
│  │                        │ 只需 EOI，无需 mask/unmask        │    │
│  ├────────────────────────┼───────────────────────────────────┤    │
│  │ handle_level_irq       │ 电平触发中断                      │    │
│  │                        │ 处理前 mask，完成后 unmask         │    │
│  ├────────────────────────┼───────────────────────────────────┤    │
│  │ handle_edge_irq        │ 边沿触发中断                      │    │
│  │                        │ 处理前 ack，防止丢边沿             │    │
│  ├────────────────────────┼───────────────────────────────────┤    │
│  │ handle_simple_irq      │ 无需硬件操作的简单中断             │    │
│  ├────────────────────────┼───────────────────────────────────┤    │
│  │ handle_percpu_irq      │ 每 CPU 本地中断（如 timer）       │    │
│  └────────────────────────┴───────────────────────────────────┘    │
│                                                                    │
│  以 handle_fasteoi_irq 为例：                                       │
│    ├─ raw_spin_lock(&desc->lock)                                   │
│    ├─ 检查中断状态 (是否被禁用等)                                   │
│    ├─ handle_irq_event(desc) ──→ Layer 3                           │
│    ├─ irq_chip->irq_eoi()   发送 EOI 给中断控制器                  │
│    └─ raw_spin_unlock(&desc->lock)                                 │
└───────────────────────────────┬────────────────────────────────────┘
                                │
                                ▼
┌────────────────────────────────────────────────────────────────────┐
│  Layer 3: 中断事件处理                                              │
│  handle_irq_event(desc)                                            │
│    ├─ desc->istate &= ~IRQS_PENDING    清除待处理标志              │
│    ├─ 设置 IRQD_IRQ_INPROGRESS        标记正在处理                 │
│    ├─ raw_spin_unlock(&desc->lock)     释放锁（允许嵌套中断）      │
│    │                                                               │
│    ├─ handle_irq_event_percpu(desc)                                │
│    │     ├─ __handle_irq_event_percpu(desc)                        │
│    │     │     └─ for_each_action: ──→ Layer 4                     │
│    │     ├─ add_interrupt_randomness()  收集随机熵                  │
│    │     └─ note_interrupt()            检测虚假中断                │
│    │                                                               │
│    ├─ raw_spin_lock(&desc->lock)       重新获取锁                  │
│    └─ 清除 IRQD_IRQ_INPROGRESS        标记处理完毕                 │
└───────────────────────────────┬────────────────────────────────────┘
                                │
                                ▼
┌────────────────────────────────────────────────────────────────────┐
│  Layer 4: 驱动处理函数                                              │
│  __handle_irq_event_percpu(desc)                                   │
│                                                                    │
│  for_each_action_of_desc(desc, action) {                           │
│      res = action->handler(irq, action->dev_id)  ★ 驱动代码 ★     │
│                                                                    │
│      switch (res) {                                                │
│          IRQ_NONE:         不是我的中断（共享中断时）               │
│          IRQ_HANDLED:      已处理完毕                               │
│          IRQ_WAKE_THREAD:  唤醒中断线程执行 thread_fn              │
│      }                                                             │
│  }                                                                 │
└────────────────────────────────────────────────────────────────────┘
```

## 三、irq_domain：硬件中断号到 Linux 虚拟中断号的映射

```
硬件世界                          Linux 内核世界
─────────                         ──────────────

GIC SPI #32  ──┐                ┌── virq 46 → irq_desc[46]
GIC SPI #33  ──┤                ├── virq 47 → irq_desc[47]
GIC SPI #34  ──┤  irq_domain   ├── virq 48 → irq_desc[48]
  ...        ──┤  (映射表)     ├── ...
GIC PPI #14  ──┤                ├── virq 30 → irq_desc[30]
GPIO pin 5   ──┤  (级联)       ├── virq 200 → irq_desc[200]
GPIO pin 6   ──┘                └── virq 201 → irq_desc[201]

为什么需要 irq_domain？
┌─────────────────────────────────────────────────────────────┐
│ 1. 硬件中断号不唯一：多个中断控制器可能有相同编号             │
│ 2. 级联支持：GPIO 控制器挂在 GIC 下面，需要二级映射          │
│ 3. 动态分配：设备树描述的中断在启动时动态映射                │
│ 4. 解耦：驱动不关心物理连接，只用 Linux 虚拟中断号          │
└─────────────────────────────────────────────────────────────┘

设备树中的中断描述：
  interrupts = <GIC_SPI 32 IRQ_TYPE_LEVEL_HIGH>;
       │
       ▼ 内核解析设备树时
  irq_domain_alloc_irqs()
       │
       ├─ 分配一个 virq（如 46）
       ├─ 创建 hwirq(32) → virq(46) 的映射
       └─ 设置 irq_desc[46] 的 irq_chip 和 flow handler
```

## 四、irq_chip：中断控制器操作抽象

```
struct irq_chip {
    const char  *name;           // 控制器名称 ("GICv3", "APIC")

    // 核心操作回调：
    void (*irq_mask)(irq_data);      // 屏蔽中断（禁止触发）
    void (*irq_unmask)(irq_data);    // 取消屏蔽
    void (*irq_ack)(irq_data);       // 确认中断（边沿触发）
    void (*irq_eoi)(irq_data);       // 发送 End-of-Interrupt 信号
    int  (*irq_set_type)(irq_data);  // 设置触发类型
    int  (*irq_set_affinity)(irq_data, cpumask); // 设置 CPU 亲和性
    void (*irq_enable)(irq_data);    // 启用中断
    void (*irq_disable)(irq_data);   // 禁用中断
};

不同流处理函数对 irq_chip 的调用模式：

handle_fasteoi_irq:
    action->handler()
    chip->irq_eoi()              ← 只需 EOI

handle_level_irq:
    chip->irq_mask()             ← 先屏蔽
    chip->irq_ack()
    action->handler()
    chip->irq_unmask()           ← 后恢复

handle_edge_irq:
    chip->irq_ack()              ← 先确认（防丢边沿）
    action->handler()
    如果期间又触发: 再次处理
```

## 五、中断线程化 (Threaded IRQ)

```
传统模式:                              线程化模式:
─────────                              ──────────

硬中断上下文（不可睡眠）                硬中断上下文（极短）
┌──────────────────────┐               ┌──────────────────────┐
│  action->handler()   │               │  action->handler()   │
│  • 读设备状态         │               │  • 快速确认           │
│  • 处理数据           │               │  • 返回 IRQ_WAKE_THREAD│
│  • 清除中断           │               └──────────┬───────────┘
│  • 返回 IRQ_HANDLED  │                          │
└──────────────────────┘                          ▼
                                       进程上下文（可睡眠，可被调度）
                                       ┌──────────────────────┐
                                       │  irq/%d-%s 线程:     │
                                       │  action->thread_fn() │
                                       │  • 处理数据           │
                                       │  • 可以睡眠           │
                                       │  • 可以获取 mutex     │
                                       │  • 返回 IRQ_HANDLED  │
                                       └──────────────────────┘

线程化中断的内核线程生命周期:

request_threaded_irq()
    └─ __setup_irq()
        └─ kthread_create(irq_thread, ...)
             创建线程 "irq/%d-%s"
             │
             ▼
┌─────────────────────────────────────────────┐
│  irq_thread() 主循环                         │
│                                             │
│  while (!irq_wait_for_interrupt(action)) {  │
│      ← 睡眠等待 IRQTF_RUNTHREAD 被设置      │
│                                             │
│      irq_thread_fn(desc, action)            │
│        → action->thread_fn(irq, dev_id)     │
│                                             │
│      如果 IRQF_ONESHOT:                      │
│        unmask_threaded_irq(desc)            │
│        → 处理完才恢复中断                    │
│  }                                          │
└─────────────────────────────────────────────┘
```

## 六、共享中断 (Shared IRQ)

```
多个设备共用一条中断线：

IRQ 线 ─────┬──── 设备 A
            ├──── 设备 B
            └──── 设备 C

irq_desc[N]:
┌─────────────────────────────────────────┐
│  action 链表:                            │
│                                         │
│  ┌─────────┐    ┌─────────┐    ┌─────────┐
│  │action A │───→│action B │───→│action C │───→ NULL
│  │handler_a│    │handler_b│    │handler_c│
│  │dev_id_a │    │dev_id_b │    │dev_id_c │
│  └─────────┘    └─────────┘    └─────────┘
└─────────────────────────────────────────┘

中断触发时的处理：

for_each_action_of_desc(desc, action) {
    res = action->handler(irq, action->dev_id);
    // handler_a: 检查设备 A → 不是我的 → 返回 IRQ_NONE
    // handler_b: 检查设备 B → 是我的！ → 处理 → 返回 IRQ_HANDLED
    // handler_c: 检查设备 C → 不是我的 → 返回 IRQ_NONE
}

共享中断的约束：
┌─────────────────────────────────────────────────────────────────┐
│ • 所有共享者必须用 IRQF_SHARED 标志                              │
│ • 所有共享者必须传入非 NULL 的 dev_id（free_irq 时用来区分）      │
│ • handler 必须能判断中断是否来自自己的设备                        │
│ • 触发类型必须兼容（不能一个边沿一个电平）                        │
└─────────────────────────────────────────────────────────────────┘
```

## 七、中断亲和性 (IRQ Affinity)

```
控制中断由哪些 CPU 处理：

$ cat /proc/irq/32/smp_affinity
f                               ← 0b1111 = CPU 0,1,2,3 都可以

$ echo 2 > /proc/irq/32/smp_affinity
                                ← 0b0010 = 只由 CPU 1 处理

内核实现：
  irq_set_affinity()
    → chip->irq_set_affinity()
      → 写中断控制器的路由寄存器

网卡多队列的典型配置：

┌──────┐     IRQ 32 → CPU 0 → RX Queue 0
│      │     IRQ 33 → CPU 1 → RX Queue 1
│ 网卡  │     IRQ 34 → CPU 2 → RX Queue 2
│      │     IRQ 35 → CPU 3 → RX Queue 3
└──────┘

效果：每个 CPU 独立处理自己队列的中断，无锁竞争
通过 irqbalance 守护进程或手动设置实现
```

## 八、中断状态管理

```
irq_desc->depth 控制嵌套禁用：

  disable_irq(irq)    → depth++, 如果 0→1 则真正屏蔽
  disable_irq(irq)    → depth++  (嵌套，不重复屏蔽)
  enable_irq(irq)     → depth--, 不恢复（还有一层）
  enable_irq(irq)     → depth--, 0 则真正取消屏蔽


irq_desc->istate 内部状态位：

  IRQS_PENDING        中断处理期间又收到了中断（边沿触发）
  IRQS_DISABLED       中断已被禁用
  IRQS_WAITING        等待首次中断（用于探测）
  IRQS_NMI            此中断配置为 NMI

irq_data->state_use_accessors 状态位：

  IRQD_IRQ_INPROGRESS    正在执行处理函数
  IRQD_LEVEL             电平触发
  IRQD_PER_CPU           per-CPU 中断
  IRQD_AFFINITY_SET      亲和性已被用户设置
  IRQD_MANAGED_SHUTDOWN  管理的中断已关闭
```

## 九、虚假中断检测 (Spurious IRQ)

```
note_interrupt() 机制：

  每次中断处理后调用 note_interrupt()
      │
      ├─ 如果返回 IRQ_NONE（所有 handler 都不认领）
      │     irq_count++
      │     irqs_unhandled++
      │
      └─ 每 100000 次中断检查一次：
           如果 unhandled > 99900 (99.9% 未处理)
               → 打印警告
               → 禁用该中断
               → 防止中断风暴锁死系统

输出示例：
  irq 19: nobody cared (try booting with the "irqpoll" option)
  Disabling IRQ #19
```

## 十、/proc/interrupts 解读

```
$ cat /proc/interrupts
           CPU0       CPU1       CPU2       CPU3
  1:      12045          0          0          0  GICv3  edge   timer
 30:       8832       7291       6543       7102  GICv3  level  eth0
 31:        142          0          0          0  GICv3  edge   uart
 33:         56          0          0          0  GICv3  level  virtio0

字段含义：
┌─────┬───────────────────┬──────────┬────────┬──────────┐
│ IRQ │ 每 CPU 中断次数    │ 控制器名  │ 触发    │ 设备名    │
│ 号  │                   │ (chip)   │ 类型    │ (devname)│
└─────┴───────────────────┴──────────┴────────┴──────────┘

触发类型：
  edge  - 边沿触发（信号跳变时触发一次）
  level - 电平触发（信号保持时持续触发）
```

## 十一、ARM64 GICv3 中断类型

```
┌────────────────────────────────────────────────────────────────┐
│  GICv3 中断类型                                                 │
├──────────┬─────────┬───────────────────────────────────────────┤
│ 类型      │ INTID   │ 说明                                      │
├──────────┼─────────┼───────────────────────────────────────────┤
│ SGI      │ 0-15    │ 软件生成中断 (IPI，核间通信)               │
│ PPI      │ 16-31   │ 私有外设中断 (每 CPU 独有，如 timer)       │
│ SPI      │ 32-1019 │ 共享外设中断 (设备中断，可路由到任意 CPU)  │
│ LPI      │ 8192+   │ 局部特定中断 (MSI, 消息信号中断)          │
└──────────┴─────────┴───────────────────────────────────────────┘

GICv3 处理流程：
  1. 设备触发中断 → GIC Distributor 收到
  2. Distributor 根据亲和性路由到目标 CPU 的 Redistributor
  3. Redistributor 通知 CPU Interface
  4. CPU Interface 向 CPU 核心发送 IRQ 异常
  5. CPU 读取 ICC_IAR1_EL1 获取 INTID（同时 acknowledge）
  6. CPU 处理中断
  7. CPU 写入 ICC_EOIR1_EL1 发送 EOI（End of Interrupt）
```

## 十二、完整调用链：网卡中断从硬件到驱动

```
网卡 DMA 完成，拉高 SPI #30 中断线
    │
    ▼
GICv3 Distributor
    → 路由到 CPU1 (根据亲和性设置)
    → CPU1 的 IRQ 异常触发
    │
    ▼
arch/arm64/kernel/entry.S: el1h_64_irq_handler
    → 保存 pt_regs
    → 切换到 IRQ 栈
    │
    ▼
generic_handle_arch_irq(regs)              [handle.c]
    │
    ├─ irq_enter()                          [softirq.c]
    │     preempt_count += HARDIRQ_OFFSET
    │
    ├─ handle_arch_irq(regs)               [= gic_handle_irq]
    │     │
    │     ├─ 读 ICC_IAR1_EL1 → INTID = 30
    │     ├─ irq_domain 查找: hwirq 30 → virq 46
    │     └─ generic_handle_irq_desc(irq_desc[46])
    │           │
    │           └─ desc->handle_irq(desc)  [= handle_fasteoi_irq]
    │                 │
    │                 ├─ spin_lock(&desc->lock)
    │                 ├─ handle_irq_event(desc)     [handle.c]
    │                 │     │
    │                 │     ├─ 设置 INPROGRESS
    │                 │     ├─ spin_unlock(&desc->lock)
    │                 │     │
    │                 │     ├─ __handle_irq_event_percpu(desc)
    │                 │     │     │
    │                 │     │     └─ action->handler(46, netdev)
    │                 │     │           │
    │                 │     │           │  ★ 网卡驱动的中断处理函数 ★
    │                 │     │           │  virtio_net_interrupt():
    │                 │     │           │    napi_schedule(&vi->napi)
    │                 │     │           │      → __raise_softirq_irqoff(NET_RX_SOFTIRQ)
    │                 │     │           │    return IRQ_HANDLED
    │                 │     │           │
    │                 │     │     ├─ add_interrupt_randomness()
    │                 │     │     └─ note_interrupt()
    │                 │     │
    │                 │     ├─ spin_lock(&desc->lock)
    │                 │     └─ 清除 INPROGRESS
    │                 │
    │                 ├─ chip->irq_eoi()  → 写 ICC_EOIR1_EL1
    │                 └─ spin_unlock(&desc->lock)
    │
    └─ irq_exit()                          [softirq.c]
          preempt_count -= HARDIRQ_OFFSET
          if (local_softirq_pending())     ← NET_RX_SOFTIRQ 已挂起
              invoke_softirq()
                → __do_softirq()
                  → net_rx_action()        ← 网络收包处理开始
                    → napi_poll()
                      → 驱动的 poll 函数
                        → napi_gro_receive()
                          → 进入协议栈...
```

## 十三、调试断点建议

| 调试目标 | 断点位置 | 观察内容 |
|----------|----------|----------|
| 中断入口 | `generic_handle_arch_irq` | 所有中断的总入口 |
| GIC 处理 | `gic_handle_irq` | 硬件中断号、路由 |
| 流处理 | `handle_fasteoi_irq` | 中断流控制 |
| 事件分发 | `__handle_irq_event_percpu` | 驱动 handler 调用 |
| 中断注册 | `request_threaded_irq` | 驱动注册中断 |
| 中断释放 | `free_irq` | 驱动卸载中断 |
| 线程唤醒 | `__irq_wake_thread` | 线程化中断触发 |
| 虚假检测 | `note_interrupt` | 未处理中断计数 |
| 中断退出 | `__irq_exit_rcu` | hardirq→softirq 转换点 |

## 十四、中断相关内核参数

| 参数 | 作用 |
|------|------|
| `threadirqs` | 强制所有可线程化中断使用线程模式 |
| `noirqdebug` | 禁用虚假中断检测 |
| `irqpoll` | 启用中断轮询（debug 虚假中断时使用） |
| `irqaffinity=0-3` | 默认中断亲和性 |
| `irqhandler.duration_warn_us=1000` | 中断处理超过 1ms 时警告 |
| `nokaslr` | 关闭地址随机化（调试必备） |
