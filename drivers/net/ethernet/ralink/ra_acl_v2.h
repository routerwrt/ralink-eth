/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RA_ACL_V2_H
#define _RA_ACL_V2_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct ralink_gsw;
struct ralink_port;
struct flow_cls_offload;

#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V2)
int ra_acl_v2_init(struct ralink_gsw *gsw);
bool ra_acl_v2_supported(struct ralink_gsw *gsw, u8 port);
int ra_acl_v2_flower(struct ralink_port *port, struct flow_cls_offload *cls);
#else
static inline int ra_acl_v2_init(struct ralink_gsw *gsw)
{
	return 0;
}
static inline bool ra_acl_v2_supported(struct ralink_gsw *gsw, u8 port)
{
	return false;
}
static inline int ra_acl_v2_flower(struct ralink_port *port,
				   struct flow_cls_offload *cls)
{
	return -EOPNOTSUPP;
}
#endif
#endif
