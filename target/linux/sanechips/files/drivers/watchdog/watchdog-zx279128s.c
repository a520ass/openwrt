// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ZTE ZX279128S / ZX279127 watchdog driver (kernel-fed, all CPUs).
 *
 * NOTE: the watchdog registers at 0x800620 are banked per CPU (PPI 14,
 * CPU_MASK_SIMPLE(2)).  Feeding from a single timer only services the CPU
 * that timer happens to run on, leaving the other cores' banks to expire
 * and hard-reset the SoC.  Every online CPU's bank must be fed.
 *
 * The feeding is done from a delayed_work (process context), not from a
 * timer softirq: on_each_cpu() must not be called from interrupt context
 * (smp_call_function_many_cond() has WARN_ON_ONCE(!in_task())).  The 2 s
 * workqueue delay is negligible against the watchdog timeout of minutes
 * to a couple of hours.  If the kernel genuinely hangs the work stops
 * running and the watchdog still resets the board.
 *
 * Problem this solves
 * -------------------
 * The stock ZTE U-Boot arms the Cortex-A9 TWD watchdog just before it jumps
 * to the kernel ("the normal boot mode arms the watchdog before starting the
 * kernel", see patch 002). The stock kernel keeps that watchdog fed from a
 * per-CPU timer in drivers/watchdog/wdt_zx.c. Mainline Linux has no driver
 * for this block (the old "arm,cortex-a9-twd-wdt" binding was dropped), so
 * on OpenWrt nobody ever feeds it. It eventually expires and hard-resets the
 * SoC with no prior kernel message -- the user just sees U-Boot appear again
 * after a few minutes to a couple of hours.
 *
 * This driver reproduces the stock feed sequence (reverse engineered from
 * the vendor vmlinux: hw_watchdog_reset / zx_wdt_probe / bsp_watchdog_conf in
 * drivers/watchdog/wdt_zx.c) and feeds the watchdog from a workqueue.
 * It does NOT expose /dev/watchdog: feeding is automatic and unconditional,
 * matching the vendor behaviour.
 *
 * Stock feed sequence (base = ioremap of watchdog@800620 regs):
 *   base+0x14 = 0x12345678        unlock step 1
 *   base+0x14 = 0x87654321        unlock step 2
 *   base+0x08 = 0                 disable
 *   base+0x0c = 1                 clear interrupt
 *   base+0x10 = 1                 clear status
 *   base+0x00 = clock*(heartbeat/2)   reload timeout
 *   base+0x08 = 9                 re-enable (reset + enable)
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/io.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/smp.h>
#include <linux/kernel.h>

/* Register offsets within the 0x20-byte watchdog block */
#define ZX_WDT_LOAD		0x00
#define ZX_WDT_VALUE		0x04
#define ZX_WDT_CTRL		0x08
#define ZX_WDT_INTCLR		0x0c
#define ZX_WDT_STATUS		0x10
#define ZX_WDT_LOCK		0x14

/* ZTE custom unlock magic (stock wdt_zx.c: hw_watchdog_reset) */
#define ZX_WDT_UNLOCK1		0x12345678
#define ZX_WDT_UNLOCK2		0x87654321

/* Feed far more often than the longest plausible timeout. The stock clock
 * is 500 MHz and heartbeat 8 -> load = 500e6*4, i.e. tens of minutes with
 * the hardware prescaler; feeding every 2 s has a huge safety margin while
 * still letting the watchdog reset a truly hung kernel. */
#define ZX_WDT_FEED_INTERVAL_SEC	2
#define ZX_WDT_HEARTBEAT_DEFAULT	8
#define ZX_WDT_RATE_FALLBACK		500000000UL

/*
 * DIAGNOSTIC BUILD -- do NOT reset on watchdog expiry.
 *
 * CTRL bit 3 (reset-on-expiry) is cleared: an expiry now raises PPI14
 * instead of silently hard-resetting the SoC. Combined with the feed-gap
 * warning below, this lets us tell a real watchdog expiry (we see the
 * warning / a stall) from a board-level hard reset (U-Boot appears with
 * no warning at all). Re-enable bit 3 (writel(9, ...)) once the root
 * cause is identified.
 */
#define ZX_WDT_FEED_WARN_MS		3000

struct zx_wdt {
	void __iomem		*base;
	struct clk		*clk;
	struct delayed_work	feed_work;
	unsigned long		load;
	unsigned int		heartbeat;
	unsigned long		last_feed_jiffies;
};

/* Arguments passed to the per-CPU feed callback. */
struct zx_wdt_feed_arg {
	void __iomem		*base;
	unsigned long		load;
};

/*
 * Run on EVERY online CPU.  The watchdog registers are banked, so writing
 * the same virtual address from a different CPU accesses that CPU's own
 * copy of the registers.
 */
static void zx_wdt_feed_cpu(void *info)
{
	struct zx_wdt_feed_arg *arg = info;
	void __iomem *b = arg->base;

	/* Unlock (ZTE sequence) */
	writel(ZX_WDT_UNLOCK1, b + ZX_WDT_LOCK);
	writel(ZX_WDT_UNLOCK2, b + ZX_WDT_LOCK);
	/* Disable, clear interrupt + status */
	writel(0, b + ZX_WDT_CTRL);
	writel(1, b + ZX_WDT_INTCLR);
	writel(1, b + ZX_WDT_STATUS);
	/* Reload timeout: stock formula = clock * (heartbeat / 2) */
	writel(arg->load, b + ZX_WDT_LOAD);
	/* DIAGNOSTIC: enable watchdog but CLEAR reset-on-expiry (bit 3).
	 * An expiry now raises PPI14 instead of a silent hard reset. */
	writel(1, b + ZX_WDT_CTRL);
}

/*
 * Runs in process context (workqueue), so on_each_cpu() is legal here.
 * Re-arm the work after feeding to keep the watchdog serviced.
 */
static void zx_wdt_feed_work(struct work_struct *work)
{
	struct zx_wdt *wdt = container_of(to_delayed_work(work),
					  struct zx_wdt, feed_work);
	struct zx_wdt_feed_arg arg = { .base = wdt->base, .load = wdt->load };
	unsigned long elapsed = jiffies - wdt->last_feed_jiffies;
	unsigned long value = readl(wdt->base + ZX_WDT_VALUE);

	/* DIAGNOSTIC: if this worker was stalled long enough that the
	 * watchdog may have expired, dump the stack so we can see what
	 * was running. In diagnostic mode the watchdog does not reset the
	 * board, so this is a warning instead of a mysterious reboot. */
	if (elapsed > msecs_to_jiffies(ZX_WDT_FEED_WARN_MS)) {
		pr_crit("ZX279128S WDT: feed delayed %u ms; counter=0x%lx load=0x%lx\n",
			jiffies_to_msecs(elapsed), value, wdt->load);
		dump_stack();
	}

	wdt->last_feed_jiffies = jiffies;

	/* Service every online CPU's bank, not just one CPU. */
	on_each_cpu(zx_wdt_feed_cpu, &arg, 1);

	queue_delayed_work(system_wq, &wdt->feed_work,
			   HZ * ZX_WDT_FEED_INTERVAL_SEC);
}

static int zx_wdt_probe(struct platform_device *pdev)
{
	struct zx_wdt *wdt;
	struct zx_wdt_feed_arg arg;
	struct resource *res;
	unsigned long rate = ZX_WDT_RATE_FALLBACK;
	int ret;

	wdt = devm_kzalloc(&pdev->dev, sizeof(*wdt), GFP_KERNEL);
	if (!wdt)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	wdt->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(wdt->base))
		return PTR_ERR(wdt->base);

	/* topcrm A9_PERIPH clock from the DTS node is what the stock driver
	 * uses with clk_get_rate(); if unavailable, fall back to 500 MHz. */
	wdt->clk = devm_clk_get(&pdev->dev, NULL);
	if (!IS_ERR(wdt->clk)) {
		ret = clk_prepare_enable(wdt->clk);
		if (!ret && clk_get_rate(wdt->clk))
			rate = clk_get_rate(wdt->clk);
	}

	wdt->heartbeat = ZX_WDT_HEARTBEAT_DEFAULT;
	of_property_read_u32(pdev->dev.of_node, "heartbeat", &wdt->heartbeat);
	wdt->load = rate * (wdt->heartbeat / 2);
	if (!wdt->load)
		wdt->load = ZX_WDT_RATE_FALLBACK * (ZX_WDT_HEARTBEAT_DEFAULT / 2);

	INIT_DELAYED_WORK(&wdt->feed_work, zx_wdt_feed_work);
	platform_set_drvdata(pdev, wdt);

	/* Arm every CPU immediately so any U-Boot timeout is superseded.
	 * probe() runs in process context, so on_each_cpu() is safe here. */
	wdt->last_feed_jiffies = jiffies;
	arg.base = wdt->base;
	arg.load = wdt->load;
	on_each_cpu(zx_wdt_feed_cpu, &arg, 1);
	queue_delayed_work(system_wq, &wdt->feed_work,
			   HZ * ZX_WDT_FEED_INTERVAL_SEC);

	dev_info(&pdev->dev,
		 "ZX279128S watchdog [DIAG no-reset]: load=0x%lx (rate=%lu heartbeat=%u), feed every %ds on all CPUs\n",
		 wdt->load, rate, wdt->heartbeat, ZX_WDT_FEED_INTERVAL_SEC);
	return 0;
}

static void zx_wdt_remove(struct platform_device *pdev)
{
	struct zx_wdt *wdt = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&wdt->feed_work);
	if (!IS_ERR(wdt->clk))
		clk_disable_unprepare(wdt->clk);
}

static const struct of_device_id zx_wdt_of_match[] = {
	{ .compatible = "zte,zx279128s-wdt" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx_wdt_of_match);

static struct platform_driver zx_wdt_driver = {
	.probe		= zx_wdt_probe,
	.remove		= zx_wdt_remove,
	.driver		= {
		.name	= "zx279128s-wdt",
		.of_match_table = zx_wdt_of_match,
	},
};
builtin_platform_driver(zx_wdt_driver);

MODULE_DESCRIPTION("ZTE ZX279128S watchdog (kernel-fed, all CPUs)");
MODULE_LICENSE("GPL");
