/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Clean-room register definitions and shared state for ZX279128S GPON.
 *
 * Covers Stage 3B (verified live RX-only telemetry & DS PLOAM sniffer) and
 * Stage 3C (read-only ranging/EqD/T-CONT/OMCC/burst diagnostics + strictly
 * gated lab TX stubs). All offsets are relative to the block bases below and
 * disjoint from zx279128s-eth (0x92000008, 0x92040018/1c, 0x921c0000..0x923fffff).
 */
#ifndef _ZX279128S_GPON_REGS_H_
#define _ZX279128S_GPON_REGS_H_

#include <linux/bits.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#define ZX_TOP_CRM_BASE			0x94000000
#define ZX_TOP_CRM_PON_RST_CTRL		0x2c

#define ZX_PON_GLB_BASE			0x92040040
#define ZX_PON_GLB_SIZE			0x40
#define ZX_PON_TOP_INT_STATUS		0x00 /* 0x92040040 */
#define ZX_PON_TOP_INT_MASK		0x04 /* 0x92040044 (0=enabled, 1=masked) */
#define  ZX_PON_TOP_IRQ_GMAC		BIT(0)
#define ZX_PON_OPT_POWER_CFG		0x28 /* 0x92040068, bit 3: 1=OFF 0=ON */
#define  ZX_PON_OPT_POWER_OFF_BIT	BIT(3)

#define ZX_GPON_MAC_BASE		0x920c0000
#define ZX_GPON_MAC_SIZE		0x1d000 /* covers 0x0c0000..0x0dcfff */

/* Core interrupts (relative to ZX_GPON_MAC_BASE = 0x920c0000) */
#define ZX_GPON_INT_STATUS		0x00000 /* W1C, valid bits 0x1ef */
#define ZX_GPON_INT_MASK		0x00004 /* 0=enabled, 1=masked */
#define  ZX_GPON_INT_ERR0		BIT(0)
#define  ZX_GPON_INT_ERR1		BIT(1)
#define  ZX_GPON_INT_EVT2		BIT(2)
#define  ZX_GPON_INT_EVT3		BIT(3)
#define  ZX_GPON_INT_ALARM1		BIT(5) /* RX_ALARM bit 4 */
#define  ZX_GPON_INT_ALARM0		BIT(6) /* RX_ALARM bit 5 */
#define  ZX_GPON_INT_PLOAM_RX		BIT(7)
#define  ZX_GPON_INT_EVT8		BIT(8)
#define  ZX_GPON_INT_RX_ENABLE_MASK	(ZX_GPON_INT_ALARM1 | ZX_GPON_INT_ALARM0 | \
					 ZX_GPON_INT_PLOAM_RX | ZX_GPON_INT_EVT8)
#define  ZX_GPON_INT_VALID_MASK		0x1ef

/* Downstream GTC / FEC / BIP / PLOAM (Stage 3B verified live) */
#define ZX_GPON_RX_PSA_CFG		0x04000 /* [6:4]=M1(2), [10:8]=M2(5) */
#define  ZX_GPON_RX_PSA_M1_MASK		GENMASK(6, 4)
#define  ZX_GPON_RX_PSA_M1_SHIFT	4
#define  ZX_GPON_RX_PSA_M2_MASK		GENMASK(10, 8)
#define  ZX_GPON_RX_PSA_M2_SHIFT	8
#define ZX_GPON_RX_ALARM_STATUS		0x04014 /* [5:0], bit5=alarm0, bit4=alarm1 */
#define  ZX_GPON_ALARM0_BIT		BIT(5)
#define  ZX_GPON_ALARM1_BIT		BIT(4)
#define ZX_GPON_RX_FEC_CTRL		0x0401c
#define ZX_GPON_RX_PLOAM_CFG		0x04024 /* [2:0]=0, bit3=1 */
#define  ZX_GPON_RX_PLOAM_CFG_MASK	GENMASK(3, 0)
#define  ZX_GPON_RX_PLOAM_CFG_INIT	BIT(3)
#define ZX_GPON_DN_GTC_CNT		0x04038
#define ZX_GPON_DN_PSYN_CNT		0x0403c
#define ZX_GPON_DN_8K_FP_CNT		0x04040
#define ZX_GPON_DN_DSYN_CNT		0x04044
#define ZX_GPON_RX_SF_CNT		0x04048
#define ZX_GPON_DN_SF_DIFF		0x04050
#define ZX_GPON_FEC_CORR_BYTES		0x04054
#define ZX_GPON_FEC_CORR_WORDS		0x04058
#define ZX_GPON_FEC_UNCORR_WORDS	0x0405c
#define ZX_GPON_FEC_TOTAL_WORDS		0x04060
#define ZX_GPON_BIP_STATUS		0x04070
#define ZX_GPON_BIP_CHECK_FRAMES	0x04074
#define ZX_GPON_PLOAM_MSG_W0		0x04084
#define ZX_GPON_PLOAM_MSG_W1		0x04088
#define ZX_GPON_PLOAM_MSG_W2		0x0408c
#define ZX_GPON_PLOAM_FIFO_ST		0x04094 /* bit0=1: message ready; clear [1:0] */
#define  ZX_GPON_PLOAM_FIFO_READY	BIT(0)
#define  ZX_GPON_PLOAM_FIFO_CLR_MASK	GENMASK(1, 0)
#define ZX_GPON_PLOAM_DN_CNT		0x0409c
#define ZX_GPON_PLOAM_BROAD_CNT		0x040c0
#define ZX_GPON_PLOAM_ONUID_CNT		0x040c4
#define ZX_GPON_PLOAM_IDLE_CNT		0x040c8
#define ZX_GPON_PLOAM_LOST_FULL		0x040cc
#define ZX_GPON_PLOAM_CPU_CNT		0x040d0
#define ZX_GPON_PLOAM_LOST_CRC		0x040d4

/* Downstream GEM & AES (Stage 3C offline RE from asicGlbDb_12xs) */
#define ZX_GPON_GEM_IDLE_CNT		0x08040
#define ZX_GPON_GEM_VALID_CNT		0x08044
#define ZX_GPON_GEM_UNDEF_CNT		0x0804c
#define ZX_GPON_AES_KEY_SHADOW		0x080d0
#define ZX_GPON_AES_KEY_SWITCH_TIME	0x080e4 /* [29:0] */
#define ZX_GPON_AES_GEM_INIT		0x0c000 /* [1:0] */

/* OMCC / GEM frame lengths & FCS/CRC (Stage 3C offline RE) */
#define ZX_GPON_OMCI_PORT_CFG		0x10000 /* [31:20]=OMCC port ID, bit1=drop */
#define  ZX_GPON_OMCI_PORT_ID_MASK	GENMASK(31, 20)
#define  ZX_GPON_OMCI_DROP_BIT		BIT(1)
#define ZX_GPON_GEM_ETH_FRAME_LEN	0x10004 /* [13:0] max, [23:16] min */
#define ZX_GPON_GEM_OMCI_FRAME_LEN	0x10008 /* [13:0] max, [23:16] min */
#define ZX_GPON_RX_ETH_OK_CNT		0x10040
#define ZX_GPON_RX_ETH_FCS_ERR_CNT	0x10044
#define ZX_GPON_RX_OMCI_OK_CNT		0x10050

/* ONU state, ranging, EqD & BWmap (Stage 3C offline RE) */
#define ZX_GPON_ONU_STATE_ID		0x14000 /* [2:0]=O1..O7 (0..6), [23:16]=ONU ID */
#define ZX_GPON_TX_RAND_DELAY_VAL	0x14004 /* [7:0] */
#define ZX_GPON_TX_RAND_DELAY_EN	0x14008 /* bit0 */
#define ZX_GPON_RESPONSE_TIME		0x14010 /* [13:0] */
#define ZX_GPON_RX_EQD			0x14014 /* [23:0] */
#define ZX_GPON_UBWT_START_CHECK	0x14018 /* [3:2] */
#define ZX_GPON_PRE_EQD			0x14024 /* [23:0] */
#define ZX_GPON_ALLOC_RCV_CNT		0x14100
#define ZX_GPON_ALLOC_CRC_ERR_CNT	0x14104
#define ZX_GPON_ALLOC_CFG_ERR_CNT	0x14108
#define ZX_GPON_ALLOC_MISS_CNT		0x1410c
#define ZX_GPON_ALLOC_DISTX_CNT		0x14110
#define ZX_GPON_ALLOC_FULL_CNT		0x14114
#define ZX_GPON_ALLOC_BWMAP		0x14400

/* Laser TX kill, SN, TX PLOAM, preamble/delimiter & burst stats (Stage 3C) */
#define ZX_GPON_LASER_CTRL		0x18000 /* bit1: 1=force TX closed */
#define  ZX_GPON_LASER_FORCE_CLOSE_BIT	BIT(1)
#define ZX_GPON_SERIAL_NUM_W0		0x18040
#define ZX_GPON_SERIAL_NUM_W1		0x18044
#define ZX_GPON_TX_PLOAM_FREE		0x18048
#define ZX_GPON_TX_PREAMBLE_W0		0x180d4 /* [25:0] */
#define ZX_GPON_TX_PREAMBLE_W1		0x180d8 /* [7:0] */
#define ZX_GPON_TX_DELIM_LEN		0x180dc /* [1:0] */
#define ZX_GPON_TX_DELIM_PAT		0x180e0 /* [23:0] */
#define ZX_GPON_UGTC_TX_BURST_CNT	0x181dc /* [15:0] */
#define ZX_GPON_TCNT_ALLOC_BW_CNT	0x18258 /* [15:0] */
#define ZX_GPON_BURST_EOP_ERR_CNT	0x182f8 /* bit0 */

/* Upstream AES/GEM/T-CONT config & counters (Stage 3C) */
#define ZX_GPON_US_AES_CTRL		0x1c020 /* [29:0] switch, bit30 shadow */
#define ZX_GPON_US_AES_FORCE		0x1c024 /* bit30 force, bit31 switch en */
#define ZX_GPON_TX_GEM_FRAMES_CNT	0x1c0a4
#define ZX_GPON_TX_GEM_BYTES_CNT	0x1c0a8
#define ZX_GPON_STATIC_TCONT		0x1c440 /* [31:0] packed 5-bit IDs */
#define ZX_GPON_TX_TCONT_SDU_CNT	0x1c480
#define ZX_GPON_TX_TCONT_GEM_CNT	0x1c4c0

/* SerDes (0x9fe00000..0x9fe000ff) */
#define ZX_SERDES_BASE			0x9fe00000
#define ZX_SERDES_SIZE			0x100
#define ZX_SERDES_ERR_RST		0x40 /* bit31: 0->1 pulse */
#define  ZX_SERDES_ERR_RST_BIT		BIT(31)
#define ZX_SERDES_ERR_LO		0x60
#define ZX_SERDES_ERR_HI		0x64
#define ZX_SERDES_RX_STATUS		0x68 /* bit4: RX ready */
#define  ZX_SERDES_RX_READY_BIT		BIT(4)
#define ZX_SERDES_PLL_STATUS		0x70 /* bit24: PLL locked */
#define  ZX_SERDES_PLL_LOCK_BIT		BIT(24)

#define ZX_PLOAM_RING_SIZE		64
#define ZX_PLOAM_MAX_DRAIN		16

enum zx_gpon_onu_state {
	ZX_GPON_O1_INITIAL = 0,
	ZX_GPON_O2_STANDBY = 1,
	ZX_GPON_O3_SERIAL_NUM = 2,
	ZX_GPON_O4_RANGING = 3,
	ZX_GPON_O5_OPERATION = 4,
	ZX_GPON_O6_POPUP = 5,
	ZX_GPON_O7_EMERGENCY = 6,
};

struct zx_ploam_entry {
	u64 seq;
	s64 ts_ms;
	u8 onu_id;
	u8 msg_id;
	u8 data[10];
};

/* Optional frontend DDM hook (populated in Stage 3E by gn25l95-ddm) */
struct zx_gpon_ddm_snapshot {
	bool tx_gate_enabled;
	s32 temperature_8472; /* signed 1/256 C */
	u32 voltage_8472;     /* 0.1 mV */
	u32 tx_bias_8472;     /* 2 uA */
	u32 tx_power_8472;    /* 0.1 uW */
	u32 rx_power_8472;    /* 0.1 uW */
	u32 valid_mask;
};

struct zx_gpon_rx {
	struct device *dev;
	void __iomem *glb;
	void __iomem *mac;
	void __iomem *serdes;
	u32 crm_rst_ctrl;
	bool tx_kill_applied;
	bool rx_init_applied;
	bool allow_lab_tx; /* Always false in Stage 3B/offline prep */
	int irq;
	u32 irq_cnt;
	u32 last_int_stat;
	u32 alarm0_cnt;
	u32 alarm1_cnt;
	u32 evt8_cnt;

	spinlock_t lock;
	struct zx_ploam_entry ring[ZX_PLOAM_RING_SIZE];
	u32 ring_head;
	u32 ring_count;
	u64 ploam_seq;
	u64 ploam_dropped;

	struct delayed_work poll_work;
	bool polling;

	/* Stage 3D/3E PonWrt skeleton netdevs & control state */
	struct net_device *pon_dev;
	struct net_device *omci_dev;
	bool data_path_configured;
	bool service_ready;
	bool omci_msk_set;
	u8 omci_msk[16];
};

/* Shared helpers */
const char *zx_gpon_onu_state_name(u32 state);
const char *zx_gpon_ponwrt_state_name(u32 state);
u32 zx_gpon_serdes_err_cnt(struct zx_gpon_rx *g);

/* Exported by gn25l95-ddm (read-only SFF-8472 DDM snapshot) */
extern int gn25l95_read_sff8472(s32 *temp_8472, u32 *vcc_8472, u32 *tx_bias_8472,
				u32 *tx_pwr_8472, u32 *rx_pwr_8472,
				bool *cal_loaded, bool *tx_disabled);

/* Generic Netlink "xpon" v1 ABI matching pbs05/openwrt-pon-userspace */
int zx_gpon_genl_init(struct zx_gpon_rx *g);
void zx_gpon_genl_exit(void);

/* pon0 / omci0 skeleton netdevs + /sys/class/net/pon0/xpon/ attributes */
int zx_gpon_net_init(struct zx_gpon_rx *g);
void zx_gpon_net_exit(struct zx_gpon_rx *g);

#endif /* _ZX279128S_GPON_REGS_H_ */
