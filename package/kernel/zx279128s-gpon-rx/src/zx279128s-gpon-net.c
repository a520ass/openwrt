// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clean-room pon0 / omci0 skeleton netdevs and /sys/class/net/pon0/xpon/ ABI
 * matching pbs05/openwrt-pon-userspace (airoha-pond 0.3.0 / luci-app-pon).
 *
 * Stage 3B/offline mode:
 *   - Carrier stays strictly OFF until Stage 3C reaches O5 on a lab OLT.
 *   - All TX frames on pon0/omci0 are validated and cleanly dropped (no HW TX).
 *   - data_path validates syntax, handles "clear", and returns -EAGAIN for
 *     provisioning rules while no hardware Alloc-ID/O5 session exists.
 */

#include <linux/ctype.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/hex.h>
#include <linux/if_arp.h>
#include <linux/io.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>

#include "zx279128s-gpon-regs.h"

#define ZX_OMCI_BASELINE_NO_MIC_LEN	44
#define ZX_OMCI_BASELINE_MIC_LEN	48
#define ZX_OMCI_HEADER_LEN		10
#define ZX_OMCI_MAX_PDU_LEN		1980
#define ZX_OMCI_DEV_ID_BASELINE		0x0a
#define ZX_OMCI_DEV_ID_EXTENDED		0x0b

struct zx_pon_priv {
	struct zx_gpon_rx *g;
};

struct zx_omci_priv {
	struct zx_gpon_rx *g;
};

static inline struct zx_gpon_rx *kobj_to_gpon(struct kobject *kobj)
{
	struct device *dev = kobj_to_dev(kobj);
	struct net_device *ndev = to_net_dev(dev);
	struct zx_pon_priv *priv = netdev_priv(ndev);

	return priv->g;
}

static size_t trimmed_len(const char *buf, size_t count)
{
	while (count && isspace((unsigned char)buf[count - 1]))
		count--;
	return count;
}

static ssize_t data_path_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = kobj_to_gpon(kobj);

	return sysfs_emit(buf, "configured=%u\n", g->data_path_configured ? 1 : 0);
}

static int validate_datapath_spec(const char *buf, size_t len)
{
	char *copy, *cur, *tok;
	int count = 0;

	copy = kstrndup(buf, len, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	cur = copy;
	while ((tok = strsep(&cur, " \t\r\n")) != NULL) {
		unsigned int alloc_id, gem_id, vlan_id, pbit, mcast = 0;
		char extra;
		int n;

		if (!*tok)
			continue;
		n = sscanf(tok, "%u:%u:%u:%x:%u%c",
			   &alloc_id, &gem_id, &vlan_id, &pbit, &mcast, &extra);
		if (n < 4 || n > 5 || alloc_id > 4095 || gem_id > 4095 ||
		    vlan_id > 4096 || pbit > 0xff || mcast > 1) {
			kfree(copy);
			return -EINVAL;
		}
		count++;
	}
	kfree(copy);
	return count > 0 ? 0 : -EINVAL;
}

static ssize_t data_path_store(struct kobject *kobj, struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	struct zx_gpon_rx *g = kobj_to_gpon(kobj);
	size_t len = trimmed_len(buf, count);
	int ret;

	if (sysfs_streq(buf, "clear")) {
		g->data_path_configured = false;
		g->service_ready = false;
		return count;
	}

	ret = validate_datapath_spec(buf, len);
	if (ret)
		return ret;

	/* Hardware Alloc-ID/GEM programming awaits Stage 3C/3D O5 session */
	if (!g->allow_lab_tx)
		return -EAGAIN;

	return -EAGAIN;
}
static struct kobj_attribute zx_attr_data_path =
	__ATTR(data_path, 0644, data_path_show, data_path_store);

static ssize_t service_ready_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = kobj_to_gpon(kobj);

	return sysfs_emit(buf, "%u\n", g->service_ready ? 1 : 0);
}

static ssize_t service_ready_store(struct kobject *kobj, struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	struct zx_gpon_rx *g = kobj_to_gpon(kobj);
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;
	if (val && !g->data_path_configured)
		return -EAGAIN;

	g->service_ready = val;
	return count;
}
static struct kobj_attribute zx_attr_service_ready =
	__ATTR(service_ready, 0644, service_ready_show, service_ready_store);

static ssize_t omci_msk_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t count)
{
	struct zx_gpon_rx *g = kobj_to_gpon(kobj);
	size_t len = trimmed_len(buf, count);
	u8 key[16];

	/* Upstream ABI accepts exactly 32 hex chars (16-byte MSK); never log key */
	if (len != 32 || hex2bin(key, buf, sizeof(key)))
		return -EINVAL;

	memcpy(g->omci_msk, key, sizeof(key));
	g->omci_msk_set = true;
	memzero_explicit(key, sizeof(key));
	return count;
}
static struct kobj_attribute zx_attr_omci_msk =
	__ATTR(omci_msk, 0200, NULL, omci_msk_store);

static ssize_t active_serial_number_show(struct kobject *kobj,
					 struct kobj_attribute *attr, char *buf)
{
	struct zx_gpon_rx *g = kobj_to_gpon(kobj);
	u32 w0 = readl(g->mac + ZX_GPON_SERIAL_NUM_W0);
	u32 w1 = readl(g->mac + ZX_GPON_SERIAL_NUM_W1);
	u8 sn[8];

	if (!w0 && !w1)
		return sysfs_emit(buf, "none\n");

	put_unaligned_be32(w0, sn);
	put_unaligned_be32(w1, sn + 4);
	return sysfs_emit(buf, "%*phN\n", 8, sn);
}
static struct kobj_attribute zx_attr_active_sn =
	__ATTR(active_serial_number, 0444, active_serial_number_show, NULL);

static struct attribute *zx_pon_xpon_attrs[] = {
	&zx_attr_data_path.attr,
	&zx_attr_service_ready.attr,
	&zx_attr_omci_msk.attr,
	&zx_attr_active_sn.attr,
	NULL,
};

static const struct attribute_group zx_pon_xpon_group = {
	.name = "xpon",
	.attrs = zx_pon_xpon_attrs,
};

static int zx_pon_open(struct net_device *dev)
{
	struct zx_pon_priv *priv = netdev_priv(dev);

	netif_start_queue(dev);
	if (priv->g->service_ready)
		netif_carrier_on(dev);
	else
		netif_carrier_off(dev);
	return 0;
}

static int zx_pon_stop(struct net_device *dev)
{
	netif_tx_disable(dev);
	netif_carrier_off(dev);
	return 0;
}

static netdev_tx_t zx_pon_xmit(struct sk_buff *skb, struct net_device *dev)
{
	/* Stage 3D connects pon0 to zx279128s-eth bp 0 / T-CONT queues */
	dev->stats.tx_dropped++;
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops zx_pon_netdev_ops = {
	.ndo_open = zx_pon_open,
	.ndo_stop = zx_pon_stop,
	.ndo_start_xmit = zx_pon_xmit,
};

static int zx_omci_iflink(const struct net_device *dev)
{
	const struct zx_omci_priv *priv = netdev_priv(dev);

	return READ_ONCE(priv->g->pon_dev->ifindex);
}

static int zx_omci_open(struct net_device *dev)
{
	netif_start_queue(dev);
	netif_carrier_off(dev); /* Carrier turns on only at O5 + OMCC active */
	return 0;
}

static int zx_omci_stop(struct net_device *dev)
{
	netif_tx_disable(dev);
	netif_carrier_off(dev);
	return 0;
}

static int zx_omci_validate_pdu(struct sk_buff *skb)
{
	u16 expected;
	u8 dev_id;

	if (skb->len > ZX_OMCI_MAX_PDU_LEN || !pskb_may_pull(skb, ZX_OMCI_HEADER_LEN))
		return -EMSGSIZE;

	dev_id = skb->data[3];
	if (dev_id == ZX_OMCI_DEV_ID_BASELINE) {
		if (skb->len == ZX_OMCI_BASELINE_MIC_LEN ||
		    skb->len == ZX_OMCI_BASELINE_NO_MIC_LEN)
			return 0;
		return -EMSGSIZE;
	}
	if (dev_id != ZX_OMCI_DEV_ID_EXTENDED)
		return -EPROTONOSUPPORT;

	expected = ZX_OMCI_HEADER_LEN + get_unaligned_be16(skb->data + 8);
	if (expected > ZX_OMCI_MAX_PDU_LEN)
		return -EMSGSIZE;
	if (skb->len == expected || skb->len == expected + 4)
		return 0;
	return -EMSGSIZE;
}

static netdev_tx_t zx_omci_xmit(struct sk_buff *skb, struct net_device *dev)
{
	/* Validate framing even in offline skeleton mode, then drop cleanly */
	zx_omci_validate_pdu(skb);
	dev->stats.tx_dropped++;
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops zx_omci_netdev_ops = {
	.ndo_open = zx_omci_open,
	.ndo_stop = zx_omci_stop,
	.ndo_start_xmit = zx_omci_xmit,
	.ndo_get_iflink = zx_omci_iflink,
};

static void zx_omci_setup(struct net_device *dev)
{
	dev->type = ARPHRD_NONE;
	dev->hard_header_len = 0;
	dev->addr_len = 0;
	dev->mtu = ZX_OMCI_MAX_PDU_LEN;
	dev->min_mtu = ZX_OMCI_HEADER_LEN;
	dev->max_mtu = ZX_OMCI_MAX_PDU_LEN;
	dev->tx_queue_len = 32;
	dev->flags = IFF_POINTOPOINT | IFF_NOARP;
	dev->netdev_ops = &zx_omci_netdev_ops;
	dev->needs_free_netdev = true;
}

int zx_gpon_net_init(struct zx_gpon_rx *g)
{
	struct net_device *pon_dev, *omci_dev;
	struct zx_pon_priv *ppriv;
	struct zx_omci_priv *opriv;
	int ret;

	pon_dev = alloc_etherdev(sizeof(*ppriv));
	if (!pon_dev)
		return -ENOMEM;

	strscpy(pon_dev->name, "pon%d", IFNAMSIZ);
	eth_hw_addr_random(pon_dev);
	pon_dev->netdev_ops = &zx_pon_netdev_ops;
	pon_dev->needs_free_netdev = true;
	SET_NETDEV_DEV(pon_dev, g->dev);
	ppriv = netdev_priv(pon_dev);
	ppriv->g = g;

	rtnl_lock();
	ret = register_netdevice(pon_dev);
	if (ret) {
		rtnl_unlock();
		free_netdev(pon_dev);
		return ret;
	}
	netif_carrier_off(pon_dev);
	g->pon_dev = pon_dev;

	omci_dev = alloc_netdev(sizeof(*opriv), "omci%d", NET_NAME_ENUM, zx_omci_setup);
	if (!omci_dev) {
		ret = -ENOMEM;
		goto err_unreg_pon;
	}
	SET_NETDEV_DEV(omci_dev, g->dev);
	dev_net_set(omci_dev, dev_net(pon_dev));
	opriv = netdev_priv(omci_dev);
	opriv->g = g;
	ret = register_netdevice(omci_dev);
	if (ret) {
		free_netdev(omci_dev);
		goto err_unreg_pon;
	}
	netif_carrier_off(omci_dev);
	g->omci_dev = omci_dev;
	rtnl_unlock();

	ret = sysfs_create_group(&pon_dev->dev.kobj, &zx_pon_xpon_group);
	if (ret) {
		dev_warn(g->dev, "failed to create /sys/class/net/%s/xpon (%d)\n",
			 pon_dev->name, ret);
		zx_gpon_net_exit(g);
		return ret;
	}

	dev_info(g->dev, "registered %s (ifindex=%d) and %s (iflink=%d) skeleton (carrier OFF)\n",
		 pon_dev->name, pon_dev->ifindex, omci_dev->name, pon_dev->ifindex);
	return 0;

err_unreg_pon:
	unregister_netdevice(pon_dev);
	g->pon_dev = NULL;
	rtnl_unlock();
	return ret;
}

void zx_gpon_net_exit(struct zx_gpon_rx *g)
{
	if (g->pon_dev)
		sysfs_remove_group(&g->pon_dev->dev.kobj, &zx_pon_xpon_group);

	rtnl_lock();
	if (g->omci_dev) {
		unregister_netdevice(g->omci_dev);
		g->omci_dev = NULL;
	}
	if (g->pon_dev) {
		unregister_netdevice(g->pon_dev);
		g->pon_dev = NULL;
	}
	rtnl_unlock();
}
