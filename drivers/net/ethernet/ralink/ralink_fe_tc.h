/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RALINK_FE_TC_H
#define _RALINK_FE_TC_H

#include <linux/netdevice.h>

int ralink_fe_setup_tc(struct net_device *dev,
                       enum tc_setup_type type, void *type_data);

#endif
