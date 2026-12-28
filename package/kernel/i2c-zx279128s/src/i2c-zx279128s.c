// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clean-room I2C controller driver for Sanechips / ZTE ZX279128S ("zte,zx-i2c").
 *
 * Register layout (0x9a102000, size 0x40, GIC SPI 22) documented from
 * offline analysis of the ZTE ZXHN F673AV9a (vid=0x67) firmware:
 *   0x04  CMD          [6]=START, [4]=READ, [1]=10-bit addr, init 0x09
 *   0x0C  ADDR_H       10-bit upper 3 address bits
 *   0x10  ADDR_L       7-bit slave address [6:0]
 *   0x14  CLK_DIV_H    divider = clamp(clk_rate / (4 * bus_freq) - 1, 0, 255)
 *   0x18  CLK_DIV_L    same divider value
 *   0x1C  TXFIFO_CTRL  init 0x1f, bit 7 = flush TX FIFO
 *   0x20  RXFIFO_CTRL  RX count (len - 1), init 0x1f then 1, bit 7 = flush RX FIFO
 *   0x24  DATA         8-bit TX/RX FIFO port
 *   0x28  STAT         R: [3]=BUSY [2]=ARBLOST [1]=NACK [0]=DONE; W: |=0x80 clear
 *   0x2C  TXFIFO_STAT  [7:2] = occupied bytes in 32-byte TX FIFO
 *   0x30  RXFIFO_STAT  [7:2] = occupied bytes in 32-byte RX FIFO
 */

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>

#define ZX_I2C_CMD		0x04
#define ZX_I2C_ADDR_H		0x0c
#define ZX_I2C_ADDR_L		0x10
#define ZX_I2C_CLK_DIV_H	0x14
#define ZX_I2C_CLK_DIV_L	0x18
#define ZX_I2C_TXFIFO_CTRL	0x1c
#define ZX_I2C_RXFIFO_CTRL	0x20
#define ZX_I2C_DATA		0x24
#define ZX_I2C_STAT		0x28
#define ZX_I2C_TXFIFO_STAT	0x2c
#define ZX_I2C_RXFIFO_STAT	0x30

#define ZX_I2C_CMD_INIT		0x09
#define ZX_I2C_CMD_10BIT	BIT(1)
#define ZX_I2C_CMD_READ		BIT(4)
#define ZX_I2C_CMD_STOP		BIT(5)
#define ZX_I2C_CMD_START	BIT(6)

#define ZX_I2C_FIFO_RESET	BIT(7)
#define ZX_I2C_FIFO_DEPTH	32

#define ZX_I2C_STAT_DONE	BIT(0)
#define ZX_I2C_STAT_NACK	BIT(1)
#define ZX_I2C_STAT_ARBLOST	BIT(2)
#define ZX_I2C_STAT_BUSY	BIT(3)
#define ZX_I2C_STAT_CLEAR	BIT(7)

#define ZX_I2C_FIFO_CNT(v)	(((v) >> 2) & 0x3f)
#define ZX_I2C_TIMEOUT_MS	200

struct zx_i2c_dev {
	void __iomem *base;
	struct device *dev;
	struct i2c_adapter adap;
	struct clk *clk;
	struct clk *pclk;
	struct reset_control *rst;
	struct completion msg_complete;
	u32 bus_freq;
	int irq;
	int error;
};

static void zx_i2c_hw_init(struct zx_i2c_dev *i2c, unsigned long clk_rate)
{
	u32 div;

	writel(ZX_I2C_CMD_INIT, i2c->base + ZX_I2C_CMD);
	div = clk_rate / (i2c->bus_freq * 4);
	if (div > 0)
		div -= 1;
	if (div > 255)
		div = 255;

	writel(div, i2c->base + ZX_I2C_CLK_DIV_H);
	writel(div, i2c->base + ZX_I2C_CLK_DIV_L);
	writel(0x1f, i2c->base + ZX_I2C_TXFIFO_CTRL);
	writel(0x1f, i2c->base + ZX_I2C_RXFIFO_CTRL);
	writel(0x01, i2c->base + ZX_I2C_RXFIFO_CTRL);
	writel(readl(i2c->base + ZX_I2C_TXFIFO_CTRL) | ZX_I2C_FIFO_RESET,
	       i2c->base + ZX_I2C_TXFIFO_CTRL);
	writel(readl(i2c->base + ZX_I2C_STAT) | ZX_I2C_STAT_CLEAR,
	       i2c->base + ZX_I2C_STAT);
}

static irqreturn_t zx_i2c_isr(int irq, void *dev_id)
{
	struct zx_i2c_dev *i2c = dev_id;
	u32 stat;

	stat = readl(i2c->base + ZX_I2C_STAT);
	writel(stat | ZX_I2C_STAT_CLEAR, i2c->base + ZX_I2C_STAT);

	if (stat & ZX_I2C_STAT_NACK) {
		i2c->error = -ENXIO;
	} else if (stat & ZX_I2C_STAT_ARBLOST) {
		i2c->error = -EAGAIN;
	} else if (stat & ZX_I2C_STAT_BUSY) {
		i2c->error = -EBUSY;
	} else if (stat & ZX_I2C_STAT_DONE) {
		i2c->error = 0;
	} else {
		return IRQ_HANDLED;
	}

	complete(&i2c->msg_complete);
	return IRQ_HANDLED;
}

static int zx_i2c_xfer_msg(struct zx_i2c_dev *i2c, struct i2c_msg *msg)
{
	bool is_read = !!(msg->flags & I2C_M_RD);
	u32 cmd, fifo_reg;
	unsigned long deadline, timeout;
	int pos = 0;

	if (!msg->len)
		return -EINVAL;

	/* Reset the active FIFO */
	fifo_reg = is_read ? ZX_I2C_RXFIFO_CTRL : ZX_I2C_TXFIFO_CTRL;
	writel(readl(i2c->base + fifo_reg) | ZX_I2C_FIFO_RESET,
	       i2c->base + fifo_reg);

	/* Program slave address */
	writel(msg->addr & 0x7f, i2c->base + ZX_I2C_ADDR_L);
	writel((msg->addr >> 7) & 0x7, i2c->base + ZX_I2C_ADDR_H);

	cmd = readl(i2c->base + ZX_I2C_CMD);
	if (msg->addr >> 7)
		cmd |= ZX_I2C_CMD_10BIT;
	else
		cmd &= ~ZX_I2C_CMD_10BIT;
	writel(cmd & 0xffff, i2c->base + ZX_I2C_CMD);

	i2c->error = 0;
	reinit_completion(&i2c->msg_complete);

	if (is_read) {
		writel(msg->len - 1, i2c->base + ZX_I2C_RXFIFO_CTRL);
		writel(readl(i2c->base + ZX_I2C_STAT) | ZX_I2C_STAT_CLEAR,
		       i2c->base + ZX_I2C_STAT);
		cmd = (readl(i2c->base + ZX_I2C_CMD) & ~ZX_I2C_CMD_STOP) |
		      ZX_I2C_CMD_START | ZX_I2C_CMD_READ;
		writel(cmd, i2c->base + ZX_I2C_CMD);

		timeout = wait_for_completion_timeout(&i2c->msg_complete,
						      msecs_to_jiffies(ZX_I2C_TIMEOUT_MS));
		if (!timeout)
			return -ETIMEDOUT;

		deadline = jiffies + msecs_to_jiffies(ZX_I2C_TIMEOUT_MS);
		while (pos < msg->len) {
			u32 cnt = ZX_I2C_FIFO_CNT(readl(i2c->base + ZX_I2C_RXFIFO_STAT));
			u32 take = min_t(u32, cnt, msg->len - pos);
			u32 k;

			for (k = 0; k < take; k++)
				msg->buf[pos++] = readl(i2c->base + ZX_I2C_DATA) & 0xff;

			if (!take) {
				if (i2c->error)
					return i2c->error;
				if (time_after(jiffies, deadline))
					return -ETIMEDOUT;
				usleep_range(50, 150);
			}
		}
		return i2c->error;
	}

	/* Write transfer: prefill TX FIFO up to 32 bytes before asserting START */
	while (pos < msg->len) {
		u32 occ = ZX_I2C_FIFO_CNT(readl(i2c->base + ZX_I2C_TXFIFO_STAT));
		u32 free = occ < ZX_I2C_FIFO_DEPTH ? ZX_I2C_FIFO_DEPTH - occ : 0;

		if (!free)
			break;
		writel(msg->buf[pos++], i2c->base + ZX_I2C_DATA);
	}

	writel(readl(i2c->base + ZX_I2C_STAT) | ZX_I2C_STAT_CLEAR,
	       i2c->base + ZX_I2C_STAT);
	cmd = (readl(i2c->base + ZX_I2C_CMD) & ~(ZX_I2C_CMD_STOP | ZX_I2C_CMD_READ)) |
	      ZX_I2C_CMD_START;
	writel(cmd, i2c->base + ZX_I2C_CMD);

	deadline = jiffies + msecs_to_jiffies(ZX_I2C_TIMEOUT_MS);
	while (pos < msg->len) {
		u32 occ = ZX_I2C_FIFO_CNT(readl(i2c->base + ZX_I2C_TXFIFO_STAT));
		u32 free = occ < ZX_I2C_FIFO_DEPTH ? ZX_I2C_FIFO_DEPTH - occ : 0;

		if (free) {
			writel(msg->buf[pos++], i2c->base + ZX_I2C_DATA);
		} else {
			if (time_after(jiffies, deadline))
				return -ETIMEDOUT;
			usleep_range(50, 150);
		}
	}

	timeout = wait_for_completion_timeout(&i2c->msg_complete,
					      msecs_to_jiffies(ZX_I2C_TIMEOUT_MS));
	if (!timeout)
		return -ETIMEDOUT;

	return i2c->error;
}

static int zx_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	struct zx_i2c_dev *i2c = i2c_get_adapdata(adap);
	int i, ret;

	for (i = 0; i < num; i++) {
		ret = zx_i2c_xfer_msg(i2c, &msgs[i]);
		if (ret)
			return ret;
	}

	return num;
}

static u32 zx_i2c_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm zx_i2c_algo = {
	.master_xfer = zx_i2c_xfer,
	.functionality = zx_i2c_func,
};

static int zx_i2c_probe(struct platform_device *pdev)
{
	struct zx_i2c_dev *i2c;
	unsigned long clk_rate;
	int ret;

	i2c = devm_kzalloc(&pdev->dev, sizeof(*i2c), GFP_KERNEL);
	if (!i2c)
		return -ENOMEM;

	i2c->dev = &pdev->dev;
	init_completion(&i2c->msg_complete);

	i2c->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(i2c->base))
		return PTR_ERR(i2c->base);

	i2c->pclk = devm_clk_get_optional_enabled(&pdev->dev, "pclk");
	if (IS_ERR(i2c->pclk))
		return PTR_ERR(i2c->pclk);

	i2c->clk = devm_clk_get_optional_enabled(&pdev->dev, "i2cclk");
	if (IS_ERR(i2c->clk))
		return PTR_ERR(i2c->clk);

	clk_rate = i2c->clk ? clk_get_rate(i2c->clk) : 25000000;
	if (!clk_rate)
		clk_rate = 25000000;

	/* Read-only bringup snapshot of LSP1 mdio/i2c0 clk regs & pinctrl */
	{
		void __iomem *lsp = ioremap(0x9a100000, 0x10);
		void __iomem *pin = ioremap(0x94200000, 0x10);

		if (lsp && pin) {
			dev_info(&pdev->dev,
				 "diag: lsp1 mdio=0x%08x i2c0=0x%08x pin=0x%08x/0x%08x/0x%08x/0x%08x\n",
				 readl(lsp + 0x04), readl(lsp + 0x08),
				 readl(pin + 0x00), readl(pin + 0x04),
				 readl(pin + 0x08), readl(pin + 0x0c));
		}
		if (lsp)
			iounmap(lsp);
		if (pin)
			iounmap(pin);
	}

	i2c->rst = devm_reset_control_get_optional_exclusive(&pdev->dev, NULL);
	if (IS_ERR(i2c->rst))
		return PTR_ERR(i2c->rst);
	if (i2c->rst) {
		reset_control_assert(i2c->rst);
		udelay(10);
		reset_control_deassert(i2c->rst);
	}

	if (device_property_read_u32(&pdev->dev, "clock-frequency", &i2c->bus_freq))
		i2c->bus_freq = I2C_MAX_STANDARD_MODE_FREQ;

	i2c->irq = platform_get_irq(pdev, 0);
	if (i2c->irq < 0)
		return i2c->irq;

	zx_i2c_hw_init(i2c, clk_rate);

	ret = devm_request_irq(&pdev->dev, i2c->irq, zx_i2c_isr, 0,
			       dev_name(&pdev->dev), i2c);
	if (ret)
		return ret;

	i2c_set_adapdata(&i2c->adap, i2c);
	i2c->adap.owner = THIS_MODULE;
	i2c->adap.algo = &zx_i2c_algo;
	i2c->adap.dev.parent = &pdev->dev;
	i2c->adap.dev.of_node = pdev->dev.of_node;
	i2c->adap.nr = pdev->id;
	snprintf(i2c->adap.name, sizeof(i2c->adap.name), "zx279128s_i2c");

	platform_set_drvdata(pdev, i2c);

	ret = i2c_add_adapter(&i2c->adap);
	if (ret)
		return ret;

	dev_info(&pdev->dev, "ZX279128S I2C ready (%u Hz, clk %lu Hz, irq %d)\n",
		 i2c->bus_freq, clk_rate, i2c->irq);
	return 0;
}

static void zx_i2c_remove(struct platform_device *pdev)
{
	struct zx_i2c_dev *i2c = platform_get_drvdata(pdev);

	i2c_del_adapter(&i2c->adap);
}

static const struct of_device_id zx_i2c_of_match[] = {
	{ .compatible = "zte,zx279128s-i2c" },
	{ .compatible = "zte,zx-i2c" },
	{},
};
MODULE_DEVICE_TABLE(of, zx_i2c_of_match);

static struct platform_driver zx_i2c_driver = {
	.probe = zx_i2c_probe,
	.remove = zx_i2c_remove,
	.driver = {
		.name = "i2c-zx279128s",
		.of_match_table = zx_i2c_of_match,
	},
};
module_platform_driver(zx_i2c_driver);

MODULE_DESCRIPTION("Sanechips/ZTE ZX279128S I2C bus driver");
MODULE_LICENSE("GPL");
