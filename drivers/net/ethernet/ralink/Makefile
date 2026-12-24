obj-$(CONFIG_NET_RALINK) += ralink-eth.o

ralink-eth-y := ralink_fe.o ralink_fe_soc.o \
		ralink_fe_ethtool.o ralink_fe_tc.o

ralink-eth-$(CONFIG_RALINK_FE_GMAC) += ralink_gmac.o

ralink-eth-$(CONFIG_RALINK_FE_ESW) += ralink_esw.o
ralink-eth-$(CONFIG_RALINK_ESW_SWITCHDEV) += ralink_esw_switchdev.o
ralink-eth-$(CONFIG_RALINK_ESW_LEDS) += ralink_esw_leds.o

ralink-eth-$(CONFIG_RALINK_FE_GSW) += ralink_gsw.o
ralink-eth-$(CONFIG_RALINK_GSW_SWITCHDEV) += ralink_gsw_switchdev.o

ralink-eth-$(CONFIG_RALINK_FE_ACL_V1) += ralink_acl_v1.o
ralink-eth-$(CONFIG_RALINK_FE_ACL_V2) += ralink_acl_v2.o

ralink-eth-$(CONFIG_RALINK_FE_PPE) += ralink_ppe.o ralink_ppe_offload.o
ralink-eth-$(CONFIG_RALINK_FE_PPE_V1) += ralink_ppe_v1.o ralink_ppe_v1_offload.o
ralink-eth-$(CONFIG_RALINK_FE_PPE_V2) += ralink_ppe_v2.o ralink_ppe_v2_offload.o
