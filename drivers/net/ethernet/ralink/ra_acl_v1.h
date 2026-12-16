/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RA_ACL_V1_H
#define _RA_ACL_V1_H

#include <linux/bits.h>
#include <linux/if_ether.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct ralink_fe_priv;

/* PPEv1 shares 512 eight-byte policy entries between ACL/meter/account. */
#define RA_ACL_POLICY_SLOTS	512
#define RA_ACL_ENTRY_SIZE	8

/* All policy ranges use [start, end) indices. */
struct ra_acl_v1_range {
	u16 start;
	u16 end;
};

struct ra_acl_v1_layout {
	struct ra_acl_v1_range pre_acl;
	struct ra_acl_v1_range pre_meter;
	struct ra_acl_v1_range pre_account;
	struct ra_acl_v1_range post_meter;
	struct ra_acl_v1_range post_account;
};

enum ra_acl_v1_type {
	RA_ACL_V1_L2,
	RA_ACL_V1_L3,
	RA_ACL_V1_L4,
	RA_ACL_V1_PT,
};

enum ra_acl_v1_l2_dir {
	RA_ACL_V1_L2_OTHER,
	RA_ACL_V1_L2_DMAC,
	RA_ACL_V1_L2_SMAC,
	RA_ACL_V1_L2_SDMAC,
};

enum ra_acl_v1_l3_dir {
	RA_ACL_V1_L3_QOS,
	RA_ACL_V1_L3_DIP,
	RA_ACL_V1_L3_SIP,
	RA_ACL_V1_L3_SDIP,
};

enum ra_acl_v1_l4_dir {
	RA_ACL_V1_L4_ANY,
	RA_ACL_V1_L4_DPORT,
	RA_ACL_V1_L4_SPORT,
	RA_ACL_V1_L4_SDPORT,
};

enum ra_acl_v1_l4_proto {
	RA_ACL_V1_L4_IP_PROTO,
	RA_ACL_V1_L4_UDP,
	RA_ACL_V1_L4_TCP,
	RA_ACL_V1_L4_TCP_UDP,
};

enum ra_acl_v1_tcp_flag_op {
	RA_ACL_V1_TCP_EQ,
	RA_ACL_V1_TCP_NE,
	RA_ACL_V1_TCP_IN_SET,
	RA_ACL_V1_TCP_NOT_IN_SET,
};

enum ra_acl_v1_action {
	RA_ACL_V1_ACTION_PRIORITY,
	RA_ACL_V1_ACTION_ALLOW,
	RA_ACL_V1_ACTION_DROP,
};

/* Logical PPEv1 rules; these are not the hardware representation. */
struct ra_acl_v1_l2_other {
	u16 vid;
	u16 ethertype_or_ppp_proto;
	u16 pppoe_session;
	bool match_vid;
	bool match_special_tag;
	bool match_ethertype;
	bool match_pppoe;
};

struct ra_acl_v1_l3_ip {
	u32 addr;
	u8 prefix_len; /* IPv4 CIDR: 0 omits this condition */
	u8 range_mantissa; /* encoder-derived, not caller input */
	u8 range_exponent; /* encoder-derived, not caller input */
	u8 segment;
	bool ipv4;
};

struct ra_acl_v1_l3_qos {
	u8 tos_start;
	u8 tos_end;
	bool fragment_offset_zero;
	bool more_fragments;
	bool match_fragment_offset;
	bool match_more_fragments;
	bool ipv4;
};

struct ra_acl_v1_l4_ports {
	u16 start;
	u16 end;
	enum ra_acl_v1_l4_proto proto;
	u8 ip_proto;
	u8 tcp_flags;
	u8 tcp_mask;
	enum ra_acl_v1_tcp_flag_op tcp_op;
};

struct ra_acl_v1_rule {
	enum ra_acl_v1_type type;
	u8 dir;
	u8 ingress_port;
	bool equal;
	bool last;
	bool or_next;
	enum ra_acl_v1_action action;
	u8 up;
	union {
		u8 mac[ETH_ALEN];
		struct ra_acl_v1_l2_other l2_other;
		struct ra_acl_v1_l3_ip l3_ip;
		struct ra_acl_v1_l3_qos l3_qos;
		struct ra_acl_v1_l4_ports l4;
	} key;
};

/* Each logical rule compiles into one or more consecutive policy entries. */
#define RA_ACL_V1_CAPACITY 192
#define RA_ACL_V1_MAX_CONDITIONS 8

struct ra_acl_v1_node {
	struct list_head list;
	u64 cookie;
	u32 pref;
	struct net_device *owner;
	bool suspended;
	u8 nentries;
	struct ra_acl_v1_entry *entries;
};

struct ra_acl_v1_state {
	struct list_head rules;
	struct mutex lock;
	u16 end;
	u8 active;
	bool initialized;
};

/* SDK policy.h common_field: control byte (0), selector byte (1). */
#define RA_ACL_EE		BIT(0)
#define RA_ACL_FPP		BIT(1)
#define RA_ACL_FPN		GENMASK(4, 2)
#define RA_ACL_UP		GENMASK(7, 5)
#define RA_ACL_LOGIC		BIT(7) /* when EE=0 */
#define RA_ACL_MATCH		BIT(0)
#define RA_ACL_PN		GENMASK(3, 1)
#define RA_ACL_RT		GENMASK(5, 4)
#define RA_ACL_DIR		GENMASK(7, 6)

#define RA_ACL_FPN_PRIORITY	5
#define RA_ACL_FPN_ALLOW	4
#define RA_ACL_FPN_DROP		7

#define RA_ACL_PN_DONT_CARE	7

/* L2 OTHER payload: SDK 'v/s/e/p/vid' in first little-endian word. */
#define RA_ACL_L2_V		BIT(0)
#define RA_ACL_L2_S		BIT(1)
#define RA_ACL_L2_E		BIT(2)
#define RA_ACL_L2_P		BIT(3)
#define RA_ACL_L2_VID		GENMASK(15, 4)

/* L3 IP payload: address, then range mantissa/exponent/v4/segment. */
#define RA_ACL_L3_RANGE_M	GENMASK(7, 0)
#define RA_ACL_L3_RANGE_E	GENMASK(12, 8)
#define RA_ACL_L3_V4		BIT(13)
#define RA_ACL_L3_SEG		GENMASK(15, 14)

/* L3 QOS: first word carries TOS start/end; final word fragment flags. */
#define RA_ACL_L3_TOS_START	GENMASK(7, 0)
#define RA_ACL_L3_TOS_END	GENMASK(15, 8)
#define RA_ACL_L3_FOZ		BIT(4)
#define RA_ACL_L3_MF		BIT(5)
#define RA_ACL_L3_FOV		BIT(6)
#define RA_ACL_L3_MFV		BIT(7)
#define RA_ACL_L3_QOS_V4	BIT(13)

/* L4 final word: TCP flag operation/value/mask, protocol selector. */
#define RA_ACL_L4_TCP_FOP	GENMASK(1, 0)
#define RA_ACL_L4_TCP_F	GENMASK(7, 2)
#define RA_ACL_L4_TCP_FM	GENMASK(13, 8)
#define RA_ACL_L4_TU		GENMASK(15, 14)
#define RA_ACL_L4_IP_PROTO	GENMASK(7, 0)

/* Hardware payload views. Each is exactly six bytes. */
struct ra_acl_v1_hw_l2_other {
	__le16 flags_vid;
	__le16 ethertype_or_ppp_proto;
	__le16 pppoe_session;
} __packed;

struct ra_acl_v1_hw_l3_ip {
	__le32 addr;
	__le16 range_flags;
} __packed;

struct ra_acl_v1_hw_l3_qos {
	__le32 tos;
	__le16 frag_flags;
} __packed;

struct ra_acl_v1_hw_l4 {
	__le16 port_start;
	__le16 port_end;
	__le16 proto_flags;
} __packed;

struct ra_acl_v1_entry {
	u8 control;
	u8 selector;
	union {
		u8 raw[6];
		u8 mac[ETH_ALEN];
		struct ra_acl_v1_hw_l2_other l2_other;
		struct ra_acl_v1_hw_l3_ip l3_ip;
		struct ra_acl_v1_hw_l3_qos l3_qos;
		struct ra_acl_v1_hw_l4 l4;
	} payload;
} __packed __aligned(4);

void ra_acl_v1_rebuild(struct ralink_fe_priv *priv);
int ra_acl_v1_insert(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie, u32 pref,
			const struct ra_acl_v1_rule *conditions, unsigned int nconditions,
			enum ra_acl_v1_action action, u8 up);
int ra_acl_v1_delete(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie);
int ra_acl_v1_replace(struct ralink_fe_priv *priv, struct net_device *owner, u64 cookie, u32 pref,
			 const struct ra_acl_v1_rule *conditions, unsigned int nconditions,
			 enum ra_acl_v1_action action, u8 up);

#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V1)
int ra_acl_v1_init(struct ralink_fe_priv *priv);
void ra_acl_v1_deinit(struct ralink_fe_priv *priv);
void ra_acl_v1_start(struct ralink_fe_priv *priv);
void ra_acl_v1_stop(struct ralink_fe_priv *priv);
#else
static inline int ra_acl_v1_init(struct ralink_fe_priv *priv)
{
	return 0;
}

static inline void ra_acl_v1_deinit(struct ralink_fe_priv *priv) {}
static inline void ra_acl_v1_start(struct ralink_fe_priv *priv) {}
static inline void ra_acl_v1_stop(struct ralink_fe_priv *priv) {}
#endif

#endif
