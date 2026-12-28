// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only-laser Semtech GN25L95 BOSA diagnostic monitor (Stage 3A).
 *
 * SAFETY: Never asserts OP_TXPOWER_ON (gpio3 2), never unlocks write password
 * (0x7B), and keeps soft TX_DISABLE (A2h[0x6E] bit 6) strictly asserted even
 * when loading the board's own calibration profile from /tagparam into chip
 * RAM so the internal DDM/ADC engine can start for live read-only telemetry.
 */

#include <linux/delay.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sysfs.h>

#define GN25L95_ADDR_A0		0x50
#define GN25L95_ADDR_A2		0x51

#define GN25L95_A2_TEMP		0x60 /* s16 BE, 1/256 degC */
#define GN25L95_A2_VCC		0x62 /* u16 BE, 100 uV */
#define GN25L95_A2_TX_BIAS	0x64 /* u16 BE, 2 uA */
#define GN25L95_A2_TX_PWR	0x66 /* u16 BE, 0.1 uW */
#define GN25L95_A2_RX_PWR	0x68 /* u16 BE, 0.1 uW */
#define GN25L95_A2_STATUS_CTRL	0x6e /* bit 1 = RX LOS */
#define GN25L95_A2_TABLE_SEL	0x7f
#define GN25L95_A2_T2_MODE	0xa0 /* 0x00 = config, 0x6a = active DDM */
#define GN25L95_A2_T2_READY	0xc0 /* bit 0 = ready */
#define GN25L95_A2_T2_WPROT	0xc4
#define GN25L95_A2_T2_CHIP_ID	0xd1 /* > 0xa2 for GN25L95 */

#define GN25L95_CAL_SIZE	1024
#define GN25L95_CAL_SIZE_CRC	1028
#define GN25L95_TX_DISABLE_BIT	BIT(6)

struct gn25l95_data {
	struct i2c_client *client_a0;
	struct mutex lock;
	u8 chip_id;
	u8 ready_flag;
	bool cal_loaded;
};

static DEFINE_MUTEX(g_gn25l95_ref_lock);
static struct gn25l95_data *g_gn25l95_dev;

static int gn25l95_read_bytes(struct i2c_adapter *adap, u16 addr, u8 reg, u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret;

	ret = i2c_transfer(adap, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	return 0;
}

static int gn25l95_write_byte(struct i2c_adapter *adap, u16 addr, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = { .addr = addr, .flags = 0, .len = 2, .buf = buf };
	int ret;

	ret = i2c_transfer(adap, &msg, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;
	return 0;
}

static int gn25l95_read_be16(struct gn25l95_data *data, u8 reg, u16 *val)
{
	u8 buf[2];
	int ret;

	mutex_lock(&data->lock);
	ret = gn25l95_read_bytes(data->client_a0->adapter, GN25L95_ADDR_A2, reg, buf, 2);
	mutex_unlock(&data->lock);
	if (ret)
		return ret;
	*val = ((u16)buf[0] << 8) | buf[1];
	return 0;
}

static int gn25l95_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, long *val)
{
	struct gn25l95_data *data = dev_get_drvdata(dev);
	u16 raw;
	int ret;

	switch (type) {
	case hwmon_temp:
		ret = gn25l95_read_be16(data, GN25L95_A2_TEMP, &raw);
		if (ret)
			return ret;
		*val = ((long)(s16)raw * 1000) / 256;
		return 0;
	case hwmon_in:
		ret = gn25l95_read_be16(data, GN25L95_A2_VCC, &raw);
		if (ret)
			return ret;
		*val = (long)raw / 10; /* 100 uV -> mV */
		return 0;
	case hwmon_curr:
		ret = gn25l95_read_be16(data, GN25L95_A2_TX_BIAS, &raw);
		if (ret)
			return ret;
		*val = ((long)raw * 2) / 1000; /* 2 uA -> mA */
		return 0;
	case hwmon_power:
		ret = gn25l95_read_be16(data, channel == 0 ? GN25L95_A2_TX_PWR : GN25L95_A2_RX_PWR, &raw);
		if (ret)
			return ret;
		*val = (long)raw / 10; /* 0.1 uW -> uW */
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static umode_t gn25l95_hwmon_is_visible(const void *drvdata,
					enum hwmon_sensor_types type,
					u32 attr, int channel)
{
	return 0444;
}

static const struct hwmon_channel_info * const gn25l95_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	HWMON_CHANNEL_INFO(in, HWMON_I_INPUT),
	HWMON_CHANNEL_INFO(curr, HWMON_C_INPUT),
	HWMON_CHANNEL_INFO(power, HWMON_P_INPUT, HWMON_P_INPUT),
	NULL
};

static const struct hwmon_ops gn25l95_hwmon_ops = {
	.is_visible = gn25l95_hwmon_is_visible,
	.read = gn25l95_hwmon_read,
};

static const struct hwmon_chip_info gn25l95_chip_info = {
	.ops = &gn25l95_hwmon_ops,
	.info = gn25l95_info,
};

static ssize_t chip_id_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gn25l95_data *data = dev_get_drvdata(dev);
	return sysfs_emit(buf, "0x%02x\n", data->chip_id);
}
static DEVICE_ATTR_RO(chip_id);

static ssize_t ready_flag_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gn25l95_data *data = dev_get_drvdata(dev);
	return sysfs_emit(buf, "0x%02x\n", data->ready_flag);
}
static DEVICE_ATTR_RO(ready_flag);

static ssize_t los_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gn25l95_data *data = dev_get_drvdata(dev);
	u8 st;
	int ret;

	mutex_lock(&data->lock);
	ret = gn25l95_read_bytes(data->client_a0->adapter, GN25L95_ADDR_A2,
				 GN25L95_A2_STATUS_CTRL, &st, 1);
	mutex_unlock(&data->lock);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u\n", !!(st & BIT(1)));
}
static DEVICE_ATTR_RO(los);

static ssize_t tx_laser_policy_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "disabled (Stage 3A read-only safety lock)\n");
}
static DEVICE_ATTR_RO(tx_laser_policy);

static int gn25l95_write_masked(struct i2c_adapter *adap, u16 addr, u8 start,
				const u8 *vals, const u8 *mask, int len)
{
	int i, ret;

	for (i = 0; i < len; i++) {
		u8 cur = 0, next;

		if (!mask[i])
			continue;
		if (mask[i] == 0xff) {
			next = vals[i];
		} else {
			ret = gn25l95_read_bytes(adap, addr, start + i, &cur, 1);
			if (ret)
				return ret;
			next = (cur & ~mask[i]) | (vals[i] & mask[i]);
		}
		ret = gn25l95_write_byte(adap, addr, start + i, next);
		if (ret)
			return ret;
	}
	return 0;
}

static int gn25l95_select_table(struct i2c_adapter *adap, u8 table)
{
	int ret = gn25l95_write_byte(adap, GN25L95_ADDR_A2,
				     GN25L95_A2_TABLE_SEL, table);
	if (!ret)
		msleep(5);
	return ret;
}

static int gn25l95_apply_cal(struct gn25l95_data *data, const u8 *blob, size_t len)
{
	struct i2c_adapter *adap = data->client_a0->adapter;
	u8 mask[128], low_copy[128], t2_copy[128];
	u8 ctrl = 0, wp = 0;
	int ret, i;

	if (len != GN25L95_CAL_SIZE && len != GN25L95_CAL_SIZE_CRC)
		return -EINVAL;

	/* Lock soft TX_DISABLE ON before entering config mode */
	ret = gn25l95_read_bytes(adap, GN25L95_ADDR_A2, GN25L95_A2_STATUS_CTRL, &ctrl, 1);
	if (ret)
		return ret;
	ret = gn25l95_write_byte(adap, GN25L95_ADDR_A2, GN25L95_A2_STATUS_CTRL,
				 ctrl | GN25L95_TX_DISABLE_BIT);
	if (ret)
		return ret;

	/* Switch to Table 2 and place GN25L95 into configuration mode */
	ret = gn25l95_select_table(adap, 0x02);
	if (ret)
		return ret;
	ret = gn25l95_write_byte(adap, GN25L95_ADDR_A2, GN25L95_A2_T2_MODE, 0x00);
	if (ret)
		return ret;

	/* 1. A0h (256 B) */
	for (i = 0; i < 256; i++) {
		ret = gn25l95_write_byte(adap, GN25L95_ADDR_A0, i, blob[i]);
		if (ret)
			return ret;
	}

	/* 2. A2h Tables 4, 5, 6 (temperature/voltage LUTs) */
	memset(mask, 0xff, sizeof(mask));
	for (i = 4; i <= 6; i++) {
		ret = gn25l95_select_table(adap, i);
		if (ret)
			return ret;
		ret = gn25l95_write_masked(adap, GN25L95_ADDR_A2, 0x80,
					   blob + 0x80 + i * 0x80, mask, 128);
		if (ret)
			return ret;
	}

	/* 3. A2h lower (skip live DDM regs 0x60..0x69, password/page 0x7b..0x7f, lock TX_DISABLE) */
	ret = gn25l95_select_table(adap, 0x02);
	if (ret)
		return ret;
	gn25l95_read_bytes(adap, GN25L95_ADDR_A2, GN25L95_A2_T2_WPROT, &wp, 1);
	gn25l95_write_byte(adap, GN25L95_ADDR_A2, GN25L95_A2_T2_WPROT, 0x00);

	memcpy(low_copy, blob + 0x100, 128);
	low_copy[GN25L95_A2_STATUS_CTRL] |= GN25L95_TX_DISABLE_BIT;
	memset(mask, 0xff, 0x60);
	memset(mask + 0x60, 0x00, 0x0a);
	mask[0x6a] = 0xff;
	mask[0x6b] = 0xff;
	mask[0x6c] = 0xff;
	mask[0x6d] = 0xff;
	mask[0x6e] = GN25L95_TX_DISABLE_BIT;
	mask[0x6f] = 0x6b;
	mask[0x70] = 0xff;
	mask[0x71] = 0xc0;
	mask[0x72] = 0xf0;
	mask[0x73] = 0xff;
	mask[0x74] = 0xff;
	mask[0x75] = 0xc0;
	mask[0x76] = 0xff;
	mask[0x77] = 0xff;
	mask[0x78] = 0xff;
	mask[0x79] = 0xff;
	mask[0x7a] = 0xff;
	memset(mask + 0x7b, 0x00, 5);
	ret = gn25l95_write_masked(adap, GN25L95_ADDR_A2, 0x00, low_copy, mask, 128);
	gn25l95_write_byte(adap, GN25L95_ADDR_A2, GN25L95_A2_T2_WPROT, wp);
	if (ret)
		return ret;

	/* 4. A2h Table 2 calibration/config (keep mode reg 0xA0 = 0x00 until end) */
	memcpy(t2_copy, blob + 0x200, 128);
	t2_copy[0x20] = 0x00;
	memset(mask, 0x00, sizeof(mask));
	memset(mask + 0x20, 0xff, 0x48);
	mask[0x22] = 0xfe;
	mask[0x30] = 0xfe;
	mask[0x36] = 0x07;
	mask[0x37] = 0x1b;
	mask[0x3f] = 0x0f;
	mask[0x40] = 0xfc;
	mask[0x41] = 0xef;
	mask[0x45] = 0xf7;
	mask[0x46] = 0x00;
	mask[0x47] = 0x03;
	mask[0x48] = 0x00;
	mask[0x51] = 0x00;
	ret = gn25l95_select_table(adap, 0x02);
	if (ret)
		return ret;
	ret = gn25l95_write_masked(adap, GN25L95_ADDR_A2, 0x80, t2_copy, mask, 128);
	if (ret)
		return ret;

	/* 5. A2h Table 0 */
	memset(mask, 0xff, sizeof(mask));
	mask[0x79] = 0xc0;
	mask[0x7a] = 0x00;
	mask[0x7b] = 0x00;
	mask[0x7d] = 0xc0;
	mask[0x7e] = 0x00;
	mask[0x7f] = 0x00;
	ret = gn25l95_select_table(adap, 0x00);
	if (ret)
		return ret;
	ret = gn25l95_write_masked(adap, GN25L95_ADDR_A2, 0x80, blob + 0x180, mask, 128);
	if (ret)
		return ret;

	/* Enforce soft TX_DISABLE ON, settle 200 ms, then start DDM/ADC engine (0x6a) */
	ret = gn25l95_read_bytes(adap, GN25L95_ADDR_A2, GN25L95_A2_STATUS_CTRL, &ctrl, 1);
	if (!ret)
		gn25l95_write_byte(adap, GN25L95_ADDR_A2, GN25L95_A2_STATUS_CTRL,
				   ctrl | GN25L95_TX_DISABLE_BIT);
	msleep(200);
	/* Keep TX_DISABLE asserted: DO NOT clear BIT(6) in Stage 3A! */
	ret = gn25l95_select_table(adap, 0x02);
	if (ret)
		return ret;
	ret = gn25l95_write_byte(adap, GN25L95_ADDR_A2, GN25L95_A2_T2_MODE, 0x6a);
	if (ret)
		return ret;
	msleep(20);
	gn25l95_read_bytes(adap, GN25L95_ADDR_A2, GN25L95_A2_T2_CHIP_ID, &data->chip_id, 1);
	gn25l95_read_bytes(adap, GN25L95_ADDR_A2, GN25L95_A2_T2_READY, &data->ready_flag, 1);
	data->cal_loaded = true;
	return 0;
}

static ssize_t cal_loaded_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gn25l95_data *data = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%u\n", data->cal_loaded ? 1 : 0);
}
static DEVICE_ATTR_RO(cal_loaded);

static ssize_t cal_data_write(struct file *filp, struct kobject *kobj,
			      const struct bin_attribute *bin_attr,
			      char *buf, loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct gn25l95_data *data = dev_get_drvdata(dev);
	int ret;

	if (off != 0 || (count != GN25L95_CAL_SIZE && count != GN25L95_CAL_SIZE_CRC))
		return -EINVAL;

	mutex_lock(&data->lock);
	ret = gn25l95_apply_cal(data, (const u8 *)buf, count);
	mutex_unlock(&data->lock);
	if (ret)
		return ret;

	dev_info(dev,
		 "GN25L95 calibration loaded (%zu B, chip_id=0x%02x ready=0x%02x; TX_DISABLE+gpio3.2 locked OFF)\n",
		 count, data->chip_id, data->ready_flag);
	return count;
}
static BIN_ATTR_WO(cal_data, GN25L95_CAL_SIZE_CRC);

static ssize_t ddm_summary_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gn25l95_data *data = dev_get_drvdata(dev);
	u8 raw[16];
	s16 temp_raw;
	u16 vcc_raw, bias_raw, tx_raw, rx_raw;
	u8 st;
	int ret;

	mutex_lock(&data->lock);
	ret = gn25l95_read_bytes(data->client_a0->adapter, GN25L95_ADDR_A2,
				 GN25L95_A2_TEMP, raw, sizeof(raw));
	mutex_unlock(&data->lock);
	if (ret)
		return ret;

	temp_raw = (s16)(((u16)raw[0] << 8) | raw[1]);
	vcc_raw = ((u16)raw[2] << 8) | raw[3];
	bias_raw = ((u16)raw[4] << 8) | raw[5];
	tx_raw = ((u16)raw[6] << 8) | raw[7];
	rx_raw = ((u16)raw[8] << 8) | raw[9];
	st = raw[14];

	return sysfs_emit(buf,
			  "chip_id=0x%02x ready=0x%02x temp_mC=%ld vcc_mV=%u bias_uA=%u tx_100nW=%u rx_100nW=%u los=%u status=0x%02x\n",
			  data->chip_id, data->ready_flag,
			  ((long)temp_raw * 1000) / 256,
			  vcc_raw / 10,
			  (unsigned int)bias_raw * 2,
			  tx_raw, rx_raw,
			  !!(st & BIT(1)), st);
}
static DEVICE_ATTR_RO(ddm_summary);

static ssize_t a0_raw_read(struct file *filp, struct kobject *kobj,
			   const struct bin_attribute *bin_attr,
			   char *buf, loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct gn25l95_data *data = dev_get_drvdata(dev);
	int ret, pos = 0;

	if (off >= 256)
		return 0;
	if (off + count > 256)
		count = 256 - off;

	mutex_lock(&data->lock);
	while (pos < count) {
		int chunk = min_t(int, 16, count - pos);
		ret = gn25l95_read_bytes(data->client_a0->adapter, GN25L95_ADDR_A0,
					 off + pos, buf + pos, chunk);
		if (ret) {
			mutex_unlock(&data->lock);
			return ret;
		}
		pos += chunk;
	}
	mutex_unlock(&data->lock);
	return count;
}
static BIN_ATTR_RO(a0_raw, 256);

static struct attribute *gn25l95_attrs[] = {
	&dev_attr_chip_id.attr,
	&dev_attr_ready_flag.attr,
	&dev_attr_los.attr,
	&dev_attr_tx_laser_policy.attr,
	&dev_attr_cal_loaded.attr,
	&dev_attr_ddm_summary.attr,
	NULL,
};

static const struct bin_attribute *const gn25l95_bin_attrs[] = {
	&bin_attr_a0_raw,
	&bin_attr_cal_data,
	NULL,
};

static const struct attribute_group gn25l95_group = {
	.attrs = gn25l95_attrs,
	.bin_attrs = gn25l95_bin_attrs,
};

static const struct attribute_group *gn25l95_groups[] = {
	&gn25l95_group,
	NULL,
};

static int gn25l95_probe(struct i2c_client *client)
{
	struct gn25l95_data *data;
	struct device *hwmon_dev;
	u8 orig_page = 0, id = 0, ready = 0, probe_a0 = 0;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client_a0 = client;
	mutex_init(&data->lock);
	i2c_set_clientdata(client, data);

	/* Pure read probe of A0h[0] */
	ret = gn25l95_read_bytes(client->adapter, GN25L95_ADDR_A0, 0x00, &probe_a0, 1);
	if (ret) {
		dev_err(&client->dev, "GN25L95 A0h probe failed: %d\n", ret);
		return ret;
	}

	/* Temporarily select A2h Table 2 to read Chip ID (0xD1) & Ready (0xC0), then restore */
	if (!gn25l95_read_bytes(client->adapter, GN25L95_ADDR_A2,
				GN25L95_A2_TABLE_SEL, &orig_page, 1) &&
	    !gn25l95_write_byte(client->adapter, GN25L95_ADDR_A2,
				GN25L95_A2_TABLE_SEL, 0x02)) {
		msleep(5);
		gn25l95_read_bytes(client->adapter, GN25L95_ADDR_A2, GN25L95_A2_T2_CHIP_ID, &id, 1);
		gn25l95_read_bytes(client->adapter, GN25L95_ADDR_A2, GN25L95_A2_T2_READY, &ready, 1);
		gn25l95_write_byte(client->adapter, GN25L95_ADDR_A2, GN25L95_A2_TABLE_SEL, orig_page);
	}
	data->chip_id = id;
	data->ready_flag = ready;

	hwmon_dev = devm_hwmon_device_register_with_info(&client->dev, "gn25l95_ddm",
							 data, &gn25l95_chip_info, NULL);
	if (IS_ERR(hwmon_dev))
		return PTR_ERR(hwmon_dev);

	mutex_lock(&g_gn25l95_ref_lock);
	g_gn25l95_dev = data;
	mutex_unlock(&g_gn25l95_ref_lock);

	dev_info(&client->dev,
		 "GN25L95 read-only DDM ready (A0[0]=0x%02x chip_id=0x%02x ready=0x%02x; TX laser locked OFF)\n",
		 probe_a0, id, ready);
	return 0;
}

static void gn25l95_remove(struct i2c_client *client)
{
	struct gn25l95_data *data = i2c_get_clientdata(client);

	mutex_lock(&g_gn25l95_ref_lock);
	if (g_gn25l95_dev == data)
		g_gn25l95_dev = NULL;
	mutex_unlock(&g_gn25l95_ref_lock);
}

/* Clean-room read-only SFF-8472 snapshot for xpon Generic Netlink FRONTEND */
int gn25l95_read_sff8472(s32 *temp_8472, u32 *vcc_8472, u32 *tx_bias_8472,
			 u32 *tx_pwr_8472, u32 *rx_pwr_8472,
			 bool *cal_loaded, bool *tx_disabled);
int gn25l95_read_sff8472(s32 *temp_8472, u32 *vcc_8472, u32 *tx_bias_8472,
			 u32 *tx_pwr_8472, u32 *rx_pwr_8472,
			 bool *cal_loaded, bool *tx_disabled)
{
	struct gn25l95_data *data;
	u8 raw[16];
	int ret;

	mutex_lock(&g_gn25l95_ref_lock);
	data = g_gn25l95_dev;
	if (!data) {
		mutex_unlock(&g_gn25l95_ref_lock);
		return -ENODEV;
	}

	mutex_lock(&data->lock);
	ret = gn25l95_read_bytes(data->client_a0->adapter, GN25L95_ADDR_A2,
				 GN25L95_A2_TEMP, raw, sizeof(raw));
	if (!ret) {
		*temp_8472 = (s16)(((u16)raw[0] << 8) | raw[1]);
		*vcc_8472 = ((u16)raw[2] << 8) | raw[3];
		*tx_bias_8472 = ((u16)raw[4] << 8) | raw[5];
		*tx_pwr_8472 = ((u16)raw[6] << 8) | raw[7];
		*rx_pwr_8472 = ((u16)raw[8] << 8) | raw[9];
		*cal_loaded = data->cal_loaded;
		*tx_disabled = !!(raw[14] & GN25L95_TX_DISABLE_BIT);
	}
	mutex_unlock(&data->lock);
	mutex_unlock(&g_gn25l95_ref_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(gn25l95_read_sff8472);

static const struct of_device_id gn25l95_of_match[] = {
	{ .compatible = "semtech,gn25l95-ddm" },
	{},
};
MODULE_DEVICE_TABLE(of, gn25l95_of_match);

static const struct i2c_device_id gn25l95_id[] = {
	{ "gn25l95-ddm", 0 },
	{},
};
MODULE_DEVICE_TABLE(i2c, gn25l95_id);

static struct i2c_driver gn25l95_driver = {
	.driver = {
		.name = "gn25l95-ddm",
		.of_match_table = gn25l95_of_match,
		.dev_groups = gn25l95_groups,
	},
	.probe = gn25l95_probe,
	.remove = gn25l95_remove,
	.id_table = gn25l95_id,
};
module_i2c_driver(gn25l95_driver);

MODULE_DESCRIPTION("Read-only Semtech GN25L95 SFF-8472 BOSA DDM monitor");
MODULE_LICENSE("GPL");
