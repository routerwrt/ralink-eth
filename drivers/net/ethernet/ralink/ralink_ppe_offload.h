/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RALINK_PPE_OFFLOAD_H
#define _RALINK_PPE_OFFLOAD_H

#include <linux/etherdevice.h>
#include <linux/in6.h>
#include <linux/rhashtable.h>
#include <linux/rcupdate.h>

#include <net/flow_offload.h>

struct ralink_ppe;

/*
 * Keep the generic flow key independent of a PPE descriptor format.
 *
 * The complete object is used as an rhashtable key, so all fields,
 * including unused address-union bytes and pad, must be initialized.
 */
union ralink_flow_addr {
	__be32 ipv4;
	struct in6_addr ipv6;
};

struct ralink_flow_key {
	__be16 n_proto;
	u8 ip_proto;
	u8 pad;

	__be16 src_port;
	__be16 dst_port;

	union ralink_flow_addr src;
	union ralink_flow_addr dst;
};

/*
 * Hardware-independent software flow state.
 *
 * PPE-generation-specific flow objects must embed this as their first
 * member. This permits the generic layer to own rhashtable and RCU
 * lifetime management while the implementation attaches its private
 * hardware template after it.
 */
struct ralink_flow_entry {
	struct rhash_head cookie_node;
	struct rhash_head tuple_node;
	struct rcu_head rcu;

	unsigned long cookie;
	struct ralink_flow_key key;
	/* Out dev is used for packets via the CPU */
	struct net_device *out_dev;
	/*
	 * Hardware flow-table association.
	 *
	 * The interpretation of the index is implementation-specific, but
	 * its lifetime semantics are common.
	 */
	u16 hash;
	bool hash_valid;

	/* Protected by ppe->lock. */
	bool dead;

	unsigned long lastused;
};

/*
 * Logical VLAN operations requested by flower.
 *
 * These are deliberately not converted into PPE INSERT/DELETE/MODIFY
 * semantics here. Each PPE generation performs that translation.
 */
struct ralink_flow_vlan {
	bool push;
	bool pop;

	__be16 push_proto;
	u16 push_vid;
	u8 push_prio;
};

/*
 * Logical PPPoE operation requested by flower.
 *
 * Do not infer an implicit PPE DELETE operation when push is false.
 * That is a hardware-generation policy decision.
 */
struct ralink_flow_pppoe {
	bool push;
	u16 sid;
};

/*
 * Logical flow produced from the flower rule.
 *
 * This structure describes what Linux asked for. It must not contain
 * PPEv1/PPEv2 descriptor fields, destination-port encoding, VLAN slots,
 * FOE packet types, or similar hardware representation.
 */
struct ralink_flow_data {
	struct ethhdr eth;

	__be16 n_proto;
	u8 l4proto;

	/*
	 * Original layer-3 tuple.
	 *
	 * For IPv4 only .ipv4 is significant.
	 * For IPv6 the complete .ipv6 member is significant.
	 */
	union ralink_flow_addr src_addr;
	union ralink_flow_addr dst_addr;

	/*
	 * Rewritten layer-3 tuple.
	 *
	 * Initialized from the original tuple before action parsing.
	 */
	union ralink_flow_addr new_src_addr;
	union ralink_flow_addr new_dst_addr;

	__be16 src_port;
	__be16 dst_port;

	__be16 new_src_port;
	__be16 new_dst_port;

	struct net_device *out_dev;

	struct ralink_flow_vlan vlan;
	struct ralink_flow_pppoe pppoe;
};

struct ralink_ppe_offload_ops {
	int (*prepare)(struct ralink_ppe *ppe,
		       struct flow_cls_offload *f,
		       const struct ralink_flow_data *data,
		       struct ralink_flow_entry **flow);
	void (*remove)(struct ralink_ppe *ppe,
		       struct ralink_flow_entry *entry);
	bool (*check)(struct ralink_ppe *ppe, u16 foe,
		      u8 reason, struct sk_buff *skb);
};

extern const struct ralink_ppe_offload_ops ralink_ppe_v1_offload_ops;
extern const struct ralink_ppe_offload_ops ralink_ppe_v2_offload_ops;

int ralink_ppe_setup_tc_block(struct ralink_ppe *ppe,
			  struct flow_block_offload *f);

int ralink_ppe_offload_init(struct ralink_ppe *ppe);
void ralink_ppe_offload_reset(struct ralink_ppe *ppe);
void ralink_ppe_offload_deinit(struct ralink_ppe *ppe);

struct ralink_flow_entry *
ralink_ppe_flow_lookup_cookie(struct ralink_ppe *ppe, unsigned long cookie);

struct ralink_flow_entry *
ralink_ppe_flow_lookup_tuple(struct ralink_ppe *ppe,
			 const struct ralink_flow_key *key);

#endif /* _RALINK_PPE_OFFLOAD_H */
