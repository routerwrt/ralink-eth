/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RALINK_PPE_H
#define _RALINK_PPE_H

#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rhashtable.h>
#include <linux/spinlock.h>
#include <linux/types.h>

struct net_device;
struct sk_buff;
struct ralink_fe_priv;
struct ralink_ppe;

struct ralink_ppe_offload_ops;

struct ralink_ppe_ops {
	int (*init)(struct ralink_ppe *ppe);
	void (*deinit)(struct ralink_ppe *ppe);

	int (*start)(struct ralink_ppe *ppe);
	void (*stop)(struct ralink_ppe *ppe);

	const struct ralink_ppe_offload_ops *offload;

	size_t foe_entry_size;

	u8 cpu_reason_unbind_rate;
	u8 cpu_reason_keepalive;
	u8 cpu_reason_force_cpu;
};

struct ralink_ppe {
	struct device *dev;
	struct ralink_fe_priv *fe;
	void __iomem *base;

	const struct ralink_ppe_ops *ops;

	void *foe_table;
	dma_addr_t foe_phys;
	u32 foe_entries;
	size_t foe_entry_size;

	/*
	 * Serializes direct manipulation of hardware-visible FOE entries.
	 */
	spinlock_t lock;
	/*
	 * Linux-authorized offload flows.
	 *
	 * flow_table:
	 *	flow cookie -> ralink_flow_entry
	 *
	 * flow_tuple_table:
	 *	exact learned IPv4 5-tuple -> ralink_flow_entry
	 */
	struct rhashtable flow_table;
	struct rhashtable flow_tuple_table;

	struct list_head flow_block_cb_list;
	struct mutex flow_lock;
};

static inline u32 ralink_ppe_r32(struct ralink_ppe *ppe, u32 reg)
{
	return readl(ppe->base + reg);
}

static inline void ralink_ppe_w32(struct ralink_ppe *ppe, u32 reg, u32 val)
{
	writel(val, ppe->base + reg);
}

void ralink_ppe_m32(struct ralink_ppe *ppe, u32 reg, u32 mask, u32 val);

int ralink_ppe_init(struct ralink_fe_priv *priv);
int ralink_ppe_start(struct ralink_ppe *ppe);
void ralink_ppe_stop(struct ralink_ppe *ppe);
void ralink_ppe_deinit(struct ralink_ppe *ppe);

#if IS_ENABLED(CONFIG_RALINK_FE_PPE)
int ralink_ppe_setup_tc(struct ralink_ppe *ppe, void *type_data);

#else
static inline int
ralink_ppe_setup_tc(struct ralink_ppe *ppe, void *type_data)
{
	return -EOPNOTSUPP;
}
#endif

bool ralink_ppe_offload_check(struct ralink_ppe *ppe, u16 foe,
			  u8 reason, struct sk_buff *skb);

#ifdef CONFIG_RALINK_FE_PPE_V1
extern const struct ralink_ppe_ops ralink_ppe_v1_ops;
#define RALINK_PPE_V1_OPS	(&ralink_ppe_v1_ops)
#else
#define RALINK_PPE_V1_OPS	NULL
#endif

#ifdef CONFIG_RALINK_FE_PPE_V2
extern const struct ralink_ppe_ops ralink_ppe_v2_ops;
#define RALINK_PPE_V2_OPS	(&ralink_ppe_v2_ops)
#else
#define RALINK_PPE_V2_OPS	NULL
#endif

#endif /* _RALINK_PPE_H */
