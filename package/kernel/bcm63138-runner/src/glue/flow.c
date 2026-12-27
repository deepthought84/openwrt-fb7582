// SPDX-License-Identifier: GPL-2.0
/*
 * Hardware forwarding of the bridged PPPoE session (DSL VLAN <-> SF2 LAN port) with the runner's flow cache.
 *
 * The firmware looks every frame up in the connection tables; a hit is rewritten and queued without the CPU, a miss
 * goes to the CPU as before. In L2 mode a flow is SA, DA, VLAN tags, ethertype, TOS and ingress port, so a PPPoE
 * session needs one flow per direction and TOS value. The result is a command list that replaces the L2 header; its
 * format and the egress fields were compared with entries of FRITZ!OS (tools/fccapture, re/NOTES.md).
 *
 * Learning: PPPoE session frames that reach the CPU are offered to a work item. It asks the bridge where both
 * addresses live and installs a flow only for a forwarding, untagged DSL VLAN <-> DSA port pair. Every second each
 * flow is checked against the bridge again; any link or bridge change removes all flows (they are learned again from
 * the next frame). Off by default: echo 1 > /sys/module/bcm63138_runner/parameters/fc_enable
 */
#include "rdp_compat.h"
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/if_bridge.h>
#include <linux/rtnetlink.h>
#include <linux/workqueue.h>
#include <net/dsa.h>
#include "rdd.h"
#include "rdd_l2_ucast.h"
#include "flow.h"

#define FC_MAX		64
#define FC_HDR		20	/* pad ffff, DA, SA, 4 byte tag, ethertype */

struct fc_key {
	u8 sa[ETH_ALEN], da[ETH_ALEN];
	u32 vtag0;		/* tag of the received frame, 0: none */
	u8 us, tos, bp;		/* direction, inner TOS, ingress bridge port of the runner */
};

struct fc_flow {
	struct fc_key k;
	bool used;
	u8 port;		/* SF2 port of the LAN side */
	u32 idx;		/* context entry */
	unsigned long misses;	/* frames of this flow seen by the CPU after installing it */
};

bool fc_on;
int fc_count;
static int fc_mtu = 1500;
module_param(fc_mtu, int, 0644);
static int fc_ds_rc = 2;	/* as FRITZ!OS for EMAC1 */
module_param(fc_ds_rc, int, 0644);
static int fc_tos = -1;		/* -1: TOS of the inner IP header is part of the key, else this value */
module_param(fc_tos, int, 0644);
static uint fc_vfill = 0xffffffff;	/* key value of an absent VLAN tag */
module_param(fc_vfill, uint, 0644);

static struct net_device *fc_dsl, *fc_eth;
static u32 fc_wan_flow;
static struct fc_flow fc_tab[FC_MAX];
static DEFINE_MUTEX(fc_lock);	/* fc_tab; taken inside RTNL */
static struct fc_key fc_cand;
static unsigned long fc_cand_busy, fc_next;
static unsigned int fc_added, fc_removed, fc_refused, fc_errors;
static const char *fc_why = "-";

static void fc_learn(struct work_struct *work);
static void fc_check(struct work_struct *work);
static DECLARE_WORK(fc_learn_work, fc_learn);
static DECLARE_DELAYED_WORK(fc_check_work, fc_check);

/* RX path, frame as received from the runner (Broadcom tag included on the LAN side) */
void __fc_rx(const u8 *p, unsigned int len, unsigned int bp, bool us)
{
	unsigned int o = us ? 16 : 12;
	struct fc_key *k = &fc_cand;
	u32 vtag = 0;
	u16 ppp;
	u8 tos;

	if (len < 60 || time_before(jiffies, READ_ONCE(fc_next)))
		return;
	if (get_unaligned_be16(p + o) == ETH_P_8021Q) {
		vtag = get_unaligned_be32(p + o);
		o += 4;
	}
	if (get_unaligned_be16(p + o) != ETH_P_PPP_SES)
		return;
	ppp = get_unaligned_be16(p + o + 8);
	if (ppp == 0x0021)
		tos = p[o + 11];
	else if (ppp == 0x0057)
		tos = p[o + 10] << 4 | p[o + 11] >> 4;
	else
		return;		/* LCP and friends: not worth a flow */
	if (test_and_set_bit_lock(0, &fc_cand_busy))
		return;
	ether_addr_copy(k->da, p);
	ether_addr_copy(k->sa, p + 6);
	k->vtag0 = vtag;
	k->us = us;
	k->tos = fc_tos >= 0 ? fc_tos : tos;
	k->bp = bp;
	WRITE_ONCE(fc_next, jiffies + 1 + HZ / 100);
	schedule_work(&fc_learn_work);
}

static bool fc_port_ok(struct net_device *dev, u16 pvid)
{
	struct bridge_vlan_info vi;

	if (!netif_running(dev) || !netif_carrier_ok(dev) || br_port_get_stp_state(dev) != BR_STATE_FORWARDING)
		return false;
	if (!pvid)
		return true;
	return !br_vlan_get_info(dev, pvid, &vi) && (vi.flags & BRIDGE_VLAN_INFO_UNTAGGED) &&
	       (vi.flags & BRIDGE_VLAN_INFO_PVID);
}

/* RTNL. SF2 port and DSL VLAN tag of a flow, negative if the bridge would not forward it like that */
static int fc_resolve(const struct fc_key *k, u32 *dsl_tag)
{
	struct net_device *vdev = NULL, *br, *lan, *up;
	const u8 *dsl_mac = k->us ? k->da : k->sa, *lan_mac = k->us ? k->sa : k->da;
	struct list_head *iter;
	struct dsa_port *dp;
	u16 pvid = 0;

	fc_why = "address";
	if (!is_valid_ether_addr(k->sa) || !is_valid_ether_addr(k->da))
		return -EINVAL;
	/* the DSL side is a VLAN device of ptm0 in a bridge; more than one is told apart by the FDB */
	rcu_read_lock();
	netdev_for_each_upper_dev_rcu(fc_dsl, up, iter) {
		if (!is_vlan_dev(up) || !netif_is_bridge_port(up) || vlan_dev_vlan_proto(up) != htons(ETH_P_8021Q))
			continue;
		if (!k->us && (k->vtag0 & VLAN_VID_MASK) != vlan_dev_vlan_id(up))
			continue;
		vdev = up;
		break;
	}
	rcu_read_unlock();
	fc_why = "no bridged DSL VLAN";
	if (!vdev)
		return -ENODEV;
	br = netdev_master_upper_dev_get(vdev);
	if (!br || !netif_is_bridge_master(br))
		return -ENODEV;
	fc_why = "DSL port VLAN";
	if (br_vlan_enabled(br) && (br_vlan_get_pvid(vdev, &pvid) || !pvid))
		return -EINVAL;
	fc_why = "DSL address not in FDB";
	if (br_fdb_find_port(br, dsl_mac, pvid) != vdev)
		return -ENOENT;
	fc_why = "LAN address not in FDB";
	lan = br_fdb_find_port(br, lan_mac, pvid);
	if (!lan || lan == vdev)
		return -ENOENT;
	fc_why = "not a switch port";
	dp = dsa_port_from_netdev(lan);
	if (IS_ERR(dp) || dsa_port_to_conduit(dp) != fc_eth || dp->index > 7)
		return -EINVAL;
	fc_why = "tag of the LAN frame";
	if (k->us && k->vtag0 && (k->vtag0 & VLAN_VID_MASK) != pvid)
		return -EINVAL;
	fc_why = "port state";
	if (!netif_carrier_ok(fc_dsl) || !fc_port_ok(vdev, pvid) || !fc_port_ok(lan, pvid))
		return -ENETDOWN;
	fc_why = "-";
	*dsl_tag = ETH_P_8021Q << 16 | vlan_dev_vlan_id(vdev);
	return dp->index;
}

static bool fc_same(const struct fc_key *a, const struct fc_key *b)
{
	return ether_addr_equal(a->sa, b->sa) && ether_addr_equal(a->da, b->da) && a->vtag0 == b->vtag0 &&
	       a->us == b->us && a->tos == b->tos && a->bp == b->bp;
}

static u32 fc_add(struct fc_flow *f, u32 dsl_tag)
{
	BL_LILAC_RDD_ADD_CONNECTION_DTE c;
	RDD_FC_UCAST_FLOW_CONTEXT_ENTRY_DTS *e = &c.context_entry.fc_ucast_flow_context_entry;
	RDD_FC_UCAST_FLOW_CONTEXT_ETH_XTM_ENTRY_DTS *x = &c.context_entry.fc_ucast_flow_context_eth_xtm_entry;
	const struct fc_key *k = &f->k;
	rdpa_l2_flow_key_t key;
	unsigned int pull;
	u8 *l;
	u32 rc;

	memset(&c, 0, sizeof(c));
	memset(&key, 0, sizeof(key));
	memcpy(&key.src_mac, k->sa, ETH_ALEN);
	memcpy(&key.dst_mac, k->da, ETH_ALEN);
	key.vtag0 = k->vtag0 ?: fc_vfill;
	key.vtag1 = fc_vfill;
	key.vtag_num = !!k->vtag0;
	key.eth_type = ETH_P_PPP_SES;
	key.tos = k->tos;
	key.dir = k->us ? rdpa_dir_us : rdpa_dir_ds;
	key.lookup_port = k->bp;
	c.l2_lookup_entry = &key;

	e->is_l2_accel = 1;
	e->mtu = fc_mtu;
	e->tos = k->tos;
	e->service_queue_id = 0x1f;	/* none */
	if (k->us) {
		e->egress_phy = rdd_egress_phy_xtm;
		x->egress_port = fc_wan_flow;
	} else {
		e->egress_phy = rdd_egress_phy_eth_lan;
		x->egress_port = BL_LILAC_RDD_EMAC_ID_1;
		x->rate_controller = fc_ds_rc;
	}

	/* received L2 header (Broadcom tag included) minus the new one: DA, SA, 4 byte tag, ethertype */
	pull = (k->us ? 4 : 0) + (k->vtag0 ? 4 : 0) - 4;
	l = e->command_list;
	memset(l, 0xff, sizeof(e->command_list));
	/* opcode 5: pull and replace; length in 2 bytes, new header in 4 bytes, replace flag */
	put_unaligned_be32(5 << 27 | (pull / 2) << 21 | (FC_HDR / 4) << 16 | 0x100, l);
	memcpy(l + 6, k->da, ETH_ALEN);
	memcpy(l + 12, k->sa, ETH_ALEN);
	put_unaligned_be32(k->us ? dsl_tag : 1 << 29 | 1 << f->port, l + 18);
	put_unaligned_be16(ETH_P_PPP_SES, l + 22);
	put_unaligned_be32(0, l + 24);	/* end */
	e->command_list_length_64 = DIV_ROUND_UP(28, 8);

	rc = rdd_l2_connection_entry_add(&c, key.dir);
	f->idx = c.xo_entry_index;
	return rc;
}

static void fc_del(struct fc_flow *f)
{
	u32 rc = rdd_l2_connection_entry_delete(f->idx);

	if (rc) {
		fc_errors++;
		pr_warn_ratelimited("rdp: flow %u: delete rc %u\n", f->idx, rc);
	}
	f->used = false;
	fc_count--;
	fc_removed++;
}

static void fc_flush(void)
{
	int i;

	mutex_lock(&fc_lock);
	for (i = 0; i < FC_MAX; i++)
		if (fc_tab[i].used)
			fc_del(&fc_tab[i]);
	mutex_unlock(&fc_lock);
}

static void fc_learn(struct work_struct *work)
{
	struct fc_flow *f, *slot = NULL;
	struct fc_key k = fc_cand;
	u32 dsl_tag, rc;
	int i, port;

	clear_bit_unlock(0, &fc_cand_busy);
	rtnl_lock();
	mutex_lock(&fc_lock);
	if (!fc_on)
		goto out;
	if (!k.us && !k.vtag0)
		goto out;
	for (i = 0; i < FC_MAX; i++) {
		f = &fc_tab[i];
		if (f->used && fc_same(&f->k, &k)) {
			f->misses++;	/* a few are normal: received before the flow was active */
			goto out;
		}
		if (!f->used && !slot)
			slot = f;
	}
	port = fc_resolve(&k, &dsl_tag);
	if (port < 0 || !slot) {
		fc_refused++;
		goto out;
	}
	memset(slot, 0, sizeof(*slot));
	slot->k = k;
	slot->port = port;
	rc = fc_add(slot, dsl_tag);
	if (rc) {
		fc_errors++;
		pr_warn_ratelimited("rdp: flow add rc %u\n", rc);
		goto out;
	}
	slot->used = true;
	fc_count++;
	fc_added++;
out:
	mutex_unlock(&fc_lock);
	rtnl_unlock();
}

static void fc_check(struct work_struct *work)
{
	u32 dsl_tag;
	int i;

	rtnl_lock();
	mutex_lock(&fc_lock);
	for (i = 0; i < FC_MAX; i++)
		if (fc_tab[i].used && fc_resolve(&fc_tab[i].k, &dsl_tag) != fc_tab[i].port)
			fc_del(&fc_tab[i]);
	if (fc_on)
		schedule_delayed_work(&fc_check_work, HZ);
	mutex_unlock(&fc_lock);
	rtnl_unlock();
}

static int fc_netdev_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	switch (event) {
	case NETDEV_CHANGE:
	case NETDEV_GOING_DOWN:
	case NETDEV_DOWN:
	case NETDEV_CHANGEADDR:
	case NETDEV_CHANGEUPPER:
	case NETDEV_UNREGISTER:
		if (fc_count)
			fc_flush();
	}
	return NOTIFY_DONE;
}

static struct notifier_block fc_nb = { .notifier_call = fc_netdev_event };

static int fc_enable_set(const char *val, const struct kernel_param *kp)
{
	bool on;
	int rc = kstrtobool(val, &on);

	if (rc)
		return rc;
	if (!fc_dsl)
		return -ENODEV;
	mutex_lock(&fc_lock);
	if (on == fc_on) {
		mutex_unlock(&fc_lock);
		return 0;
	}
	if (on) {
		WRITE_ONCE(fc_next, jiffies);	/* 0 would lie in the future for the first 5 minutes after boot */
		rdd_fc_accel_mode_write(1);	/* look up by L2 key */
	}
	WRITE_ONCE(fc_on, on);
	mutex_unlock(&fc_lock);
	if (on) {
		schedule_delayed_work(&fc_check_work, HZ);
	} else {
		cancel_work_sync(&fc_learn_work);
		clear_bit(0, &fc_cand_busy);
		cancel_delayed_work_sync(&fc_check_work);
		fc_flush();
		rdd_fc_accel_mode_write(0);
	}
	pr_info("rdp: hardware forwarding %s\n", on ? "on" : "off");
	return 0;
}

static const struct kernel_param_ops fc_enable_ops = { .set = fc_enable_set, .get = param_get_bool };
module_param_cb(fc_enable, &fc_enable_ops, &fc_on, 0644);

static int fc_flows_get(char *buf, const struct kernel_param *kp)
{
	int i, n;

	mutex_lock(&fc_lock);
	n = scnprintf(buf, PAGE_SIZE, "on %d flows %d added %u removed %u refused %u (%s) errors %u\n", fc_on,
		      fc_count, fc_added, fc_removed, fc_refused, fc_why, fc_errors);
	for (i = 0; i < FC_MAX; i++) {
		struct fc_flow *f = &fc_tab[i];
		const u8 __iomem *c;

		if (!f->used)
			continue;
		c = (void __iomem *)(ContextTableBase + f->idx * LILAC_RDD_CONTEXT_ENTRY_SIZE);
		n += scnprintf(buf + n, PAGE_SIZE - n, "%s %pM > %pM tag %08x tos %02x bp %u port %u: %u frames %u bytes, %lu to CPU\n",
			       f->k.us ? "up  " : "down", f->k.sa, f->k.da, f->k.vtag0, f->k.tos, f->k.bp, f->port,
			       ioread32be(c), ioread32be(c + 4), f->misses);
	}
	mutex_unlock(&fc_lock);
	return n;
}

static const struct kernel_param_ops fc_flows_ops = { .get = fc_flows_get };
module_param_cb(fc_flows, &fc_flows_ops, NULL, 0444);

/* what the firmware sees: last L2 key and looked up entry, port maps, table addresses */
static int fc_debug_get(char *buf, const struct kernel_param *kp)
{
	static const struct { const char *n; u32 a, l; } t[] = {
		{ "ds key", 0x10000 + DS_FC_L2_UCAST_TUPLE_BUFFER_ADDRESS, 32 },
		{ "us key", 0x50000 + US_FC_L2_UCAST_TUPLE_BUFFER_ADDRESS, 32 },
		{ "ds entry", 0x10000 + DS_FC_L2_UCAST_CONNECTION_BUFFER_ADDRESS, 16 },
		{ "us entry", 0x50000 + US_FC_L2_UCAST_CONNECTION_BUFFER_ADDRESS, 16 },
		{ "ds mode", 0x10000 + DS_FC_ACCEL_MODE_ADDRESS, 1 },
		{ "us mode", 0x50000 + US_FC_ACCEL_MODE_ADDRESS, 1 },
		{ "switch>bridge port", 0x50000 + BROADCOM_SWITCH_PORT_TO_BRIDGE_PORT_MAPPING_TABLE_ADDRESS, 8 },
		{ "ds lookup port", 0x10000 + DS_BRIDGE_PORT_TO_LOOKUP_PORT_MAPPING_TABLE_ADDRESS, 16 },
		{ "us lookup port", 0x50000 + US_BRIDGE_PORT_TO_LOOKUP_PORT_MAPPING_TABLE_ADDRESS, 16 },
		{ "ds tables", 0x10000 + DS_CONNECTION_TABLE_CONFIG_ADDRESS, 4 },
		{ "us tables", 0x50000 + US_CONNECTION_TABLE_CONFIG_ADDRESS, 4 },
		{ "ds context", 0x10000 + DS_CONTEXT_TABLE_CONFIG_ADDRESS, 4 },
		{ "us context", 0x50000 + US_CONTEXT_TABLE_CONFIG_ADDRESS, 4 },
	};
	u8 b[32];
	int i, j, n = 0;

	if (!fc_dsl)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(t); i++) {
		for (j = 0; j < t[i].l; j++)
			b[j] = ioread8(bcm63138_rdp_base + t[i].a + j);
		n += scnprintf(buf + n, PAGE_SIZE - n, "%-18s %*phN\n", t[i].n, (int)t[i].l, b);
	}
	return n;
}

static const struct kernel_param_ops fc_debug_ops = { .get = fc_debug_get };
module_param_cb(fc_debug, &fc_debug_ops, NULL, 0444);

int fc_init(struct net_device *eth, struct net_device *dsl, u32 wan_flow)
{
	if (!eth || !dsl)
		return -ENODEV;
	fc_eth = eth;
	fc_wan_flow = wan_flow;
	fc_dsl = dsl;
	return register_netdevice_notifier(&fc_nb);
}
