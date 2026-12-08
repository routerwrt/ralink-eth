#ifndef _RALINK_FE_TC_H
#define _RALINK_FE_TC_H

#include <linux/errno.h>
#include <linux/kconfig.h>

struct ralink_fe_priv;
struct net_device;

struct flow_block_offload;

#if IS_ENABLED(CONFIG_RALINK_FE_PPE_V1)
int ralink_fe_tc_setup_block(struct ra_ppe *ppe, struct net_device *dev,
			    struct flow_block_offload *f);
#else
static inline int
ralink_fe_tc_setup_block(struct ra_ppe *ppe,
			 struct net_device *dev,
			 struct flow_block_offload *f)
{
	return -EOPNOTSUPP;
}
#endif

#endif
