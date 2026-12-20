// irq_flags.c - Topic 5: flow handlers, IRQF_ONESHOT and the shared-line request rules.
//
//   insmod irq_flags.ko mode=0..4   one device on a fake "fasteoi" controller, every
//                                   controller callback and handler call is traced
//   insmod irq_flags.ko mode=5      a matrix of request_irq() calls on one shared line
//
// Everything runs inside module init and is torn down before init returns, so the
// loaded module is empty afterwards. Read the result with: sudo dmesg | tail -60
//
// Limits of the fake (same as irq_reg.c): "raising an interrupt" calls the flow
// handler from process context with local IRQs off, so in_hardirq() is false in
// the handlers. A software call into the flow handler also bypasses the controller's
// mask bit, so the fake keeps its own model of that bit (line_masked) and refuses
// to "deliver" while it is set, the way real hardware would.

#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/numa.h>
#include <linux/delay.h>
#include <linux/sched.h>

static int mode;
module_param(mode, int, 0444);
MODULE_PARM_DESC(mode, "0-4: flow/ONESHOT experiments, 5: shared-line request matrix");

#define T(fmt, ...) pr_info("irq_flags: " fmt "\n", ##__VA_ARGS__)

static unsigned int virq;
static bool line_masked;          /* our model of the controller's mask bit */
static u32 dev_status;            /* modes 0-4: a level device, 1 = still asserting */
static unsigned long prim_calls, thread_runs;

/* ---- the fake interrupt controller: every callback is traced ---- */
static void fc_mask(struct irq_data *d)
{
	WRITE_ONCE(line_masked, true);
	T("   [chip] irq_mask");
}

static void fc_unmask(struct irq_data *d)
{
	WRITE_ONCE(line_masked, false);
	T("   [chip] irq_unmask");
}

static void fc_eoi(struct irq_data *d)
{
	T("   [chip] irq_eoi");
}

static int fc_set_type(struct irq_data *d, unsigned int type)
{
	T("   [chip] irq_set_type(%u)", type);
	return IRQ_SET_MASK_OK;
}

static struct irq_chip fchip = {
	.name         = "fakechip",
	.irq_mask     = fc_mask,
	.irq_unmask   = fc_unmask,
	.irq_eoi      = fc_eoi,
	.irq_set_type = fc_set_type,
};

/* ================= modes 0-4: flow handler and ONESHOT ================= */

static irqreturn_t prim_fn(int irq, void *id)
{
	prim_calls++;
	T("   [primary] runs; device still asserting = %u", READ_ONCE(dev_status));
	if (mode == 0) {
		WRITE_ONCE(dev_status, 0);      /* plain handler: ack right here */
		return IRQ_HANDLED;
	}
	return IRQ_WAKE_THREAD;                 /* ack is left to the thread */
}

static irqreturn_t slow_thread_fn(int irq, void *id)
{
	thread_runs++;
	T("   [thread ] starts in %s", current->comm);
	msleep(50);                             /* slow work; the device keeps asserting meanwhile */
	WRITE_ONCE(dev_status, 0);              /* only now is the cause removed */
	T("   [thread ] done, device acked");
	return IRQ_HANDLED;
}

static void raise_line(const char *why)
{
	unsigned long flags;

	T("%s", why);
	WRITE_ONCE(dev_status, 1);
	if (READ_ONCE(line_masked)) {
		T("   line is MASKED at the controller: not delivered, device keeps asserting");
		return;
	}
	local_irq_save(flags);
	generic_handle_irq(virq);
	local_irq_restore(flags);
}

static void run_flow_experiment(void)
{
	void *id = &dev_status;         /* any unique non-NULL cookie */
	int ret;

	switch (mode) {
	case 0:
		ret = request_irq(virq, prim_fn, 0, "flowdev", id);
		break;
	case 1:
		ret = request_threaded_irq(virq, prim_fn, slow_thread_fn,
					   IRQF_ONESHOT, "flowdev", id);
		break;
	case 2:
		ret = request_threaded_irq(virq, prim_fn, slow_thread_fn,
					   0, "flowdev", id);
		break;
	case 3:
		ret = request_threaded_irq(virq, NULL, slow_thread_fn,
					   0, "flowdev", id);
		break;
	default:        /* 4 */
		ret = request_threaded_irq(virq, NULL, slow_thread_fn,
					   IRQF_ONESHOT, "flowdev", id);
		break;
	}
	T("mode %d: request returned %d", mode, ret);
	if (ret)
		return;

	raise_line("R1: device asserts the line");
	msleep(10);
	raise_line("R2: device asserts again 10 ms later (R1's thread, if any, is still busy)");
	msleep(150);
	raise_line("R3: device asserts again after everything has settled");
	msleep(150);
	T("summary: primary handler ran %lu times, thread ran %lu times",
	  prim_calls, thread_runs);
	T("freeing the interrupt (watch the chip calls)");
	free_irq(virq, id);
	T("free_irq returned");
}

/* ================= mode 5: the shared-line request matrix ================= */

struct sdev {
	const char   *name;
	u32           status;
	unsigned long calls;
	unsigned long handled;
};

static struct sdev sa = { .name = "devA" };
static struct sdev sb = { .name = "devB" };

static irqreturn_t shared_isr(int irq, void *id)
{
	struct sdev *s = id;

	s->calls++;
	if (!READ_ONCE(s->status))
		return IRQ_NONE;                /* not my interrupt: say so */
	WRITE_ONCE(s->status, 0);               /* device-level ack */
	s->handled++;
	return IRQ_HANDLED;
}

static irqreturn_t dummy_thread_fn(int irq, void *id)
{
	return IRQ_HANDLED;
}

static void raise_shared(struct sdev *who, const char *why)
{
	unsigned long flags;

	T("%s", why);
	if (who)
		WRITE_ONCE(who->status, 1);
	local_irq_save(flags);
	generic_handle_irq(virq);
	local_irq_restore(flags);
}

/* One more registration attempt; an unexpected success is undone at once. */
static void try_req(const char *what, const char *name, irq_handler_t h,
		    irq_handler_t th, unsigned long flags, void *id)
{
	int ret = request_threaded_irq(virq, h, th, flags, name, id);

	T("%-46s flags=0x%08lx -> %d", what, flags, ret);
	if (!ret)
		free_irq(virq, id);
}

#define SH_HI (IRQF_SHARED | IRQF_TRIGGER_HIGH)

static void run_sharing_matrix(void)
{
	static int cookie[8];
	int ret;

	/*
	 * Pretend firmware (DT/ACPI) described this line as level-high. The real
	 * irq_create_fwspec_mapping() records the trigger type exactly like this.
	 */
	irqd_set_trigger_type(irq_get_irq_data(virq), IRQ_TYPE_LEVEL_HIGH);

	ret = request_irq(virq, shared_isr, SH_HI, "devA", &sa);
	T("%-46s flags=0x%08lx -> %d", "A: first sharer, SHARED|TRIGGER_HIGH",
	  (unsigned long)SH_HI, ret);
	if (ret)
		return;

	ret = request_irq(virq, shared_isr, SH_HI, "devB", &sb);
	T("%-46s flags=0x%08lx -> %d", "B: second sharer, identical flags",
	  (unsigned long)SH_HI, ret);
	if (ret)
		goto out_a;

	try_req("C: SHARED, trigger NONE", "devC", shared_isr, NULL,
		IRQF_SHARED, &cookie[0]);
	try_req("D: SHARED|TRIGGER_LOW", "devD", shared_isr, NULL,
		IRQF_SHARED | IRQF_TRIGGER_LOW, &cookie[1]);
	try_req("E: NOT shared, TRIGGER_HIGH", "devE", shared_isr, NULL,
		IRQF_TRIGGER_HIGH, &cookie[2]);
	try_req("F: SHARED|HIGH but dev_id == NULL", "devF", shared_isr, NULL,
		SH_HI, NULL);
	try_req("G: SHARED|HIGH|NO_AUTOEN", "devG", shared_isr, NULL,
		SH_HI | IRQF_NO_AUTOEN, &cookie[3]);
	try_req("H: SHARED|HIGH|ONESHOT (A has no ONESHOT)", "devH", shared_isr,
		dummy_thread_fn, SH_HI | IRQF_ONESHOT, &cookie[4]);

	T("--- dispatch: every handler on the line runs for every interrupt ---");
	raise_shared(&sa, "devA asserts");
	raise_shared(&sb, "devB asserts");
	raise_shared(NULL, "nobody asserts (spurious)");
	T("devA: calls=%lu handled=%lu | devB: calls=%lu handled=%lu",
	  sa.calls, sa.handled, sb.calls, sb.handled);

	free_irq(virq, &sb);
out_a:
	free_irq(virq, &sa);
}

/* ================= glue ================= */

static int __init irq_flags_init(void)
{
	/* owner NULL: otherwise our own handlers pin this module (see the irq_reg bug) */
	int v = __irq_alloc_descs(-1, 0, 1, NUMA_NO_NODE, NULL, NULL);

	if (v < 0)
		return v;
	virq = v;
	irq_set_chip_and_handler_name(virq, &fchip, handle_fasteoi_irq, "fasteoi");
	irq_clear_status_flags(virq, IRQ_NOREQUEST);
	T("mode %d, Linux IRQ %u, chip '%s', flow handler handle_fasteoi_irq",
	  mode, virq, fchip.name);

	if (mode >= 0 && mode <= 4)
		run_flow_experiment();
	else if (mode == 5)
		run_sharing_matrix();
	else
		T("unknown mode %d (use 0..5)", mode);

	irq_free_descs(virq, 1);
	return 0;
}

static void __exit irq_flags_exit(void)
{
}

module_init(irq_flags_init);
module_exit(irq_flags_exit);
MODULE_LICENSE("GPL");