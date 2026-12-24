// SPDX-License-Identifier: GPL-2.0-only
/* Ralink FE v1 pre-ACL; independent of the FOE/NAT table. */
#include <linux/bits.h>
#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/build_bug.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>

#include "ralink_fe.h"
#include "ralink_esw.h"
#include "ralink_ppe_v1_regs.h"
#include "ralink_acl_v1.h"

/*
 * PPEv1 shares 512 policy slots. Two 192-slot ACL banks allow rebuilding
 * inactive rules before publishing the new boundary in one register write.
 * The final 128 slots reserve 32 pre + 32 post entries each for metering
 * and accounting (64 counters per resource). Ranges are [start, end).
 */
static const struct ralink_acl_v1_layout ralink_acl_v1_layout = {
	.pre_acl      = { .start =   0, .end = 384 },
	.pre_meter    = { .start = 384, .end = 416 },
	.pre_account  = { .start = 416, .end = 448 },
	.post_meter   = { .start = 448, .end = 480 },
	.post_account = { .start = 480, .end = 511 },
};

static void ralink_acl_v1_set_range(struct ralink_fe_priv *priv, u16 start, u16 end)
{
	ralink_fe_m32(priv, RALINK_REG_PPE_FLOW_SET,
			RALINK_PPE_FUC_ACL | RALINK_PPE_FBC_ACL | RALINK_PPE_FMC_ACL,
			0);

	ralink_fe_w32(priv, RALINK_REG_PPE_PRE_ACL, (u32)start | ((u32)end << 16));

	ralink_fe_m32(priv, RALINK_REG_PPE_GLO_CFG, RALINK_PPE_ACL_PRI_EN,
		      start != end ? RALINK_PPE_ACL_PRI_EN : 0);
	if (start != end)
		ralink_fe_m32(priv, RALINK_REG_PPE_FLOW_SET,
			      RALINK_PPE_FUC_ACL | RALINK_PPE_FBC_ACL | RALINK_PPE_FMC_ACL,
			      RALINK_PPE_FUC_ACL | RALINK_PPE_FBC_ACL | RALINK_PPE_FMC_ACL);
}

/* Empty reserved ranges: hardware uses [start, end) boundaries. */
static void ralink_acl_v1_disable_aux(struct ralink_fe_priv *priv)
{
	const struct ralink_acl_v1_layout *l = &ralink_acl_v1_layout;

	/* Preserve FOE and ACL enable bits. */
	ralink_fe_w32(priv, RALINK_REG_PPE_PRE_MTR,
		    (u32)l->pre_meter.start | ((u32)l->pre_meter.start << 16));
	ralink_fe_w32(priv, RALINK_REG_PPE_PRE_AC,
		    (u32)l->pre_account.start | ((u32)l->pre_account.start << 16));
	ralink_fe_w32(priv, RALINK_REG_PPE_POST_MTR,
		    (u32)l->post_meter.start | ((u32)l->post_meter.start << 16));
	ralink_fe_w32(priv, RALINK_REG_PPE_POST_AC,
		    (u32)l->post_account.start | ((u32)l->post_account.start << 16));
}

static u16 ralink_acl_v1_partition_start(unsigned int partition)
{
	return partition * RALINK_ACL_V1_CAPACITY;
}

/* One condition. EE and action are assigned by the chain compiler. */
static int ralink_acl_v1_encode(const struct ralink_acl_v1_rule *rule,
			    struct ralink_acl_v1_entry *entry)
{
	u16 flags;
	int i;

	if (!rule || rule->ingress_port > RALINK_ACL_PN_DONT_CARE)
		return -EOPNOTSUPP;

	memset(entry, 0, sizeof(*entry));
	entry->selector = (rule->equal ? RALINK_ACL_MATCH : 0) |
		FIELD_PREP(RALINK_ACL_PN, rule->ingress_port) |
		FIELD_PREP(RALINK_ACL_RT, rule->type) |
		FIELD_PREP(RALINK_ACL_DIR, rule->dir);

	switch (rule->type) {
	case RALINK_ACL_V1_L2:
		switch (rule->dir) {
		case RALINK_ACL_V1_L2_DMAC:
		case RALINK_ACL_V1_L2_SMAC:
			if (!is_valid_ether_addr(rule->key.mac))
				return -EINVAL;
			for (i = 0; i < ETH_ALEN; i++)
				entry->payload.mac[i] = rule->key.mac[ETH_ALEN - 1 - i];
			break;
		case RALINK_ACL_V1_L2_OTHER: {
			const struct ralink_acl_v1_l2_other *k = &rule->key.l2_other;

			flags = FIELD_PREP(RALINK_ACL_L2_VID, k->vid);
			if (k->vid >= VLAN_N_VID ||
			    (k->match_special_tag && k->match_ethertype))
				return -EINVAL;
			if (k->match_vid)
				flags |= RALINK_ACL_L2_V;
			if (k->match_special_tag)
				flags |= RALINK_ACL_L2_S;
			if (k->match_ethertype)
				flags |= RALINK_ACL_L2_E;
			if (k->match_pppoe)
				flags |= RALINK_ACL_L2_P;

			entry->payload.l2_other.flags_vid = cpu_to_le16(flags);
			entry->payload.l2_other.ethertype_or_ppp_proto =
				cpu_to_le16(k->ethertype_or_ppp_proto);
			entry->payload.l2_other.pppoe_session =
				cpu_to_le16(k->pppoe_session);
			break;
		}
		default:
			return -EOPNOTSUPP;
		}
		break;
	case RALINK_ACL_V1_L3:
		switch (rule->dir) {
		case RALINK_ACL_V1_L3_SIP:
		case RALINK_ACL_V1_L3_DIP: {
			const struct ralink_acl_v1_l3_ip *k = &rule->key.l3_ip;

			if (!k->ipv4 || !k->prefix_len || k->prefix_len > 32 ||
			    k->segment > 3)
				return -EINVAL;
			/* A CIDR prefix has 2^(32-prefix_len) addresses. */
			if (k->addr & (u32)((u64)U32_MAX >> k->prefix_len))
				return -EINVAL;
			flags = FIELD_PREP(RALINK_ACL_L3_RANGE_M, 1) |
				FIELD_PREP(RALINK_ACL_L3_RANGE_E, 32 - k->prefix_len) |
				FIELD_PREP(RALINK_ACL_L3_SEG, k->segment);
			if (k->ipv4)
				flags |= RALINK_ACL_L3_V4;

			entry->payload.l3_ip.addr = cpu_to_le32(k->addr);
			entry->payload.l3_ip.range_flags = cpu_to_le16(flags);
			break;
		}
		case RALINK_ACL_V1_L3_QOS: {
			const struct ralink_acl_v1_l3_qos *k = &rule->key.l3_qos;

			if (k->tos_start > k->tos_end)
				return -EINVAL;
			entry->payload.l3_qos.tos = cpu_to_le32(
				FIELD_PREP(RALINK_ACL_L3_TOS_START, k->tos_start) |
				FIELD_PREP(RALINK_ACL_L3_TOS_END, k->tos_end));
			flags = k->ipv4 ? RALINK_ACL_L3_QOS_V4 : 0;
			if (k->fragment_offset_zero)
				flags |= RALINK_ACL_L3_FOZ;
			if (k->more_fragments)
				flags |= RALINK_ACL_L3_MF;
			if (k->match_fragment_offset)
				flags |= RALINK_ACL_L3_FOV;
			if (k->match_more_fragments)
				flags |= RALINK_ACL_L3_MFV;
			entry->payload.l3_qos.frag_flags = cpu_to_le16(flags);
			break;
		}
		default:
			return -EOPNOTSUPP;
		}
		break;
	case RALINK_ACL_V1_L4: {
		const struct ralink_acl_v1_l4_ports *k = &rule->key.l4;

		if (rule->dir != RALINK_ACL_V1_L4_SPORT &&
		    rule->dir != RALINK_ACL_V1_L4_DPORT &&
		    rule->dir != RALINK_ACL_V1_L4_ANY)
			return -EOPNOTSUPP;
		if (rule->dir == RALINK_ACL_V1_L4_ANY &&
		    k->proto != RALINK_ACL_V1_L4_IP_PROTO)
			return -EOPNOTSUPP;
		if (k->start > k->end || k->proto > RALINK_ACL_V1_L4_TCP_UDP ||
		    k->tcp_op > RALINK_ACL_V1_TCP_NOT_IN_SET ||
		    k->tcp_flags > 63 || k->tcp_mask > 63)
			return -EINVAL;
		entry->payload.l4.port_start = cpu_to_le16(k->start);
		entry->payload.l4.port_end = cpu_to_le16(k->end);
		flags = FIELD_PREP(RALINK_ACL_L4_TU, k->proto);
		if (k->proto == RALINK_ACL_V1_L4_IP_PROTO) {
			flags |= FIELD_PREP(RALINK_ACL_L4_IP_PROTO, k->ip_proto);
		} else if (k->proto == RALINK_ACL_V1_L4_TCP ||
			   k->proto == RALINK_ACL_V1_L4_TCP_UDP) {
			/* SDK uses EQUAL and mask 0x3f for TCP port rules. */
			flags |= FIELD_PREP(RALINK_ACL_L4_TCP_FOP, RALINK_ACL_V1_TCP_EQ) |
				 FIELD_PREP(RALINK_ACL_L4_TCP_FM, 0x3f);
		}
		entry->payload.l4.proto_flags = cpu_to_le16(flags);
		break;
	}
	default:
		return -EOPNOTSUPP;
	}
	return 0;
}

static int ralink_acl_v1_compile(const struct ralink_acl_v1_rule *conditions,
			     unsigned int n, enum ralink_acl_v1_action action,
			     u8 up, struct ralink_acl_v1_entry *entries)
{
	u8 fpn;
	unsigned int i;
	int err;

	if (!conditions || !n || n > RALINK_ACL_V1_MAX_CONDITIONS || up > 7)
		return -EINVAL;
	switch (action) {
	case RALINK_ACL_V1_ACTION_PRIORITY:
		fpn = RALINK_ACL_FPN_PRIORITY;
		break;
	case RALINK_ACL_V1_ACTION_ALLOW:
		fpn = RALINK_ACL_FPN_ALLOW;
		break;
	case RALINK_ACL_V1_ACTION_DROP:
		fpn = RALINK_ACL_FPN_DROP;
		break;
	default:
		return -EOPNOTSUPP;
	}

	for (i = 0; i < n; i++) {
		if (conditions[i].type == RALINK_ACL_V1_L3 &&
		    (conditions[i].dir == RALINK_ACL_V1_L3_SIP ||
		     conditions[i].dir == RALINK_ACL_V1_L3_DIP) &&
		    !conditions[i].key.l3_ip.prefix_len)
			return -EINVAL; /* Caller must omit unrestricted /0. */
		if (i == n - 1 && conditions[i].or_next)
			return -EINVAL;
		err = ralink_acl_v1_encode(&conditions[i], &entries[i]);
		if (err)
			return err;
		if (i == n - 1)
			entries[i].control = RALINK_ACL_EE |
				FIELD_PREP(RALINK_ACL_FPN, fpn) |
				FIELD_PREP(RALINK_ACL_UP, up);
		else if (conditions[i].or_next)
			entries[i].control = RALINK_ACL_LOGIC;
		/* Intermediate entries: EE=0, LOGIC=0 (AND) or 1 (OR). */
	}
	return 0;
}

static void ralink_acl_v1_write_entry(struct ralink_fe_priv *priv, u16 slot,
				  const struct ralink_acl_v1_entry *entry)
{
	u32 reg = RALINK_REG_POLICY_TABLE + (u32)slot * sizeof(*entry);
	__le32 words[2];

	/* Aligned entry; memcpy avoids strict-aliasing violations. */

	memcpy(words, entry, sizeof(words));
	ralink_fe_w32(priv, reg, le32_to_cpu(words[0]));
	ralink_fe_w32(priv, reg + 4, le32_to_cpu(words[1]));
}

/* Caller serializes configuration operations; no packet-path locking. */
static struct ralink_acl_v1_node *ralink_acl_v1_find(struct ralink_acl_v1_state *acl,
					      struct net_device *owner, u64 cookie)
{
	struct ralink_acl_v1_node *node;

	list_for_each_entry(node, &acl->rules, list)
		if (node->owner == owner && node->cookie == cookie)
			return node;
	return NULL;
}

static void ralink_acl_v1_write_entries(struct ralink_fe_priv *priv, u16 slot,
				    const struct ralink_acl_v1_node *node)
{
	unsigned int i;

	for (i = 0; i < node->nentries; i++)
		ralink_acl_v1_write_entry(priv, slot + i, &node->entries[i]);
}

/* The list is authoritative and already sorted by TC preference. */
static void ralink_acl_v1_rebuild(struct ralink_fe_priv *priv)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	struct ralink_acl_v1_node *node;
	u8 next = acl->active ^ 1;
	u16 start = ralink_acl_v1_partition_start(next), end = start;

	list_for_each_entry(node, &acl->rules, list) {
		if (node->suspended)
			continue;
		ralink_acl_v1_write_entries(priv, end, node);
		end += node->nentries;
	}
	ralink_acl_v1_set_range(priv, start, end);
	acl->active = next;
	acl->end = end;
}

static unsigned int ralink_acl_v1_used(const struct ralink_acl_v1_state *acl)
{
	const struct ralink_acl_v1_node *node;
	unsigned int used = 0;

	list_for_each_entry(node, &acl->rules, list)
		used += node->nentries;
	return used;
}

/* Equal preferences retain insertion order; no separate sequence number. */
static void ralink_acl_v1_link(struct ralink_acl_v1_state *acl,
			   struct ralink_acl_v1_node *new)
{
	struct ralink_acl_v1_node *pos;

	list_for_each_entry(pos, &acl->rules, list) {
		if (!pos->nft && (new->nft || pos->pref > new->pref)) {
			list_add_tail(&new->list, &pos->list);
			return;
		}
	}
	list_add_tail(&new->list, &acl->rules);
}

static struct ralink_acl_v1_node *
ralink_acl_v1_new_node(struct net_device *owner, u64 cookie, u32 pref, bool nft,
		   const struct ralink_acl_v1_rule *conditions,
		   unsigned int n, enum ralink_acl_v1_action action, u8 up)
{
	struct ralink_acl_v1_node *node;
	int err;

	if (!n || n > RALINK_ACL_V1_MAX_CONDITIONS)
		return ERR_PTR(-EINVAL);

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return ERR_PTR(-ENOMEM);
	node->entries = kcalloc(n, sizeof(*node->entries), GFP_KERNEL);
	if (!node->entries) {
		kfree(node);
		return ERR_PTR(-ENOMEM);
	}
	err = ralink_acl_v1_compile(conditions, n, action, up, node->entries);
	if (err) {
		kfree(node->entries);
		kfree(node);
		return ERR_PTR(err);
	}
	node->owner = owner;
	dev_hold(owner);
	node->cookie = cookie;
	node->pref = pref;
	node->nft = nft;
	node->nentries = n;
	return node;
}

static void ralink_acl_v1_free_node(struct ralink_acl_v1_node *node)
{
	dev_put(node->owner);
	kfree(node->entries);
	kfree(node);
}

static int ralink_acl_v1_insert(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie, u32 pref, bool nft,
		     const struct ralink_acl_v1_rule *conditions, unsigned int n,
		     enum ralink_acl_v1_action action, u8 up)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	struct ralink_acl_v1_node *node, *last;
	u16 limit;
	bool append;

	if (!acl || !acl->initialized)
		return -EINVAL;

	if (ralink_acl_v1_find(acl, owner, cookie))
		return -EEXIST;

	node = ralink_acl_v1_new_node(owner, cookie, pref, nft, conditions, n, action, up);
	if (IS_ERR(node))
		return PTR_ERR(node);

	if (ralink_acl_v1_used(acl) + node->nentries > RALINK_ACL_V1_CAPACITY) {
		ralink_acl_v1_free_node(node);
		return -ENOSPC;
	}

	append = list_empty(&acl->rules);
	if (!append) {
		last = list_last_entry(&acl->rules, struct ralink_acl_v1_node, list);
		append = last->nft || (!nft && pref >= last->pref);
	}
	if (append) {
		limit = ralink_acl_v1_partition_start(acl->active) + RALINK_ACL_V1_CAPACITY;
		/* The capacity preflight above guarantees this. */
		if (WARN_ON(acl->end + node->nentries > limit)) {
			ralink_acl_v1_free_node(node);
			return -ENOSPC;
		}
		ralink_acl_v1_write_entries(priv, acl->end, node);
		acl->end += node->nentries;
		ralink_acl_v1_set_range(priv, ralink_acl_v1_partition_start(acl->active),
					acl->end);
		list_add_tail(&node->list, &acl->rules);
	} else {
		ralink_acl_v1_link(acl, node);
		ralink_acl_v1_rebuild(priv);
	}
	return 0;
}

static int ralink_acl_v1_delete(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	struct ralink_acl_v1_node *node;

	if (!acl || !acl->initialized)
		return -EINVAL;

	node = ralink_acl_v1_find(acl, owner, cookie);
	if (!node)
		return -ENOENT;

	list_del(&node->list);
	ralink_acl_v1_rebuild(priv);
	ralink_acl_v1_free_node(node);

	return 0;
}

static int ralink_acl_v1_replace(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie, u32 pref, bool nft,
		      const struct ralink_acl_v1_rule *conditions, unsigned int n,
		      enum ralink_acl_v1_action action, u8 up)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	struct ralink_acl_v1_node *old, *node;

	if (!acl || !acl->initialized)
		return -EINVAL;

	old = ralink_acl_v1_find(acl, owner, cookie);
	if (!old)
		return -ENOENT;

	node = ralink_acl_v1_new_node(owner, cookie, pref, nft, conditions, n, action, up);
	if (IS_ERR(node))
		return PTR_ERR(node);

	if (ralink_acl_v1_used(acl) - old->nentries + node->nentries >
	    RALINK_ACL_V1_CAPACITY) {
		ralink_acl_v1_free_node(node);
		return -ENOSPC;
	}

	if (old->nft == nft && (nft || old->pref == pref)) {
		/* Replacement retains its position among equal preferences. */
		list_replace(&old->list, &node->list);
	} else {
		list_del(&old->list);
		ralink_acl_v1_link(acl, node);
	}
	ralink_acl_v1_rebuild(priv);
	ralink_acl_v1_free_node(old);

	return 0;
}

static int ralink_acl_v1_init(struct ralink_fe_priv *priv)
{
	struct ralink_acl_v1_state *acl;

	BUILD_BUG_ON(2 * RALINK_ACL_V1_CAPACITY != 384);
	BUILD_BUG_ON(RALINK_ACL_POLICY_SLOTS != 512);
	if (WARN_ON_ONCE(ralink_acl_v1_layout.post_account.end !=
			 RALINK_ACL_POLICY_SLOTS))
		return -EINVAL;

	acl = devm_kzalloc(priv->dev, sizeof(*acl), GFP_KERNEL);
	if (!acl)
		return -ENOMEM;

	INIT_LIST_HEAD(&acl->rules);
	mutex_init(&acl->lock);

	/* Empty policy, with the meter/account partitions reserved. */
	ralink_acl_v1_set_range(priv, 0, 0);
	ralink_acl_v1_disable_aux(priv);

	/* Retain the earlier ACL priority configuration. */
	ralink_fe_w32(priv, RALINK_REG_UP_MAP_VPRI, 0x76543210);
	ralink_fe_m32(priv, RALINK_REG_UP_RES, RALINK_UP_AUP_MASK,
		      FIELD_PREP(RALINK_UP_AUP_MASK, 7));

	acl->initialized = true;
	priv->acl_v1 = acl;

	return 0;
}

/*
 * ACL-only mode still needs the FE v1 packet parser. Do not allocate a
 * FOE table or enable any of the NAT/FOE lookup functions. When the PPE
 * frontend is present, its existing start/stop owns this shared path.
 */
static void ralink_acl_v1_set_gdma_fwd(struct ralink_fe_priv *priv, bool enable)
{
	u32 val = enable ? RALINK_GDM_ALL_FRC_PPE : 0;

	ralink_fe_m32(priv, RALINK_REG_GDMA1_FWD_CFG, RALINK_GDM_ALL_FRC_MASK, val);
	if (priv->soc->num_gmacs > 1)
		ralink_fe_m32(priv, RALINK_REG_GDMA2_FWD_CFG,
			      RALINK_GDM_ALL_FRC_MASK, val);
}

static void ralink_acl_v1_start(struct ralink_fe_priv *priv)
{
	u32 val = RALINK_PPE_GLO_EN | FIELD_PREP(RALINK_PPE_RED_MODE_MASK, 1);

	if (!priv->acl_v1 || priv->ppe)
		return;

	ralink_acl_v1_set_gdma_fwd(priv, false);
	ralink_fe_m32(priv, RALINK_REG_PPE_FLOW_SET,
		      RALINK_PPE_FUC_FOE | RALINK_PPE_FMC_FOE | RALINK_PPE_FBC_FOE |
		      RALINK_PPE_IPV4_NAT_EN | RALINK_PPE_IPV4_NAPT_EN |
		      RALINK_PPE_IPV6_FOE_EN | RALINK_PPE_IPV6_PE_EN, 0);
	/* Do not regenerate the customer PCP on a transparent conduit. */
	if (!priv->esw || !priv->esw->passthrough)
		val |= RALINK_PPE_REG_VPRI;
	ralink_fe_m32(priv, RALINK_REG_PPE_GLO_CFG,
		      RALINK_PPE_GLO_EN | RALINK_PPE_RED_MODE_MASK | RALINK_PPE_REG_VPRI,
		      val);
	ralink_acl_v1_set_gdma_fwd(priv, true);
}

static void ralink_acl_v1_stop(struct ralink_fe_priv *priv)
{
	if (!priv->acl_v1 || priv->ppe)
		return;

	ralink_acl_v1_set_gdma_fwd(priv, false);
	ralink_fe_m32(priv, RALINK_REG_PPE_GLO_CFG, RALINK_PPE_GLO_EN, 0);
}

static void ralink_acl_v1_deinit(struct ralink_fe_priv *priv)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	struct ralink_acl_v1_node *node, *tmp;

	if (!acl)
		return;

	/* The FE has unregistered its netdevs and stopped the datapath. */
	ralink_acl_v1_set_range(priv, 0, 0);
	ralink_acl_v1_disable_aux(priv);
	ralink_fe_m32(priv, RALINK_REG_PPE_GLO_CFG,
		      RALINK_PPE_REG_VPRI | RALINK_PPE_ACL_PRI_EN, 0);
	list_for_each_entry_safe(node, tmp, &acl->rules, list) {
		list_del(&node->list);
		ralink_acl_v1_free_node(node);
	}

	acl->initialized = false;
	priv->acl_v1 = NULL;
}

struct ralink_acl_v1_flower {
	u8 ingress_port;
	u16 vid;
	bool match_vid;
	struct ralink_acl_v1_rule cond[RALINK_ACL_V1_MAX_CONDITIONS];
	unsigned int n;
	enum ralink_acl_v1_action action;
	u8 up;
};

static struct ralink_acl_v1_rule *ralink_acl_v1_flower_add(struct ralink_acl_v1_flower *f,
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

static bool ralink_acl_v1_prefix(const u8 *mask, unsigned int len, u8 *prefix)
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

static int ralink_acl_v1_flower_parse(struct flow_rule *rule,
				  struct ralink_acl_v1_flower *f)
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
	r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L2, RALINK_ACL_V1_L2_OTHER);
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
			r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L4,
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
			r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L2,
						 RALINK_ACL_V1_L2_SMAC);
			if (!r)
				return -ENOSPC;
			ether_addr_copy(r->key.mac, eth.key->src);
		}
		if (!is_zero_ether_addr(eth.mask->dst)) {
			if (!is_broadcast_ether_addr(eth.mask->dst))
				return -EOPNOTSUPP;
			r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L2,
						 RALINK_ACL_V1_L2_DMAC);
			if (!r)
				return -ENOSPC;
			ether_addr_copy(r->key.mac, eth.key->dst);
		}
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		flow_rule_match_ipv4_addrs(rule, &ip4);

		if (!ralink_acl_v1_prefix((const u8 *)&ip4.mask->src, 4, &prefix))
			return -EOPNOTSUPP;
		if (prefix) {
			r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L3,
						 RALINK_ACL_V1_L3_SIP);
			if (!r)
				return -ENOSPC;
			r->key.l3_ip.addr = ntohl(ip4.key->src);
			r->key.l3_ip.prefix_len = prefix;
			r->key.l3_ip.ipv4 = true;
		}
		if (!ralink_acl_v1_prefix((const u8 *)&ip4.mask->dst, 4, &prefix))
			return -EOPNOTSUPP;
		if (prefix) {
			r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L3,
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
			r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L3,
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
			r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L4,
						 RALINK_ACL_V1_L4_SPORT);
			if (!r)
				return -ENOSPC;
			r->key.l4.start = ntohs(ports.key->src);
			r->key.l4.end = r->key.l4.start;
			r->key.l4.proto = proto == IPPROTO_TCP ?
				RALINK_ACL_V1_L4_TCP : RALINK_ACL_V1_L4_UDP;
		}
		if (ports.mask->dst) {
			r = ralink_acl_v1_flower_add(f, RALINK_ACL_V1_L4,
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
static int ralink_acl_v1_domain(struct ralink_port *port,
				struct ralink_acl_v1_flower *f)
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

static int ralink_acl_v1_flower_owner(struct ralink_fe_priv *priv,
				  struct net_device *owner,
				  struct ralink_port *port, bool nft,
				  struct flow_cls_offload *cls)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	struct ralink_acl_v1_flower f = {};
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
		err = ralink_acl_v1_domain(port, &f);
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
	err = ralink_acl_v1_flower_parse(rule, &f);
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

static bool ralink_acl_v1_supported(struct ralink_port *port)
{
	struct ralink_acl_v1_flower fdom = {};

	return port->fe->acl_v1 &&
	       !ralink_acl_v1_domain(port, &fdom);
}

static int ralink_acl_v1_flower(struct ralink_port *port,
			       struct flow_cls_offload *cls, bool nft)
{
	return ralink_acl_v1_flower_owner(port->fe, port->ndev,
					port, nft, cls);
}

#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
struct ralink_acl_v1_indr {
	struct ralink_fe_priv *priv;
	struct net_device *dev;
	bool nft;
};

static LIST_HEAD(ralink_fe_indr_block_list);

static int ralink_acl_v1_indr_flower(enum tc_setup_type type,
				   void *type_data, void *cb_priv)
{
	struct ralink_acl_v1_indr *ctx = cb_priv;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	return ralink_acl_v1_flower_owner(ctx->priv, ctx->dev, NULL,
					 ctx->nft, type_data);
}

static void ralink_acl_v1_indr_release(void *cb_priv)
{
	struct ralink_acl_v1_indr *ctx = cb_priv;

	dev_put(ctx->dev);
	kfree(ctx);
}

static int ralink_acl_v1_indr_cb(struct net_device *dev, struct Qdisc *sch,
			void *cb_priv, enum tc_setup_type type,
			void *type_data, void *data,
			void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct ralink_fe_priv *priv = cb_priv;
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *block_cb;
	struct ralink_acl_v1_indr *ctx;
	u16 vid;

	if (!dev || !netif_is_bridge_master(dev) || type != TC_SETUP_BLOCK ||
	    !f || f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &ralink_fe_indr_block_list;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (f->block_shared || ralink_esw_acl_bridge_vid(priv, dev, &vid))
			return -EOPNOTSUPP;
		if (flow_block_cb_is_busy(ralink_acl_v1_indr_flower, data,
					  &ralink_fe_indr_block_list))
			return -EBUSY;
		ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
		if (!ctx)
			return -ENOMEM;
		ctx->priv = priv;
		ctx->dev = dev;
		ctx->nft = !sch;
		dev_hold(dev);
		block_cb = flow_indr_block_cb_alloc(ralink_acl_v1_indr_flower, data,
				ctx, ralink_acl_v1_indr_release, f, dev, sch, data,
				priv, cleanup);
		if (IS_ERR(block_cb)) {
			ralink_acl_v1_indr_release(ctx);
			return PTR_ERR(block_cb);
		}
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &ralink_fe_indr_block_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, ralink_acl_v1_indr_flower, data);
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

static int ralink_acl_v1_register_indr(struct ralink_fe_priv *priv)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	int err;

	if (!acl || !priv->esw || priv->esw->passthrough)
		return 0;

	err = flow_indr_dev_register(ralink_acl_v1_indr_cb, priv);
	if (!err)
		acl->indr_registered = true;

	return err;
}

static void ralink_acl_v1_unregister_indr(struct ralink_fe_priv *priv)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;

	if (!acl || !acl->indr_registered)
		return;

	flow_indr_dev_unregister(ralink_acl_v1_indr_cb, priv,
				 ralink_acl_v1_indr_release);

	acl->indr_registered = false;
}

static void ralink_acl_v1_bridge_refresh(struct ralink_fe_priv *priv)
{
	struct ralink_acl_v1_state *acl = priv->acl_v1;
	struct ralink_acl_v1_node *node;
	bool changed = false;

	if (!acl)
		return;

	mutex_lock(&acl->lock);

	list_for_each_entry(node, &acl->rules, list) {
		u16 vid, flags, next;
		bool suspended;

		if (!netif_is_bridge_master(node->owner))
			continue;

		suspended = ralink_esw_acl_bridge_vid(priv,
						    node->owner, &vid) != 0;
		if (node->suspended != suspended) {
			node->suspended = suspended;
			changed = true;
		}

		if (suspended)
			continue;

		flags = le16_to_cpu(node->entries[0].payload.l2_other.flags_vid);
		next = (flags & ~RALINK_ACL_L2_VID) |
		       FIELD_PREP(RALINK_ACL_L2_VID, vid);

		if (flags != next) {
			node->entries[0].payload.l2_other.flags_vid =
				cpu_to_le16(next);
			changed = true;
		}
	}

	if (changed)
		ralink_acl_v1_rebuild(priv);

	mutex_unlock(&acl->lock);
}

static bool ralink_acl_v1_port_has_rules(struct ralink_port *port)
{
	struct ralink_acl_v1_state *acl = port->fe->acl_v1;
	struct ralink_acl_v1_node *rule;
	bool found = false;

	if (!acl)
		return false;

	mutex_lock(&acl->lock);

	list_for_each_entry(rule, &acl->rules, list) {
		if (rule->owner == port->ndev) {
			found = true;
			break;
		}
	}

	mutex_unlock(&acl->lock);

	return found;
}
#endif

const struct ralink_acl_ops ralink_acl_v1_ops = {
	.init			= ralink_acl_v1_init,
	.deinit			= ralink_acl_v1_deinit,
	.start			= ralink_acl_v1_start,
	.stop			= ralink_acl_v1_stop,

	.supported		= ralink_acl_v1_supported,
	.flower			= ralink_acl_v1_flower,

#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	.register_indr		= ralink_acl_v1_register_indr,
	.unregister_indr	= ralink_acl_v1_unregister_indr,
	.bridge_refresh	= ralink_acl_v1_bridge_refresh,
	.port_has_rules	= ralink_acl_v1_port_has_rules,
#endif
};
