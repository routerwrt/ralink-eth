// SPDX-License-Identifier: GPL-2.0
/*
 * Ralink/MediaTek GSW switchdev offload.
 */

#include <linux/device.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/slab.h>
#include <net/switchdev.h>

#include "ralink_fe.h"
#include "ralink_gsw.h"

struct ralink_gsw_switchdev {
	struct ralink_fe_priv *fe;
	struct notifier_block netdevice_nb;
	struct notifier_block switchdev_nb;
	struct notifier_block blocking_nb;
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

static int ralink_gsw_netdevice_event(struct notifier_block *nb,
				      unsigned long event, void *ptr)
{
	struct ralink_gsw_switchdev *swdev;
	struct netdev_notifier_changeupper_info *info;
	struct net_device *ndev;

	if (event != NETDEV_CHANGEUPPER)
		return NOTIFY_DONE;

	swdev = container_of(nb, struct ralink_gsw_switchdev, netdevice_nb);
	ndev = netdev_notifier_info_to_dev(ptr);
	if (!ralink_gsw_port_dev_check(swdev->fe, ndev))
		return NOTIFY_DONE;

	info = ptr;
	if (!netif_is_bridge_master(info->upper_dev))
		return NOTIFY_DONE;

	netdev_dbg(ndev, "GSW bridge %s %s\n",
		   info->linking ? "join" : "leave", info->upper_dev->name);

	return NOTIFY_DONE;
}

static int ralink_gsw_switchdev_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	/* FDB and atomic attribute offload will be added here. */
	return NOTIFY_DONE;
}

static int ralink_gsw_switchdev_blocking_event(struct notifier_block *nb,
					      unsigned long event, void *ptr)
{
	/* Sleeping attribute and object offload will be added here. */
	return NOTIFY_DONE;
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
