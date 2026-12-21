/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RALINK_ESW_H_
#define _RALINK_ESW_H_

#include <linux/bitfield.h>
#include <linux/errno.h>
#include <linux/bits.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/io.h>
#include <linux/phy.h>

#define RALINK_ESW_MDIO_TIMEOUT_US		1000
#define RALINK_ESW_ATU_TIMEOUT_US		4000

#define RALINK_ESW_NUM_PORTS			7

#define RALINK_ESW_MAX_FRAME_LEN 1536

#define RALINK_ESW_MAX_MTU \
	(RALINK_ESW_MAX_FRAME_LEN - ETH_HLEN - VLAN_HLEN - ETH_FCS_LEN)

#define RALINK_ESW_NUM_VLANS			16
#define RALINK_ESW_VID_NONE			0

#define RALINK_ESW_ISR				0x0000
#define RALINK_ESW_IMR				0x0004
#define   RALINK_ESW_PORT_ST_CHG		BIT(26)

#define RALINK_ESW_FCT0				0x0008
#define RALINK_ESW_FCT1				0x000c
#define RALINK_ESW_PFC0				0x0010
#define RALINK_ESW_PFC2				0x0018

#define RALINK_ESW_FC_RLS_TH			GENMASK(31, 24)
#define RALINK_ESW_FC_SET_TH			GENMASK(23, 16)
#define RALINK_ESW_DROP_RLS_TH			GENMASK(15, 8)
#define RALINK_ESW_DROP_SET_TH			GENMASK(7, 0)

#define RALINK_ESW_PORT_TH			GENMASK(7, 0)

#define RALINK_ESW_MTCC_LMT			GENMASK(27, 24)
#define RALINK_ESW_TURN_OFF_FC			GENMASK(23, 16)
#define RALINK_ESW_WRR_VO			GENMASK(15, 12)
#define RALINK_ESW_WRR_CL			GENMASK(11, 8)
#define RALINK_ESW_WRR_BE			GENMASK(7, 4)
#define RALINK_ESW_WRR_BK			GENMASK(3, 0)

#define RALINK_ESW_MIN_VO			GENMASK(31, 24)
#define RALINK_ESW_MIN_CL			GENMASK(23, 16)
#define RALINK_ESW_MIN_BE			GENMASK(15, 8)
#define RALINK_ESW_MIN_BK			GENMASK(7, 0)



#define RALINK_ESW_PCR0				0x00c0
#define   RALINK_ESW_PCR0_PHY_ADDR		GENMASK(4, 0)
#define   RALINK_ESW_PCR0_PHY_REG		GENMASK(12, 8)
#define   RALINK_ESW_PCR0_WT_PHY_CMD		BIT(13)
#define   RALINK_ESW_PCR0_RD_PHY_CMD		BIT(14)
#define   RALINK_ESW_PCR0_WT_DATA		GENMASK(31, 16)

#define RALINK_ESW_PCR1				0x00c4
#define   RALINK_ESW_PCR1_WT_DONE		BIT(0)
#define   RALINK_ESW_PCR1_RD_RDY		BIT(1)
#define   RALINK_ESW_PCR1_RD_DATA		GENMASK(31, 16)

#define RALINK_ESW_FPA				0x0084
#define   RALINK_ESW_FPA_FORCE_MODE_SHIFT	27
#define   RALINK_ESW_FPA_FORCE_LNK_SHIFT	22
#define   RALINK_ESW_FPA_FORCE_XFC_SHIFT	16
#define   RALINK_ESW_FPA_FORCE_DPX_SHIFT	8
#define   RALINK_ESW_FPA_FORCE_SPD_SHIFT	0

#define RALINK_ESW_FPA1				0x00c8
#define   RALINK_ESW_FPA1_FORCE_LNK0		BIT(12)
#define   RALINK_ESW_FPA1_FORCE_LNK1		BIT(13)
#define   RALINK_ESW_FPA1_FORCE_EN0		BIT(10)
#define   RALINK_ESW_FPA1_FORCE_EN1		BIT(11)
#define   RALINK_ESW_FPA1_FORCE_DPX0		BIT(4)
#define   RALINK_ESW_FPA1_FORCE_DPX1		BIT(5)
#define   RALINK_ESW_FPA1_FORCE_XFC0_SHIFT	6
#define   RALINK_ESW_FPA1_FORCE_XFC1_SHIFT	8
#define   RALINK_ESW_FPA1_FORCE_SPD0_SHIFT	0
#define   RALINK_ESW_FPA1_FORCE_SPD1_SHIFT	2
#define   RALINK_ESW_FPA1_FORCE_XFC0		GENMASK(7, 6)
#define   RALINK_ESW_FPA1_FORCE_XFC1		GENMASK(9, 8)
#define   RALINK_ESW_FPA1_FORCE_SPD0		GENMASK(1, 0)
#define   RALINK_ESW_FPA1_FORCE_SPD1		GENMASK(3, 2)

#define RALINK_ESW_POA				0x0080
#define   RALINK_ESW_POA_LINK_SHIFT		25

#define RALINK_ESW_POC0				0x0090
#define   RALINK_ESW_POC0_DIS_PORT_SHIFT	23
#define   RALINK_ESW_POC0_DIS_PORT_MASK		GENMASK(29, 23)

#define RALINK_ESW_PFC1				0x0014
#define   RALINK_ESW_PFC1_CPU_USE_Q1_EN		BIT(31)
#define   RALINK_ESW_PFC1_EN_TOS		GENMASK(30, 24)
#define   RALINK_ESW_PFC1_EN_TOS_SHIFT		24
#define   RALINK_ESW_PFC1_EN_VLAN		GENMASK(22, 16)
#define   RALINK_ESW_PFC1_EN_VLAN_SHIFT		16
#define   RALINK_ESW_PFC1_PRIORITY_OPTION	BIT(15)
#define   RALINK_ESW_PFC1_IGMP_SNOOP		BIT(14)

#define   RALINK_ESW_PFC1_PORT_PRI_SHIFT(port)	((port) * 2)
#define   RALINK_ESW_PFC1_PORT_PRI_MASK(port)	\
	(0x3u << RALINK_ESW_PFC1_PORT_PRI_SHIFT(port))
#define   RALINK_ESW_PFC1_PORT_PRI_VAL(port, pri) \
	((u32)(pri) << RALINK_ESW_PFC1_PORT_PRI_SHIFT(port))

#define RALINK_ESW_PFC1_EN_VLAN_BIT(port) \
	BIT(RALINK_ESW_PFC1_EN_VLAN_SHIFT + (port))

#define RALINK_ESW_PFC1_EN_TOS_BIT(port) \
	BIT(RALINK_ESW_PFC1_EN_TOS_SHIFT + (port))

#define RALINK_ESW_SOCPC			0x008c
#define   RALINK_ESW_SOCPC_CRC_PADDING		BIT(25)
#define   RALINK_ESW_SOCPC_CPU_SELECTION	GENMASK(24, 23)
#define   RALINK_ESW_SOCPC_DISBC2CPU		GENMASK(22, 16)
#define   RALINK_ESW_SOCPC_DISMC2CPU		GENMASK(14, 8)
#define   RALINK_ESW_SOCPC_DISUN2CPU		GENMASK(6, 0)

#define   RALINK_ESW_SOCPC_DISUN2CPU_SHIFT	0
#define   RALINK_ESW_SOCPC_DISMC2CPU_SHIFT	8
#define   RALINK_ESW_SOCPC_DISBC2CPU_SHIFT	16

#define RALINK_ESW_SOCPC_DISUN2CPU_BIT(port) \
	BIT(RALINK_ESW_SOCPC_DISUN2CPU_SHIFT + (port))

#define RALINK_ESW_SOCPC_DISMC2CPU_BIT(port) \
	BIT(RALINK_ESW_SOCPC_DISMC2CPU_SHIFT + (port))

#define RALINK_ESW_SOCPC_DISBC2CPU_BIT(port) \
	BIT(RALINK_ESW_SOCPC_DISBC2CPU_SHIFT + (port))

#define RALINK_ESW_SGC				0x009c
#define   RALINK_ESW_SGC_BKOFF_ALG		BIT(30)
#define   RALINK_ESW_SGC_LEN_ERR_CHK		BIT(29)
#define   RALINK_ESW_SGC_IP_MULT_RULE		GENMASK(28, 27)
#define   RALINK_ESW_SGC_RMC_RULE		GENMASK(26, 25)
#define   RALINK_ESW_SGC_LED_FLASH_TIME		GENMASK(24, 23)
#define   RALINK_ESW_SGC_BISH_TH		GENMASK(22, 21)
#define   RALINK_ESW_SGC_BISH_DIS		BIT(20)
#define   RALINK_ESW_SGC_BP_MODE		GENMASK(19, 18)
#define   RALINK_ESW_SGC_DISMII_WAS_TX		GENMASK(17, 16)
#define   RALINK_ESW_SGC_BP_JAM_CNT		GENMASK(15, 12)
#define   RALINK_ESW_SGC_DIS_TX_BACKOFF		BIT(11)
#define   RALINK_ESW_SGC_ADDR_HASH_ALG		GENMASK(10, 9)
#define   RALINK_ESW_SGC_DIS_PKT_TX_ABORT	BIT(8)
#define   RALINK_ESW_SGC_PKT_MAX_LEN		GENMASK(7, 6)
#define   RALINK_ESW_SGC_BC_STORM_PROT		GENMASK(5, 4)
#define   RALINK_ESW_SGC_AGING_INTERVAL		GENMASK(3, 0)

#define RALINK_ESW_SGC2				0x00e4
#define   RALINK_ESW_SGC2_P6_RXFC_QUE_EN	BIT(31)
#define   RALINK_ESW_SGC2_P6_TXFC_WL_EN		BIT(30)
#define   RALINK_ESW_SGC2_LAN_PMAP		GENMASK(29, 24)
#define   RALINK_ESW_SGC2_LAN_PMAP_SHIFT	24
#define   RALINK_ESW_SGC2_TX_CPU_TPID_BIT_MAP	GENMASK(22, 16)
#define   RALINK_ESW_SGC2_P6_TXFC_QUE_EN	BIT(12)
#define   RALINK_ESW_SGC2_CPU_TPID_EN		BIT(10)
#define   RALINK_ESW_SGC2_DOUBLE_TAG_EN		GENMASK(6, 0)

#define RALINK_ESW_SGC2_LAN_PMAP_BIT(port) \
	BIT(RALINK_ESW_SGC2_LAN_PMAP_SHIFT + (port))

#define RALINK_ESW_SGC2_DOUBLE_TAG_EN_BIT(port) BIT(port)

#define RALINK_ESW_POC1				0x0094
#define   RALINK_ESW_POC1_DIS_IPMC2CPU		GENMASK(29, 23)
#define   RALINK_ESW_POC1_BLOCKING		GENMASK(22, 16)
#define   RALINK_ESW_POC1_BLOCKING_SHIFT	16
#define   RALINK_ESW_POC1_DIS_LRNING		GENMASK(14, 8)
#define   RALINK_ESW_POC1_DIS_LRNING_SHIFT	8
#define   RALINK_ESW_POC1_SA_SECURE_PORT	GENMASK(6, 0)

#define RALINK_ESW_POC1_BLOCKING_BIT(port) \
	BIT(RALINK_ESW_POC1_BLOCKING_SHIFT + (port))

#define RALINK_ESW_POC1_DIS_LRNING_BIT(port) \
	BIT(RALINK_ESW_POC1_DIS_LRNING_SHIFT + (port))

#define RALINK_ESW_POC2				0x0098
#define   RALINK_ESW_POC2_MLD2CPU_EN		BIT(25)
#define   RALINK_ESW_POC2_IPV6_MULT_RULE	GENMASK(24, 23)
#define   RALINK_ESW_POC2_DIS_UC_PAUSE		GENMASK(22, 16)
#define   RALINK_ESW_POC2_PER_VLAN_UNTAG_EN	BIT(15)
#define   RALINK_ESW_POC2_ENAGING		GENMASK(14, 8)
#define   RALINK_ESW_POC2_UNTAG_EN		GENMASK(6, 0)

#define RALINK_ESW_POC2_UNTAG_EN_BIT(port)	BIT(port)

#define RALINK_ESW_P0PC				0x00e8
#define RALINK_ESW_P01_ING_CTRL			0x011C
#define RALINK_ESW_P0_ING_THRES			0x0128
#define RALINK_ESW_P01_EG_CTRL			0x0140
#define RALINK_ESW_RL_TOKEN			GENMASK(9, 0)
#define RALINK_ESW_RL_TICK			GENMASK(11, 10)
#define RALINK_ESW_INGRESS_FLOW_CTRL		BIT(12)
#define RALINK_ESW_INGRESS_MGMT_BYPASS		BIT(13)
#define RALINK_ESW_INGRESS_CTRL			BIT(14)
#define RALINK_ESW_EGRESS_CTRL			BIT(12)
#define RALINK_ESW_INGRESS_FC_ON_THRES		GENMASK(15, 0)

#define RALINK_ESW_P0TPC			0x0150
#define RALINK_ESW_PCRI				0x014c

#define   RALINK_ESW_PKT_CNT_GOOD		GENMASK(15, 0)
#define   RALINK_ESW_PKT_CNT_BAD		GENMASK(31, 16)

#define   RALINK_ESW_PCRI_GOOD_PKT_REC(port)	BIT(port)
#define   RALINK_ESW_PCRI_BADD_PKT_REC(port)	BIT((port) + 8)
#define   RALINK_ESW_PCRI_TXOK_PKT_REC(port)	BIT((port) + 16)
#define   RALINK_ESW_PCRI_TCOL_PKT_REC(port)	BIT((port) + 24)

/* ATU / MAC table search & write */
#define RALINK_ESW_ATS				0x0024
#define   RALINK_ESW_ATS_AT_LKUP_IDLE		BIT(2)
#define   RALINK_ESW_ATS_SEARCH_NEXT_ADDR	BIT(1)
#define   RALINK_ESW_ATS_BEGIN_SEARCH_ADDR	BIT(0)

#define RALINK_ESW_ATS0				0x0028
#define   RALINK_ESW_ATS0_HASH_ADD_LU		GENMASK(31, 22)
#define   RALINK_ESW_ATS0_R_PORT_MAP		GENMASK(18, 12)
#define   RALINK_ESW_ATS0_R_VID			GENMASK(10, 7)
#define   RALINK_ESW_ATS0_R_AGE_FIELD		GENMASK(6, 4)
#define   RALINK_ESW_ATS0_R_MC_INGRESS		BIT(2)
#define   RALINK_ESW_ATS0_AT_TABLE_END		BIT(1)
#define   RALINK_ESW_ATS0_SEARCH_RDY		BIT(0)

#define RALINK_ESW_ATU_HASH_MASK		0x3ff

#define RALINK_ESW_ATS1				0x002c
#define RALINK_ESW_ATS2				0x0030

#define RALINK_ESW_WMAD0			0x0034
#define   RALINK_ESW_WMAD0_HASH_ADD_CFG		GENMASK(31, 22)
#define   RALINK_ESW_WMAD0_AT_CFG_IDLE		BIT(19)
#define   RALINK_ESW_WMAD0_W_PORT_MAP		GENMASK(18, 12)
#define   RALINK_ESW_WMAD0_W_INDEX		GENMASK(10, 7)
#define   RALINK_ESW_WMAD0_W_AGE_FIELD		GENMASK(6, 4)
#define   RALINK_ESW_WMAD0_W_MC_INGRESS		BIT(2)
#define   RALINK_ESW_WMAD0_W_MAC_DONE		BIT(1)
#define   RALINK_ESW_WMAD0_W_MAC_CMD		BIT(0)

#define RALINK_ESW_WMAD1			0x0038
#define RALINK_ESW_WMAD2			0x003c

#define RALINK_ESW_ATU_AGE_INVALID		0
#define RALINK_ESW_ATU_AGE_STATIC		7

/* Packed VLAN tables */
#define RALINK_ESW_PVIDC_BASE			0x0040
#define RALINK_ESW_VLANI_BASE			0x0050
#define RALINK_ESW_VMSC_BASE			0x0070
#define RALINK_ESW_VUB_BASE			0x0100

#define RALINK_ESW_TBL_PER_REG_2		2
#define RALINK_ESW_TBL_PER_REG_4		4

#define RALINK_ESW_TBL_WID_VID			12 /* 12 bits used */
#define RALINK_ESW_TBL_WID_MSC			8  /* port bitmap */
#define RALINK_ESW_TBL_WID_UTG			7  /* untag bitmap */

/* Packed lane helper (idx selects lane 0/1 within a 32-bit register) */
static inline u32 ralink_esw_tbl_reg(u32 base, u16 idx, u16 per_reg)
{
	return base + (idx / per_reg) * 4;
}

static inline u32 ralink_esw_tbl_mask(u16 idx, u16 per_reg, u16 width)
{
	u16 shift = (idx % per_reg) * width;

	return GENMASK(width - 1, 0) << shift;
}

/*
 * Each populated physical port permanently owns its matching VLAN slot.
 * Other ESW slots are available to bridge domains. CDM steering VIDs
 * are fixed independently of the ESW VLAN table.
 */
#define RALINK_ESW_CPU_PORT			6
#define RALINK_ESW_TPID_PORT_MASK		0x0007

#define RALINK_ESW_PRIVATE_VID_MIN		4080
#define RALINK_ESW_PORT_VID_BASE		4094
#define RALINK_ESW_BRIDGE_BASE			4088
#define RALINK_ESW_PORT_VID(p)			(RALINK_ESW_PORT_VID_BASE - (p))
#define RALINK_ESW_BRIDGE_VID(b)		(RALINK_ESW_BRIDGE_BASE - (b))
#define RALINK_ESW_VID_PORT(v)			(RALINK_ESW_PORT_VID_BASE - (v))
struct ralink_esw_switchdev;
struct ralink_fe_priv;
struct ralink_port;
struct device_node;
struct sk_buff;
struct net_device;
struct netlink_callback;

struct ralink_esw_soc_data {
	bool per_vlan_untag;
	bool has_tx_cntr;
	bool has_rate_limit;
};

struct ralink_esw {
	struct device				*dev;
	struct device_node			*np;
	void __iomem				*base;
	const struct ralink_esw_soc_data	*soc;
	struct mutex				reg_mutex;
	phy_interface_t				interface[RALINK_ESW_CPU_PORT];
	u8					user_port_mask;
	u8					cpu_port;
	u16					cpu_speed;
	bool					passthrough;
#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	struct ralink_esw_switchdev		*swdev;
	/* Zero: isolated, private VID: unaware, VLAN_N_VID: aware. */
	u16					bridge_vid[RALINK_ESW_CPU_PORT];
	/* Active shared slots: VID in low 16 bits, member mask above. */
	u32					rx_vlan[RALINK_ESW_NUM_VLANS];
	u8					trunk_ports;
#endif
};

void ralink_esw_rmw(struct ralink_esw *esw, u32 reg, u32 mask, u32 set);
void ralink_esw_vlan_write(struct ralink_esw *esw, int slot, u16 vid,
			   u8 members, u8 untag);
void ralink_esw_port_pvid_set(struct ralink_esw *esw, int port, u16 vid);

#if IS_ENABLED(CONFIG_RALINK_FE_ESW)
int ralink_esw_init(struct ralink_fe_priv *priv);

int ralink_esw_tx_prepare(struct ralink_port *port, struct sk_buff **pskb,
			  u32 *info4);

int ralink_esw_set_rate(struct ralink_port *port, bool ingress,
		        u64 rate, u32 burst);

static inline bool ralink_esw_rate_supported(struct ralink_esw *esw, u8 id)
{
	return esw && esw->soc->has_rate_limit &&
	       id < 5 && (esw->user_port_mask & BIT(id));
}

struct ralink_port *
ralink_esw_rx_slow(struct ralink_fe_priv *priv, struct sk_buff *skb);

static inline struct ralink_port *
ralink_esw_rx_port(struct ralink_fe_priv *priv, struct sk_buff *skb)
{
	struct vlan_ethhdr *vh = (void *)skb->data;
	struct ralink_port *port;
	u16 tpid = ntohs(vh->h_vlan_proto);
	u8 sp = tpid & RALINK_ESW_TPID_PORT_MASK;

	if (unlikely((tpid & ~RALINK_ESW_TPID_PORT_MASK) != ETH_P_8021Q))
		return NULL;

	if (!sp)
		return ralink_esw_rx_slow(priv, skb);

	port = READ_ONCE(priv->rx_ports[sp]);
	if (unlikely(!port || !READ_ONCE(port->active)))
		return NULL;

	memmove(skb->data + VLAN_HLEN, skb->data, 2 * ETH_ALEN);
	skb_pull(skb, VLAN_HLEN);

#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	skb->offload_fwd_mark = !!READ_ONCE(priv->esw->bridge_vid[sp]);
#endif

	return port;
}

#else
static inline int ralink_esw_init(struct ralink_fe_priv *priv)
{
	return -EOPNOTSUPP;
}

static inline struct ralink_port *
ralink_esw_rx_port(struct ralink_fe_priv *priv, struct sk_buff *skb)
{
	return NULL;
}

static inline int ralink_esw_tx_prepare(struct ralink_port *port,
					struct sk_buff **pskb, u32 *info4)
{
	return -EOPNOTSUPP;
}

static inline int ralink_esw_set_rate(struct ralink_port *port, bool ingress,
				     u64 rate, u32 burst)
{
	return -EOPNOTSUPP;
}

static inline bool ralink_esw_rate_supported(struct ralink_esw *esw, u8 id)
{
	return false;
}
#endif

#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
int ralink_esw_switchdev_init(struct ralink_fe_priv *priv);
void ralink_esw_switchdev_quiesce(struct ralink_fe_priv *priv);
int ralink_esw_acl_bridge_vid(struct ralink_fe_priv *priv,
			     struct net_device *bridge, u16 *vid);
int ralink_esw_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb,
		       struct net_device *dev, struct net_device *filter_dev,
		       int *idx);

struct ralink_port * ralink_esw_switchdev_rx(struct ralink_fe_priv *priv,
		       struct sk_buff *skb, u16 vid);

#else
static inline int ralink_esw_switchdev_init(struct ralink_fe_priv *priv)
{
	return 0;
}

static inline void ralink_esw_switchdev_quiesce(struct ralink_fe_priv *priv)
{
}
#endif

#endif /* _RALINK_ESW_H_ */
