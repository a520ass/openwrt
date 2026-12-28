// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clean-room Stage 3B/3C-prep GPON MAC & SerDes driver for ZX279128S.
 *
 * SAFETY: Strictly RX-only / telemetry / downstream PLOAM sniffer.
 * Keeps BOTH GPON MAC hardware TX kill bits asserted on probe and during
 * rx_init (enforce_tx_kill=1 default), on top of gpio3.2 (OP_TXPOWER_ON LOW)
 * and GN25L95 A2h[0x6e] bit 6 (TX_DISABLE). Stage 3C TX registers are exposed
 * READ-ONLY via `stage3c_regs` until an isolated lab OLT is attached.
 */

#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "zx279128s-gpon-regs.h"

static bool enforce_tx_kill = true;
module_param(enforce_tx_kill, bool, 0444);
MODULE_PARM_DESC(enforce_tx_kill, "Assert GPON hardware TX laser kill bits (default: 1)");

static bool rx_init = true;
module_param(rx_init, bool, 0444);
MODULE_PARM_DESC(rx_init, "Apply RX-only frame delineation & PLOAM filter init (default: 1)");

static unsigned int poll_ms = 50;
module_param(poll_ms, uint, 0444);
MODULE_PARM_DESC(poll_ms, "PLOAM RX polling interval ms when no IRQ is bound (0=disable, default: 50)");

static struct platform_device *gpon_pdev;

const char *zx_gpon_onu_state_name(u32 state)
{
	static const char *const names[] = {
		"O1-Initial", "O2-Standby", "O3-SerialNumber", "O4-Ranging",
		"O5-Operation", "O6-POPUP", "O7-EmergencyStop", "Reserved"
	};

	return names[state & 0x7];
}

const char *zx_gpon_ponwrt_state_name(u32 state)
{
	static const char *const names[] = {
		"o1", "o2", "o3", "o4", "o5", "o6", "o7", "unknown"
	};

	return names[state & 0x7];
}

/* ITU-T G.984.3 downstream PLOAM message IDs */
static const char *gpon_ds_ploam_name(u8 msg_id)
{
	switch (msg_id) {
	case 0x01: return "Upstream_Overhead";
	case 0x02: return "Serial_Number_Mask";
	case 0x03: return "Assign_ONU-ID";
	case 0x04: return "Ranging_Time";
	case 0x05: return "Deactivate_ONU-ID";
	case 0x06: return "Disable_Serial_Number";
	case 0x08: return "Encrypted_Port-ID";
	case 0x09: return "Request_Password";
	case 0x0a: return "Assign_Alloc-ID";
	case 0x0b: return "No_Message";
	case 0x0c: return "Popup";
	case 0x0d: return "Request_Key";
	case 0x0e: return "Configure_Port-ID";
	case 0x0f: return "PEE";
	case 0x10: return "Change_Power_Level";
	case 0x11: return "PST";
	case 0x12: return "BER_Interval";
	case 0x13: return "Key_Switching_Time";
	case 0x14: return "Extended_Burst_Length";
	default:   return "Unknown";
	}
}

static void zx_gpon_lock_tx_off(struct zx_gpon_rx *g)
{
	u32 opt = readl(g->glb + ZX_PON_OPT_POWER_CFG);
	u32 laser = readl(g->mac + ZX_GPON_LASER_CTRL);

	writel(opt | ZX_PON_OPT_POWER_OFF_BIT, g->glb + ZX_PON_OPT_POWER_CFG);
	writel(laser | ZX_GPON_LASER_FORCE_CLOSE_BIT, g->mac + ZX_GPON_LASER_CTRL);
	g->tx_kill_applied = true;
}

u32 zx_gpon_serdes_err_cnt(struct zx_gpon_rx *g)
{
	u32 lo = readl(g->serdes + ZX_SERDES_ERR_LO);
	u32 hi = readl(g->serdes + ZX_SERDES_ERR_HI);

	return (hi << 16) | (lo >> 16);
}

static int zx_gpon_drain_ploam_locked(struct zx_gpon_rx *g)
{
	int drained = 0;

	while (drained < ZX_PLOAM_MAX_DRAIN) {
		u32 st = readl(g->mac + ZX_GPON_PLOAM_FIFO_ST);
		struct zx_ploam_entry *e;
		u32 w0, w1, w2;

		if (!(st & ZX_GPON_PLOAM_FIFO_READY))
			break;

		w0 = readl(g->mac + ZX_GPON_PLOAM_MSG_W0);
		w1 = readl(g->mac + ZX_GPON_PLOAM_MSG_W1);
		w2 = readl(g->mac + ZX_GPON_PLOAM_MSG_W2);

		/* Acknowledge/pop current FIFO entry while preserving upper bits */
		writel(st & ~ZX_GPON_PLOAM_FIFO_CLR_MASK, g->mac + ZX_GPON_PLOAM_FIFO_ST);

		e = &g->ring[g->ring_head];
		e->seq = ++g->ploam_seq;
		e->ts_ms = ktime_to_ms(ktime_get_boottime());
		e->onu_id = (w0 >> 24) & 0xff;
		e->msg_id = (w0 >> 16) & 0xff;
		e->data[0] = (w0 >> 8) & 0xff;
		e->data[1] = w0 & 0xff;
		e->data[2] = (w1 >> 24) & 0xff;
		e->data[3] = (w1 >> 16) & 0xff;
		e->data[4] = (w1 >> 8) & 0xff;
		e->data[5] = w1 & 0xff;
		e->data[6] = (w2 >> 24) & 0xff;
		e->data[7] = (w2 >> 16) & 0xff;
		e->data[8] = (w2 >> 8) & 0xff;
		e->data[9] = w2 & 0xff;

		g->ring_head = (g->ring_head + 1) % ZX_PLOAM_RING_SIZE;
		if (g->ring_count < ZX_PLOAM_RING_SIZE)
			g->ring_count++;
		else
			g->ploam_dropped++;

		drained++;
	}

	return drained;
}

static irqreturn_t zx_gpon_rx_irq(int irq, void *dev_id)
{
	struct zx_gpon_rx *g = dev_id;
	u32 top_st, top_mask, top_act;
	u32 st, mask, act;
	unsigned long flags;

	top_st = readl(g->glb + ZX_PON_TOP_INT_STATUS);
	top_mask = readl(g->glb + ZX_PON_TOP_INT_MASK);
	top_act = top_st & ~top_mask;
	if (!(top_act & ZX_PON_TOP_IRQ_GMAC))
		return IRQ_NONE;

	spin_lock_irqsave(&g->lock, flags);
	st = readl(g->mac + ZX_GPON_INT_STATUS);
	mask = readl(g->mac + ZX_GPON_INT_MASK);
	act = st & ZX_GPON_INT_VALID_MASK & ~mask;

	g->irq_cnt++;
	g->last_int_stat = st;

	if (act & ZX_GPON_INT_ALARM0) {
		g->alarm0_cnt++;
		writel(ZX_GPON_INT_ALARM0, g->mac + ZX_GPON_INT_STATUS);
	}
	if (act & ZX_GPON_INT_ALARM1) {
		g->alarm1_cnt++;
		writel(ZX_GPON_INT_ALARM1, g->mac + ZX_GPON_INT_STATUS);
	}
	if (act & ZX_GPON_INT_EVT8) {
		g->evt8_cnt++;
		writel(ZX_GPON_INT_EVT8, g->mac + ZX_GPON_INT_STATUS);
	}
	if (act & ZX_GPON_INT_PLOAM_RX)
		zx_gpon_drain_ploam_locked(g);

	if (act & (ZX_GPON_INT_ERR0 | ZX_GPON_INT_ERR1 | ZX_GPON_INT_EVT2 | ZX_GPON_INT_EVT3))
		writel(act & 0x0f, g->mac + ZX_GPON_INT_STATUS);

	spin_unlock_irqrestore(&g->lock, flags);
	return IRQ_HANDLED;
}

static void zx_gpon_poll_fn(struct work_struct *work)
{
	struct zx_gpon_rx *g = container_of(work, struct zx_gpon_rx, poll_work.work);
	unsigned long flags;

	spin_lock_irqsave(&g->lock, flags);
	zx_gpon_drain_ploam_locked(g);
	spin_unlock_irqrestore(&g->lock, flags);

	if (g->polling && poll_ms)
		schedule_delayed_work(&g->poll_work, msecs_to_jiffies(poll_ms));
}

static void zx_gpon_rx_mac_init(struct zx_gpon_rx *g)
{
	u32 val;

	/* Frame delineation thresholds: M1=2, M2=5 */
	val = readl(g->mac + ZX_GPON_RX_PSA_CFG);
	val &= ~(ZX_GPON_RX_PSA_M1_MASK | ZX_GPON_RX_PSA_M2_MASK);
	val |= (2u << ZX_GPON_RX_PSA_M1_SHIFT) | (5u << ZX_GPON_RX_PSA_M2_SHIFT);
	writel(val, g->mac + ZX_GPON_RX_PSA_CFG);

	/* Downstream PLOAM RX filter config: [2:0]=0, bit3=1 */
	val = readl(g->mac + ZX_GPON_RX_PLOAM_CFG);
	val &= ~ZX_GPON_RX_PLOAM_CFG_MASK;
	val |= ZX_GPON_RX_PLOAM_CFG_INIT;
	writel(val, g->mac + ZX_GPON_RX_PLOAM_CFG);

	/* Clear pending RX interrupt status bits before unmasking */
	writel(ZX_GPON_INT_RX_ENABLE_MASK, g->mac + ZX_GPON_INT_STATUS);

	g->rx_init_applied = true;
}

static ssize_t summary_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);
	u32 pll = readl(g->serdes + ZX_SERDES_PLL_STATUS);
	u32 rxst = readl(g->serdes + ZX_SERDES_RX_STATUS);
	u32 opt = readl(g->glb + ZX_PON_OPT_POWER_CFG);
	u32 laser = readl(g->mac + ZX_GPON_LASER_CTRL);
	u32 st_id = readl(g->mac + ZX_GPON_ONU_STATE_ID);
	u32 alarm = readl(g->mac + ZX_GPON_RX_ALARM_STATUS) & 0x3f;
	u32 state = st_id & 0x7;
	unsigned long flags;
	u64 pseq, pdrop;
	u32 irq_cnt, a0, a1, e8;

	spin_lock_irqsave(&g->lock, flags);
	pseq = g->ploam_seq;
	pdrop = g->ploam_dropped;
	irq_cnt = g->irq_cnt;
	a0 = g->alarm0_cnt;
	a1 = g->alarm1_cnt;
	e8 = g->evt8_cnt;
	spin_unlock_irqrestore(&g->lock, flags);

	return sysfs_emit(buf,
		"pll_lock=%u rx_ready=%u serdes_err=%u onu_state=%u(%s) onu_id=%u "
		"opt_pwr_off=%u tx_force_close=%u rx_init=%u crm_2c=0x%08x "
		"alarm=0x%02x(b5=%u,b4=%u) irq=%d irq_cnt=%u a0=%u a1=%u e8=%u "
		"ploam_cap=%llu ploam_drop=%llu "
		"gtc=%u psyn=%u fp8k=%u dsyn=%u sf=%u sf_diff=%u "
		"bip_err=%u bip_frm=%u fec_cb=%u fec_cw=%u fec_ucw=%u fec_tot=%u "
		"ploam_dn=%u ploam_bcast=%u ploam_onuid=%u ploam_idle=%u "
		"ploam_full=%u ploam_crc=%u gem_idle=%u gem_valid=%u\n",
		!!(pll & ZX_SERDES_PLL_LOCK_BIT),
		!!(rxst & ZX_SERDES_RX_READY_BIT),
		zx_gpon_serdes_err_cnt(g),
		state, zx_gpon_onu_state_name(state),
		(st_id >> 16) & 0xff,
		!!(opt & ZX_PON_OPT_POWER_OFF_BIT),
		!!(laser & ZX_GPON_LASER_FORCE_CLOSE_BIT),
		g->rx_init_applied ? 1 : 0,
		g->crm_rst_ctrl,
		alarm, !!(alarm & ZX_GPON_ALARM0_BIT), !!(alarm & ZX_GPON_ALARM1_BIT),
		g->irq, irq_cnt, a0, a1, e8,
		pseq, pdrop,
		readl(g->mac + ZX_GPON_DN_GTC_CNT),
		readl(g->mac + ZX_GPON_DN_PSYN_CNT),
		readl(g->mac + ZX_GPON_DN_8K_FP_CNT),
		readl(g->mac + ZX_GPON_DN_DSYN_CNT),
		readl(g->mac + ZX_GPON_RX_SF_CNT),
		readl(g->mac + ZX_GPON_DN_SF_DIFF) & 0xffff,
		readl(g->mac + ZX_GPON_BIP_STATUS),
		readl(g->mac + ZX_GPON_BIP_CHECK_FRAMES) & 0xffff,
		readl(g->mac + ZX_GPON_FEC_CORR_BYTES),
		readl(g->mac + ZX_GPON_FEC_CORR_WORDS),
		readl(g->mac + ZX_GPON_FEC_UNCORR_WORDS),
		readl(g->mac + ZX_GPON_FEC_TOTAL_WORDS),
		readl(g->mac + ZX_GPON_PLOAM_DN_CNT) & 0xffff,
		readl(g->mac + ZX_GPON_PLOAM_BROAD_CNT) & 0xff,
		readl(g->mac + ZX_GPON_PLOAM_ONUID_CNT) & 0xff,
		readl(g->mac + ZX_GPON_PLOAM_IDLE_CNT) & 0xff,
		readl(g->mac + ZX_GPON_PLOAM_LOST_FULL) & 0xff,
		readl(g->mac + ZX_GPON_PLOAM_LOST_CRC) & 0xff,
		readl(g->mac + ZX_GPON_GEM_IDLE_CNT),
		readl(g->mac + ZX_GPON_GEM_VALID_CNT));
}
static DEVICE_ATTR_RO(summary);

static ssize_t serdes_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);
	u32 pll = readl(g->serdes + ZX_SERDES_PLL_STATUS);
	u32 rxst = readl(g->serdes + ZX_SERDES_RX_STATUS);

	return sysfs_emit(buf,
		"pll_lock=%u rx_ready=%u err_cnt=%u\n"
		"r00=0x%08x r08=0x%08x r0c=0x%08x r14=0x%08x r20=0x%08x r24=0x%08x\n"
		"r40=0x%08x r60=0x%08x r64=0x%08x r68=0x%08x r70=0x%08x\n",
		!!(pll & ZX_SERDES_PLL_LOCK_BIT),
		!!(rxst & ZX_SERDES_RX_READY_BIT),
		zx_gpon_serdes_err_cnt(g),
		readl(g->serdes + 0x00), readl(g->serdes + 0x08),
		readl(g->serdes + 0x0c), readl(g->serdes + 0x14),
		readl(g->serdes + 0x20), readl(g->serdes + 0x24),
		readl(g->serdes + 0x40), readl(g->serdes + 0x60),
		readl(g->serdes + 0x64), rxst, pll);
}
static DEVICE_ATTR_RO(serdes);

static ssize_t serdes_err_reset_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);
	unsigned long v;
	u32 r40;

	if (kstrtoul(buf, 0, &v) || v != 1)
		return -EINVAL;

	r40 = readl(g->serdes + ZX_SERDES_ERR_RST);
	writel(r40 & ~ZX_SERDES_ERR_RST_BIT, g->serdes + ZX_SERDES_ERR_RST);
	writel(r40 | ZX_SERDES_ERR_RST_BIT, g->serdes + ZX_SERDES_ERR_RST);
	return count;
}
static DEVICE_ATTR_WO(serdes_err_reset);

static ssize_t tx_kill_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);
	u32 opt = readl(g->glb + ZX_PON_OPT_POWER_CFG);
	u32 laser = readl(g->mac + ZX_GPON_LASER_CTRL);

	return sysfs_emit(buf,
		"enforced=%u allow_lab_tx=%u opt_pwr_cfg=0x%08x (off=%u) laser_ctrl=0x%08x (force_close=%u)\n",
		g->tx_kill_applied ? 1 : 0,
		g->allow_lab_tx ? 1 : 0,
		opt, !!(opt & ZX_PON_OPT_POWER_OFF_BIT),
		laser, !!(laser & ZX_GPON_LASER_FORCE_CLOSE_BIT));
}
static DEVICE_ATTR_RO(tx_kill);

static ssize_t regs_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);

	return sysfs_emit(buf,
		"top_crm_2c=0x%08x pon_top_istat=0x%08x pon_top_imask=0x%08x opt_pwr_cfg=0x%08x\n"
		"int_stat=0x%08x int_mask=0x%08x last_int_stat=0x%08x\n"
		"rx_psa_cfg=0x%08x rx_alarm=0x%08x rx_fec_ctrl=0x%08x rx_ploam_cfg=0x%08x\n"
		"ploam_fifo_st=0x%08x ploam_cpu_cnt=0x%08x onu_state_id=0x%08x laser_ctrl=0x%08x\n",
		g->crm_rst_ctrl,
		readl(g->glb + ZX_PON_TOP_INT_STATUS),
		readl(g->glb + ZX_PON_TOP_INT_MASK),
		readl(g->glb + ZX_PON_OPT_POWER_CFG),
		readl(g->mac + ZX_GPON_INT_STATUS),
		readl(g->mac + ZX_GPON_INT_MASK),
		g->last_int_stat,
		readl(g->mac + ZX_GPON_RX_PSA_CFG),
		readl(g->mac + ZX_GPON_RX_ALARM_STATUS),
		readl(g->mac + ZX_GPON_RX_FEC_CTRL),
		readl(g->mac + ZX_GPON_RX_PLOAM_CFG),
		readl(g->mac + ZX_GPON_PLOAM_FIFO_ST),
		readl(g->mac + ZX_GPON_PLOAM_CPU_CNT),
		readl(g->mac + ZX_GPON_ONU_STATE_ID),
		readl(g->mac + ZX_GPON_LASER_CTRL));
}
static DEVICE_ATTR_RO(regs);

/* Read-only snapshot of Stage 3C ranging/EqD/OMCC/burst/T-CONT registers */
static ssize_t stage3c_regs_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);
	u32 omci_cfg = readl(g->mac + ZX_GPON_OMCI_PORT_CFG);

	return sysfs_emit(buf,
		"rsp_time=%u eqd=%u pre_eqd=%u rand_dly=%u rand_en=%u\n"
		"omci_port_id=%u omci_drop=%u gem_eth_len=0x%08x gem_omci_len=0x%08x\n"
		"tx_preamble=0x%02x:%08x tx_delim=len=%u,pat=0x%06x tx_ploam_free=0x%08x\n"
		"static_tcont=0x%08x sn_cfg=0x%08x:0x%08x\n"
		"alloc_rcv=%u alloc_crc_err=%u alloc_cfg_err=%u alloc_miss=%u alloc_distx=%u alloc_full=%u\n"
		"tx_burst=%u tcnt_bw=%u burst_eop_err=%u tx_gem=%u tx_gem_bytes=%u rx_eth_ok=%u rx_eth_fcs=%u rx_omci_ok=%u\n",
		readl(g->mac + ZX_GPON_RESPONSE_TIME) & 0x3fff,
		readl(g->mac + ZX_GPON_RX_EQD) & 0xffffff,
		readl(g->mac + ZX_GPON_PRE_EQD) & 0xffffff,
		readl(g->mac + ZX_GPON_TX_RAND_DELAY_VAL) & 0xff,
		readl(g->mac + ZX_GPON_TX_RAND_DELAY_EN) & 0x1,
		(u32)((omci_cfg & ZX_GPON_OMCI_PORT_ID_MASK) >> 20),
		!!(omci_cfg & ZX_GPON_OMCI_DROP_BIT),
		readl(g->mac + ZX_GPON_GEM_ETH_FRAME_LEN),
		readl(g->mac + ZX_GPON_GEM_OMCI_FRAME_LEN),
		readl(g->mac + ZX_GPON_TX_PREAMBLE_W1) & 0xff,
		readl(g->mac + ZX_GPON_TX_PREAMBLE_W0) & 0x3ffffff,
		readl(g->mac + ZX_GPON_TX_DELIM_LEN) & 0x3,
		readl(g->mac + ZX_GPON_TX_DELIM_PAT) & 0xffffff,
		readl(g->mac + ZX_GPON_TX_PLOAM_FREE),
		readl(g->mac + ZX_GPON_STATIC_TCONT),
		readl(g->mac + ZX_GPON_SERIAL_NUM_W0),
		readl(g->mac + ZX_GPON_SERIAL_NUM_W1),
		readl(g->mac + ZX_GPON_ALLOC_RCV_CNT),
		readl(g->mac + ZX_GPON_ALLOC_CRC_ERR_CNT),
		readl(g->mac + ZX_GPON_ALLOC_CFG_ERR_CNT),
		readl(g->mac + ZX_GPON_ALLOC_MISS_CNT),
		readl(g->mac + ZX_GPON_ALLOC_DISTX_CNT),
		readl(g->mac + ZX_GPON_ALLOC_FULL_CNT),
		readl(g->mac + ZX_GPON_UGTC_TX_BURST_CNT) & 0xffff,
		readl(g->mac + ZX_GPON_TCNT_ALLOC_BW_CNT) & 0xffff,
		readl(g->mac + ZX_GPON_BURST_EOP_ERR_CNT) & 0x1,
		readl(g->mac + ZX_GPON_TX_GEM_FRAMES_CNT),
		readl(g->mac + ZX_GPON_TX_GEM_BYTES_CNT),
		readl(g->mac + ZX_GPON_RX_ETH_OK_CNT),
		readl(g->mac + ZX_GPON_RX_ETH_FCS_ERR_CNT),
		readl(g->mac + ZX_GPON_RX_OMCI_OK_CNT));
}
static DEVICE_ATTR_RO(stage3c_regs);

static ssize_t ploam_fifo_raw_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);
	u32 st = readl(g->mac + ZX_GPON_PLOAM_FIFO_ST);
	u32 w0 = readl(g->mac + ZX_GPON_PLOAM_MSG_W0);
	u32 w1 = readl(g->mac + ZX_GPON_PLOAM_MSG_W1);
	u32 w2 = readl(g->mac + ZX_GPON_PLOAM_MSG_W2);

	return sysfs_emit(buf, "ready=%u st=0x%08x %08x %08x %08x\n",
			  !!(st & ZX_GPON_PLOAM_FIFO_READY), st, w0, w1, w2);
}
static DEVICE_ATTR_RO(ploam_fifo_raw);

static ssize_t ploam_log_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);
	struct zx_ploam_entry *snap;
	unsigned long flags;
	u32 count, start, i;
	u64 total, dropped;
	int len = 0;

	snap = kmalloc_array(ZX_PLOAM_RING_SIZE, sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	spin_lock_irqsave(&g->lock, flags);
	count = g->ring_count;
	start = (g->ring_head + ZX_PLOAM_RING_SIZE - count) % ZX_PLOAM_RING_SIZE;
	total = g->ploam_seq;
	dropped = g->ploam_dropped;
	for (i = 0; i < count; i++)
		snap[i] = g->ring[(start + i) % ZX_PLOAM_RING_SIZE];
	spin_unlock_irqrestore(&g->lock, flags);

	len += sysfs_emit_at(buf, len, "captured=%llu buffered=%u dropped=%llu\n",
			     total, count, dropped);
	for (i = 0; i < count && len < PAGE_SIZE - 96; i++) {
		const struct zx_ploam_entry *e = &snap[i];

		len += sysfs_emit_at(buf, len,
			"%llu %lld onu=%u id=0x%02x(%s) %*phN\n",
			e->seq, e->ts_ms, e->onu_id, e->msg_id,
			gpon_ds_ploam_name(e->msg_id), 10, e->data);
	}
	kfree(snap);
	return len;
}
static DEVICE_ATTR_RO(ploam_log);

static ssize_t clear_ploam_log_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct zx_gpon_rx *g = dev_get_drvdata(dev);
	unsigned long flags, v;

	if (kstrtoul(buf, 0, &v) || v != 1)
		return -EINVAL;

	spin_lock_irqsave(&g->lock, flags);
	g->ring_head = 0;
	g->ring_count = 0;
	g->ploam_dropped = 0;
	spin_unlock_irqrestore(&g->lock, flags);
	return count;
}
static DEVICE_ATTR_WO(clear_ploam_log);

static struct attribute *zx_gpon_rx_attrs[] = {
	&dev_attr_summary.attr,
	&dev_attr_serdes.attr,
	&dev_attr_serdes_err_reset.attr,
	&dev_attr_tx_kill.attr,
	&dev_attr_regs.attr,
	&dev_attr_stage3c_regs.attr,
	&dev_attr_ploam_fifo_raw.attr,
	&dev_attr_ploam_log.attr,
	&dev_attr_clear_ploam_log.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zx_gpon_rx);

static int zx_gpon_rx_probe(struct platform_device *pdev)
{
	struct zx_gpon_rx *g;
	void __iomem *crm;
	int irq, ret;
	u32 mask;

	g = devm_kzalloc(&pdev->dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;

	g->dev = &pdev->dev;
	g->irq = -1;
	g->allow_lab_tx = false; /* Hard-disabled until lab OLT Stage 3C */
	spin_lock_init(&g->lock);
	INIT_DELAYED_WORK(&g->poll_work, zx_gpon_poll_fn);

	crm = ioremap(ZX_TOP_CRM_BASE + ZX_TOP_CRM_PON_RST_CTRL, 4);
	if (crm) {
		g->crm_rst_ctrl = readl(crm);
		iounmap(crm);
	}

	g->glb = devm_ioremap(&pdev->dev, ZX_PON_GLB_BASE, ZX_PON_GLB_SIZE);
	g->mac = devm_ioremap(&pdev->dev, ZX_GPON_MAC_BASE, ZX_GPON_MAC_SIZE);
	g->serdes = devm_ioremap(&pdev->dev, ZX_SERDES_BASE, ZX_SERDES_SIZE);
	if (!g->glb || !g->mac || !g->serdes)
		return -ENOMEM;

	if (enforce_tx_kill)
		zx_gpon_lock_tx_off(g);

	if (rx_init)
		zx_gpon_rx_mac_init(g);

	platform_set_drvdata(pdev, g);

	irq = platform_get_irq_optional(pdev, 0);
	if (irq > 0 && rx_init) {
		ret = devm_request_irq(&pdev->dev, irq, zx_gpon_rx_irq,
				       IRQF_SHARED, "zx279128s-gpon-rx", g);
		if (ret) {
			dev_warn(&pdev->dev, "IRQ %d request failed (%d), falling back to polling\n",
				 irq, ret);
		} else {
			g->irq = irq;
			mask = readl(g->mac + ZX_GPON_INT_MASK);
			mask |= 0x1ff;
			mask &= ~ZX_GPON_INT_RX_ENABLE_MASK;
			writel(mask, g->mac + ZX_GPON_INT_MASK);

			mask = readl(g->glb + ZX_PON_TOP_INT_MASK);
			mask &= ~ZX_PON_TOP_IRQ_GMAC;
			writel(mask, g->glb + ZX_PON_TOP_INT_MASK);
		}
	}

	if (g->irq < 0 && poll_ms) {
		g->polling = true;
		schedule_delayed_work(&g->poll_work, msecs_to_jiffies(poll_ms));
	}

	if (enforce_tx_kill)
		zx_gpon_lock_tx_off(g);

	ret = zx_gpon_net_init(g);
	if (ret)
		dev_warn(&pdev->dev, "pon0/omci0 skeleton init failed (%d)\n", ret);

	ret = zx_gpon_genl_init(g);
	if (ret)
		dev_warn(&pdev->dev, "xpon genl registration failed (%d)\n", ret);

	dev_info(&pdev->dev,
		 "ZX279128S GPON RX+genl ready (crm_2c=0x%08x pll=%u rx_ready=%u "
		 "rx_init=%u irq=%d poll_ms=%u opt_off=%u tx_close=%u onu_state=%s)\n",
		 g->crm_rst_ctrl,
		 !!(readl(g->serdes + ZX_SERDES_PLL_STATUS) & ZX_SERDES_PLL_LOCK_BIT),
		 !!(readl(g->serdes + ZX_SERDES_RX_STATUS) & ZX_SERDES_RX_READY_BIT),
		 g->rx_init_applied ? 1 : 0,
		 g->irq,
		 g->polling ? poll_ms : 0,
		 !!(readl(g->glb + ZX_PON_OPT_POWER_CFG) & ZX_PON_OPT_POWER_OFF_BIT),
		 !!(readl(g->mac + ZX_GPON_LASER_CTRL) & ZX_GPON_LASER_FORCE_CLOSE_BIT),
		 zx_gpon_onu_state_name(readl(g->mac + ZX_GPON_ONU_STATE_ID) & 0x7));
	return 0;
}

static void zx_gpon_rx_remove(struct platform_device *pdev)
{
	struct zx_gpon_rx *g = platform_get_drvdata(pdev);
	u32 mask;

	zx_gpon_genl_exit();
	zx_gpon_net_exit(g);

	g->polling = false;
	cancel_delayed_work_sync(&g->poll_work);

	if (g->irq > 0) {
		mask = readl(g->glb + ZX_PON_TOP_INT_MASK);
		mask |= ZX_PON_TOP_IRQ_GMAC;
		writel(mask, g->glb + ZX_PON_TOP_INT_MASK);

		mask = readl(g->mac + ZX_GPON_INT_MASK);
		mask |= 0x1ff;
		writel(mask, g->mac + ZX_GPON_INT_MASK);
	}
}

static const struct of_device_id zx_gpon_rx_of_match[] = {
	{ .compatible = "zte,zx279128s-gpon-rx" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx_gpon_rx_of_match);

static struct platform_driver zx_gpon_rx_driver = {
	.probe = zx_gpon_rx_probe,
	.remove = zx_gpon_rx_remove,
	.driver = {
		.name = "zx279128s-gpon-rx",
		.of_match_table = zx_gpon_rx_of_match,
		.dev_groups = zx_gpon_rx_groups,
	},
};

static int __init zx_gpon_rx_init(void)
{
	struct device_node *np;
	int ret;

	ret = platform_driver_register(&zx_gpon_rx_driver);
	if (ret)
		return ret;

	np = of_find_compatible_node(NULL, NULL, "zte,zx279128s-gpon-rx");
	if (np) {
		of_node_put(np);
		return 0;
	}

	gpon_pdev = platform_device_register_simple("zx279128s-gpon-rx", -1, NULL, 0);
	if (IS_ERR(gpon_pdev)) {
		platform_driver_unregister(&zx_gpon_rx_driver);
		return PTR_ERR(gpon_pdev);
	}
	return 0;
}

static void __exit zx_gpon_rx_exit(void)
{
	if (gpon_pdev)
		platform_device_unregister(gpon_pdev);
	platform_driver_unregister(&zx_gpon_rx_driver);
}

module_init(zx_gpon_rx_init);
module_exit(zx_gpon_rx_exit);

MODULE_DESCRIPTION("Clean-room ZX279128S GPON RX + xpon Generic Netlink driver");
MODULE_LICENSE("GPL");
