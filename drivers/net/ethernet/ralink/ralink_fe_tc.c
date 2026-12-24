// SPDX-License-Identifier: GPL-2.0-only
/* Ralink FE TC frontend. */
#include <linux/errno.h>
#include <linux/bitfield.h>
#include <linux/slab.h>
#include <linux/rtnetlink.h>
#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/pkt_cls.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>

#include "ralink_fe.h"
#include "ralink_ppe.h"
#include "ralink_fe_tc.h"

static LIST_HEAD(ralink_fe_block_cb_list);

static bool ralink_fe_rate_supported(struct ralink_port *port)
{
	const struct ralink_frontend_ops *ops =
		port->fe->soc->frontend_ops;

	return ops->rate_supported && ops->rate_supported(port);
}

static int ralink_fe_set_rate(struct ralink_port *port, bool ingress,
			      u64 rate, u32 burst)
{
	const struct ralink_frontend_ops *ops =
		port->fe->soc->frontend_ops;

	if (!ops->set_rate)
		return -EOPNOTSUPP;

	return ops->set_rate(port, ingress, rate, burst);
}

static int ralink_fe_matchall(struct ralink_port *port,
			      struct tc_cls_matchall_offload *cls)
{
	const struct flow_action_entry *act;
	int err;

	if (!ralink_fe_rate_supported(port))
		return -EOPNOTSUPP;

	if (cls->command == TC_CLSMATCHALL_DESTROY) {
		if (!port->police_active || port->police_cookie != cls->cookie)
			return -ENOENT;
		err = ralink_fe_set_rate(port, true, 0, 0);
		if (!err)
			port->police_active = false;
		return err;
	}
	if (cls->command != TC_CLSMATCHALL_REPLACE ||
	    cls->common.chain_index || cls->common.protocol != htons(ETH_P_ALL) ||
	    !tc_can_offload(port->ndev) || cls->rule->action.num_entries != 1)
		return -EOPNOTSUPP;
	if (port->police_active && port->police_cookie != cls->cookie)
		return -EBUSY;
	act = &cls->rule->action.entries[0];
	if (act->id != FLOW_ACTION_POLICE || !act->police.rate_bytes_ps ||
	    act->police.peakrate_bytes_ps || act->police.avrate ||
	    act->police.overhead || act->police.rate_pkt_ps || act->police.burst_pkt ||
	    act->police.exceed.act_id != FLOW_ACTION_DROP ||
	    act->police.notexceed.act_id != FLOW_ACTION_PIPE)
		return -EOPNOTSUPP;
	err = ralink_fe_set_rate(port, true, act->police.rate_bytes_ps,
				 act->police.burst);
	if (!err) {
		port->police_cookie = cls->cookie;
		port->police_active = true;
	}
	return err;
}

static int ralink_fe_tbf(struct ralink_port *port,
			 struct tc_tbf_qopt_offload *tbf)
{
	int err;

	if (!ralink_fe_rate_supported(port) || tbf->parent != TC_H_ROOT)
		return -EOPNOTSUPP;

	if (tbf->command == TC_TBF_DESTROY) {
		if (!port->tbf_active || port->tbf_handle != tbf->handle)
			return -ENOENT;
		err = ralink_fe_set_rate(port, false, 0, 0);
		if (!err)
			port->tbf_active = false;
		return err;
	}

	if (tbf->command != TC_TBF_REPLACE || !tc_can_offload(port->ndev) ||
	    !tbf->replace_params.rate.rate_bytes_ps ||
	    tbf->replace_params.rate.overhead || tbf->replace_params.rate.mpu ||
	    tbf->replace_params.rate.linklayer == TC_LINKLAYER_ATM)
		return -EOPNOTSUPP;

	if (port->tbf_active && port->tbf_handle != tbf->handle)
		return -EBUSY;

	err = ralink_fe_set_rate(port, false,
				 tbf->replace_params.rate.rate_bytes_ps, 0);
	if (!err) {
		port->tbf_handle = tbf->handle;
		port->tbf_active = true;
	}
	return err;
}

static int ralink_fe_tc_block_dispatch(enum tc_setup_type type,
				      void *type_data,
				      void *cb_priv, bool nft)
{
	struct ralink_port *port = cb_priv;
	const struct ralink_acl_ops *acl =
		port->fe->soc->acl_ops;

	switch (type) {
	case TC_SETUP_CLSMATCHALL:
		return ralink_fe_matchall(port, type_data);

	case TC_SETUP_CLSFLOWER:
		if (acl && acl->flower)
			return acl->flower(port, type_data, nft);
		break;

	default:
		break;
	}

	return -EOPNOTSUPP;
}

static int ralink_fe_tc_block_cb(enum tc_setup_type type, void *data, void *priv)
{
	return ralink_fe_tc_block_dispatch(type, data, priv, false);
}

static int ralink_fe_nft_block_cb(enum tc_setup_type type, void *data, void *priv)
{
	return ralink_fe_tc_block_dispatch(type, data, priv, true);
}

static bool ralink_fe_acl_supported(struct ralink_port *port)
{
	const struct ralink_acl_ops *acl =
		port->fe->soc->acl_ops;

	return acl && acl->supported && acl->supported(port);
}

static int ralink_fe_tc_setup_block(struct net_device *dev,
				    struct flow_block_offload *f)
{
	struct ralink_port *port = netdev_priv(dev);
	struct flow_block_cb *block_cb;
	flow_setup_cb_t *cb = f->sch ? ralink_fe_tc_block_cb : ralink_fe_nft_block_cb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	if (f->command == FLOW_BLOCK_BIND &&
	    !ralink_fe_rate_supported(port) &&
	    !ralink_fe_acl_supported(port))
		return -EOPNOTSUPP;

	f->driver_block_list = &ralink_fe_block_cb_list;

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}

		block_cb = flow_block_cb_alloc(cb, dev, port, NULL);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);

		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list,
			      &ralink_fe_block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (!block_cb)
			return -ENOENT;

		if (!flow_block_cb_decref(block_cb)) {
			flow_block_cb_remove(block_cb, f);
			list_del(&block_cb->driver_list);
		}

		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int ralink_fe_setup_tc(struct net_device *dev,
		  enum tc_setup_type type, void *type_data)
{
	struct ralink_fe_priv *priv = ralink_fe_netdev_priv(dev);

	switch (type) {
	case TC_SETUP_QDISC_TBF:
		return ralink_fe_tbf(netdev_priv(dev), type_data);
	case TC_SETUP_BLOCK:
		return ralink_fe_tc_setup_block(dev, type_data);
	case TC_SETUP_FT:
		return ralink_ppe_setup_tc(priv->ppe, type_data);
	default:
		return -EOPNOTSUPP;
	}
}
