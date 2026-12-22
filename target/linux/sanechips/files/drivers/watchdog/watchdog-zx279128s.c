// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ZTE ZX279128S / ZX279127 watchdog driver.
 *
 * MODELED AFTER THE STOCK DRIVER (Linux 4.1.25, drivers/watchdog/wdt_zx.c),
 * reverse engineered from the vendor vmlinux and cross-checked with
 * `cat /proc/watchdog/ctrl` on a running stock system:
 *
 *   clock:3906250 heartbeat:8 wdt_state:1 watchdog_lastfeed_tick:0xd751
 *
 * Stock parameters:
 *   - watchdog tick = 3906250 Hz (1 GHz / 256), NOT 300 MHz.
 *   - LOAD = clock * heartbeat - 1  (31249999 for heartbeat=8).
 *   - CTRL enable = 0x7f09 (enable + reset-on-expiry + ZTE high bits).
 *   - unlock: LOCK(+0x14)=0x12345678 then 0x87654321 before any write.
 *
 * FEED CONTEXT: the stock driver feeds from a timer softirq via
 * mod_timer(&timer, jiffies + 10) -- i.e. every 10 jiffies = 100 ms at
 * HZ=100.  With heartbeat=8 s that is an 80x safety margin.  We mirror
 * that here: a single struct timer_list feeds ONE global register block
 * (the stock driver never calls on_each_cpu -- the watchdog block is
 * serviced as a single unit, not per-core banked).  Feeding in softirq
 * means NO on_each_cpu() (illegal from interrupt context) and NO sleeping.
 *
 * /proc/watchdog/ctrl mirrors the stock four fields plus two diagnostics:
 *   clock / heartbeat / wdt_state / watchdog_lastfeed_tick  (stock)
 *   feed_count      cumulative feed count since boot
 *   reboot_reason   reset-status register value (if configured in DTS)
 *
 * To make `cat /proc/watchdog/ctrl` a one-shot reset diagnostic, a board
 * can provide the reset-status register via:
 *   zte,reset-status-reg = <phys_addr offset mask>;
 * The driver ioremaps phys_addr once and reports (value & mask) at each
 * read.  If absent, reboot_reason reads "unavailable".
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/io.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/slab.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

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

/* Stock watchdog tick rate: 3906250 Hz (= 1 GHz / 256), from the vendor
 * /proc/watchdog/ctrl "clock:" field.  Do NOT use clk_get_rate() here: the
 * clock framework reports A9_PERIPH (500 MHz), which is not the watchdog
 * tick rate. */
#define ZX_WDT_TICK_HZ			3906250UL
/* Stock CTRL enable value (hw_watchdog_enable). */
#define ZX_WDT_ENABLE_CTRL		0x7f09UL
#define ZX_WDT_LOAD_MAX			0xFFFFFF00UL
#define ZX_WDT_HEARTBEAT_DEFAULT	8

/* Feed every 10 jiffies (100 ms at HZ=100), matching the stock mod_timer.
 * With heartbeat=8 s this is an 80x margin. */
#define ZX_WDT_FEED_JIFFIES		10

/* Diagnostic mode (DTS: zte,wdt-disable): keep hammering CTRL=0 so a late
 * re-enable cannot bring reset-on-expiry back.  Also driven by a timer. */
#define ZX_WDT_DISABLE_JIFFIES		10

struct zx_wdt {
	void __iomem		*base;
	struct clk		*clk;
	struct timer_list	timer;
	unsigned long		load;
	unsigned int		heartbeat;
	unsigned long		last_feed_jiffies;
	unsigned long		feed_count;
	unsigned int		state;		/* 0 = disabled, 1 = running */
	bool			disable_mode;	/* zte,wdt-disable */

	/* Optional reset-status register (zte,reset-status-reg) */
	void __iomem		*reset_reg;
	u32			reset_mask;

	struct mutex		proc_lock;
	struct proc_dir_entry	*proc_dir;
};

/*
 * Feed the single global watchdog block.  Runs in softirq (timer callback):
 * no sleeping, no on_each_cpu.  Mirrors stock hw_watchdog_reset "fast"
 * path: unlock is not re-issued on every feed in the stock driver, but we
 * keep it for safety -- it is pure register writes and safe in softirq.
 */
static void zx_wdt_feed_regs(struct zx_wdt *wdt)
{
	void __iomem *b = wdt->base;

	writel(ZX_WDT_UNLOCK1, b + ZX_WDT_LOCK);
	writel(ZX_WDT_UNLOCK2, b + ZX_WDT_LOCK);
	writel(0, b + ZX_WDT_CTRL);
	writel(1, b + ZX_WDT_INTCLR);
	writel(1, b + ZX_WDT_STATUS);
	writel(wdt->load, b + ZX_WDT_LOAD);
	writel(ZX_WDT_ENABLE_CTRL, b + ZX_WDT_CTRL);
}

static void zx_wdt_disable_regs(struct zx_wdt *wdt)
{
	void __iomem *b = wdt->base;

	writel(ZX_WDT_UNLOCK1, b + ZX_WDT_LOCK);
	writel(ZX_WDT_UNLOCK2, b + ZX_WDT_LOCK);
	writel(0, b + ZX_WDT_CTRL);
}

/* Timer callback: process one feed (or one diagnostic disable) and re-arm.
 * Runs in timer softirq context. */
static void zx_wdt_timer_fn(struct timer_list *t)
{
	struct zx_wdt *wdt = from_timer(wdt, t, timer);

	if (wdt->disable_mode) {
		zx_wdt_disable_regs(wdt);
	} else {
		wdt->last_feed_jiffies = jiffies;
		wdt->feed_count++;
		zx_wdt_feed_regs(wdt);
	}

	mod_timer(&wdt->timer, jiffies + (wdt->disable_mode ?
			ZX_WDT_DISABLE_JIFFIES : ZX_WDT_FEED_JIFFIES));
}

/* ------------------------------------------------------------------ */
/* /proc/watchdog/ctrl -- stock-compatible status and control          */
/* ------------------------------------------------------------------ */

static int zx_wdt_proc_show(struct seq_file *m, void *v)
{
	struct zx_wdt *wdt = m->private;

	mutex_lock(&wdt->proc_lock);
	seq_printf(m,
		   "clock:%u\n"
		   "heartbeat:%u\n"
		   "wdt_state:%d\n"
		   "watchdog_lastfeed_tick:0x%lx\n"
		   "feed_count:%lu\n"
		   "reboot_reason:",
		   ZX_WDT_TICK_HZ, wdt->heartbeat, wdt->state,
		   wdt->last_feed_jiffies, wdt->feed_count);
	if (wdt->reset_reg)
		seq_printf(m, "0x%x\n", readl(wdt->reset_reg) & wdt->reset_mask);
	else
		seq_puts(m, "unavailable\n");
	mutex_unlock(&wdt->proc_lock);
	return 0;
}

static int zx_wdt_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, zx_wdt_proc_show, PDE_DATA(inode));
}

static ssize_t zx_wdt_proc_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	struct seq_file *sf = file->private_data;
	struct zx_wdt *wdt = sf->private;
	char kbuf[64];
	size_t len = min(count, sizeof(kbuf) - 1);
	unsigned int val;
	const char *p;

	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	while (len && (kbuf[len - 1] == '\n' || kbuf[len - 1] == '\r'))
		kbuf[--len] = '\0';

	mutex_lock(&wdt->proc_lock);

	if (!strncmp(kbuf, "feeddog", 7) || !strncmp(kbuf, "enable", 6)) {
		wdt->disable_mode = false;
		wdt->last_feed_jiffies = jiffies;
		wdt->feed_count++;
		zx_wdt_feed_regs(wdt);
		wdt->state = 1;
		mod_timer(&wdt->timer, jiffies + ZX_WDT_FEED_JIFFIES);
	} else if (!strncmp(kbuf, "disable", 7)) {
		del_timer_sync(&wdt->timer);
		zx_wdt_disable_regs(wdt);
		wdt->state = 0;
	} else if (!strncmp(kbuf, "timeout", 7)) {
		/* Accept "timeout 8" and "timeout=8". */
		p = kbuf + 7;
		while (*p == ' ' || *p == '\t' || *p == '=')
			p++;
		if (kstrtouint(p, 0, &val) || !val ||
		    val > ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ) {
			mutex_unlock(&wdt->proc_lock);
			return -EINVAL;
		}
		wdt->heartbeat = val;
		wdt->load = ZX_WDT_TICK_HZ * val - 1;
		wdt->last_feed_jiffies = jiffies;
		wdt->feed_count++;
		zx_wdt_feed_regs(wdt);
		wdt->state = 1;
		mod_timer(&wdt->timer, jiffies + ZX_WDT_FEED_JIFFIES);
	} else {
		mutex_unlock(&wdt->proc_lock);
		return -EINVAL;
	}

	mutex_unlock(&wdt->proc_lock);
	return count;
}

static const struct file_operations zx_wdt_proc_fops = {
	.owner		= THIS_MODULE,
	.open		= zx_wdt_proc_open,
	.read		= seq_read,
	.write		= zx_wdt_proc_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static void zx_wdt_proc_init(struct zx_wdt *wdt)
{
	mutex_init(&wdt->proc_lock);
	wdt->proc_dir = proc_mkdir("watchdog", NULL);
	if (!wdt->proc_dir)
		return;
	proc_create_data("ctrl", 0644, wdt->proc_dir, &zx_wdt_proc_fops, wdt);
}

static void zx_wdt_proc_exit(struct zx_wdt *wdt)
{
	if (!wdt->proc_dir)
		return;
	remove_proc_entry("ctrl", wdt->proc_dir);
	remove_proc_entry("watchdog", NULL);
	wdt->proc_dir = NULL;
}

/* ------------------------------------------------------------------ */

/* Optional reset-status register: zte,reset-status-reg = <phys offset mask>;
 * phys is an absolute physical address (e.g. 0x94000000). */
static void zx_wdt_reset_reg_init(struct zx_wdt *wdt, struct device *dev)
{
	struct device_node *np = dev->of_node;
	const __be32 *p;
	u32 cells[3];

	p = of_get_property(np, "zte,reset-status-reg", NULL);
	if (!p)
		return;
	if (of_property_read_u32_array(np, "zte,reset-status-reg",
				       cells, ARRAY_SIZE(cells))) {
		dev_warn(dev, "bad zte,reset-status-reg, ignoring\n");
		return;
	}
	wdt->reset_reg = ioremap(cells[0] + cells[1], sizeof(u32));
	if (!wdt->reset_reg) {
		dev_warn(dev, "cannot map reset-status reg 0x%x\n",
			 cells[0] + cells[1]);
		return;
	}
	wdt->reset_mask = cells[2] ? cells[2] : 0xffffffff;
	dev_info(dev, "reset-status reg at 0x%x mask 0x%x\n",
		 cells[0] + cells[1], wdt->reset_mask);
}

static int zx_wdt_probe(struct platform_device *pdev)
{
	struct zx_wdt *wdt;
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

	/* Enable the clock so the block runs, but timing uses the stock
	 * 3.90625 MHz tick rate, not the clock framework's 500 MHz. */
	wdt->clk = devm_clk_get(&pdev->dev, NULL);
	if (!IS_ERR(wdt->clk)) {
		ret = clk_prepare_enable(wdt->clk);
		if (!ret)
			reported_rate = clk_get_rate(wdt->clk);
	}

	zx_wdt_reset_reg_init(wdt, &pdev->dev);
	platform_set_drvdata(pdev, wdt);
	zx_wdt_proc_init(wdt);
	timer_setup(&wdt->timer, zx_wdt_timer_fn, 0);

	if (of_property_read_bool(pdev->dev.of_node, "zte,wdt-disable")) {
		wdt->disable_mode = true;
		wdt->heartbeat = 0;
		wdt->state = 0;
		zx_wdt_disable_regs(wdt);
		mod_timer(&wdt->timer, jiffies + ZX_WDT_DISABLE_JIFFIES);
		dev_info(&pdev->dev,
			"watchdog DISABLED (diagnostic): CTRL=0 re-written every %d jiffies\n",
			ZX_WDT_DISABLE_JIFFIES);
		return 0;
	}

	wdt->heartbeat = ZX_WDT_HEARTBEAT_DEFAULT;
	of_property_read_u32(pdev->dev.of_node, "heartbeat", &wdt->heartbeat);

	/* Clamp BEFORE the multiply: LOAD_MAX/TICK_HZ ~= 1101 s. */
	if (wdt->heartbeat > ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ) {
		dev_warn(&pdev->dev, "heartbeat %us exceeds 32-bit LOAD, clamp to %lus\n",
			 wdt->heartbeat, ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ);
		wdt->heartbeat = ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ;
	}
	wdt->load = ZX_WDT_TICK_HZ * wdt->heartbeat - 1;
	wdt->state = 1;

	/* Arm immediately, then let the timer keep it fed in softirq. */
	wdt->last_feed_jiffies = jiffies;
	zx_wdt_feed_regs(wdt);
	mod_timer(&wdt->timer, jiffies + ZX_WDT_FEED_JIFFIES);

	dev_info(&pdev->dev,
		 "ZX279128S watchdog: load=0x%lx (%lu Hz * %us - 1), "
		 "clk reports %luHz, feed every %d jiffies (80x margin), CTRL=0x%lx\n",
		 wdt->load, ZX_WDT_TICK_HZ, wdt->heartbeat, reported_rate,
		 ZX_WDT_FEED_JIFFIES, ZX_WDT_ENABLE_CTRL);
	return 0;
}

static void zx_wdt_remove(struct platform_device *pdev)
{
	struct zx_wdt *wdt = platform_get_drvdata(pdev);

	del_timer_sync(&wdt->timer);
	zx_wdt_proc_exit(wdt);
	if (wdt->reset_reg)
		iounmap(wdt->reset_reg);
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

MODULE_DESCRIPTION("ZTE ZX279128S watchdog (stock-timed, softirq-fed)");
MODULE_LICENSE("GPL");
