// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ZTE ZX279128S / ZX279127 watchdog driver (kernel-fed, all CPUs).
 *
 * The watchdog register block at 0x800620 is banked per CPU (A9 private
 * timer PPI).  Feeding from a single timer only services the CPU that timer
 * runs on, leaving the other cores' banks to expire and hard-reset the SoC.
 * Every online CPU's bank must be serviced.
 *
 * Feeding runs from a delayed_work (process context): on_each_cpu() is not
 * legal from softirq/timer context.
 *
 * Parameters recovered from the stock kernel (Linux 4.1.25,
 * drivers/watchdog/wdt_zx.c) by disassembling the vendor vmlinux and by
 * reading `cat /proc/watchdog/ctrl` on a running stock system:
 *
 *   clock:3906250 heartbeat:8 wdt_state:1 watchdog_lastfeed_tick:0xd751
 *
 *   hw_watchdog_enable():
 *       LOAD = clock * heartbeat - 1        (= 31249999 for heartbeat=8)
 *       CTRL = 0x7f09                       (enable + reset-on-expiry + ZTE bits)
 *   hw_watchdog_disable():
 *       LOCK=0x12345678, LOCK=0x87654321, CTRL=0, INTCLR=1, STATUS=1
 *
 * The earlier 300 MHz assumption was WRONG: the actual watchdog tick is
 * 3.90625 MHz (1 GHz / 256).  A 300 MHz LOAD would give a ~13-minute timeout
 * instead of the intended 8-10 s, so the watchdog would effectively never
 * fire.  All timing below now uses the stock 3.90625 MHz clock.
 *
 * In addition to automatic feeding this driver exposes /proc/watchdog/ctrl
 * with the same four fields as the stock driver, plus write commands:
 *   feeddog          service every CPU immediately
 *   enable           re-arm every CPU
 *   disable          stop every CPU (stops the feed worker too)
 *   timeout <sec>    set heartbeat and re-arm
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
/* Stock CTRL enable value (hw_watchdog_enable): bit0 enable, bit3
 * reset-on-expiry, plus the ZTE-defined high bits 0x7f00. */
#define ZX_WDT_ENABLE_CTRL		0x7f09UL
#define ZX_WDT_LOAD_MAX			0xFFFFFF00UL
#define ZX_WDT_FEED_INTERVAL_SEC	2
#define ZX_WDT_HEARTBEAT_DEFAULT	10
/* Diagnostic mode: re-write the disable flag this often so a late
 * re-enable (secondary CPU hotplug, another driver touching the TWD)
 * cannot bring reset-on-expiry back. */
#define ZX_WDT_DISABLE_INTERVAL_SEC	2

/* A feed gap beyond this prints a stack trace as an early warning before
 * the watchdog would fire, so a reset leaves a clue about what blocked the
 * worker. */
#define ZX_WDT_FEED_WARN_MS		3000

struct zx_wdt {
	void __iomem		*base;
	struct clk		*clk;
	struct delayed_work	feed_work;
	unsigned long		load;
	unsigned int		heartbeat;
	unsigned long		last_feed_jiffies;
	unsigned int		state;		/* 0 = disabled, 1 = running */
	struct mutex		proc_lock;
	struct proc_dir_entry	*proc_dir;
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
	/* Reload timeout: stock formula = clock * heartbeat - 1 */
	writel(arg->load, b + ZX_WDT_LOAD);
	/* Re-enable with the stock CTRL value (reset-on-expiry + enable). */
	writel(ZX_WDT_ENABLE_CTRL, b + ZX_WDT_CTRL);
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

/* ------------------------------------------------------------------ */
/* /proc/watchdog/ctrl -- stock-compatible status and control          */
/* ------------------------------------------------------------------ */

static int zx_wdt_proc_show(struct seq_file *m, void *v)
{
	struct zx_wdt *wdt = m->private;

	seq_printf(m,
		   "clock:%u\nheartbeat:%u\nwdt_state:%d\nwatchdog_lastfeed_tick:0x%lx\n",
		   ZX_WDT_TICK_HZ, wdt->heartbeat, wdt->state,
		   wdt->last_feed_jiffies);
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
	struct zx_wdt_feed_arg arg;
	char kbuf[64];
	size_t len = min(count, sizeof(kbuf) - 1);
	unsigned int val;
	const char *p;

	if (copy_from_user(kbuf, buf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	/* Trim a trailing newline from `echo`. */
	while (len && (kbuf[len - 1] == '\n' || kbuf[len - 1] == '\r'))
		kbuf[--len] = '\0';

	arg.base = wdt->base;
	arg.load = wdt->load;

	mutex_lock(&wdt->proc_lock);

	if (!strncmp(kbuf, "feeddog", 7) || !strncmp(kbuf, "enable", 6)) {
		wdt->last_feed_jiffies = jiffies;
		on_each_cpu(zx_wdt_feed_cpu, &arg, 1);
		wdt->state = 1;
		/* queue_delayed_work() is a no-op for an already-pending work,
		 * and re-arms it if an earlier "disable" cancelled it. */
		queue_delayed_work(system_wq, &wdt->feed_work,
				   HZ * ZX_WDT_FEED_INTERVAL_SEC);
	} else if (!strncmp(kbuf, "disable", 7)) {
		cancel_delayed_work_sync(&wdt->feed_work);
		on_each_cpu(zx_wdt_disable_cpu, wdt->base, 1);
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
		arg.load = wdt->load;
		wdt->last_feed_jiffies = jiffies;
		on_each_cpu(zx_wdt_feed_cpu, &arg, 1);
		wdt->state = 1;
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

	/* Enable the clock so the block runs, but timing uses the stock
	 * 3.90625 MHz tick rate, not the clock framework's 500 MHz. */
	wdt->clk = devm_clk_get(&pdev->dev, NULL);
	if (!IS_ERR(wdt->clk)) {
		ret = clk_prepare_enable(wdt->clk);
		if (!ret)
			reported_rate = clk_get_rate(wdt->clk);
	}

	platform_set_drvdata(pdev, wdt);
	zx_wdt_proc_init(wdt);

	if (of_property_read_bool(pdev->dev.of_node, "zte,wdt-disable")) {
		struct zx_wdt_reg_arg reg = { .base = wdt->base, .tag = "before" };

		wdt->heartbeat = 0;
		wdt->state = 0;
		on_each_cpu(zx_wdt_reg_cpu, &reg, 1);
		on_each_cpu(zx_wdt_disable_cpu, wdt->base, 1);
		/* 200 ms at 3.90625 MHz would move VALUE by ~781250: if the
		 * "after" read equals the "before" read the counter is really
		 * stopped and no watchdog reset can occur any more. */
		msleep(200);
		reg.tag = "after";
		on_each_cpu(zx_wdt_reg_cpu, &reg, 1);

		/* Keep hammering CTRL=0 every few seconds. If any later code
		 * re-arms the TWD (secondary CPU hotplug, another driver), the
		 * next pass switches it straight back off before it can expire. */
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
	 * LOAD_MAX/TICK_HZ ~= 1101 s at 3.90625 MHz. */
	if (wdt->heartbeat > ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ) {
		dev_warn(&pdev->dev, "heartbeat %us exceeds 32-bit LOAD, clamp to %lus\n",
			 wdt->heartbeat, ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ);
		wdt->heartbeat = ZX_WDT_LOAD_MAX / ZX_WDT_TICK_HZ;
	}
	wdt->load = ZX_WDT_TICK_HZ * wdt->heartbeat - 1;
	wdt->state = 1;

	INIT_DELAYED_WORK(&wdt->feed_work, zx_wdt_feed_work);

	/* Arm every CPU immediately so any U-Boot timeout is superseded.
	 * probe() runs in process context, so on_each_cpu() is safe here. */
	wdt->last_feed_jiffies = jiffies;
	arg.base = wdt->base;
	arg.load = wdt->load;
	on_each_cpu(zx_wdt_feed_cpu, &arg, 1);
	queue_delayed_work(system_wq, &wdt->feed_work,
			   HZ * ZX_WDT_FEED_INTERVAL_SEC);

	dev_info(&pdev->dev,
		 "ZX279128S watchdog: load=0x%lx (%lu Hz * %us - 1 = %lus), "
		 "clk reports %luHz, feed every %ds on all CPUs, "
		 "CTRL=0x%lx\n",
		 wdt->load, ZX_WDT_TICK_HZ, wdt->heartbeat,
		 wdt->load / ZX_WDT_TICK_HZ, reported_rate,
		 ZX_WDT_FEED_INTERVAL_SEC, ZX_WDT_ENABLE_CTRL);
	return 0;
}

static void zx_wdt_remove(struct platform_device *pdev)
{
	struct zx_wdt *wdt = platform_get_drvdata(pdev);

	/* Both normal and diagnostic builds run a delayed work. */
	cancel_delayed_work_sync(&wdt->feed_work);
	zx_wdt_proc_exit(wdt);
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
