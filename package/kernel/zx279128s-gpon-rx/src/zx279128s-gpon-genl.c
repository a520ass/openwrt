// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clean-room Generic Netlink "xpon" v1 skeleton for ZX279128S GPON.
 *
 * Wire-compatible with pbs05/openwrt-pon-userspace (airoha-ponctl / luci-app-pon)
 * so Stage 3D/3E can plug straight into upstream OpenWrt PON userspace once
 * lab OLT testing begins. Strictly read-only telemetry in Stage 3B; SET_LINE
 * accepts only GPON (mode 1) and never disables any hardware TX kill lock.
 */

#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <net/genetlink.h>

#include "zx279128s-gpon-regs.h"

#define ZX_XPON_GENL_NAME	"xpon"
#define ZX_XPON_GENL_VERSION	1

enum zx_xpon_mode {
	ZX_XPON_MODE_GPON = 1,
	ZX_XPON_MODE_XGPON = 2,
	ZX_XPON_MODE_XGSPON = 3,
	ZX_XPON_MODE_EPON_1G = 4,
	ZX_XPON_MODE_EPON_10G_1G = 5,
	ZX_XPON_MODE_EPON_10G_10G = 6,
};

enum zx_xpon_genl_cmd {
	ZX_XPON_CMD_UNSPEC,
	ZX_XPON_CMD_GET_LINE,
	ZX_XPON_CMD_SET_LINE,
	ZX_XPON_CMD_GET_STATUS,
};

enum zx_xpon_genl_attr {
	ZX_XPON_ATTR_UNSPEC,
	ZX_XPON_ATTR_IFINDEX,
	ZX_XPON_ATTR_MODE,
	ZX_XPON_ATTR_ACTIVE_MODE,
	ZX_XPON_ATTR_LINE,
	ZX_XPON_ATTR_FRONTEND,
	ZX_XPON_ATTR_REGISTRATION,
	ZX_XPON_ATTR_DATAPATH,
	ZX_XPON_ATTR_COUNTERS,
	__ZX_XPON_ATTR_MAX,
};
#define ZX_XPON_ATTR_MAX (__ZX_XPON_ATTR_MAX - 1)

enum zx_xpon_line_attr {
	XPON_LINE_UNSPEC,
	XPON_LINE_CONFIGURED_MODE,
	XPON_LINE_ACTIVE_MODE,
	XPON_LINE_MODE_PENDING,
	XPON_LINE_LIFECYCLE,
	XPON_LINE_LAST_START_ERROR,
	XPON_LINE_OPTICAL_SIGNAL,
	XPON_LINE_RX_ACTIVE,
	XPON_LINE_PHY_READY,
	XPON_LINE_XGTC_SYNC,
	XPON_LINE_PCS_SYNC,
	XPON_LINE_PCS_PROFILE_VALID,
	XPON_LINE_PCS_PROFILE,
};

enum zx_xpon_frontend_attr {
	XPON_FRONTEND_UNSPEC,
	XPON_FRONTEND_ERROR,
	XPON_FRONTEND_CALIBRATION,
	XPON_FRONTEND_TX_GATE_ENABLED,
	XPON_FRONTEND_TEMPERATURE_8472,
	XPON_FRONTEND_VOLTAGE_8472,
	XPON_FRONTEND_TX_BIAS_8472,
	XPON_FRONTEND_TX_POWER_8472,
	XPON_FRONTEND_RX_POWER_8472,
};

enum zx_xpon_registration_attr {
	XPON_REGISTRATION_UNSPEC,
	XPON_REGISTRATION_ONU_STATE,
	XPON_REGISTRATION_ONU_ID_VALID,
	XPON_REGISTRATION_ONU_ID,
	XPON_REGISTRATION_MPCP_STATE,
	XPON_REGISTRATION_LLID_VALID,
	XPON_REGISTRATION_LLID,
	XPON_REGISTRATION_UPSTREAM_TX_ARMED,
	XPON_REGISTRATION_SERIAL_CONFIGURED,
	XPON_REGISTRATION_REGISTRATION_ID_CONFIGURED,
};

enum zx_xpon_datapath_attr {
	XPON_DATAPATH_UNSPEC,
	XPON_DATAPATH_DATA_PATH_CONFIGURED,
	XPON_DATAPATH_SERVICE_READY,
};

enum zx_xpon_counters_attr {
	XPON_COUNTERS_UNSPEC,
	XPON_COUNTERS_RX_START_COUNT,
	XPON_COUNTERS_XGTC_RX,
	XPON_COUNTERS_UPSTREAM_BURSTS_TX,
	XPON_COUNTERS_PLOAMD_RX,
	XPON_COUNTERS_PLOAMU_TX,
	XPON_COUNTERS_XGEM_RX,
	XPON_COUNTERS_XGEM_TX,
	XPON_COUNTERS_DISCOVERY_GATES,
	XPON_COUNTERS_REGISTER_REQUESTS,
	XPON_COUNTERS_REGISTER_MESSAGES,
	XPON_COUNTERS_REGISTER_ACKS,
	XPON_COUNTERS_REGISTER_NACKS,
	XPON_COUNTERS_MPCP_TIMEOUTS,
	XPON_COUNTERS_MAC_ERRORS,
	XPON_COUNTERS_SYNC_LOSSES,
	XPON_COUNTERS_RECOVERIES,
	XPON_COUNTERS_FULL_REINITIALIZATIONS,
};

static DEFINE_MUTEX(zx_xpon_lock);
static struct zx_gpon_rx *zx_xpon_g;
static struct genl_family zx_xpon_genl_family;

static bool zx_xpon_match_ifindex(struct net *net, u32 ifindex)
{
	struct net_device *dev;

	/* Allow ifindex=0 as shorthand for the primary GPON instance */
	if (ifindex == 0)
		return true;

	if (zx_xpon_g && zx_xpon_g->pon_dev &&
	    dev_net(zx_xpon_g->pon_dev) == net &&
	    zx_xpon_g->pon_dev->ifindex == ifindex)
		return true;

	dev = dev_get_by_name(net, "pon0");
	if (dev) {
		bool match = (dev->ifindex == ifindex);

		dev_put(dev);
		return match;
	}
	return false;
}

static u32 zx_xpon_active_ifindex(struct zx_gpon_rx *g, u32 req_ifindex)
{
	if (req_ifindex)
		return req_ifindex;
	return g->pon_dev ? (u32)g->pon_dev->ifindex : 0;
}

static int zx_xpon_get_line(struct sk_buff *skb, struct genl_info *info)
{
	struct zx_gpon_rx *g;
	struct sk_buff *reply;
	void *hdr;
	u32 ifindex;
	int ret;

	if (!info->attrs[ZX_XPON_ATTR_IFINDEX])
		return -EINVAL;
	ifindex = nla_get_u32(info->attrs[ZX_XPON_ATTR_IFINDEX]);

	mutex_lock(&zx_xpon_lock);
	g = zx_xpon_g;
	if (!g || !zx_xpon_match_ifindex(genl_info_net(info), ifindex)) {
		mutex_unlock(&zx_xpon_lock);
		return -ENODEV;
	}

	reply = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!reply) {
		mutex_unlock(&zx_xpon_lock);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(reply, info, &zx_xpon_genl_family, 0,
				ZX_XPON_CMD_GET_LINE);
	if (!hdr) {
		nlmsg_free(reply);
		mutex_unlock(&zx_xpon_lock);
		return -EMSGSIZE;
	}

	ret = nla_put_u32(reply, ZX_XPON_ATTR_IFINDEX,
			  zx_xpon_active_ifindex(g, ifindex)) ?:
	      nla_put_u8(reply, ZX_XPON_ATTR_MODE, ZX_XPON_MODE_GPON);
	if (!ret && g->rx_init_applied)
		ret = nla_put_u8(reply, ZX_XPON_ATTR_ACTIVE_MODE, ZX_XPON_MODE_GPON);
	mutex_unlock(&zx_xpon_lock);

	if (ret) {
		nlmsg_free(reply);
		return ret;
	}
	genlmsg_end(reply, hdr);
	return genlmsg_reply(reply, info);
}

static int zx_xpon_set_line(struct sk_buff *skb, struct genl_info *info)
{
	u32 ifindex;
	u8 mode;

	if (!info->attrs[ZX_XPON_ATTR_IFINDEX] || !info->attrs[ZX_XPON_ATTR_MODE])
		return -EINVAL;
	ifindex = nla_get_u32(info->attrs[ZX_XPON_ATTR_IFINDEX]);
	mode = nla_get_u8(info->attrs[ZX_XPON_ATTR_MODE]);

	mutex_lock(&zx_xpon_lock);
	if (!zx_xpon_g || !zx_xpon_match_ifindex(genl_info_net(info), ifindex)) {
		mutex_unlock(&zx_xpon_lock);
		return -ENODEV;
	}
	mutex_unlock(&zx_xpon_lock);

	/* ZX279128S F673AV9a is GPON-only hardware */
	if (mode != ZX_XPON_MODE_GPON)
		return -EOPNOTSUPP;
	return 0;
}

static int zx_xpon_get_status(struct sk_buff *skb, struct genl_info *info)
{
	struct zx_gpon_rx *g;
	struct sk_buff *reply;
	struct nlattr *grp;
	void *hdr;
	u32 ifindex, st_id, state, onu_id, alarm, opt, laser;
	u32 pll, rxst, gtc, ploam_dn, gem_rx, gem_tx, tx_burst;
	bool los, lof, rx_ready, tx_armed, onu_valid;
	int ret = -EMSGSIZE;

	if (!info->attrs[ZX_XPON_ATTR_IFINDEX])
		return -EINVAL;
	ifindex = nla_get_u32(info->attrs[ZX_XPON_ATTR_IFINDEX]);

	mutex_lock(&zx_xpon_lock);
	g = zx_xpon_g;
	if (!g || !zx_xpon_match_ifindex(genl_info_net(info), ifindex)) {
		mutex_unlock(&zx_xpon_lock);
		return -ENODEV;
	}

	reply = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!reply) {
		mutex_unlock(&zx_xpon_lock);
		return -ENOMEM;
	}
	hdr = genlmsg_put_reply(reply, info, &zx_xpon_genl_family, 0,
				ZX_XPON_CMD_GET_STATUS);
	if (!hdr) {
		nlmsg_free(reply);
		mutex_unlock(&zx_xpon_lock);
		return -EMSGSIZE;
	}

	st_id = readl(g->mac + ZX_GPON_ONU_STATE_ID);
	state = st_id & 0x7;
	onu_id = (st_id >> 16) & 0xff;
	alarm = readl(g->mac + ZX_GPON_RX_ALARM_STATUS) & 0x3f;
	opt = readl(g->glb + ZX_PON_OPT_POWER_CFG);
	laser = readl(g->mac + ZX_GPON_LASER_CTRL);
	pll = readl(g->serdes + ZX_SERDES_PLL_STATUS);
	rxst = readl(g->serdes + ZX_SERDES_RX_STATUS);
	gtc = readl(g->mac + ZX_GPON_DN_GTC_CNT);
	ploam_dn = readl(g->mac + ZX_GPON_PLOAM_DN_CNT) & 0xffff;
	gem_rx = readl(g->mac + ZX_GPON_GEM_VALID_CNT);
	gem_tx = readl(g->mac + ZX_GPON_TX_GEM_FRAMES_CNT);
	tx_burst = readl(g->mac + ZX_GPON_UGTC_TX_BURST_CNT) & 0xffff;

	los = !!(alarm & ZX_GPON_ALARM0_BIT);
	lof = !!(alarm & ZX_GPON_ALARM1_BIT);
	rx_ready = !!(pll & ZX_SERDES_PLL_LOCK_BIT) &&
		   !!(rxst & ZX_SERDES_RX_READY_BIT);
	tx_armed = g->allow_lab_tx &&
		   !(opt & ZX_PON_OPT_POWER_OFF_BIT) &&
		   !(laser & ZX_GPON_LASER_FORCE_CLOSE_BIT);
	onu_valid = (state == ZX_GPON_O4_RANGING || state == ZX_GPON_O5_OPERATION);

	grp = nla_nest_start(reply, ZX_XPON_ATTR_LINE);
	if (!grp)
		goto out_err;
	if (nla_put_string(reply, XPON_LINE_CONFIGURED_MODE, "gpon") ||
	    nla_put_string(reply, XPON_LINE_ACTIVE_MODE,
			   g->rx_init_applied ? "gpon" : "none") ||
	    nla_put_u8(reply, XPON_LINE_MODE_PENDING, 0) ||
	    nla_put_string(reply, XPON_LINE_LIFECYCLE,
			   g->rx_init_applied ? "rx-only-locked" : "idle") ||
	    nla_put_s32(reply, XPON_LINE_LAST_START_ERROR, 0) ||
	    nla_put_u8(reply, XPON_LINE_OPTICAL_SIGNAL, !los) ||
	    nla_put_u8(reply, XPON_LINE_RX_ACTIVE, g->rx_init_applied) ||
	    nla_put_u8(reply, XPON_LINE_PHY_READY, rx_ready) ||
	    nla_put_string(reply, XPON_LINE_XGTC_SYNC,
			   (!los && !lof) ? "sync" : "hunt") ||
	    nla_put_u8(reply, XPON_LINE_PCS_PROFILE_VALID, 0))
		goto out_err;
	nla_nest_end(reply, grp);

	grp = nla_nest_start(reply, ZX_XPON_ATTR_FRONTEND);
	if (!grp)
		goto out_err;
	{
		s32 temp_raw = 0;
		u32 vcc_raw = 0, bias_raw = 0, tx_raw = 0, rx_raw = 0;
		bool cal_loaded = false, tx_dis = true;
		int ddm_ret;

		ddm_ret = gn25l95_read_sff8472(&temp_raw, &vcc_raw, &bias_raw,
					       &tx_raw, &rx_raw,
					       &cal_loaded, &tx_dis);
		if (nla_put_s32(reply, XPON_FRONTEND_ERROR, ddm_ret) ||
		    nla_put_string(reply, XPON_FRONTEND_CALIBRATION,
				   (!ddm_ret && cal_loaded) ? "loaded" : "uncalibrated"))
			goto out_err;
		if (!ddm_ret) {
			if (nla_put_u8(reply, XPON_FRONTEND_TX_GATE_ENABLED,
				       (tx_armed && !tx_dis) ? 1 : 0) ||
			    nla_put_s32(reply, XPON_FRONTEND_TEMPERATURE_8472, temp_raw) ||
			    nla_put_u32(reply, XPON_FRONTEND_VOLTAGE_8472, vcc_raw) ||
			    nla_put_u32(reply, XPON_FRONTEND_TX_BIAS_8472, bias_raw) ||
			    nla_put_u32(reply, XPON_FRONTEND_TX_POWER_8472, tx_raw) ||
			    nla_put_u32(reply, XPON_FRONTEND_RX_POWER_8472, rx_raw))
				goto out_err;
		}
	}
	nla_nest_end(reply, grp);

	grp = nla_nest_start(reply, ZX_XPON_ATTR_REGISTRATION);
	if (!grp)
		goto out_err;
	if (nla_put_string(reply, XPON_REGISTRATION_ONU_STATE,
			   zx_gpon_ponwrt_state_name(state)) ||
	    nla_put_u8(reply, XPON_REGISTRATION_ONU_ID_VALID, onu_valid ? 1 : 0) ||
	    (onu_valid && nla_put_u32(reply, XPON_REGISTRATION_ONU_ID, onu_id)) ||
	    nla_put_string(reply, XPON_REGISTRATION_MPCP_STATE, "not-applicable") ||
	    nla_put_u8(reply, XPON_REGISTRATION_UPSTREAM_TX_ARMED, tx_armed ? 1 : 0) ||
	    nla_put_u8(reply, XPON_REGISTRATION_SERIAL_CONFIGURED,
		       !!readl(g->mac + ZX_GPON_SERIAL_NUM_W0)) ||
	    nla_put_u8(reply, XPON_REGISTRATION_REGISTRATION_ID_CONFIGURED, 0))
		goto out_err;
	nla_nest_end(reply, grp);

	grp = nla_nest_start(reply, ZX_XPON_ATTR_DATAPATH);
	if (!grp)
		goto out_err;
	if (nla_put_u8(reply, XPON_DATAPATH_DATA_PATH_CONFIGURED,
		       g->data_path_configured ? 1 : 0) ||
	    nla_put_u8(reply, XPON_DATAPATH_SERVICE_READY,
		       g->service_ready ? 1 : 0))
		goto out_err;
	nla_nest_end(reply, grp);

	grp = nla_nest_start(reply, ZX_XPON_ATTR_COUNTERS);
	if (!grp)
		goto out_err;
	if (nla_put_u32(reply, XPON_COUNTERS_RX_START_COUNT, g->rx_init_applied ? 1 : 0) ||
	    nla_put_u64_64bit(reply, XPON_COUNTERS_XGTC_RX, gtc, XPON_COUNTERS_UNSPEC) ||
	    nla_put_u64_64bit(reply, XPON_COUNTERS_UPSTREAM_BURSTS_TX, tx_burst, XPON_COUNTERS_UNSPEC) ||
	    nla_put_u64_64bit(reply, XPON_COUNTERS_PLOAMD_RX, ploam_dn, XPON_COUNTERS_UNSPEC) ||
	    nla_put_u64_64bit(reply, XPON_COUNTERS_PLOAMU_TX, 0, XPON_COUNTERS_UNSPEC) ||
	    nla_put_u64_64bit(reply, XPON_COUNTERS_XGEM_RX, gem_rx, XPON_COUNTERS_UNSPEC) ||
	    nla_put_u64_64bit(reply, XPON_COUNTERS_XGEM_TX, gem_tx, XPON_COUNTERS_UNSPEC) ||
	    nla_put_u64_64bit(reply, XPON_COUNTERS_MAC_ERRORS,
			      zx_gpon_serdes_err_cnt(g), XPON_COUNTERS_UNSPEC) ||
	    nla_put_u64_64bit(reply, XPON_COUNTERS_SYNC_LOSSES,
			      g->alarm1_cnt, XPON_COUNTERS_UNSPEC))
		goto out_err;
	nla_nest_end(reply, grp);

	mutex_unlock(&zx_xpon_lock);
	genlmsg_end(reply, hdr);
	return genlmsg_reply(reply, info);

out_err:
	mutex_unlock(&zx_xpon_lock);
	nlmsg_free(reply);
	return ret;
}

static const struct nla_policy zx_xpon_genl_policy[ZX_XPON_ATTR_MAX + 1] = {
	[ZX_XPON_ATTR_IFINDEX] = { .type = NLA_U32 },
	[ZX_XPON_ATTR_MODE] = NLA_POLICY_RANGE(NLA_U8, ZX_XPON_MODE_GPON,
					       ZX_XPON_MODE_EPON_10G_10G),
	[ZX_XPON_ATTR_ACTIVE_MODE] = { .type = NLA_U8 },
};

static const struct genl_small_ops zx_xpon_genl_ops[] = {
	{
		.cmd = ZX_XPON_CMD_GET_LINE,
		.doit = zx_xpon_get_line,
	},
	{
		.cmd = ZX_XPON_CMD_SET_LINE,
		.flags = GENL_ADMIN_PERM,
		.doit = zx_xpon_set_line,
	},
	{
		.cmd = ZX_XPON_CMD_GET_STATUS,
		.doit = zx_xpon_get_status,
	},
};

static struct genl_family zx_xpon_genl_family = {
	.name = ZX_XPON_GENL_NAME,
	.version = ZX_XPON_GENL_VERSION,
	.maxattr = ZX_XPON_ATTR_MAX,
	.policy = zx_xpon_genl_policy,
	.netnsok = true,
	.module = THIS_MODULE,
	.small_ops = zx_xpon_genl_ops,
	.n_small_ops = ARRAY_SIZE(zx_xpon_genl_ops),
};

int zx_gpon_genl_init(struct zx_gpon_rx *g)
{
	int ret;

	mutex_lock(&zx_xpon_lock);
	zx_xpon_g = g;
	mutex_unlock(&zx_xpon_lock);

	ret = genl_register_family(&zx_xpon_genl_family);
	if (ret) {
		mutex_lock(&zx_xpon_lock);
		zx_xpon_g = NULL;
		mutex_unlock(&zx_xpon_lock);
	}
	return ret;
}

void zx_gpon_genl_exit(void)
{
	genl_unregister_family(&zx_xpon_genl_family);
	mutex_lock(&zx_xpon_lock);
	zx_xpon_g = NULL;
	mutex_unlock(&zx_xpon_lock);
}
