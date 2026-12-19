/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RALINK_FE_TC_H
#define _RALINK_FE_TC_H

#include <linux/netdevice.h>

struct ralink_fe_priv;

int ralink_fe_tc_init(struct ralink_fe_priv *priv);
void ralink_fe_tc_deinit(struct ralink_fe_priv *priv);

int ralink_fe_setup_tc(struct net_device *dev,
			enum tc_setup_type type, void *type_data);

#endif /* _RALINK_FE_TC_H */
