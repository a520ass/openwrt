// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ZTE ZX279128S / ZX279127 watchdog driver (kernel-fed, all CPUs).
 *
 * NOTE: the watchdog registers at 0x800620 are banked per CPU (PPI 14,
 * CPU_MASK_SIMPLE(2)).  Feeding from a single timer only services the CPU
 * that timer happens to run on, leaving the other cores' banks to expire
 * and hard-reset the SoC.  This driver feeds every online CPU via
 * on_each_cpu(), so no bank is left unattended.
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
 * drivers/watchdog/wdt_zx.c) and feeds the watchdog from a kernel timer.
 * It does NOT expose /dev/watchdog: feeding is automatic and unconditional,
 * matching the vendor behaviour. If the kernel genuinely hangs the timer
 * stops and the watchdog still resets the board, so the fail-safe is kept.
 *
 * Stock feed sequence (base = ioremap of the watchdog@800620 regs):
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
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/smp.h>

/* Register offsets within the 0x20-byte watchdog block */
#define ZX_WDT_LOAD		0x00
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

struct zx_wdt {
	void __iomem		*base;
	struct clk		*clk;
	struct timer_list	feed_timer;
	unsigned long		load;
	unsigned int		heartbeat;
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
	/* Re-enable: reset-on-expiry + watchdog enable */
	writel(9, b + ZX_WDT_CTRL);
}

static void zx_wdt_feed(struct timer_list *t)
{
	struct zx_wdt *wdt = container_of(t, struct zx_wdt, feed_timer);
	struct zx_wdt_feed_arg arg = { .base = wdt->base, .load = wdt->load };

	/* Service every online CPU's bank, not just the timer's own CPU. */
	on_each_cpu(zx_wdt_feed_cpu, &arg, 1);

	mod_timer(&wdt->feed_timer, jiffies + HZ * ZX_WDT_FEED_INTERVAL_SEC);
}

static int zx_wdt_probe(struct platform_device *pdev)
{
	struct zx_wdt *wdt;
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

	timer_setup(&wdt->feed_timer, zx_wdt_feed, 0);
	platform_set_drvdata(pdev, wdt);

	/* Arm every CPU immediately so any U-Boot timeout is superseded. */
	{
		struct zx_wdt_feed_arg arg = {
			.base = wdt->base,
			.load = wdt->load,
		};
		on_each_cpu(zx_wdt_feed_cpu, &arg, 1);
		mod_timer(&wdt->feed_timer,
			  jiffies + HZ * ZX_WDT_FEED_INTERVAL_SEC);
	}

	dev_info(&pdev->dev,
		 "ZX279128S watchdog: load=0x%lx (rate=%lu heartbeat=%u), feed every %ds\n",
		 wdt->load, rate, wdt->heartbeat, ZX_WDT_FEED_INTERVAL_SEC);
	return 0;
}

static void zx_wdt_remove(struct platform_device *pdev)
{
	struct zx_wdt *wdt = platform_get_drvdata(pdev);

	timer_delete_sync(&wdt->feed_timer);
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

MODULE_DESCRIPTION("ZTE ZX279128S watchdog (kernel-fed)");
MODULE_LICENSE("GPL");
