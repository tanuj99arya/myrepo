// irq_mask.c - Topic 6: disable_irq / enable_irq nesting, lazy disable, and what
// "wait for the handler" really means (disable_irq_nosync vs disable_irq).
//
//  sudo  insmod irq_mask.ko part=0 [flow=0|1] [chip_disable=0|1] [unbalanced=0|1]
//   insmod irq_mask.ko part=1
//
// Same style as irq_flags.c: everything runs inside init and is undone before init
// returns, so the module that stays loaded is empty (exit function intentionally empty).
// Read the trace with: sudo dmesg | tail -70
//
// part=0  nesting depth and what an interrupt does while the line is disabled
//   flow=0  fasteoi flow, level semantics (the device keeps asserting until acked)
//   flow=1  edge flow (an event that arrives while disabled must be replayed)
//   chip_disable=1  the fake chip implements irq_disable/irq_enable (eager), 0 = lazy
// part=1  a handler is running on ANOTHER CPU while we disable the line
//
// Fake-hardware limits (same as irq_flags.c): "raising" an interrupt calls the flow
// handler from process context with local IRQs off, and the fake keeps its own model
// of the controller mask bit (line_masked). A real edge controller would latch an edge
// that arrives while masked; this fake simply drops it, so in flow=1 only the CORE's
// own pending bookkeeping can replay an event.
//
// Not compiled by its author (no kernel build tree in the sandbox); prototypes and
// inline helpers were checked against v6.8 headers.

#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/numa.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/completion.h>
#include <linux/ktime.h>
#include <linux/smp.h>

static int part;
module_param(part, int, 0444);
static int flow;
module_param(flow, int, 0444);
MODULE_PARM_DESC(flow, "0 = fasteoi/level semantics, 1 = edge flow");
static int chip_disable;
module_param(chip_disable, int, 0444);
MODULE_PARM_DESC(chip_disable, "1 = fake chip implements irq_disable/irq_enable (no lazy disable)");
static int unbalanced;
module_param(unbalanced, int, 0444);
MODULE_PARM_DESC(unbalanced, "1 = one enable_irq() too many at the end of part 0");

#define T(fmt, ...) pr_info("irq_mask: " fmt "\n", ##__VA_ARGS__)

static unsigned int virq;
static bool line_masked;          /* our model of the controller's mask bit */
static u32 dev_status;            /* 1 = device is asserting */
static unsigned long hcalls;      /* times the device handler ran */
static int slow_ms;               /* part 1: how long the handler takes */
static bool in_handler;

/* ---- the fake controller: every callback is traced ---- */
static void fc_mask(struct irq_data *d)    { WRITE_ONCE(line_masked, true);  T("   [chip] irq_mask"); }
static void fc_unmask(struct irq_data *d)  { WRITE_ONCE(line_masked, false); T("   [chip] irq_unmask"); }
static void fc_eoi(struct irq_data *d)     { T("   [chip] irq_eoi"); }
static void fc_ack(struct irq_data *d)     { T("   [chip] irq_ack"); }
static void fc_disable(struct irq_data *d) { WRITE_ONCE(line_masked, true);  T("   [chip] irq_disable"); }
static void fc_enable(struct irq_data *d)  { WRITE_ONCE(line_masked, false); T("   [chip] irq_enable"); }

static struct irq_chip fchip = {
	.name       = "fakechip",
	.irq_mask   = fc_mask,
	.irq_unmask = fc_unmask,
	.irq_eoi    = fc_eoi,
	.irq_ack    = fc_ack,
};

static irqreturn_t dev_isr(int irq, void *id)
{
	hcalls++;
	T("   [handler] runs on CPU %d, device asserting = %u", smp_processor_id(),
	  READ_ONCE(dev_status));
	if (slow_ms) {
		WRITE_ONCE(in_handler, true);
		mdelay(slow_ms);                /* a slow handler; IRQs are off, we are in the flow */
		WRITE_ONCE(in_handler, false);
	}
	WRITE_ONCE(dev_status, 0);              /* device-level ack */
	return IRQ_HANDLED;
}

static void deliver(void)
{
	unsigned long flags;

	local_irq_save(flags);
	generic_handle_irq(virq);
	local_irq_restore(flags);
}

static void raise_line(const char *why)
{
	T("%s", why);
	WRITE_ONCE(dev_status, 1);
	if (READ_ONCE(line_masked)) {
		T("   controller line is MASKED: nothing delivered (device keeps asserting)");
		return;
	}
	deliver();
}

/* A level controller re-presents the interrupt as soon as it is unmasked and the
 * device is still asserting. The fake has to do that by hand. */
static void level_resample(void)
{
	if (flow == 0 && READ_ONCE(dev_status) && !READ_ONCE(line_masked)) {
		T("   (level hardware: device still asserting and line unmasked -> re-delivered)");
		deliver();
	}
}

static void state(const char *when)
{
	struct irq_data *d = irq_get_irq_data(virq);

	/*
	 * desc->depth is not reachable from a module: irq_to_desc() is not exported
	 * on x86 (SPARSE_IRQ). The depth is visible through its effect instead:
	 * "disabled" stays 1 until the LAST matching enable_irq().
	 */
	T("%-26s core: disabled=%d masked=%d | hw_masked=%d | handler calls=%lu",
	  when, irqd_irq_disabled(d), irqd_irq_masked(d),
	  READ_ONCE(line_masked), hcalls);
}

/* ================= part 0: nesting, lazy disable, replay ================= */

static void part0(void)
{
	void *id = &dev_status;
	int ret = request_irq(virq, dev_isr, 0, "maskdev", id);

	T("request_irq returned %d", ret);
	if (ret)
		return;
	state("after request");

	raise_line("R1: line enabled, device asserts");
	state("after R1");

	disable_irq(virq);
	state("after disable_irq #1");
	disable_irq(virq);
	state("after disable_irq #2");

	raise_line("R2: line disabled (depth 2), device asserts");
	state("after R2");

	enable_irq(virq);
	state("after enable_irq #1");
	level_resample();
	raise_line("R3: one enable done, device asserts");
	state("after R3");

	enable_irq(virq);
	state("after enable_irq #2");
	level_resample();
	msleep(50);                             /* give a software resend time to run, if any */
	state("50 ms later");

	if (unbalanced) {
		T("one enable_irq() too many ...");
		enable_irq(virq);
		state("after extra enable");
	}

	raise_line("R4: fully enabled again");
	state("after R4");
	free_irq(virq, id);
	T("free_irq returned");
}

/* ================= part 1: handler running on another CPU ================= */

static DECLARE_COMPLETION(raiser_done);

static int raiser_fn(void *arg)
{
	WRITE_ONCE(dev_status, 1);
	deliver();                              /* runs the slow handler on this CPU */
	complete(&raiser_done);
	return 0;
}

static void one_variant(const char *name, int how)
{
	ktime_t t0;
	s64 us;

	reinit_completion(&raiser_done);
	kthread_run(raiser_fn, NULL, "irq_mask_raiser");
	while (!READ_ONCE(in_handler))          /* wait until the handler is really running */
		usleep_range(100, 200);

	T("--- %s: handler is running on the other CPU, calling it now ---", name);
	t0 = ktime_get();
	if (how == 0)
		disable_irq_nosync(virq);
	else
		disable_irq(virq);
	us = ktime_us_delta(ktime_get(), t0);
	T("%s returned after %lld us; handler still running = %d", name, us,
	  READ_ONCE(in_handler));

	wait_for_completion(&raiser_done);
	T("raiser finished; handler calls=%lu", hcalls);
	enable_irq(virq);                       /* undo our disable (depth back to 0) */
	msleep(20);
}

static void part1(void)
{
	void *id = &dev_status;
	int ret;

	T("online CPUs: %u (need at least 2 for this part)", num_online_cpus());
	if (num_online_cpus() < 2)
		return;

	slow_ms = 30;
	ret = request_irq(virq, dev_isr, 0, "maskdev", id);
	T("request_irq returned %d", ret);
	if (ret)
		return;

	one_variant("disable_irq_nosync", 0);
	one_variant("disable_irq", 1);

	/*
	 * Do NOT add a third variant that calls disable_irq() from inside dev_isr()
	 * on its own line: it waits for "no handler in progress", and the handler that
	 * is in progress is the caller. That hangs the CPU for good. Predict why.
	 */
	free_irq(virq, id);
	T("free_irq returned");
}

/* ================= glue ================= */

static int __init irq_mask_init(void)
{
	/* owner NULL: see the irq_reg.c module-pinning bug */
	int v = __irq_alloc_descs(-1, 0, 1, NUMA_NO_NODE, NULL, NULL);

	if (v < 0)
		return v;
	virq = v;

	if (chip_disable) {
		fchip.irq_disable = fc_disable;
		fchip.irq_enable  = fc_enable;
	}
	if (flow == 1) {
		irq_set_chip_and_handler_name(virq, &fchip, handle_edge_irq, "edge");
	} else {
		irq_set_chip_and_handler_name(virq, &fchip, handle_fasteoi_irq, "fasteoi");
		irq_set_status_flags(virq, IRQ_LEVEL);   /* level semantics: no software replay */
	}
	irq_clear_status_flags(virq, IRQ_NOREQUEST);
	T("part %d, flow=%d (%s), chip_disable=%d, Linux IRQ %u", part, flow,
	  flow ? "edge" : "fasteoi+level", chip_disable, virq);

	if (part == 0)
		part0();
	else if (part == 1)
		part1();
	else
		T("unknown part %d (use 0 or 1)", part);

	irq_free_descs(virq, 1);
	return 0;
}

static void __exit irq_mask_exit(void)
{
}

module_init(irq_mask_init);
module_exit(irq_mask_exit);
MODULE_LICENSE("GPL");