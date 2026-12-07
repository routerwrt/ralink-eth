// SPDX-License-Identifier: GPL-2.0-only
/* TC flower frontend for Ralink FE PPEv1 ACL. */
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/pkt_cls.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>

#include "ra_ppe.h"
#include "ra_acl_v1.h"
#include "ralink_fe_tc.h"

struct ralink_fe_flower {
	struct ra_acl_v1_rule cond[RA_ACL_V1_MAX_CONDITIONS];
	unsigned int n;
	enum ra_acl_v1_action action;
	u8 up;
};

static struct ra_acl_v1_rule *ralink_fe_flower_add(struct ralink_fe_flower *f,
					   enum ra_acl_v1_type type, u8 dir)
{
	struct ra_acl_v1_rule *r;

	if (f->n == ARRAY_SIZE(f->cond))
		return NULL;
	r = &f->cond[f->n++];
	memset(r, 0, sizeof(*r));
	r->type = type;
	r->dir = dir;
	r->equal = true;
	r->ingress_port = RA_ACL_PN_DONT_CARE;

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
			if (!(mask[i] & bit))
				zero = true;
			else if (zero)
				return false;
			else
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
	struct flow_match_vlan vlan;
	struct ra_acl_v1_rule *r;
	const struct flow_action_entry *act;
	const u64 supported_keys =
		BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) |
		BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) |
		BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS) |
		BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) |
		BIT_ULL(FLOW_DISSECTOR_KEY_IP) |
		BIT_ULL(FLOW_DISSECTOR_KEY_VLAN) |
		BIT_ULL(FLOW_DISSECTOR_KEY_PORTS);
	u8 prefix, proto = 0;

	/* Reject unknown keys before translating any supported match. */
	if (rule->match.dissector->used_keys & ~supported_keys)
		return -EOPNOTSUPP;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		flow_rule_match_control(rule, &control);

		pr_info("control: flags=%x addr_type=%x thoff=%x\n",
			control.mask->flags,
			control.mask->addr_type,
			control.mask->thoff);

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
			r = ralink_fe_flower_add(f, RA_ACL_V1_L4,
						 RA_ACL_V1_L4_ANY);
			if (!r)
				return -ENOSPC;
			r->key.l4.proto = RA_ACL_V1_L4_IP_PROTO;
			r->key.l4.ip_proto = proto;
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		flow_rule_match_eth_addrs(rule, &eth);

		if (!is_zero_ether_addr(eth.mask->src)) {
			if (!is_broadcast_ether_addr(eth.mask->src))
				return -EOPNOTSUPP;
			r = ralink_fe_flower_add(f, RA_ACL_V1_L2,
						 RA_ACL_V1_L2_SMAC);
			if (!r)
				return -ENOSPC;
			ether_addr_copy(r->key.mac, eth.key->src);
		}
		if (!is_zero_ether_addr(eth.mask->dst)) {
			if (!is_broadcast_ether_addr(eth.mask->dst))
				return -EOPNOTSUPP;
			r = ralink_fe_flower_add(f, RA_ACL_V1_L2,
						 RA_ACL_V1_L2_DMAC);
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
			r = ralink_fe_flower_add(f, RA_ACL_V1_L3,
						 RA_ACL_V1_L3_SIP);
			if (!r)
				return -ENOSPC;
			r->key.l3_ip.addr = ntohl(ip4.key->src);
			r->key.l3_ip.prefix_len = prefix;
			r->key.l3_ip.ipv4 = true;
		}
		if (!ralink_fe_prefix((const u8 *)&ip4.mask->dst, 4, &prefix))
			return -EOPNOTSUPP;
		if (prefix) {
			r = ralink_fe_flower_add(f, RA_ACL_V1_L3,
						 RA_ACL_V1_L3_DIP);
			if (!r)
				return -ENOSPC;
			r->key.l3_ip.addr = ntohl(ip4.key->dst);
			r->key.l3_ip.prefix_len = prefix;
			r->key.l3_ip.ipv4 = true;
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IP)) {
		flow_rule_match_ip(rule, &ip);

		if (ip.mask->ttl || (ip.mask->tos && ip.mask->tos != 0xff))
			return -EOPNOTSUPP;
		if (!ip.mask->tos)
			goto skip_tos;
		r = ralink_fe_flower_add(f, RA_ACL_V1_L3,
					 RA_ACL_V1_L3_QOS);
		if (!r)
			return -ENOSPC;
		r->key.l3_qos.tos_start = ip.key->tos;
		r->key.l3_qos.tos_end = ip.key->tos;
		r->key.l3_qos.ipv4 = true;
skip_tos:
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		flow_rule_match_vlan(rule, &vlan);
		if (vlan.mask->vlan_priority || vlan.mask->vlan_tpid ||
		    (vlan.mask->vlan_id && vlan.mask->vlan_id != 0xfff))
			return -EOPNOTSUPP;
		if (vlan.mask->vlan_id) {
			r = ralink_fe_flower_add(f, RA_ACL_V1_L2,
						 RA_ACL_V1_L2_OTHER);
			if (!r)
				return -ENOSPC;
			r->key.l2_other.match_vid = true;
			r->key.l2_other.vid = vlan.key->vlan_id;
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
			r = ralink_fe_flower_add(f, RA_ACL_V1_L4,
						 RA_ACL_V1_L4_SPORT);
			if (!r)
				return -ENOSPC;
			r->key.l4.start = ntohs(ports.key->src);
			r->key.l4.end = r->key.l4.start;
			r->key.l4.proto = proto == IPPROTO_TCP ?
				RA_ACL_V1_L4_TCP : RA_ACL_V1_L4_UDP;
		}
		if (ports.mask->dst) {
			r = ralink_fe_flower_add(f, RA_ACL_V1_L4,
						 RA_ACL_V1_L4_DPORT);
			if (!r)
				return -ENOSPC;
			r->key.l4.start = ntohs(ports.key->dst);
			r->key.l4.end = r->key.l4.start;
			r->key.l4.proto = proto == IPPROTO_TCP ?
				RA_ACL_V1_L4_TCP : RA_ACL_V1_L4_UDP;
		}
	}

	if (rule->action.num_entries != 1)
		return -EOPNOTSUPP;

	act = &rule->action.entries[0];
	switch (act->id) {
	case FLOW_ACTION_DROP:
		f->action = RA_ACL_V1_ACTION_DROP;
		break;
	case FLOW_ACTION_PRIORITY:
		if (act->priority > 7)
			return -EOPNOTSUPP;
		f->action = RA_ACL_V1_ACTION_PRIORITY;
		f->up = act->priority;
		break;
	default:
		return -EOPNOTSUPP;
	}

	if (!f->n)
		return -EOPNOTSUPP; /* No unconditional ACL encoding yet. */

	return 0;
}

static int ralink_fe_flower(struct ra_ppe *ppe, struct flow_cls_offload *cls)
{
	struct ralink_fe_flower f = {};
	struct flow_rule *rule;
	int err;

	if (!ppe)
		return -EOPNOTSUPP;

	if (cls->command == FLOW_CLS_DESTROY)
		return ra_acl_v1_delete(ppe, cls->cookie);

	if (cls->command != FLOW_CLS_REPLACE)
		return -EOPNOTSUPP;

	if (cls->common.protocol != htons(ETH_P_IP))
		return -EOPNOTSUPP;

	rule = flow_cls_offload_flow_rule(cls);
	pr_info("flower: rule=%px keys=%llx actions=%u\n",
	        rule,
	        (unsigned long long)rule->match.dissector->used_keys,
	        rule->action.num_entries);

	err = ralink_fe_flower_parse(rule, &f);
	if (err) {
		pr_info("flower_parse: %d, n=%u, keys=%llx\n",
			err, f.n,
			(unsigned long long)rule->match.dissector->used_keys);

		return err;
	}

	err = ra_acl_v1_replace(ppe, cls->cookie, cls->common.prio,
				f.cond, f.n, f.action, f.up);

	pr_info("ACL replace: %d\n", err);
	if (err == -ENOENT) {
		err = ra_acl_v1_insert(ppe, cls->cookie, cls->common.prio,
				       f.cond, f.n, f.action, f.up);

		pr_info("ACL insert: %d\n", err);
	}

	return err;
}

static int ralink_fe_tc_block_cb(enum tc_setup_type type, void *type_data,
				 void *cb_priv)
{
	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	pr_info("FE block_cb: type=%u\n", type);

	return ralink_fe_flower(cb_priv, type_data);
}

int ralink_fe_tc_setup_block(struct ra_ppe *ppe, struct net_device *dev,
			    struct flow_block_offload *f)
{
	struct flow_block_cb *block_cb;
	flow_setup_cb_t *cb = ralink_fe_tc_block_cb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &ppe->flow_block_cb_list;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		block_cb = flow_block_cb_alloc(cb, dev, ppe, NULL);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);
		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &ppe->flow_block_cb_list);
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
