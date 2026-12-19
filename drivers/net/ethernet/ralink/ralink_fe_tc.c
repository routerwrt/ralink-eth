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
#include "ralink_esw.h"
#include "ralink_gsw.h"
#include "ralink_fe_tc.h"
#include "ralink_acl_v2.h"

#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V1)
#include "ralink_acl_v1.h"

struct ralink_fe_flower {
	u8 ingress_port;
	u16 vid;
	bool match_vid;
	struct ralink_acl_v1_rule cond[RALINK_ACL_V1_MAX_CONDITIONS];
	unsigned int n;
	enum ralink_acl_v1_action action;
	u8 up;
};

static struct ralink_acl_v1_rule *ralink_fe_flower_add(struct ralink_fe_flower *f,
					   enum ralink_acl_v1_type type, u8 dir)
{
	struct ralink_acl_v1_rule *r;

	if (f->n == ARRAY_SIZE(f->cond))
		return NULL;
	r = &f->cond[f->n++];
	memset(r, 0, sizeof(*r));
	r->type = type;
	r->dir = dir;
	r->equal = true;
	r->ingress_port = f->ingress_port;

	return r;
}

static bool ralink_fe_prefix(const u8 *mask, unsigned int len, u8 *prefix)
{
	unsigned int i;
	bool zero = false;
	u8 bit;

	*prefix = 0;

	for (i = 0; i < len; i++) {
		for (bit = 0x80; bit; bit >>= 1) {
			if (!(mask[i] & bit)) {
				zero = true;
				continue;
			}

			if (zero)
				return false;

			(*prefix)++;
		}
	}

	return true;
}

static int ralink_fe_flower_parse(struct flow_rule *rule,
				  struct ralink_fe_flower *f)
{
	struct flow_match_basic basic;
	struct flow_match_eth_addrs eth;
	struct flow_match_ipv4_addrs ip4;
	struct flow_match_ports ports;
	struct flow_match_ip ip;
	struct flow_match_control control;
	struct ralink_acl_v1_rule *r;
	const struct flow_action_entry *act;
	const u64 supported_keys =
		BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) |
		BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) |
		BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS) |
		BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) |
		BIT_ULL(FLOW_DISSECTOR_KEY_IP) |
		BIT_ULL(FLOW_DISSECTOR_KEY_PORTS);
	u8 prefix, proto = 0;

	/* Reject unknown keys before translating any supported match. */
	if (rule->match.dissector->used_keys & ~supported_keys)
		return -EOPNOTSUPP;

	/* An IP-protocol flower rule must not match a non-IP Ethernet frame. */
	r = ralink_fe_flower_add(f, RALINK_ACL_V1_L2, RALINK_ACL_V1_L2_OTHER);
	if (!r)
		return -ENOSPC;
	r->key.l2_other.match_ethertype = true;
	r->key.l2_other.ethertype_or_ppp_proto = ETH_P_IP;
	r->key.l2_other.match_vid = f->match_vid;
	r->key.l2_other.vid = f->vid;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		flow_rule_match_control(rule, &control);

		if (control.mask->flags || control.mask->thoff)
			return -EOPNOTSUPP;

		if (control.mask->addr_type &&
		    (control.mask->addr_type != 0xffff ||
		     control.key->addr_type != FLOW_DISSECTOR_KEY_IPV4_ADDRS))
			return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
		flow_rule_match_basic(rule, &basic);

		if (basic.mask->n_proto &&
		    (basic.mask->n_proto != htons(0xffff) ||
		     basic.key->n_proto != htons(ETH_P_IP)))
			return -EOPNOTSUPP;
		if (basic.mask->ip_proto) {
			if (basic.mask->ip_proto != 0xff)
				return -EOPNOTSUPP;
			proto = basic.key->ip_proto;
			r = ralink_fe_flower_add(f, RALINK_ACL_V1_L4,
						 RALINK_ACL_V1_L4_ANY);
			if (!r)
				return -ENOSPC;
			r->key.l4.proto = RALINK_ACL_V1_L4_IP_PROTO;
			r->key.l4.ip_proto = proto;
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		flow_rule_match_eth_addrs(rule, &eth);

		if (!is_zero_ether_addr(eth.mask->src)) {
			if (!is_broadcast_ether_addr(eth.mask->src))
				return -EOPNOTSUPP;
			r = ralink_fe_flower_add(f, RALINK_ACL_V1_L2,
						 RALINK_ACL_V1_L2_SMAC);
			if (!r)
				return -ENOSPC;
			ether_addr_copy(r->key.mac, eth.key->src);
		}
		if (!is_zero_ether_addr(eth.mask->dst)) {
			if (!is_broadcast_ether_addr(eth.mask->dst))
				return -EOPNOTSUPP;
			r = ralink_fe_flower_add(f, RALINK_ACL_V1_L2,
						 RALINK_ACL_V1_L2_DMAC);
			if (!r)
				return -ENOSPC;
			ether_addr_copy(r->key.mac, eth.key->dst);
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		flow_rule_match_ipv4_addrs(rule, &ip4);

		if (!ralink_fe_prefix((const u8 *)&ip4.mask->src, 4, &prefix))
			return -EOPNOTSUPP;
		if (prefix) {
			r = ralink_fe_flower_add(f, RALINK_ACL_V1_L3,
						 RALINK_ACL_V1_L3_SIP);
			if (!r)
				return -ENOSPC;
			r->key.l3_ip.addr = ntohl(ip4.key->src);
			r->key.l3_ip.prefix_len = prefix;
			r->key.l3_ip.ipv4 = true;
		}
		if (!ralink_fe_prefix((const u8 *)&ip4.mask->dst, 4, &prefix))
			return -EOPNOTSUPP;
		if (prefix) {
			r = ralink_fe_flower_add(f, RALINK_ACL_V1_L3,
						 RALINK_ACL_V1_L3_DIP);
			if (!r)
				return -ENOSPC;
			r->key.l3_ip.addr = ntohl(ip4.key->dst);
			r->key.l3_ip.prefix_len = prefix;
			r->key.l3_ip.ipv4 = true;
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IP)) {
		flow_rule_match_ip(rule, &ip);

		if (ip.mask->ttl ||
		    (ip.mask->tos && ip.mask->tos != 0xff &&
		     ip.mask->tos != 0xfc))
			return -EOPNOTSUPP;

		if (ip.mask->tos) {
			r = ralink_fe_flower_add(f, RALINK_ACL_V1_L3,
						 RALINK_ACL_V1_L3_QOS);
			if (!r)
				return -ENOSPC;
			r->key.l3_qos.tos_start = ip.key->tos & ip.mask->tos;
			r->key.l3_qos.tos_end = r->key.l3_qos.tos_start |
						(u8)~ip.mask->tos;
			r->key.l3_qos.ipv4 = true;
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		flow_rule_match_ports(rule, &ports);

		if (proto != IPPROTO_TCP && proto != IPPROTO_UDP)
			return -EOPNOTSUPP;
		if (ports.mask->src && ports.mask->src != htons(0xffff))
			return -EOPNOTSUPP;
		if (ports.mask->dst && ports.mask->dst != htons(0xffff))
			return -EOPNOTSUPP;
		if (ports.mask->src) {
			r = ralink_fe_flower_add(f, RALINK_ACL_V1_L4,
						 RALINK_ACL_V1_L4_SPORT);
			if (!r)
				return -ENOSPC;
			r->key.l4.start = ntohs(ports.key->src);
			r->key.l4.end = r->key.l4.start;
			r->key.l4.proto = proto == IPPROTO_TCP ?
				RALINK_ACL_V1_L4_TCP : RALINK_ACL_V1_L4_UDP;
		}
		if (ports.mask->dst) {
			r = ralink_fe_flower_add(f, RALINK_ACL_V1_L4,
						 RALINK_ACL_V1_L4_DPORT);
			if (!r)
				return -ENOSPC;
			r->key.l4.start = ntohs(ports.key->dst);
			r->key.l4.end = r->key.l4.start;
			r->key.l4.proto = proto == IPPROTO_TCP ?
				RALINK_ACL_V1_L4_TCP : RALINK_ACL_V1_L4_UDP;
		}
	}

	if (rule->action.num_entries != 1)
		return -EOPNOTSUPP;

	act = &rule->action.entries[0];
	switch (act->id) {
	case FLOW_ACTION_DROP:
		f->action = RALINK_ACL_V1_ACTION_DROP;
		break;
	case FLOW_ACTION_PRIORITY:
		if (act->priority > 7)
			return -EOPNOTSUPP;
		f->action = RALINK_ACL_V1_ACTION_PRIORITY;
		f->up = act->priority;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

/* PN selects the FE ingress; ESW steering uses the outer VID. */
static int ralink_fe_acl_domain(struct ralink_port *port,
				struct ralink_fe_flower *f)
{
	struct ralink_esw *esw = port->fe->esw;

	f->ingress_port = esw ? 1 : port->sp;
	if (!f->ingress_port || f->ingress_port >= RALINK_ACL_PN_DONT_CARE)
		return -EOPNOTSUPP;

	if (!esw || esw->passthrough)
		return 0;

	if (port->id >= RALINK_ESW_CPU_PORT ||
	    !(esw->user_port_mask & BIT(port->id)) ||
	    netif_is_bridge_port(port->ndev))
		return -EOPNOTSUPP;

	f->match_vid = true;
	f->vid = RALINK_ESW_PORT_VID(port->id);
	return 0;
}

static int ralink_fe_flower_owner(struct ralink_fe_priv *priv,
				  struct net_device *owner,
				  struct ralink_port *port, bool nft,
				  struct flow_cls_offload *cls)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	struct ralink_fe_flower f = {};
	struct flow_rule *rule;
	int err;

	if (!acl)
		return -EOPNOTSUPP;

	if (cls->command == FLOW_CLS_DESTROY) {
		mutex_lock(&acl->lock);
		err = ralink_acl_v1_delete(priv, owner, cls->cookie);
		mutex_unlock(&acl->lock);
		return err;
	}

	if (cls->command != FLOW_CLS_REPLACE ||
	    cls->common.protocol != htons(ETH_P_IP) ||
	    cls->common.chain_index ||
	    (port && !tc_can_offload(owner)))
		return -EOPNOTSUPP;

	if (port)
		err = ralink_fe_acl_domain(port, &f);
#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	else {
		err = ralink_esw_acl_bridge_vid(priv, owner, &f.vid);
		f.ingress_port = 1;
		f.match_vid = true;
	}
#else
	else
		err = -EOPNOTSUPP;
#endif
	if (err)
		return err;

	rule = flow_cls_offload_flow_rule(cls);
	err = ralink_fe_flower_parse(rule, &f);
	if (err)
		return err;

	mutex_lock(&acl->lock);
	err = ralink_acl_v1_replace(priv, owner, cls->cookie,
				cls->common.prio, nft, f.cond, f.n, f.action, f.up);
	if (err == -ENOENT)
		err = ralink_acl_v1_insert(priv, owner, cls->cookie,
				       cls->common.prio, nft, f.cond, f.n,
				       f.action, f.up);
	mutex_unlock(&acl->lock);

	return err;
}

#endif  /* CONFIG_RALINK_FE_ACL_V1 */

static LIST_HEAD(ralink_fe_block_cb_list);

static bool ralink_fe_rate_supported(struct ralink_port *port, bool ingress)
{
	if (port->fe->esw)
		return port->id <= 4 &&
		       (!ingress || port->fe->soc->esw_rate_limit);

	return ralink_gsw_rate_supported(port->fe->gsw, port->id);
}

static int ralink_fe_set_rate(struct ralink_port *port, bool ingress,
			      u64 rate, u32 burst)
{
	if (port->fe->esw)
		return ralink_esw_set_rate(port, ingress, rate, burst);
	if (port->fe->gsw)
		return ralink_gsw_set_rate(port, ingress, rate, burst);
	return -EOPNOTSUPP;
}

static int ralink_fe_matchall(struct ralink_port *port,
			      struct tc_cls_matchall_offload *cls)
{
	const struct flow_action_entry *act;
	int err;

	if (!ralink_fe_rate_supported(port, true))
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

	if (!ralink_fe_rate_supported(port, false) || tbf->parent != TC_H_ROOT)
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

static int ralink_fe_tc_block_dispatch(enum tc_setup_type type, void *type_data,
				 void *cb_priv, bool nft)
{
	if (type == TC_SETUP_CLSMATCHALL)
		return ralink_fe_matchall(cb_priv, type_data);
	if (type == TC_SETUP_CLSFLOWER) {
		struct ralink_port *port = cb_priv;

		if (ralink_acl_v2_supported(port->fe->gsw, port->id))
			return ralink_acl_v2_flower(port, type_data);
#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V1)
		return ralink_fe_flower_owner(port->fe, port->ndev, port, nft, type_data);
#endif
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

static bool ralink_fe_acl_v1_supported(struct ralink_port *port)
{
#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V1)
	struct ralink_fe_flower fdom = {};

	return port->fe->acl_v1 &&
	       !ralink_fe_acl_domain(port, &fdom);
#else
	return false;
#endif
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
	    !ralink_fe_rate_supported(port, true) &&
	    !ralink_acl_v2_supported(port->fe->gsw, port->id) &&
	    !ralink_fe_acl_v1_supported(port))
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

#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V1) && IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
struct ralink_fe_indr {
	struct ralink_fe_priv *priv;
	struct net_device *dev;
	bool nft;
};

static LIST_HEAD(ralink_fe_indr_block_list);

static int ralink_fe_indr_flower(enum tc_setup_type type,
				void *type_data, void *cb_priv)
{
	struct ralink_fe_indr *ctx = cb_priv;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	return ralink_fe_flower_owner(ctx->priv, ctx->dev, NULL,
					ctx->nft, type_data);
}

static void ralink_fe_indr_release(void *cb_priv)
{
	struct ralink_fe_indr *ctx = cb_priv;

	dev_put(ctx->dev);
	kfree(ctx);
}

static int ralink_fe_indr_cb(struct net_device *dev, struct Qdisc *sch,
			void *cb_priv, enum tc_setup_type type,
			void *type_data, void *data,
			void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct ralink_fe_priv *priv = cb_priv;
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *block_cb;
	struct ralink_fe_indr *ctx;
	u16 vid;

	if (!dev || !netif_is_bridge_master(dev) || type != TC_SETUP_BLOCK ||
	    !f || f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &ralink_fe_indr_block_list;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (f->block_shared || ralink_esw_acl_bridge_vid(priv, dev, &vid))
			return -EOPNOTSUPP;
		if (flow_block_cb_is_busy(ralink_fe_indr_flower, data,
					  &ralink_fe_indr_block_list))
			return -EBUSY;
		ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
		if (!ctx)
			return -ENOMEM;
		ctx->priv = priv;
		ctx->dev = dev;
		ctx->nft = !sch;
		dev_hold(dev);
		block_cb = flow_indr_block_cb_alloc(ralink_fe_indr_flower, data,
				ctx, ralink_fe_indr_release, f, dev, sch, data,
				priv, cleanup);
		if (IS_ERR(block_cb)) {
			ralink_fe_indr_release(ctx);
			return PTR_ERR(block_cb);
		}
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &ralink_fe_indr_block_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, ralink_fe_indr_flower, data);
		if (!block_cb)
			return -ENOENT;
		ctx = flow_block_cb_priv(block_cb);
		if (ctx->priv != priv)
			return -ENOENT;
		flow_indr_block_cb_remove(block_cb, f);
		list_del(&block_cb->driver_list);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}
#endif

int ralink_fe_tc_init(struct ralink_fe_priv *priv)
{
#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V1) && IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	if (priv->acl_v1 && priv->esw && !priv->esw->passthrough)
		return flow_indr_dev_register(ralink_fe_indr_cb, priv);
#endif
	return 0;
}

void ralink_fe_tc_deinit(struct ralink_fe_priv *priv)
{
#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V1) && IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	if (priv->acl_v1 && priv->esw && !priv->esw->passthrough)
		flow_indr_dev_unregister(ralink_fe_indr_cb, priv,
					 ralink_fe_indr_release);
#endif
}
