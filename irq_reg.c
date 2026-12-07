// irq_reg.c - Topic 4: request_irq() / free_irq() / irqreturn_t with software IRQs.
//
// Two fake devices, each with its own Linux IRQ number but ONE handler function.
// The dev_id cookie tells the handler which device it is serving.
//
// "Raising an interrupt" = set the device's status register, then run the
// kernel's IRQ flow for that IRQ with local IRQs off, the way the CPU would after
// taking a real interrupt. Limitation: we are not inside irq_enter()/irq_exit(),
// so in_hardirq() is false in the handler. That is fine for Topic 4 (registration,
// cookies, return values) but is NOT a context test; Topic 3's hrtimer was.
//
// The prototypes used here were checked against the v6.8 headers by reading them.
// The module itself has not been compiled or run by its author.

#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/numa.h>

#define NDEV 2

static bool sloppy;
module_param(sloppy, bool, 0444);
MODULE_PARM_DESC(sloppy, "1 = handler always returns IRQ_HANDLED (the classic bug)");

static unsigned int storm = 200000;
module_param(storm, uint, 0444);
MODULE_PARM_DESC(storm, "number of interrupts with nothing pending sent to foo_irq1");

struct fdev {
	const char   *name;
	unsigned int  virq;      /* Linux IRQ number */
	u32           status;    /* fake status register: bit 0 = event pending */
	unsigned long calls;     /* times the handler ran */
	unsigned long handled;   /* ... and found work to do */
	unsigned long spurious;  /* ... and found nothing to do */
};

static struct fdev devs[NDEV] = {
	{ .name = "foo_irq0" },
	{ .name = "foo_irq1" },
};
static int first_virq;

/* One handler for both devices: dev_id says which one. */
static irqreturn_t foo_isr(int irq, void *dev_id)
{
	struct fdev *d = dev_id;
	u32 st = READ_ONCE(d->status);

	d->calls++;

	if (!st) {
		/* The device has nothing pending, so this interrupt was not for us. */
		d->spurious++;
		if (sloppy)
			return IRQ_HANDLED;     /* BUG: claims work it never did */
		return IRQ_NONE;                /* honest answer */
	}

	WRITE_ONCE(d->status, 0);               /* device-level ack */
	d->handled++;
	return IRQ_HANDLED;
}

static void raise_irq(struct fdev *d, u32 status)
{
	unsigned long flags;

	WRITE_ONCE(d->status, status);          /* what the device is asserting */
	local_irq_save(flags);                  /* a real IRQ is taken with IRQs off */
	generic_handle_irq(d->virq);
	local_irq_restore(flags);
}

static void report(const char *when)
{
	int i;

	pr_info("irq_reg: --- %s (sloppy=%d) ---\n", when, sloppy);
	for (i = 0; i < NDEV; i++)
		pr_info("irq_reg: %s virq=%u calls=%lu handled=%lu spurious=%lu\n",
			devs[i].name, devs[i].virq, devs[i].calls,
			devs[i].handled, devs[i].spurious);
}

static int __init irq_reg_init(void)
{
	unsigned int n;
	int i, ret;

	/* Make two Linux IRQ numbers that no hardware is behind. */
	first_virq = __irq_alloc_descs(-1, 0, NDEV, NUMA_NO_NODE, NULL, NULL);
	if (first_virq < 0)
		return first_virq;

	for (i = 0; i < NDEV; i++) {
		devs[i].virq = first_virq + i;
		irq_set_chip_and_handler_name(devs[i].virq, &dummy_irq_chip,
					      handle_simple_irq, "simple");
		irq_clear_status_flags(devs[i].virq, IRQ_NOREQUEST);
	}

	/*
	 * Everything the handler touches (devs[]) is ready BEFORE the first
	 * request_irq(): the handler may run as soon as the line is started.
	 */
	for (i = 0; i < NDEV; i++) {
		ret = request_irq(devs[i].virq, foo_isr, 0, devs[i].name, &devs[i]);
		if (ret) {
			pr_err("irq_reg: request_irq(%s) failed: %d\n", devs[i].name, ret);
			goto err_free;
		}
		pr_info("irq_reg: %s -> Linux IRQ %u\n", devs[i].name, devs[i].virq);
	}

	/* Phase 1: real events. 5 on device 0, 3 on device 1. */
	for (n = 0; n < 5; n++)
		raise_irq(&devs[0], 1);
	for (n = 0; n < 3; n++)
		raise_irq(&devs[1], 1);
	report("after phase 1");

	/* Phase 2: a noisy line. Interrupts arrive but nothing is pending. */
	for (n = 0; n < storm; n++)
		raise_irq(&devs[1], 0);
	report("after phase 2 (storm on foo_irq1)");
	return 0;

err_free:
	while (--i >= 0)
		free_irq(devs[i].virq, &devs[i]);
	irq_free_descs(first_virq, NDEV);
	return ret;
}

static void __exit irq_reg_exit(void)
{
	int i;

	/* free_irq() returns only when no handler is still running anywhere. */
	for (i = 0; i < NDEV; i++)
		free_irq(devs[i].virq, &devs[i]);
	irq_free_descs(first_virq, NDEV);
	report("at unload");
}

module_init(irq_reg_init);
module_exit(irq_reg_exit);
MODULE_LICENSE("GPL");