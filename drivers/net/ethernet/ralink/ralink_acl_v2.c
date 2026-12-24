// SPDX-License-Identifier: GPL-2.0-only
/* MT7620 GSW ingress ACL. Experimental: verify first-hit index order. */
#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>

#include "ralink_fe.h"
#include "ralink_gsw.h"
#include "ralink_acl_v2.h"

#define RALINK_ACL_V2_PATTERNS		64
#define RALINK_ACL_V2_RULES		32
/* Reserve a disabled pattern for unused rule masks (never use zero mask). */
#define RALINK_ACL_V2_UNUSED		63
#define RALINK_ACL_V2_MAX_WORDS		16
#define RALINK_ACL_V2_EN		BIT(19)
#define RALINK_ACL_V2_OFFSET_TYPE	GENMASK(18, 16)
#define RALINK_ACL_V2_SP		GENMASK(15, 8)
#define RALINK_ACL_V2_OFFSET		GENMASK(7, 1)
#define RALINK_ACL_V2_PORT_FW		GENMASK(2, 0)
#define RALINK_ACL_V2_UP		GENMASK(6, 4)
#define RALINK_ACL_V2_DROP		7
#define RALINK_ACL_V2_PCR_EN		BIT(10)

enum ralink_acl_v2_offset {
	RALINK_ACL_V2_MAC = 0,
	RALINK_ACL_V2_IP = 2,
	RALINK_ACL_V2_L4 = 4,
};

struct ralink_acl_v2_pattern {
	u32 data1;
	u32 data2;
};

struct ralink_acl_v2_rule {
	struct list_head list;
	unsigned long cookie;
	u32 pref;
	u32 action[2];
	u8 port;
	u8 n;
	struct ralink_acl_v2_pattern pattern[RALINK_ACL_V2_MAX_WORDS];
};

struct ralink_acl_v2_state {
	struct list_head rules;
	bool failed;
};

static bool ralink_acl_v2_supported(struct ralink_port *port)
{
	struct ralink_gsw *gsw = port->fe->gsw;

	return gsw && gsw->acl_v2 && port->id < 6 &&
	       (gsw->user_port_mask & BIT(port->id));
}

static int ralink_acl_v2_word(struct ralink_acl_v2_rule *r, u8 type, u8 offset,
			  u16 value, u16 mask)
{
	struct ralink_acl_v2_pattern *p;

	if (!mask)
		return 0;
	if (r->n == ARRAY_SIZE(r->pattern))
		return -ENOSPC;
	p = &r->pattern[r->n++];
	p->data1 = ((u32)mask << 16) | (value & mask);
	p->data2 = RALINK_ACL_V2_EN |
		FIELD_PREP(RALINK_ACL_V2_OFFSET_TYPE, type) |
		FIELD_PREP(RALINK_ACL_V2_SP, BIT(r->port)) |
		FIELD_PREP(RALINK_ACL_V2_OFFSET, offset);
	return 0;
}

static int ralink_acl_v2_bytes(struct ralink_acl_v2_rule *r, u8 type, u8 offset,
			   const u8 *key, const u8 *mask, unsigned int len)
{
	unsigned int i;
	int err;

	for (i = 0; i < len; i += 2) {
		err = ralink_acl_v2_word(r, type, offset + i / 2,
				     (key[i] << 8) | key[i + 1],
				     (mask[i] << 8) | mask[i + 1]);
		if (err)
			return err;
	}
	return 0;
}

static int ralink_acl_v2_parse(struct ralink_acl_v2_rule *r,
			   struct flow_cls_offload *cls)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	const struct flow_action_entry *act;
	struct flow_match_control control;
	struct flow_match_basic basic;
	struct flow_match_eth_addrs eth;
	struct flow_match_ipv4_addrs ip4;
	struct flow_match_ip ip;
	struct flow_match_ports ports;
	struct flow_match_tcp tcp;
	struct flow_match_vlan vlan;
	const u64 keys = BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) |
		BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) |
		BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS) |
		BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) |
		BIT_ULL(FLOW_DISSECTOR_KEY_IP) |
		BIT_ULL(FLOW_DISSECTOR_KEY_PORTS) |
		BIT_ULL(FLOW_DISSECTOR_KEY_TCP) |
		BIT_ULL(FLOW_DISSECTOR_KEY_VLAN);
	__be16 payload = cls->common.protocol;
	u8 proto = 0;
	int err;

	if (rule->match.dissector->used_keys & ~keys ||
	    rule->action.num_entries != 1)
		return -EOPNOTSUPP;
	/* Match the outer EtherType; VLAN payload parsing is separate. */
	if (cls->common.protocol != htons(ETH_P_ALL)) {
		if (ntohs(cls->common.protocol) < ETH_P_802_3_MIN)
			return -EOPNOTSUPP;
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_MAC, 6,
				     ntohs(cls->common.protocol), 0xffff);
		if (err)
			return err;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		u16 value, mask;

		flow_rule_match_vlan(rule, &vlan);
		if (cls->common.protocol != htons(ETH_P_8021Q) &&
		    cls->common.protocol != htons(ETH_P_8021AD))
			return -EOPNOTSUPP;
		if (vlan.mask->vlan_tpid &&
		    (vlan.mask->vlan_tpid != htons(0xffff) ||
		     vlan.key->vlan_tpid != cls->common.protocol))
			return -EOPNOTSUPP;
		if (vlan.mask->vlan_dei)
			return -EOPNOTSUPP;
		value = vlan.key->vlan_id | (vlan.key->vlan_priority << 13);
		mask = vlan.mask->vlan_id | (vlan.mask->vlan_priority << 13);
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_MAC, 7, value, mask);
		if (err)
			return err;
		payload = 0;
		if (vlan.mask->vlan_eth_type) {
			if (vlan.mask->vlan_eth_type != htons(0xffff))
				return -EOPNOTSUPP;
			payload = vlan.key->vlan_eth_type;
		}
		/* Flower may convey the inner protocol in BASIC instead. */
		if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
			flow_rule_match_basic(rule, &basic);
			if (basic.mask->n_proto) {
				if (basic.mask->n_proto != htons(0xffff) ||
				    (payload && payload != basic.key->n_proto))
					return -EOPNOTSUPP;
				payload = basic.key->n_proto;
			}
		}
		if (payload) {
			if (ntohs(payload) < ETH_P_802_3_MIN ||
			    payload == htons(ETH_P_8021Q) ||
			    payload == htons(ETH_P_8021AD))
				return -EOPNOTSUPP;
			err = ralink_acl_v2_word(r, RALINK_ACL_V2_MAC, 8,
					     ntohs(payload), 0xffff);
			if (err)
				return err;
		}
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		flow_rule_match_control(rule, &control);
		if (control.mask->flags || control.mask->thoff ||
		    (control.mask->addr_type &&
		     (payload != htons(ETH_P_IP) ||
		      control.mask->addr_type != 0xffff ||
		      control.key->addr_type != FLOW_DISSECTOR_KEY_IPV4_ADDRS)))
			return -EOPNOTSUPP;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
		flow_rule_match_basic(rule, &basic);
		if (basic.mask->n_proto &&
		    (basic.mask->n_proto != htons(0xffff) ||
		     basic.key->n_proto != payload))
			return -EOPNOTSUPP;
		if (basic.mask->ip_proto) {
			if (payload != htons(ETH_P_IP) ||
			    basic.mask->ip_proto != 0xff)
				return -EOPNOTSUPP;
			proto = basic.key->ip_proto;
			err = ralink_acl_v2_word(r, RALINK_ACL_V2_IP, 4, proto, 0xff);
			if (err)
				return err;
		}
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		flow_rule_match_eth_addrs(rule, &eth);
		err = ralink_acl_v2_bytes(r, RALINK_ACL_V2_MAC, 0, eth.key->dst,
				      eth.mask->dst, ETH_ALEN);
		if (err)
			return err;
		err = ralink_acl_v2_bytes(r, RALINK_ACL_V2_MAC, 3, eth.key->src,
				      eth.mask->src, ETH_ALEN);
		if (err)
			return err;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		if (payload != htons(ETH_P_IP))
			return -EOPNOTSUPP;
		flow_rule_match_ipv4_addrs(rule, &ip4);
		err = ralink_acl_v2_bytes(r, RALINK_ACL_V2_IP, 6,
			(const u8 *)&ip4.key->src, (const u8 *)&ip4.mask->src, 4);
		if (err)
			return err;
		err = ralink_acl_v2_bytes(r, RALINK_ACL_V2_IP, 8,
			(const u8 *)&ip4.key->dst, (const u8 *)&ip4.mask->dst, 4);
		if (err)
			return err;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IP)) {
		if (payload != htons(ETH_P_IP))
			return -EOPNOTSUPP;
		flow_rule_match_ip(rule, &ip);
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_IP, 4,
				     (u16)ip.key->ttl << 8,
				     (u16)ip.mask->ttl << 8);
		if (err)
			return err;
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_IP, 0, ip.key->tos,
				     ip.mask->tos);
		if (err)
			return err;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		if (proto != IPPROTO_TCP && proto != IPPROTO_UDP)
			return -EOPNOTSUPP;
		flow_rule_match_ports(rule, &ports);
		/* Non-initial IPv4 fragments have no transport header. */
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_IP, 3, 0, 0x1fff);
		if (err)
			return err;
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_L4, 0,
				     ntohs(ports.key->src), ntohs(ports.mask->src));
		if (err)
			return err;
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_L4, 1,
				     ntohs(ports.key->dst), ntohs(ports.mask->dst));
		if (err)
			return err;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_TCP)) {
		if (proto != IPPROTO_TCP)
			return -EOPNOTSUPP;
		flow_rule_match_tcp(rule, &tcp);
		if (ntohs(tcp.mask->flags) & ~0x01ff)
			return -EOPNOTSUPP;
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_IP, 3, 0, 0x1fff);
		if (err)
			return err;
		err = ralink_acl_v2_word(r, RALINK_ACL_V2_L4, 6,
				     ntohs(tcp.key->flags), ntohs(tcp.mask->flags));
		if (err)
			return err;
	}
	if (!r->n)
		return -EOPNOTSUPP;
	act = &rule->action.entries[0];
	switch (act->id) {
	case FLOW_ACTION_DROP:
		r->action[0] = FIELD_PREP(RALINK_ACL_V2_PORT_FW, RALINK_ACL_V2_DROP);
		break;
	case FLOW_ACTION_PRIORITY:
		if (act->priority > 7)
			return -EOPNOTSUPP;
		r->action[0] = FIELD_PREP(RALINK_ACL_V2_UP, act->priority);
		break;
	default:
		return -EOPNOTSUPP;
	}
	return 0;
}

static int ralink_acl_v2_write(struct ralink_gsw *gsw,
			   enum RALINK_gsw_table_cmd cmd, unsigned int idx,
			   u32 data1, u32 data2)
{
	ralink_gsw_w32(gsw, RALINK_GSW_VAWD1, data1);
	ralink_gsw_w32(gsw, RALINK_GSW_VAWD2, data2);
	return ralink_gsw_table_cmd_locked(gsw, cmd, idx);
}

static void ralink_acl_v2_ports(struct ralink_gsw *gsw, u8 mask)
{
	unsigned int p;

	for (p = 0; p < 6; p++)
		if (gsw->user_port_mask & BIT(p))
			ralink_gsw_rmw(gsw, RALINK_GSW_PCR(p), RALINK_ACL_V2_PCR_EN,
				       mask & BIT(p) ? RALINK_ACL_V2_PCR_EN : 0);
}

/*
 * Initial implementation: compact rebuild under table_mutex. ACL is bypassed
 * during updates. Not an atomic security policy update; hardware validation
 * is required before relying on this for filtering untrusted traffic.
 */
static int ralink_acl_v2_sync(struct ralink_gsw *gsw)
{
	struct ralink_acl_v2_rule *r;
	unsigned int i, j, pat = 0, idx = 0;
	u8 ports = 0;
	u64 mask;
	int err;

	ralink_acl_v2_ports(gsw, 0);
	err = ralink_acl_v2_write(gsw, RALINK_GSW_TBL_ACL_WRITE,
			      RALINK_ACL_V2_UNUSED, 0, 0);
	if (err)
		return err;
	for (i = 0; i < RALINK_ACL_V2_RULES; i++) {
		err = ralink_acl_v2_write(gsw, RALINK_GSW_TBL_ACL_MASK_WRITE,
				      i, 0, BIT(31));
		if (err)
			return err;
		err = ralink_acl_v2_write(gsw, RALINK_GSW_TBL_ACL_CTRL_WRITE,
				      i, 0, 0);
		if (err)
			return err;
		err = ralink_acl_v2_write(gsw, RALINK_GSW_TBL_RATE_WRITE, i, 0, 0);
		if (err)
			return err;
	}
	list_for_each_entry(r, &gsw->acl_v2->rules, list) {
		mask = 0;
		for (j = 0; j < r->n; j++, pat++) {
			err = ralink_acl_v2_write(gsw, RALINK_GSW_TBL_ACL_WRITE, pat,
					      r->pattern[j].data1, r->pattern[j].data2);
			if (err)
				return err;
			mask |= BIT_ULL(pat);
		}
		err = ralink_acl_v2_write(gsw, RALINK_GSW_TBL_ACL_CTRL_WRITE,
				      idx, r->action[0], r->action[1]);
		if (err)
			return err;
		err = ralink_acl_v2_write(gsw, RALINK_GSW_TBL_ACL_MASK_WRITE,
				      idx++, lower_32_bits(mask), upper_32_bits(mask));
		if (err)
			return err;
		ports |= BIT(r->port);
	}
	for (; pat < RALINK_ACL_V2_UNUSED; pat++) {
		err = ralink_acl_v2_write(gsw, RALINK_GSW_TBL_ACL_WRITE, pat, 0, 0);
		if (err)
			return err;
	}
	ralink_acl_v2_ports(gsw, ports);
	return 0;
}

static void ralink_acl_v2_insert(struct ralink_acl_v2_state *acl,
			     struct ralink_acl_v2_rule *r)
{
	struct ralink_acl_v2_rule *pos;

	list_for_each_entry(pos, &acl->rules, list) {
		if (pos->pref > r->pref) {
			list_add_tail(&r->list, &pos->list);
			return;
		}
	}
	list_add_tail(&r->list, &acl->rules);
}

static int ralink_acl_v2_flower(struct ralink_port *port,
			       struct flow_cls_offload *cls, bool nft)
{
	struct ralink_gsw *gsw = port->fe->gsw;
	struct ralink_acl_v2_rule *r, *old = NULL, *new = NULL;
	struct list_head *prev = NULL;
	unsigned int n = 0, patterns = 0;
	int err;

	if (!ralink_acl_v2_supported(port))
		return -EOPNOTSUPP;

	if (cls->command == FLOW_CLS_REPLACE) {
		if (cls->common.chain_index || !tc_can_offload(port->ndev))
			return -EOPNOTSUPP;
		new = kzalloc(sizeof(*new), GFP_KERNEL);
		if (!new)
			return -ENOMEM;
		new->port = port->id;
		new->cookie = cls->cookie;
		new->pref = cls->common.prio;
		err = ralink_acl_v2_parse(new, cls);
		if (err)
			goto free_new;
	} else if (cls->command != FLOW_CLS_DESTROY) {
		return -EOPNOTSUPP;
	}
	mutex_lock(&gsw->table_mutex);
	if (gsw->acl_v2->failed) {
		err = -EIO;
		goto unlock;
	}
	list_for_each_entry(r, &gsw->acl_v2->rules, list) {
		if (r->port == port->id && r->cookie == cls->cookie) {
			old = r;
			continue;
		}
		n++;
		patterns += r->n;
	}
	if (!new && !old) {
		err = -ENOENT;
		goto unlock;
	}
	if (new && (n >= RALINK_ACL_V2_RULES ||
		    patterns + new->n > RALINK_ACL_V2_UNUSED)) {
		err = -ENOSPC;
		goto unlock;
	}
	if (old) {
		prev = old->list.prev;
		list_del(&old->list);
	}
	if (new) {
		if (old && old->pref == new->pref)
			list_add(&new->list, prev);
		else
			ralink_acl_v2_insert(gsw->acl_v2, new);
	}
	err = ralink_acl_v2_sync(gsw);
	if (err) {
		if (new)
			list_del(&new->list);
		if (old)
			list_add(&old->list, prev);
		if (ralink_acl_v2_sync(gsw)) {
			gsw->acl_v2->failed = true;
			dev_err(gsw->dev, "ACL restore failed; ACL bypassed until reprobe\n");
		}
		goto unlock;
	}
	kfree(old);
	new = NULL;
unlock:
	mutex_unlock(&gsw->table_mutex);
free_new:
	kfree(new);
	return err;
}

static void ralink_acl_v2_release(void *data)
{
	struct ralink_gsw *gsw = data;
	struct ralink_acl_v2_rule *r, *tmp;

	mutex_lock(&gsw->table_mutex);
	ralink_acl_v2_ports(gsw, 0);
	list_for_each_entry_safe(r, tmp, &gsw->acl_v2->rules, list) {
		list_del(&r->list);
		kfree(r);
	}
	mutex_unlock(&gsw->table_mutex);
}

int ralink_acl_v2_init(struct ralink_gsw *gsw)
{
	gsw->acl_v2 = devm_kzalloc(gsw->dev, sizeof(*gsw->acl_v2), GFP_KERNEL);
	if (!gsw->acl_v2)
		return -ENOMEM;
	INIT_LIST_HEAD(&gsw->acl_v2->rules);
	ralink_acl_v2_ports(gsw, 0);
	return devm_add_action_or_reset(gsw->dev, ralink_acl_v2_release, gsw);
}

static void ralink_acl_v2_deinit(struct ralink_fe_priv *priv)
{
	struct ralink_gsw *gsw = priv->gsw;

	if (gsw && gsw->acl_v2)
		devm_release_action(gsw->dev,
				    ralink_acl_v2_release, gsw);
}

const struct ralink_acl_ops ralink_acl_v2_ops = {
	.init		= NULL, /* Initialized by GSW. */
	.deinit		= ralink_acl_v2_deinit,
	.supported	= ralink_acl_v2_supported,
	.flower		= ralink_acl_v2_flower,
};
