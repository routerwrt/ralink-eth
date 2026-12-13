// SPDX-License-Identifier: GPL-2.0
/*
 * RT305x ESW VLAN-unaware bridge offload.
 *
 * The private per-port VLANs are permanent directed TX destinations.
 * Each hardware bridge uses another ESW VLAN slot as its ingress domain.
 * User VLAN and switchdev FDB/MDB synchronization are deliberately separate.
 */
#include <linux/device.h>
#include <linux/if_bridge.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <net/switchdev.h>

#include "ralink_fe.h"
#include "ralink_esw.h"

struct ralink_esw_bridge_port {
	struct net_device *bridge;
	u8 slot;
	u8 stp_state;
	bool learning;
	bool offloaded;
};

struct ralink_esw_switchdev {
	struct ralink_fe_priv *fe;
	struct notifier_block netdevice_nb;
	struct notifier_block blocking_nb;
	struct ralink_esw_bridge_port ports[RALINK_ESW_CPU_PORT];
	bool table_failed;
};

/*
 * The ESW ATU stores a VLAN slot index, not the VID. Invalidate entries
 * before reusing a slot or changing its member ports. Learning is disabled
 * for the domain while this runs. Use the hardware's returned hash address
 * and restart the search after each deletion.
 */
static int ralink_esw_atu_flush_slot(struct ralink_esw *esw, u8 slot)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(500);
	u32 ats0, ats1, ats2, cmd, val;
	unsigned int removed = 0, scanned;
	int err;

	for (;;) {
		err = readl_poll_timeout(esw->base + RALINK_ESW_WMAD0, val,
					 val & RALINK_ESW_WMAD0_AT_CFG_IDLE,
					 1, RALINK_ESW_ATU_TIMEOUT_US);
		if (err)
			return err;

		cmd = RALINK_ESW_ATS_BEGIN_SEARCH_ADDR;

		for (scanned = 0; scanned <= RALINK_ESW_ATU_HASH_MASK + 1;
		     scanned++) {
			if (time_after(jiffies, deadline))
				return -ETIMEDOUT;

			/* Consume any stale read-clear search status. */
			readl_relaxed(esw->base + RALINK_ESW_ATS0);
			writel_relaxed(cmd, esw->base + RALINK_ESW_ATS);
			err = readl_poll_timeout(esw->base + RALINK_ESW_ATS0,
					 ats0,
					 ats0 & (RALINK_ESW_ATS0_SEARCH_RDY |
						 RALINK_ESW_ATS0_AT_TABLE_END),
					 1, RALINK_ESW_ATU_TIMEOUT_US);
			if (err)
				return err;

			if ((ats0 & RALINK_ESW_ATS0_SEARCH_RDY) &&
			    (ats0 & RALINK_ESW_ATS0_R_AGE_FIELD) &&
			    FIELD_GET(RALINK_ESW_ATS0_R_VID, ats0) == slot)
				break;

			if (ats0 & RALINK_ESW_ATS0_AT_TABLE_END)
				return 0;

			cmd = RALINK_ESW_ATS_SEARCH_NEXT_ADDR;
		}

		if (scanned > RALINK_ESW_ATU_HASH_MASK + 1 ||
		    removed++ > RALINK_ESW_ATU_HASH_MASK)
			return -EIO;

		ats1 = readl_relaxed(esw->base + RALINK_ESW_ATS1);
		ats2 = readl_relaxed(esw->base + RALINK_ESW_ATS2);

		err = readl_poll_timeout(esw->base + RALINK_ESW_WMAD0, val,
					 val & RALINK_ESW_WMAD0_AT_CFG_IDLE,
					 1, RALINK_ESW_ATU_TIMEOUT_US);
		if (err)
			return err;

		/* A zero age field invalidates the selected entry. */
		val = FIELD_PREP(RALINK_ESW_WMAD0_HASH_ADD_CFG,
				 FIELD_GET(RALINK_ESW_ATS0_HASH_ADD_LU, ats0)) |
		      FIELD_PREP(RALINK_ESW_WMAD0_W_INDEX, slot) |
		      RALINK_ESW_WMAD0_W_MAC_CMD;
		if (ats0 & RALINK_ESW_ATS0_R_MC_INGRESS)
			val |= RALINK_ESW_WMAD0_W_MC_INGRESS;

		writel_relaxed(ats1 & 0xffff, esw->base + RALINK_ESW_WMAD1);
		writel_relaxed(ats2, esw->base + RALINK_ESW_WMAD2);
		writel(val, esw->base + RALINK_ESW_WMAD0);

		err = readl_poll_timeout(esw->base + RALINK_ESW_WMAD0, val,
					 val & RALINK_ESW_WMAD0_W_MAC_DONE,
					 1, RALINK_ESW_ATU_TIMEOUT_US);
		if (err)
			return err;

		readl_relaxed(esw->base + RALINK_ESW_WMAD0);
	}
}

static void ralink_esw_port_learning(struct ralink_esw *esw, int id,
				    bool enable)
{
	u32 mask = RALINK_ESW_POC1_DIS_LRNING_BIT(id);

	ralink_esw_rmw(esw, RALINK_ESW_POC1, mask, enable ? 0 : mask);
}

static void ralink_esw_port_isolate(struct ralink_esw *esw, int id)
{
	ralink_esw_port_learning(esw, id, false);
	ralink_esw_port_pvid_set(esw, id, RALINK_ESW_PORT_VID(id));
	WRITE_ONCE(esw->bridge_vid[id], 0);
}

/* Only the bridge slots are ever changed; direct CPU TX slots stay valid. */
static void ralink_esw_bridge_fail(struct ralink_esw_switchdev *swdev,
				   int err)
{
	struct ralink_esw *esw = swdev->fe->esw;
	int i;

	if (swdev->table_failed)
		return;
	swdev->table_failed = true;

	for (i = RALINK_ESW_BRIDGE_SLOT_FIRST;
	     i < RALINK_ESW_BRIDGE_SLOT_END; i++)
		ralink_esw_vlan_write(esw, i, 0, 0);

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++)
		if (esw->user_port_mask & BIT(i))
			ralink_esw_port_isolate(esw, i);

	dev_err(esw->dev, "ESW ATU error %d; hardware bridge disabled\n", err);
}

static int ralink_esw_bridge_slot(struct ralink_esw_switchdev *swdev,
				  struct net_device *bridge)
{
	unsigned long used = 0;
	int i, slot;

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++) {
		struct ralink_esw_bridge_port *p = &swdev->ports[i];

		if (!p->bridge)
			continue;
		if (p->bridge == bridge)
			return p->slot;
		used |= BIT(p->slot);
	}

	for (slot = RALINK_ESW_BRIDGE_SLOT_FIRST;
	     slot < RALINK_ESW_BRIDGE_SLOT_END; slot++)
		if (!(used & BIT(slot)))
			return slot;

	return -ENOSPC;
}

/*
 * Only forwarding ports share the internal VID. Other STP states keep
 * their private VID, so Linux can still receive BPDUs and enforce STP.
 * Block forwarding during membership changes, then re-enable learning.
 */
static int ralink_esw_bridge_update(struct ralink_esw_switchdev *swdev,
				    u8 slot)
{
	struct ralink_esw *esw = swdev->fe->esw;
	u16 vid = RALINK_ESW_BRIDGE_VID(slot);
	u8 members = 0;
	int i, err;

	ASSERT_RTNL();

	if (swdev->table_failed)
		return -EIO;

	ralink_esw_vlan_write(esw, slot, vid, 0);

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++) {
		struct ralink_esw_bridge_port *p = &swdev->ports[i];

		if (!p->bridge || p->slot != slot)
			continue;

		ralink_esw_port_isolate(esw, i);
		if (p->offloaded && p->stp_state == BR_STATE_FORWARDING)
			members |= BIT(i);
	}

	err = ralink_esw_atu_flush_slot(esw, slot);
	if (err) {
		ralink_esw_bridge_fail(swdev, err);
		return err;
	}

	if (!members) {
		ralink_esw_vlan_write(esw, slot, 0, 0);
		return 0;
	}

	ralink_esw_vlan_write(esw, slot, vid, members | BIT(esw->cpu_port));

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++) {
		if (!(members & BIT(i)))
			continue;

		WRITE_ONCE(esw->bridge_vid[i], vid);
		ralink_esw_port_pvid_set(esw, i, vid);
		ralink_esw_port_learning(esw, i, swdev->ports[i].learning);
	}

	return 0;
}

static int ralink_esw_bridge_join(struct ralink_esw_switchdev *swdev,
				  struct ralink_port *port,
				  struct net_device *bridge,
				  struct netlink_ext_ack *extack)
{
	struct ralink_esw_bridge_port *p = &swdev->ports[port->id];
	int slot, err;

	if (p->bridge)
		return 0;

	/* VLAN-aware bridges continue to work in software. */
	if (br_vlan_enabled(bridge) || swdev->table_failed)
		goto software;

	slot = ralink_esw_bridge_slot(swdev, bridge);
	if (slot < 0)
		goto software;

	switchdev_deferred_process();

	p->bridge = bridge;
	p->slot = slot;
	p->stp_state = br_port_get_stp_state(port->ndev);
	p->learning = br_port_flag_is_set(port->ndev, BR_LEARNING);

	/* No FDB/VLAN/MDB replay for this initial bridge implementation. */
	err = switchdev_bridge_port_offload(port->ndev, port->ndev, port,
					    NULL, NULL, false, extack);
	if (err) {
		memset(p, 0, sizeof(*p));
		return err;
	}

	p->offloaded = true;
	err = ralink_esw_bridge_update(swdev, slot);
	if (err) {
		p->offloaded = false;
		switchdev_bridge_port_unoffload(port->ndev, port, NULL, NULL);
		memset(p, 0, sizeof(*p));
		/* ATU failure leaves all ESW ports isolated for software. */
	}

software:
	ralink_fe_port_set_tx_profile(port, RA_TX_BRIDGED);
	ralink_fe_port_set_queues(port, true);

	return 0;
}

static void ralink_esw_bridge_leave(struct ralink_esw_switchdev *swdev,
				    struct ralink_port *port)
{
	struct ralink_esw_bridge_port *p = &swdev->ports[port->id];

	if (p->offloaded) {
		/* Remove from the hardware domain before unoffloading. */
		p->offloaded = false;
		if (!swdev->table_failed)
			ralink_esw_bridge_update(swdev, p->slot);

		switchdev_bridge_port_unoffload(port->ndev, port, NULL, NULL);
		memset(p, 0, sizeof(*p));
	}

	ralink_fe_port_set_tx_profile(port, RA_TX_STANDALONE);
	ralink_fe_port_set_queues(port, false);
}

static int ralink_esw_netdevice_event(struct notifier_block *nb,
				      unsigned long event, void *ptr)
{
	struct ralink_esw_switchdev *swdev =
		container_of(nb, struct ralink_esw_switchdev, netdevice_nb);
	struct netdev_notifier_changeupper_info *info = ptr;
	struct net_device *ndev;
	struct ralink_port *port;
	int err = 0;

	if (event != NETDEV_CHANGEUPPER && event != NETDEV_PRECHANGEUPPER)
		return NOTIFY_DONE;

	ndev = netdev_notifier_info_to_dev(ptr);
	port = ralink_fe_find_port(swdev->fe, ndev);
	if (!port || !(swdev->fe->esw->user_port_mask & BIT(port->id)) ||
	    !netif_is_bridge_master(info->upper_dev))
		return NOTIFY_DONE;

	if (event == NETDEV_CHANGEUPPER && info->linking)
		err = ralink_esw_bridge_join(swdev, port, info->upper_dev,
					     netdev_notifier_info_to_extack(ptr));
	else if (event == NETDEV_PRECHANGEUPPER && !info->linking)
		ralink_esw_bridge_leave(swdev, port);

	return notifier_from_errno(err);
}

static int ralink_esw_switchdev_event(struct notifier_block *nb,
				    unsigned long event, void *ptr)
{
	struct ralink_esw_switchdev *swdev =
		container_of(nb, struct ralink_esw_switchdev, blocking_nb);
	struct switchdev_notifier_port_attr_info *info = ptr;
	struct ralink_esw_bridge_port *p;
	struct ralink_port *port;
	const struct switchdev_attr *attr;
	int i;

	if (event != SWITCHDEV_PORT_ATTR_SET || swdev->table_failed)
		return NOTIFY_DONE;

	attr = info->attr;

	/* Do not let an active hardware bridge become VLAN-aware. */
	if (attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING) {
		for (i = 0; i < RALINK_ESW_CPU_PORT; i++) {
			p = &swdev->ports[i];
			if (!p->offloaded || p->bridge != attr->orig_dev)
				continue;

			info->handled = true;
			if (attr->u.vlan_filtering) {
				NL_SET_ERR_MSG_MOD(info->info.extack,
						   "ESW VLAN filtering not supported; detach ports first");
				return notifier_from_errno(-EOPNOTSUPP);
			}
			return NOTIFY_OK;
		}
		return NOTIFY_DONE;
	}

	port = ralink_fe_find_port(swdev->fe, switchdev_notifier_info_to_dev(ptr));
	if (!port || port->id >= RALINK_ESW_CPU_PORT)
		return NOTIFY_DONE;

	p = &swdev->ports[port->id];
	if (!p->offloaded)
		return NOTIFY_DONE;

	switch (attr->id) {
	case SWITCHDEV_ATTR_ID_PORT_STP_STATE:
		if (p->stp_state != attr->u.stp_state) {
			p->stp_state = attr->u.stp_state;
			ralink_esw_bridge_update(swdev, p->slot);
		}
		break;
	case SWITCHDEV_ATTR_ID_PORT_PRE_BRIDGE_FLAGS:
		if (attr->u.brport_flags.mask & ~BR_LEARNING) {
			NL_SET_ERR_MSG_MOD(info->info.extack,
					   "Only ESW bridge learning flag is supported");
			return notifier_from_errno(-EOPNOTSUPP);
		}
		break;
	case SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS:
		if (attr->u.brport_flags.mask & BR_LEARNING) {
			bool learning = attr->u.brport_flags.val & BR_LEARNING;

			if (p->learning != learning) {
				p->learning = learning;
				ralink_esw_bridge_update(swdev, p->slot);
			}
		}
		break;
	default:
		return NOTIFY_DONE;
	}

	info->handled = true;
	return NOTIFY_OK;
}

static void ralink_esw_switchdev_exit(void *data)
{
	struct ralink_esw_switchdev *swdev = data;

	unregister_netdevice_notifier(&swdev->netdevice_nb);
	unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
	swdev->fe->esw->swdev = NULL;
}

int ralink_esw_switchdev_init(struct ralink_fe_priv *priv)
{
	struct ralink_esw_switchdev *swdev;
	int err;

	if (priv->esw->passthrough)
		return 0;

	swdev = devm_kzalloc(priv->dev, sizeof(*swdev), GFP_KERNEL);
	if (!swdev)
		return -ENOMEM;

	swdev->fe = priv;
	swdev->netdevice_nb.notifier_call = ralink_esw_netdevice_event;
	swdev->blocking_nb.notifier_call = ralink_esw_switchdev_event;

	err = register_switchdev_blocking_notifier(&swdev->blocking_nb);
	if (err)
		return err;

	err = register_netdevice_notifier(&swdev->netdevice_nb);
	if (err) {
		unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
		return err;
	}

	priv->esw->swdev = swdev;
	err = devm_add_action_or_reset(priv->dev, ralink_esw_switchdev_exit,
				       swdev);
	if (err)
		return err;

	dev_info(priv->dev, "ESW switchdev bridge offload registered\n");
	return 0;
}
