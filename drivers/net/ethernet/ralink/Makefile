obj-$(CONFIG_NET_RALINK) += ralink-fe.o

ralink-fe-y := ralink_fe.o ralink_gmac.o ralink_fe_ethtool.o ralink_fe_tc.o

ralink-fe-$(CONFIG_RALINK_FE_ESW) += ralink_esw.o
ralink-fe-$(CONFIG_RALINK_ESW_SWITCHDEV) += ralink_esw_switchdev.o

ralink-fe-$(CONFIG_RALINK_FE_GSW) += ralink_gsw.o
ralink-fe-$(CONFIG_RALINK_GSW_SWITCHDEV) += ralink_gsw_switchdev.o

ralink-fe-$(CONFIG_RALINK_FE_ACL_V1) += ra_acl_v1.o
ralink-fe-$(CONFIG_RALINK_FE_ACL_V2) += ra_acl_v2.o

ralink-fe-$(CONFIG_RALINK_FE_PPE) += ra_ppe.o
ralink-fe-$(CONFIG_RALINK_FE_PPE) += ra_ppe_offload.o

ralink-fe-$(CONFIG_RALINK_FE_PPE_V1) += ra_ppe_v1.o
ralink-fe-$(CONFIG_RALINK_FE_PPE_V1) += ra_ppe_v1_offload.o

ralink-fe-$(CONFIG_RALINK_FE_PPE_V2) += ra_ppe_v2.o
ralink-fe-$(CONFIG_RALINK_FE_PPE_V2) += ra_ppe_v2_offload.o
