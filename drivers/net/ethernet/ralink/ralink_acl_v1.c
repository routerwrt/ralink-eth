// SPDX-License-Identifier: GPL-2.0-only
/* Ralink FE v1 pre-ACL; independent of the FOE/NAT table. */
#include <linux/bits.h>
#include <linux/bitfield.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/build_bug.h>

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
	.post_account = { .start = 480, .end = 512 },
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

	static_assert(sizeof(struct ralink_acl_v1_entry) == RALINK_ACL_ENTRY_SIZE);
	static_assert(__alignof__(struct ralink_acl_v1_entry) >= 4);
	static_assert(sizeof(struct ralink_acl_v1_hw_l2_other) == 6);
	static_assert(sizeof(struct ralink_acl_v1_hw_l3_ip) == 6);
	static_assert(sizeof(struct ralink_acl_v1_hw_l3_qos) == 6);
	static_assert(sizeof(struct ralink_acl_v1_hw_l4) == 6);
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
void ralink_acl_v1_rebuild(struct ralink_fe_priv *priv)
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

int ralink_acl_v1_insert(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie, u32 pref, bool nft,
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

int ralink_acl_v1_delete(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie)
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

int ralink_acl_v1_replace(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie, u32 pref, bool nft,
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

int ralink_acl_v1_init(struct ralink_fe_priv *priv)
{
	struct ralink_acl_v1_state *acl;

	if (!priv->soc->has_acl_v1)
		return 0;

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

void ralink_acl_v1_start(struct ralink_fe_priv *priv)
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

void ralink_acl_v1_stop(struct ralink_fe_priv *priv)
{
	if (!priv->acl_v1 || priv->ppe)
		return;

	ralink_acl_v1_set_gdma_fwd(priv, false);
	ralink_fe_m32(priv, RALINK_REG_PPE_GLO_CFG, RALINK_PPE_GLO_EN, 0);
}

void ralink_acl_v1_deinit(struct ralink_fe_priv *priv)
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
