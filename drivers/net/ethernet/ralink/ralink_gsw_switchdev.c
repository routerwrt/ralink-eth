// SPDX-License-Identifier: GPL-2.0
/*
 * Ralink/MediaTek GSW switchdev offload.
 */

#include <linux/device.h>
#include <linux/if_bridge.h>
#include <linux/rtnetlink.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/slab.h>
#include <net/switchdev.h>

#include "ralink_fe.h"
#include "ralink_gsw.h"

struct ralink_gsw_bridge_port {
	struct net_device *bridge;
	u8 stp_state;
};

struct ralink_gsw_switchdev {
	struct ralink_fe_priv *fe;
	struct notifier_block netdevice_nb;
	struct notifier_block switchdev_nb;
	struct notifier_block blocking_nb;
	struct ralink_gsw_bridge_port ports[RALINK_GSW_NUM_PORTS];
};

static bool ralink_gsw_port_dev_check(struct ralink_fe_priv *fe,
				      const struct net_device *ndev)
{
	unsigned int id;

	if (ndev->dev.parent != fe->dev)
		return false;

	/* Compare private pointers without dereferencing foreign netdevs. */
	for (id = 0; id < ARRAY_SIZE(fe->ports); id++) {
		if (!(fe->gsw->user_port_mask & BIT(id)))
			continue;

		if (READ_ONCE(fe->ports[id]) == netdev_priv(ndev))
			return true;
	}

	return false;
}

static void ralink_gsw_port_set_matrix(struct ralink_gsw *gsw, int port,
				       u8 matrix)
{
	ralink_gsw_rmw(gsw, RALINK_GSW_PCR(port),
		       RALINK_PCR_PORT_MATRIX,
		       FIELD_PREP(RALINK_PCR_PORT_MATRIX, matrix));
}

static void ralink_gsw_update_port_matrices(struct ralink_gsw_switchdev *swdev)
{
	struct ralink_fe_priv *fe = swdev->fe;
	struct ralink_gsw *gsw = fe->gsw;
	unsigned int i, j;
	u8 matrix;

	ASSERT_RTNL();

	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		struct ralink_gsw_bridge_port *p = &swdev->ports[i];

		if (!(gsw->user_port_mask & BIT(i)))
			continue;

		matrix = BIT(gsw->cpu_port);

		if (p->bridge && p->stp_state == BR_STATE_FORWARDING) {
			for (j = 0; j < RALINK_GSW_NUM_PORTS; j++) {
				struct ralink_gsw_bridge_port *other;

				other = &swdev->ports[j];

				if (i == j || !(gsw->user_port_mask & BIT(j)))
					continue;

				if (other->bridge == p->bridge &&
				    other->stp_state == BR_STATE_FORWARDING)
					matrix |= BIT(j);
			}
		}

		ralink_gsw_port_set_matrix(gsw, i, matrix);
		dev_dbg(gsw->dev, "GSW P%u matrix %#x\n", i, matrix);

		if (fe->ports[i])
			WRITE_ONCE(fe->ports[i]->offload_fwd_mark,
				   !!(matrix & ~BIT(gsw->cpu_port)));
	}

	/* Keep the CPU matrix valid for standalone and directed TX. */
	ralink_gsw_port_set_matrix(gsw, gsw->cpu_port, gsw->user_port_mask);
}

static void ralink_gsw_port_set_learning(struct ralink_gsw *gsw,
					 int port, bool enable)
{
	u32 psc;

	ralink_gsw_rmw(gsw, RALINK_GSW_PSC(port),
		       RALINK_PSC_SA_DIS,
		       enable ? 0 : RALINK_PSC_SA_DIS);

	psc = ralink_gsw_r32(gsw, RALINK_GSW_PSC(port));

	dev_dbg(gsw->dev, "GSW P%d learning %s, PSC=%#010x\n",
		 port, enable ? "on" : "off", psc);
}

static void ralink_gsw_port_stp_state_set(struct ralink_gsw *gsw,
					  int port, u8 state)
{
	u8 gsw_state;
	u32 val = 0;
	int fid;

	switch (state) {
	case BR_STATE_DISABLED:
		gsw_state = RALINK_GSW_STP_DISABLED;
		break;
	case BR_STATE_BLOCKING:
	case BR_STATE_LISTENING:
		gsw_state = RALINK_GSW_STP_BLOCKING;
		break;
	case BR_STATE_LEARNING:
		gsw_state = RALINK_GSW_STP_LEARNING;
		break;
	case BR_STATE_FORWARDING:
		gsw_state = RALINK_GSW_STP_FORWARDING;
		break;
	default:
		return;
	}

	for (fid = 0; fid < 8; fid++)
		val |= gsw_state << (fid * 2);

	ralink_gsw_rmw(gsw, RALINK_GSW_SSC(port), GENMASK(15, 0), val);
}

static int ralink_gsw_bridge_join(struct ralink_gsw_switchdev *swdev,
				  struct ralink_port *port,
				  struct net_device *bridge,
				  struct netlink_ext_ack *extack)
{
	struct ralink_gsw_bridge_port *p = &swdev->ports[port->id];
	struct ralink_gsw *gsw = swdev->fe->gsw;
	int err;

	/* VLAN-aware bridges remain entirely software-forwarded for now. */
	if (br_vlan_enabled(bridge))
		return 0;

	if (p->bridge)
		return 0;

	/* Consume any initial STP events queued before CHANGEUPPER. */
	switchdev_deferred_process();

	err = switchdev_bridge_port_offload(port->ndev, port->ndev, port,
					    &swdev->switchdev_nb,
					    &swdev->blocking_nb, false, extack);
	if (err)
		return err;

	p->bridge = bridge;
	p->stp_state = br_port_get_stp_state(port->ndev);

	ralink_gsw_port_set_learning(gsw, port->id,
				     br_port_flag_is_set(port->ndev, BR_LEARNING));

	ralink_gsw_port_stp_state_set(gsw, port->id, p->stp_state);
	ralink_gsw_update_port_matrices(swdev);

	netdev_dbg(port->ndev, "GSW bridge join %s\n", bridge->name);

	return 0;
}

static void ralink_gsw_bridge_leave(struct ralink_gsw_switchdev *swdev,
				    struct ralink_port *port)
{
	struct ralink_gsw_bridge_port *p = &swdev->ports[port->id];
	struct ralink_gsw *gsw = swdev->fe->gsw;

	if (!p->bridge)
		return;

	netdev_dbg(port->ndev, "GSW bridge leave %s\n", p->bridge->name);

	/* Stop autonomous forwarding before removing the hardware domain. */
	ralink_gsw_port_set_learning(gsw, port->id, false);
	p->bridge = NULL;
	ralink_gsw_update_port_matrices(swdev);

	switchdev_bridge_port_unoffload(port->ndev, port,
					&swdev->switchdev_nb,
					&swdev->blocking_nb);

	/* Restore the standalone port, including direct CPU traffic. */
	p->stp_state = BR_STATE_FORWARDING;
	ralink_gsw_port_stp_state_set(gsw, port->id, p->stp_state);
}

static int ralink_gsw_netdevice_event(struct notifier_block *nb,
				      unsigned long event, void *ptr)
{
	struct ralink_gsw_switchdev *swdev;
	struct netdev_notifier_changeupper_info *info;
	struct net_device *ndev;
	struct ralink_port *port;
	int err = 0;

	if (event != NETDEV_CHANGEUPPER && event != NETDEV_PRECHANGEUPPER)
		return NOTIFY_DONE;

	swdev = container_of(nb, struct ralink_gsw_switchdev, netdevice_nb);
	ndev = netdev_notifier_info_to_dev(ptr);
	if (!ralink_gsw_port_dev_check(swdev->fe, ndev))
		return NOTIFY_DONE;

	info = ptr;
	if (!netif_is_bridge_master(info->upper_dev))
		return NOTIFY_DONE;

	port = netdev_priv(ndev);
	if (event == NETDEV_CHANGEUPPER && info->linking)
		err = ralink_gsw_bridge_join(swdev, port, info->upper_dev,
					     netdev_notifier_info_to_extack(ptr));
	else if (event == NETDEV_PRECHANGEUPPER && !info->linking)
		ralink_gsw_bridge_leave(swdev, port);

	return notifier_from_errno(err);
}

static int ralink_gsw_switchdev_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	/* FDB offload is a separate step. */
	return NOTIFY_DONE;
}

static int ralink_gsw_switchdev_blocking_event(struct notifier_block *nb,
					      unsigned long event, void *ptr)
{
	struct ralink_gsw_switchdev *swdev;
	struct switchdev_notifier_port_attr_info *info = ptr;
	struct net_device *ndev;
	struct ralink_gsw_bridge_port *p;
	struct ralink_port *port;
	unsigned int i;

	if (event != SWITCHDEV_PORT_ATTR_SET)
		return NOTIFY_DONE;

	swdev = container_of(nb, struct ralink_gsw_switchdev, blocking_nb);
	ndev = switchdev_notifier_info_to_dev(ptr);

	/* Do not allow VLAN filtering to bypass software on an offloaded bridge. */
	if (info->attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING &&
	    info->attr->u.vlan_filtering) {
		for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
			if (swdev->ports[i].bridge != info->attr->orig_dev)
				continue;

			info->handled = true;
			return notifier_from_errno(-EBUSY);
		}
	}

	if (!ralink_gsw_port_dev_check(swdev->fe, ndev))
		return NOTIFY_DONE;

	port = netdev_priv(ndev);
	p = &swdev->ports[port->id];
	if (!p->bridge)
		return NOTIFY_DONE;

	switch (info->attr->id) {
	case SWITCHDEV_ATTR_ID_PORT_STP_STATE:
		p->stp_state = info->attr->u.stp_state;

		ralink_gsw_port_stp_state_set(swdev->fe->gsw,
					      port->id, p->stp_state);
		ralink_gsw_update_port_matrices(swdev);

		netdev_dbg(ndev, "GSW STP state %u\n", p->stp_state);
		break;
	case SWITCHDEV_ATTR_ID_PORT_PRE_BRIDGE_FLAGS:
		if (info->attr->u.brport_flags.mask & ~BR_LEARNING)
			return notifier_from_errno(-EINVAL);
		break;
	case SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS:
		if (info->attr->u.brport_flags.mask & BR_LEARNING)
			ralink_gsw_port_set_learning(swdev->fe->gsw,
					port->id,
					info->attr->u.brport_flags.val &
					BR_LEARNING);
		break;
	default:
		return NOTIFY_DONE;
	}

	info->handled = true;

	return NOTIFY_OK;
}

static void ralink_gsw_switchdev_exit(void *data)
{
	struct ralink_gsw_switchdev *swdev = data;

	unregister_netdevice_notifier(&swdev->netdevice_nb);
	unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
	unregister_switchdev_notifier(&swdev->switchdev_nb);
}

int ralink_gsw_switchdev_init(struct ralink_fe_priv *priv)
{
	struct ralink_gsw_switchdev *swdev;
	int err;

	if (!priv->gsw->user_port_mask)
		return 0;

	swdev = devm_kzalloc(priv->dev, sizeof(*swdev), GFP_KERNEL);
	if (!swdev)
		return -ENOMEM;

	swdev->fe = priv;
	swdev->netdevice_nb.notifier_call = ralink_gsw_netdevice_event;
	swdev->switchdev_nb.notifier_call = ralink_gsw_switchdev_event;
	swdev->blocking_nb.notifier_call = ralink_gsw_switchdev_blocking_event;

	err = register_switchdev_notifier(&swdev->switchdev_nb);
	if (err)
		return err;

	err = register_switchdev_blocking_notifier(&swdev->blocking_nb);
	if (err)
		goto err_switchdev;

	err = register_netdevice_notifier(&swdev->netdevice_nb);
	if (err)
		goto err_blocking;

	err = devm_add_action_or_reset(priv->dev, ralink_gsw_switchdev_exit,
				       swdev);
	if (err)
		return err;

	dev_info(priv->dev, "GSW switchdev notifiers registered\n");

	return 0;

err_blocking:
	unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
err_switchdev:
	unregister_switchdev_notifier(&swdev->switchdev_nb);

	return err;
}
