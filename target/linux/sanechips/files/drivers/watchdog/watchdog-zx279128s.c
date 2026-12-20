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
 * The A9 TWD LOAD register is only 32 bits. At the measured 300 MHz that
 * caps the timeout at ~14.3 s; anything larger wraps into a dangerous
 * short timeout. The old "tens of minutes / prescaler" assumption was
 * wrong -- the stock design is a SHORT timeout fed frequently.
 *
 * Problem this solves
 * -------------------
 * The stock ZTE U-Boot arms the Cortex-A9 TWD watchdog just before it jumps
 * to the kernel ("the normal boot mode arms the watchdog before starting the
 * kernel", see patch 002). The stock kernel keeps that watchdog fed from a
 * per-CPU timer in drivers/watchdog/wdt_zx.c. Mainline Linux has no driver
 * for this block (the old "arm,cortex-a9-twd-wdt" binding was dropped), so
 * on OpenWrt nobody ever feeds it. It eventually expires and hard-resets the
 * SoC with no prior kernel message -- the user just sees U-Boot appear again.
 * Measured timeout with heartbeat=8 was ~4 s (rate * heartbeat/2).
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
#include <linux/delay.h>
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

/* Measured on GM630: U-Boot's `watchdog reset` uses ms*0x493E0 (300000
 * ticks/ms) and the observed countdown matches 300 MHz -- the A9 TWD has
 * NO prescaler. LOAD is 32-bit, so timeout = load/300MHz and the hard
 * ceiling is 0xFFFFFFFF/300MHz ~= 14.3 s. Do not use clk_get_rate() here:
 * the clock framework reports A9_PERIPH (500 MHz) which disagrees with
 * the actual watchdog tick rate and would overflow load at heartbeat=10. */
#define ZX_WDT_TICK_HZ			300000000UL
#define ZX_WDT_LOAD_MAX			0xFFFFFF00UL
#define ZX_WDT_FEED_INTERVAL_SEC	2
#define ZX_WDT_HEARTBEAT_DEFAULT	10
/* Diagnostic build: re-write the disable flag this often so a late
 * re-enable (e.g. a secondary CPU coming online or another driver touching
 * the TWD) cannot bring reset-on-expiry back. */
#define ZX_WDT_DISABLE_INTERVAL_SEC	2

/*
 * Reset-on-expiry is ENABLED (CTRL bit3=1, writel(9,...)), with a safe
 * 10 s timeout. A feed gap >3 s still prints a stack trace as an early
 * warning before the watchdog would fire, so if a reset ever happens we
 * can see what was blocking the feed worker right before it.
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
	/* Re-enable: reset-on-expiry + watchdog enable (bit3 + bit0 = 9).
	 * Timeout is now a safe 10 s (was ~4 s), so a genuine hang still
	 * resets the board, but normal scheduling jitter cannot trip it. */
	writel(9, b + ZX_WDT_CTRL);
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

	/* If this worker was stalled long enough that the watchdog may
	 * expire, dump the stack so we can see what was running before a
	 * possible reset. */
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

/*
 * Diagnostic mode (DTS: zte,wdt-disable): switch the watchdog OFF on every
 * CPU bank and never feed it.  With reset-on-expiry gone, a kernel hang can
 * no longer "reboot" the board -- it would just freeze.  So if the board
 * still finds its way back to U-Boot with this build, the reset source is
 * hardware (power / thermal / PMIC / SoC), not the watchdog.
 */
static void zx_wdt_disable_cpu(void *info)
{
	void __iomem *b = info;

	writel(ZX_WDT_UNLOCK1, b + ZX_WDT_LOCK);
	writel(ZX_WDT_UNLOCK2, b + ZX_WDT_LOCK);
	writel(0, b + ZX_WDT_CTRL);
}

/*
 * Diagnostic mode worker: periodically re-write CTRL=0 on every CPU bank.
 * Process context (workqueue) so on_each_cpu() is legal. Re-arming keeps
 * the TWD off even if something re-enables it after probe.
 */
static void zx_wdt_disable_work(struct work_struct *work)
{
	struct zx_wdt *wdt = container_of(to_delayed_work(work),
					  struct zx_wdt, feed_work);

	on_each_cpu(zx_wdt_disable_cpu, wdt->base, 1);

	queue_delayed_work(system_wq, &wdt->feed_work,
			   HZ * ZX_WDT_DISABLE_INTERVAL_SEC);
}

struct zx_wdt_reg_arg {
	void __iomem	*base;
	const char	*tag;
};

/* Reads must run on the owning CPU: the registers are banked per core. */
static void zx_wdt_reg_cpu(void *info)
{
	struct zx_wdt_reg_arg *arg = info;

	pr_info("ZX279128S WDT: cpu%d %-6s CTRL=0x%x VALUE=0x%x\n",
		smp_processor_id(), arg->tag,
		readl(arg->base + ZX_WDT_CTRL), readl(arg->base + ZX_WDT_VALUE));
}

static int zx_wdt_probe(struct platform_device *pdev)
{
	struct zx_wdt *wdt;
	struct zx_wdt_feed_arg arg;
	struct resource *res;
	unsigned long reported_rate = 0;
	int ret;

	wdt = devm_kzalloc(&pdev->dev, sizeof(*wdt), GFP_KERNEL);
	if (!wdt)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	wdt->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(wdt->base))
		return PTR_ERR(wdt->base);

	/* Enable the clock so the block runs, but do NOT use its rate for the
	 * timeout: A9_PERIPH (500 MHz) is not the watchdog tick rate (300 MHz). */
	wdt->clk = devm_clk_get(&pdev->dev, NULL);
	if (!IS_ERR(wdt->clk)) {
		ret = clk_prepare_enable(wdt->clk);
		if (!ret)
			reported_rate = clk_get_rate(wdt->clk);
	}

	if (of_property_read_bool(pdev->dev.of_node, "zte,wdt-disable")) {
		struct zx_wdt_reg_arg reg = { .base = wdt->base, .tag = "before" };

		on_each_cpu(zx_wdt_reg_cpu, &reg, 1);
		on_each_cpu(zx_wdt_disable_cpu, wdt->base, 1);
		/* 200 ms at 300 MHz would move VALUE by ~60000000: if the
		 * "after" read equals the "before" read the counter is really
		 * stopped and no watchdog reset can occur any more. */
		msleep(200);
		reg.tag = "after";
		on_each_cpu(zx_wdt_reg_cpu, &reg, 1);

		/* Keep hammering CTRL=0 every few seconds. If any later code
		 * re-arms the TWD (secondary CPU hotplug, another driver), the
		 * next pass switches it straight back off before it can expire. */
		platform_set_drvdata(pdev, wdt);
		INIT_DELAYED_WORK(&wdt->feed_work, zx_wdt_disable_work);
		queue_delayed_work(system_wq, &wdt->feed_work,
				   HZ * ZX_WDT_DISABLE_INTERVAL_SEC);

		dev_info(&pdev->dev,
			"watchdog DISABLED (diagnostic build): no feed, reset-on-expiry off, "
			"CTRL=0 re-written every %ds on all CPUs\n",
			ZX_WDT_DISABLE_INTERVAL_SEC);
		return 0;
	}

	wdt->heartbeat = ZX_WDT_HEARTBEAT_DEFAULT;
	of_property_read_u32(pdev->dev.of_node, "heartbeat", &wdt->heartbeat);

	/* Clamp BEFORE the multiply: heartbeat comes from DTS and a 32-bit
	 * multiply would itself overflow before the check could catch it.
	 * LOAD_MAX/TICK_HZ ~= 14 s on this hardware. */
	if (wdt->heartbeat > ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ) {
		dev_warn(&pdev->dev, "heartbeat %us exceeds 32-bit LOAD, clamp to %lus\n",
			 wdt->heartbeat, ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ);
		wdt->heartbeat = ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ;
	}
	wdt->load = ZX_WDT_TICK_HZ * wdt->heartbeat;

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
		 "ZX279128S watchdog: load=0x%lx (%lu Hz * %us = %lus), "
		 "clk reports %luHz, feed every %ds on all CPUs\n",
		 wdt->load, ZX_WDT_TICK_HZ, wdt->heartbeat,
		 wdt->load / ZX_WDT_TICK_HZ, reported_rate, ZX_WDT_FEED_INTERVAL_SEC);
	return 0;
}

static void zx_wdt_remove(struct platform_device *pdev)
{
	struct zx_wdt *wdt = platform_get_drvdata(pdev);

	/* Both normal and diagnostic builds now run a delayed work. */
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
