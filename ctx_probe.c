// ctx_probe.c
#include <linux/module.h>
#include <linux/version.h>
#include <linux/preempt.h>
#include <linux/hardirq.h>
#include <linux/irqflags.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>
#include <linux/sched.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
#define ctx_del_timer_sync(t) timer_delete_sync(t)
#else
#define ctx_del_timer_sync(t) del_timer_sync(t)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
#define ctx_hrtimer_setup(t, fn) \
	hrtimer_setup((t), (fn), CLOCK_MONOTONIC, HRTIMER_MODE_REL)
#else
#define ctx_hrtimer_setup(t, fn) do { \
	hrtimer_init((t), CLOCK_MONOTONIC, HRTIMER_MODE_REL); \
	(t)->function = (fn); } while (0)
#endif

/* Stand-in for might_sleep(): warns if sleeping would be illegal here. */
#define CTX_ASSERT_MAY_SLEEP(where)                                            \
	WARN_ONCE(in_interrupt() || irqs_disabled() ||                         \
		  (IS_ENABLED(CONFIG_PREEMPT_COUNT) && preempt_count() != 0),  \
		  "ctx_probe: '%s' must not sleep here (pc=0x%x irqs_off=%d)\n",\
		  where, preempt_count(), !!irqs_disabled())

static void probe_ctx(const char *where)
{
	unsigned int pc = preempt_count();

	pr_info("%-26s pc=0x%05x [preempt=%u softirq=%u hardirq=%u nmi=%u] task=%d serving_sirq=%d sirq=%d hirq=%d intr=%d irqs_off=%d preemptible=%d cur=%s/%d\n",
		where, pc,
		(pc & PREEMPT_MASK) >> PREEMPT_SHIFT,
		(pc & SOFTIRQ_MASK) >> SOFTIRQ_SHIFT,
		(pc & HARDIRQ_MASK) >> HARDIRQ_SHIFT,
		(pc & NMI_MASK) >> NMI_SHIFT,
		!!in_task(), !!in_serving_softirq(), !!in_softirq(),
		!!in_hardirq(), !!in_interrupt(),
		!!irqs_disabled(), !!preemptible(),
		current->comm, current->pid);
}

static DEFINE_SPINLOCK(lock_proc);
static DEFINE_SPINLOCK(lock_soft);
static DEFINE_SPINLOCK(lock_hard);
static DEFINE_SPINLOCK(lock_work);

static struct timer_list soft_timer;
static struct hrtimer hard_timer;
static struct delayed_work kw;

static void run_process_probes(void)
{
	unsigned long flags;

	probe_ctx("process: plain");
	CTX_ASSERT_MAY_SLEEP("process: plain");

	spin_lock(&lock_proc);
	probe_ctx("process: spin_lock");
	CTX_ASSERT_MAY_SLEEP("process: spin_lock");
	spin_unlock(&lock_proc);

	spin_lock_bh(&lock_proc);
	probe_ctx("process: spin_lock_bh");
	spin_unlock_bh(&lock_proc);

	spin_lock_irqsave(&lock_proc, flags);
	probe_ctx("process: irqsave");
	spin_unlock_irqrestore(&lock_proc, flags);

	preempt_disable();
	probe_ctx("process: preempt_disable");
	preempt_enable();

	local_irq_disable();
	probe_ctx("process: local_irq_disable");
	local_irq_enable();
}

static void soft_fn(struct timer_list *t)
{
	probe_ctx("timer_list cb");
	CTX_ASSERT_MAY_SLEEP("timer_list cb");

	spin_lock_bh(&lock_soft);
	probe_ctx("timer_list + spin_lock_bh");
	spin_unlock_bh(&lock_soft);
}

static enum hrtimer_restart hard_fn(struct hrtimer *t)
{
	probe_ctx("hrtimer cb");
	CTX_ASSERT_MAY_SLEEP("hrtimer cb");

	spin_lock(&lock_hard);
	probe_ctx("hrtimer + spin_lock");
	spin_unlock(&lock_hard);
	return HRTIMER_NORESTART;
}

static void work_fn(struct work_struct *w)
{
	unsigned long flags;

	probe_ctx("kworker cb");
	CTX_ASSERT_MAY_SLEEP("kworker cb");

	spin_lock_irqsave(&lock_work, flags);
	probe_ctx("kworker + irqsave");
	CTX_ASSERT_MAY_SLEEP("kworker + irqsave");
	spin_unlock_irqrestore(&lock_work, flags);
}

static int __init ctx_init(void)
{
	pr_info("ctx_probe: PREEMPT_COUNT=%d DEBUG_ATOMIC_SLEEP=%d PROVE_LOCKING=%d PREEMPT_RT=%d\n",
		IS_ENABLED(CONFIG_PREEMPT_COUNT),
		IS_ENABLED(CONFIG_DEBUG_ATOMIC_SLEEP),
		IS_ENABLED(CONFIG_PROVE_LOCKING),
		IS_ENABLED(CONFIG_PREEMPT_RT));

	run_process_probes();

	timer_setup(&soft_timer, soft_fn, 0);
	mod_timer(&soft_timer, jiffies + msecs_to_jiffies(100));

	ctx_hrtimer_setup(&hard_timer, hard_fn);
	hrtimer_start(&hard_timer, ms_to_ktime(200), HRTIMER_MODE_REL);

	INIT_DELAYED_WORK(&kw, work_fn);
	schedule_delayed_work(&kw, msecs_to_jiffies(300));
	return 0;
}

static void __exit ctx_exit(void)
{
	hrtimer_cancel(&hard_timer);
	ctx_del_timer_sync(&soft_timer);
	cancel_delayed_work_sync(&kw);
}

module_init(ctx_init);
module_exit(ctx_exit);
MODULE_LICENSE("GPL");