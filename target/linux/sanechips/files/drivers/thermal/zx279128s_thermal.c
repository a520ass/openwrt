// SPDX-License-Identifier: GPL-2.0-only
/*
 * Thermal sensor driver for the ZTE ZX279128S SoC.
 *
 * The sensor is a small analogue block inside the CRM2 register space
 * with three registers: CFG at 0x00, the conversion counter at 0x04 and
 * the interrupt registers at 0x08.  A conversion is started by pulsing
 * the power-down bit and then the work bit of CFG; when it is done the
 * counter holds a 10 bit code that rises with the die temperature.
 *
 * The register sequence, the timing and the conversion formula were all
 * read from the vendor driver (zx_temp_probe, bsp_temp_start and
 * temp_read_threadfn in the stock 4.1 kernel):
 *
 *   - 250 us between the register writes of one conversion
 *   - a sample is taken ten times, 50 ms apart, and averaged
 *   - T (degree Celsius) = code * 1550 / 1024 - 1104
 *
 * The vendor driver hands T out through a proc file and an exported
 * symbol and never acts on it.  This one registers a thermal zone.
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/math.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <linux/types.h>

#define ZX_TEMP_CFG			0x00
#define ZX_TEMP_CFG_PD			BIT(12)
#define ZX_TEMP_CFG_WORK		BIT(13)
/* cleared once by the vendor probe, meaning unknown */
#define ZX_TEMP_CFG_RSVD		GENMASK(18, 17)
#define ZX_TEMP_CODE			0x04
#define ZX_TEMP_CODE_MASK		GENMASK(9, 0)
#define ZX_TEMP_IRQ_CFG			0x08
#define ZX_TEMP_IRQ_CFG_ALL		0x3fffffff

#define ZX_TEMP_STEP_US			250
#define ZX_TEMP_SAMPLES			10
#define ZX_TEMP_SAMPLE_MS		50
#define ZX_TEMP_MAX_TRIES		(4 * ZX_TEMP_SAMPLES)
#define ZX_TEMP_READY_RETRIES		100
#define ZX_TEMP_READY_US		100

#define ZX_TEMP_MILLI_NUM		1550000
#define ZX_TEMP_DEN			1024
#define ZX_TEMP_MILLI_OFF		1104000
#define ZX_TEMP_SANE_MIN_MC		(-40000)
#define ZX_TEMP_SANE_MAX_MC		150000

struct zx_temp {
	void __iomem *base;
	struct mutex lock;
};

static int zx_temp_code_to_mC(u32 code)
{
	return DIV_ROUND_CLOSEST((s32)code * ZX_TEMP_MILLI_NUM, ZX_TEMP_DEN) -
		ZX_TEMP_MILLI_OFF;
}

static void zx_temp_cfg_clr(struct zx_temp *zt, u32 bits)
{
	writel(readl(zt->base + ZX_TEMP_CFG) & ~bits, zt->base + ZX_TEMP_CFG);
}

static void zx_temp_cfg_set(struct zx_temp *zt, u32 bits)
{
	writel(readl(zt->base + ZX_TEMP_CFG) | bits, zt->base + ZX_TEMP_CFG);
}

/* Bring the sensor out of power-down and start the counter.  The other
 * bits of CFG keep their value. */
static void zx_temp_start(struct zx_temp *zt)
{
	zx_temp_cfg_clr(zt, ZX_TEMP_CFG_RSVD | ZX_TEMP_CFG_PD |
			ZX_TEMP_CFG_WORK);
	writel(ZX_TEMP_IRQ_CFG_ALL, zt->base + ZX_TEMP_IRQ_CFG);

	zx_temp_cfg_clr(zt, ZX_TEMP_CFG_PD);
	udelay(ZX_TEMP_STEP_US);
	zx_temp_cfg_set(zt, ZX_TEMP_CFG_WORK);
}

static int zx_temp_convert(struct zx_temp *zt, u32 *code)
{
	u32 val = 0;
	int i;

	/* One conversion: the bit sequence of the vendor driver. */
	zx_temp_cfg_clr(zt, ZX_TEMP_CFG_WORK);
	udelay(ZX_TEMP_STEP_US);
	zx_temp_cfg_set(zt, ZX_TEMP_CFG_PD);
	udelay(ZX_TEMP_STEP_US);
	zx_temp_cfg_clr(zt, ZX_TEMP_CFG_PD);
	udelay(ZX_TEMP_STEP_US);
	zx_temp_cfg_set(zt, ZX_TEMP_CFG_WORK);
	udelay(ZX_TEMP_STEP_US);

	/* The counter reads 0 until the conversion is done.  The vendor
	 * driver retries without a limit; give up instead. */
	for (i = 0; i < ZX_TEMP_READY_RETRIES; i++) {
		val = readl(zt->base + ZX_TEMP_CODE) & ZX_TEMP_CODE_MASK;
		if (val)
			break;
		udelay(ZX_TEMP_READY_US);
	}
	if (!val)
		return -ETIMEDOUT;
	if (val == ZX_TEMP_CODE_MASK)
		/* railed counter: not a temperature */
		return -EIO;

	*code = val;
	return 0;
}

/* Caller holds zt->lock. */
static int zx_temp_read_code(struct zx_temp *zt, u32 *code)
{
	u32 sum = 0;
	int samples = 0;
	int tries;

	for (tries = 0; tries < ZX_TEMP_MAX_TRIES; tries++) {
		u32 val;
		int ret;

		if (samples == ZX_TEMP_SAMPLES)
			break;

		ret = zx_temp_convert(zt, &val);
		if (ret == -ETIMEDOUT)
			/* not done yet, the vendor driver simply retries */
			continue;
		if (ret)
			return ret;

		sum += val;
		samples++;
		msleep(ZX_TEMP_SAMPLE_MS);
	}
	if (!samples)
		return -ETIMEDOUT;

	*code = DIV_ROUND_CLOSEST(sum, samples);
	return 0;
}

/* Runs when the device is unbound, after the thermal zone is gone. */
static void zx_temp_powerdown(void *data)
{
	struct zx_temp *zt = data;

	mutex_lock(&zt->lock);
	/* back to power-down, as the vendor driver leaves it */
	zx_temp_cfg_clr(zt, ZX_TEMP_CFG_WORK);
	zx_temp_cfg_set(zt, ZX_TEMP_CFG_PD);
	mutex_unlock(&zt->lock);
}

static int zx_temp_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct zx_temp *zt = thermal_zone_device_priv(tz);
	u32 code;
	int ret;

	mutex_lock(&zt->lock);
	ret = zx_temp_read_code(zt, &code);
	mutex_unlock(&zt->lock);
	if (ret)
		return ret;

	*temp = zx_temp_code_to_mC(code);
	return 0;
}

static const struct thermal_zone_device_ops zx_temp_ops = {
	.get_temp = zx_temp_get_temp,
};

/* Raw counter value, to check the conversion formula against a real
 * thermometer. */
static ssize_t code_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct zx_temp *zt = dev_get_drvdata(dev);
	u32 code;
	int ret;

	mutex_lock(&zt->lock);
	ret = zx_temp_read_code(zt, &code);
	mutex_unlock(&zt->lock);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u %d\n", code, zx_temp_code_to_mC(code));
}
static DEVICE_ATTR_RO(code);

static int zx_temp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_zone_device *tz;
	struct zx_temp *zt;
	struct resource *res;
	u32 code;
	int temp;
	int ret;

	zt = devm_kzalloc(dev, sizeof(*zt), GFP_KERNEL);
	if (!zt)
		return -ENOMEM;

	/* The sensor registers at 0x34 live inside the CRM2 register page
	 * (0x94100000..0x94100fff) which the clock driver already claims as
	 * one resource.  devm_platform_ioremap_resource() would request that
	 * whole page again and fail with -EBUSY, so map the (already claimed)
	 * range without claiming it a second time.
	 */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return dev_err_probe(dev, -ENODEV, "no sensor registers\n");
	zt->base = devm_ioremap(dev, res->start, resource_size(res));
	if (!zt->base)
		return dev_err_probe(dev, -ENOMEM, "cannot map sensor registers\n");

	mutex_init(&zt->lock);
	platform_set_drvdata(pdev, zt);

	/* Printed before the first register access, so a bus hang on that
	 * access is visible on the console as the line after this one. */
	/* Added before anything touches the registers and before the zone
	 * is registered, so on an unbind the sensor is powered down only
	 * after the zone has stopped reading it. */
	ret = devm_add_action(dev, zx_temp_powerdown, zt);
	if (ret)
		return ret;

	dev_info(dev, "initialising the sensor\n");
	zx_temp_start(zt);

	ret = zx_temp_read_code(zt, &code);
	if (ret)
		return dev_err_probe(dev, ret,
				     "sensor does not report a conversion\n");

	temp = zx_temp_code_to_mC(code);
	dev_info(dev, "counter %u reads %d mC\n", code, temp);
	/* The formula was taken from the vendor kernel, not from a data
	 * sheet.  Do not arm a critical trip on a number that cannot be
	 * a die temperature. */
	if (temp < ZX_TEMP_SANE_MIN_MC || temp > ZX_TEMP_SANE_MAX_MC) {
		dev_err(dev,
			"counter %u converts to %d mC, outside of %d..%d mC: no zone\n",
			code, temp, ZX_TEMP_SANE_MIN_MC, ZX_TEMP_SANE_MAX_MC);
		return -ENODEV;
	}

	tz = devm_thermal_of_zone_register(dev, 0, zt, &zx_temp_ops);
	if (IS_ERR(tz))
		return dev_err_probe(dev, PTR_ERR(tz),
				     "failed to register the thermal zone\n");

	return device_create_file(dev, &dev_attr_code);
}

static void zx_temp_remove(struct platform_device *pdev)
{
	device_remove_file(&pdev->dev, &dev_attr_code);
}

/* The compatible string of the stock device tree. */
static const struct of_device_id zx_temp_of_match[] = {
	{ .compatible = "zxic,tempsensor" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx_temp_of_match);

static struct platform_driver zx_temp_driver = {
	.probe = zx_temp_probe,
	.remove = zx_temp_remove,
	.driver = {
		.name = "zx279128s-thermal",
		.of_match_table = zx_temp_of_match,
	},
};
module_platform_driver(zx_temp_driver);

MODULE_DESCRIPTION("ZTE ZX279128S thermal sensor driver");
MODULE_LICENSE("GPL");
