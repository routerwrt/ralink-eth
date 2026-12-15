/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RALINK_GSW_H_
#define _RALINK_GSW_H_

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/clk.h>
#include <linux/if_vlan.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/phy.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/if_ether.h>
#include <linux/errno.h>

struct ralink_fe_priv;
struct ralink_port;
struct ralink_gsw_switchdev;
struct netlink_callback;
struct sk_buff;
struct net_device;

#define RALINK_GSW_NUM_PORTS		8
#define RALINK_GSW_CPU_PORT		6
#define RALINK_GSW_PPE_PORT		7
#define RALINK_GSW_NUM_VLANS		16

#define RALINK_GSW_MAX_FRAME_LEN	1522
#define RALINK_GSW_MAX_MTU \
	(RALINK_GSW_MAX_FRAME_LEN - ETH_HLEN - VLAN_HLEN)

#define RALINK_GSW_PSC(p)		(RALINK_GSW_PORT_BASE(p) + 0x000c)
#define RALINK_PSC_SA_DIS		BIT(4)

/* ARL/global block */
#define RALINK_GSW_PFC			0x0004
#define RALINK_PFC_PPE_PORT		GENMASK(2, 0)
#define RALINK_PFC_PPE_EN		BIT(3)

#define RALINK_GSW_AGC			0x000c
#define RALINK_GSW_MFC			0x0010

#define RALINK_MFC_BC_FFP		GENMASK(31, 24)
#define RALINK_MFC_UNM_FFP		GENMASK(23, 16)
#define RALINK_MFC_UNU_FFP		GENMASK(15, 8)
#define RALINK_MFC_CPU_EN		BIT(7)
#define RALINK_MFC_CPU_PORT		GENMASK(6, 4)

#define RALINK_GSW_BPC			0x0024
#define RALINK_GSW_RGAC1		0x0028
#define RALINK_GSW_RGAC2		0x002c

#define RALINK_RMC_PORT_FW_LO		GENMASK(2, 0)
#define RALINK_RMC_EG_TAG_LO		GENMASK(8, 6)

#define RALINK_RMC_PORT_FW_HI		GENMASK(18, 16)
#define RALINK_RMC_EG_TAG_HI		GENMASK(24, 22)

#define RALINK_RMC_BPDU_FR_LO		BIT(9)
#define RALINK_RMC_BPDU_FR_HI		BIT(25)

#define RALINK_RMC_FW_CPU_ONLY		6
#define RALINK_RMC_TAG_CONSISTENT	1

/* Per-port rate limit control (Programming Guide, 358/359). */
#define RALINK_GSW_ERLCR(p)		(0x1040 + (p) * 0x100)
#define RALINK_GSW_IRLCR(p)		(0x1080 + (p) * 0x100)
#define RALINK_GSW_RL_EN		BIT(15)
#define RALINK_GSW_RL_EXP		GENMASK(11, 8)
#define RALINK_GSW_RL_MAN		GENMASK(6, 0)
#define RALINK_GSW_GERLCR		0x1f80
#define RALINK_GSW_GIRLCR		0x1ff0
#define RALINK_GSW_RL_MFRM_EX		BIT(9)
#define RALINK_GSW_RL_IPG_OP		BIT(8)
#define RALINK_GSW_RL_IPG_BYTE		GENMASK(7, 0)

/* Per-port registers */
#define RALINK_GSW_PORT_BASE(p)		(0x2000 + ((p) * 0x100))
#define RALINK_GSW_SSC(p)		(RALINK_GSW_PORT_BASE(p) + 0x0000)

#define RALINK_GSW_TPF(p)		(RALINK_GSW_PORT_BASE(p) + 0x0030)

#define RALINK_GSW_PMCR(p)		(0x3000 + ((p) * 0x100))
#define RALINK_GSW_PMEEECR(p)		(0x3004 + ((p) * 0x100))
#define RALINK_GSW_PMSR(p)		(0x3008 + ((p) * 0x100))

/* TPF: TO_PPE Forwarding Register */
#define RALINK_TPF_IPV4_PPE_MYUC	BIT(0)
#define RALINK_TPF_IPV4_PPE_MC		BIT(1)
#define RALINK_TPF_IPV4_PPE_IPM		BIT(2)
#define RALINK_TPF_IPV4_PPE_BC		BIT(3)
#define RALINK_TPF_IPV4_PPE_LUC		BIT(4)
#define RALINK_TPF_IPV4_PPE_UN		BIT(5)

#define RALINK_TPF_IPV6_PPE_MYUC	BIT(8)
#define RALINK_TPF_IPV6_PPE_MC		BIT(9)
#define RALINK_TPF_IPV6_PPE_IPM		BIT(10)
#define RALINK_TPF_IPV6_PPE_BC		BIT(11)
#define RALINK_TPF_IPV6_PPE_LUC		BIT(12)
#define RALINK_TPF_IPV6_PPE_UN		BIT(13)

#define RALINK_TPF_IPV4_PPE_MASK \
	(RALINK_TPF_IPV4_PPE_MYUC | \
	 RALINK_TPF_IPV4_PPE_LUC | \
	 RALINK_TPF_IPV4_PPE_UN)
/*
#define RALINK_TPF_IPV4_PPE_MASK \
	(RALINK_TPF_IPV4_PPE_MYUC | \
	 RALINK_TPF_IPV4_PPE_MC | \
	 RALINK_TPF_IPV4_PPE_IPM | \
	 RALINK_TPF_IPV4_PPE_LUC | \
	 RALINK_TPF_IPV4_PPE_UN)
*/

#define RALINK_TPF_IPV6_PPE_MASK \
	(RALINK_TPF_IPV6_PPE_MYUC | \
	 RALINK_TPF_IPV6_PPE_MC | \
	 RALINK_TPF_IPV6_PPE_IPM | \
	 RALINK_TPF_IPV6_PPE_LUC | \
	 RALINK_TPF_IPV6_PPE_UN)

/* SSC: 8 FIDs, 2-bit STP state each */
#define RALINK_GSW_STP_DISABLED		0
#define RALINK_GSW_STP_BLOCKING		1
#define RALINK_GSW_STP_LEARNING		2
#define RALINK_GSW_STP_FORWARDING	3

/* PMCR: Port MAC Control Register */
#define RALINK_PMCR_IPG			BIT(18)
#define RALINK_PMCR_MAC_MODE		BIT(16)
#define RALINK_PMCR_FORCE		BIT(15)
#define RALINK_PMCR_MAC_TX_EN		BIT(14)
#define RALINK_PMCR_MAC_RX_EN		BIT(13)
#define RALINK_PMCR_BACKOFF		BIT(9)
#define RALINK_PMCR_BACKPRES		BIT(8)
#define RALINK_PMCR_RX_FC		BIT(5)
#define RALINK_PMCR_TX_FC		BIT(4)
#define RALINK_PMCR_SPEED_MASK		GENMASK(3, 2)
#define RALINK_PMCR_DUPLEX		BIT(1)
#define RALINK_PMCR_LINK		BIT(0)

#define RALINK_PMCR_SPEED(x)		FIELD_PREP(RALINK_PMCR_SPEED_MASK, (x))

#define RALINK_GSW_PPSC			0x7000
#define RALINK_PPSC_PHY_AP_EN		BIT(31)
#define RALINK_PPSC_PHY_PRE_EN		BIT(30)
#define RALINK_PPSC_PHY_MDC_CFG		GENMASK(29, 24)
#define RALINK_PPSC_EMB_AN_EN		BIT(23)
#define RALINK_PPSC_EEE_AN_EN		GENMASK(21, 16)
#define RALINK_PPSC_PHY_END_ADDR	GENMASK(12, 8)
#define RALINK_PPSC_PHY_ST_ADDR		GENMASK(4, 0)

/* Switch extended/global registers */
#define RALINK_GSW_CKGCR		0x3ff0
#define RALINK_GSW_CPC			0x7010
#define RALINK_CPC_SW_EN		BIT(31)
#define RALINK_CPC_PBUS_EN		BIT(30)
#define RALINK_CPC_FE_XFC		BIT(27)
#define RALINK_CPC_WAN_XFC		BIT(26)
#define RALINK_CPC_SWQUE_XFC		BIT(25)
#define RALINK_CPC_FEQUE_XFC		BIT(24)
#define RALINK_CPC_LAN_PAMP		GENMASK(23, 16)
#define RALINK_CPC_FE2SW_IPG		GENMASK(15, 8)
#define RALINK_CPC_SW2FE_IPG		GENMASK(7, 0)
#define RALINK_GSW_GPC1			0x7014
#define RALINK_GSW_GPC2			0x701c
#define RALINK_GPC2_FE2SW_IPG		GENMASK(31, 24)
#define RALINK_GPC1_PHY_DIS		GENMASK(28, 24)
#define RALINK_GPC1_PHY_BASE		GENMASK(20, 16)

/* MDIO PIAC */
#define RALINK_GSW_PIAC			0x7004
#define RALINK_MDIO_TIMEOUT_US		10000

#define RALINK_PIAC_PHY_ACS_ST		BIT(31)
#define RALINK_PIAC_REG_ADDR		GENMASK(29, 25)
#define RALINK_PIAC_PHY_ADDR		GENMASK(24, 20)
#define RALINK_PIAC_CMD			GENMASK(19, 18)
#define RALINK_PIAC_CMD_WRITE		1
#define RALINK_PIAC_CMD_READ		2
#define RALINK_PIAC_ST			GENMASK(17, 16)
#define RALINK_PIAC_ST_START		1
#define RALINK_PIAC_DATA		GENMASK(15, 0)

/* sysctl offsets */
#define RALINK_SYSCFG1			0x14
#define RALINK_GPIOMODE			0x60

#define RALINK_SYSCFG1_PCIE_RC_MODE	BIT(8)
#define RALINK_GE1_MODE			GENMASK(13, 12)
#define RALINK_GE2_MODE			GENMASK(15, 14)

#define RALINK_GE_MODE_RGMII		0
#define RALINK_GE_MODE_MII		1
#define RALINK_GE_MODE_RVMII		2
#define RALINK_GE_MODE_RJ45		3

/*
 * Keep these in the SoC header if they already exist there.
 * They are fallback values for out-of-tree bring-up.
 */
#ifndef RALINK_GPIOMODE_GE1
#define RALINK_GPIOMODE_GE1		BIT(9)
#endif
#ifndef RALINK_GPIOMODE_GE2
#define RALINK_GPIOMODE_GE2		BIT(10)
#endif
#ifndef RALINK_GPIOMODE_MDIO
#define RALINK_GPIOMODE_MDIO		BIT(7)
#endif

#define RALINK_GSW_PCR(p)		(RALINK_GSW_PORT_BASE(p) + 0x0004)
#define RALINK_GSW_PVC(p)		(RALINK_GSW_PORT_BASE(p) + 0x0010)

/* VLAN/ACL indirect table engine */
#define RALINK_GSW_VTCR			0x0090
/* Address table (ATC) */
#define RALINK_GSW_ATA1			0x0074
#define RALINK_GSW_ATA2			0x0078
#define RALINK_GSW_ATWD			0x007c
#define RALINK_GSW_ATC			0x0080
#define RALINK_GSW_TSRA1		0x0084
#define RALINK_GSW_TSRA2		0x0088
#define RALINK_GSW_ATRD			0x008c

#define RALINK_ATA2_IVL			BIT(15)
#define RALINK_ATA2_FID			GENMASK(14, 12)
#define RALINK_ATA2_VID			GENMASK(11, 0)
#define RALINK_ATWD_AGE			GENMASK(31, 24)
#define RALINK_ATWD_PORT_MAP		GENMASK(11, 4)
#define RALINK_ATWD_STATUS		GENMASK(3, 2)
#define RALINK_ATC_BUSY			BIT(15)
#define RALINK_ATC_SEARCH_END		BIT(14)
#define RALINK_ATC_SEARCH_HIT		BIT(13)
#define RALINK_ATC_INVALID		BIT(12)
#define RALINK_ATC_MATCH		GENMASK(11, 8)

#define RALINK_FDB_READ			0
#define RALINK_FDB_WRITE		1
#define RALINK_FDB_FLUSH		2
#define RALINK_FDB_START		4
#define RALINK_FDB_NEXT			5
#define RALINK_FDB_EMPTY		0
#define RALINK_FDB_STATIC		3
#define RALINK_FDB_MATCH_DYNAMIC	4
#define RALINK_FDB_ENTRIES		2048

#define RALINK_GSW_VAWD1		0x0094
#define RALINK_GSW_VAWD2		0x0098

#define RALINK_VTCR_BUSY		BIT(31)
#define RALINK_VTCR_FUNC		GENMASK(15, 12)
#define RALINK_VTCR_INDEX		GENMASK(11, 0)

/* VAWD1 - VLAN entry */
#define RALINK_VAWD1_PORT_STAG		BIT(31)
#define RALINK_VAWD1_IVL_MAC		BIT(30)
#define RALINK_VAWD1_EG_CON		BIT(29)
#define RALINK_VAWD1_VTAG_EN		BIT(28)
#define RALINK_VAWD1_COPY_PRI		BIT(27)
#define RALINK_VAWD1_USER_PRI		GENMASK(26, 24)
#define RALINK_VAWD1_PORT_MEM		GENMASK(23, 16)
#define RALINK_VAWD1_STAG1		GENMASK(15, 12)
#define RALINK_VAWD1_FID		GENMASK(3, 1)
#define RALINK_VAWD1_VALID		BIT(0)

/* VAWD2 - 2 bits of egress control per port */
#define RALINK_VLAN_EGRESS_UNTAG	0
#define RALINK_VLAN_EGRESS_SWAP		1
#define RALINK_VLAN_EGRESS_TAG		2
#define RALINK_VLAN_EGRESS_STACK	3

#define RALINK_VAWD2_EGRESS(p, mode)	((u32)(mode) << ((p) * 2))

/* PPBV1 */
#define RALINK_GSW_PPBV1(p)		(RALINK_GSW_PORT_BASE(p) + 0x14)
#define RALINK_PPBV1_PVID		GENMASK(11, 0)

/* PVC */
#define RALINK_PVC_FORCE_PVID		BIT(14)
#define RALINK_PVC_EG_TAG		GENMASK(10, 8)
#define RALINK_PVC_VLAN_ATTR		GENMASK(7, 6)
#define RALINK_PVC_PORT_SPEC_TAG	BIT(5)
#define RALINK_PVC_ACCEPT_FRAME		GENMASK(1, 0)

#define RALINK_PVC_EG_TAG_DISABLED	0
#define RALINK_PVC_EG_TAG_CONSISTENT	1
#define RALINK_PVC_EG_TAG_UNTAGGED	4
#define RALINK_PVC_EG_TAG_SWAP		5
#define RALINK_PVC_EG_TAG_TAGGED	6
#define RALINK_PVC_EG_TAG_STACK		7

#define RALINK_PVC_VLAN_ATTR_USER		0
#define RALINK_PVC_VLAN_ATTR_STACK		1
#define RALINK_PVC_VLAN_ATTR_TRANSLATION	2
#define RALINK_PVC_VLAN_ATTR_TRANSPARENT	3

#define RALINK_PVC_ACCEPT_ALL		0
#define RALINK_PVC_ACCEPT_TAGGED	1
#define RALINK_PVC_ACCEPT_UNTAGGED	2

/* PCR PORT_VLAN */
#define RALINK_PCR_EG_TAG		GENMASK(29, 28)
#define RALINK_PCR_PORT_MATRIX		GENMASK(23, 16)
#define RALINK_PCR_PORT_VLAN		GENMASK(1, 0)

#define RALINK_PCR_EG_UNTAGGED		0
#define RALINK_PCR_EG_SWAP		1
#define RALINK_PCR_EG_TAGGED		2
#define RALINK_PCR_EG_STACK		3

#define RALINK_PORT_MATRIX_MODE		0
#define RALINK_PORT_FALLBACK_MODE	1
#define RALINK_PORT_CHECK_MODE		2
#define RALINK_PORT_SECURITY_MODE	3

/* VLAN table access */
#define RALINK_TABLE_VLAN_READ		0x0
#define RALINK_TABLE_VLAN_WRITE		0x1
#define RALINK_TABLE_VLAN_INVALID	0x2
#define RALINK_TABLE_VLAN_VALID		0x3

enum RALINK_gsw_table_cmd {
	RALINK_GSW_TBL_VLAN_READ	= 0x0,
	RALINK_GSW_TBL_VLAN_WRITE	= 0x1,
	RALINK_GSW_TBL_VLAN_INVALID	= 0x2,
	RALINK_GSW_TBL_VLAN_VALID	= 0x3,

	RALINK_GSW_TBL_ACL_READ		= 0x4,
	RALINK_GSW_TBL_ACL_WRITE	= 0x5,
	RALINK_GSW_TBL_TRTCM_READ	= 0x6,
	RALINK_GSW_TBL_TRTCM_WRITE	= 0x7,

	RALINK_GSW_TBL_ACL_MASK_READ	= 0x8,
	RALINK_GSW_TBL_ACL_MASK_WRITE	= 0x9,
	RALINK_GSW_TBL_ACL_CTRL_READ	= 0xa,
	RALINK_GSW_TBL_ACL_CTRL_WRITE	= 0xb,
	RALINK_GSW_TBL_RATE_READ	= 0xc,
	RALINK_GSW_TBL_RATE_WRITE	= 0xd,
};

#define RALINK_GSW_VTIM1		0x0100

#define RALINK_GSW_VTIM(slot) \
	(RALINK_GSW_VTIM1 + (((slot) >> 1) * sizeof(u32)))

#define RALINK_VTIM_VID			GENMASK(11, 0)


enum ralink_gsw_port_role {
	RALINK_GSW_PORT_UNUSED,
	RALINK_GSW_PORT_EPHY,
	RALINK_GSW_PORT_CPU,
	RALINK_GSW_PORT_PPE,
	RALINK_GSW_PORT_EXT_MAC,
	RALINK_GSW_PORT_EXT_PHY,
};

struct ralink_gsw_port {
	enum ralink_gsw_port_role	role;
	phy_interface_t			interface;
};

struct ra_acl_v2_state;

struct ralink_gsw {
	struct ra_acl_v2_state		*acl_v2;
	struct ralink_gsw_switchdev	*swdev;
	struct device			*dev;
	void __iomem			*base;
	struct regmap			*sysctl;

	struct clk			*clk;
	struct reset_control		*rst_gsw;
	struct reset_control		*rst_ephy;

	struct device_node		*np;

	struct mutex			reg_mutex;
	struct mutex			table_mutex; /* VTCR/VAWD and ATC */
	struct mutex			mdio_lock;

	struct ralink_gsw_port		ports[RALINK_GSW_NUM_PORTS];

	u8				user_port_mask;
	u8				ephy_base;
	u8				cpu_port;
	u8				ppe_port;
};

static inline u32 ralink_gsw_r32(struct ralink_gsw *gsw, u32 reg)
{
	return readl_relaxed(gsw->base + reg);
}

static inline void ralink_gsw_w32(struct ralink_gsw *gsw, u32 reg, u32 val)
{
	writel_relaxed(val, gsw->base + reg);
}

void ralink_gsw_rmw(struct ralink_gsw *gsw, u32 reg, u32 mask, u32 set);

#if IS_ENABLED(CONFIG_RALINK_FE_GSW)
/* Caller holds table_mutex across staging, command and readback. */
int ralink_gsw_table_cmd_locked(struct ralink_gsw *gsw,
				 enum RALINK_gsw_table_cmd cmd,
				 unsigned int index);
int ralink_gsw_init(struct ralink_fe_priv *priv);
int ralink_gsw_set_rate(struct ralink_port *port, bool ingress,
			 u64 rate, u32 burst);
static inline bool ralink_gsw_rate_supported(struct ralink_gsw *gsw, u8 id)
{
	return gsw && id < 5 && (gsw->user_port_mask & BIT(id)) &&
	       gsw->ports[id].role == RALINK_GSW_PORT_EPHY;
}
void ralink_gsw_ppe_enable(struct ralink_gsw *gsw, bool enable);
#else
static inline bool ralink_gsw_rate_supported(struct ralink_gsw *gsw, u8 id)
{
	return false;
}

static inline int ralink_gsw_set_rate(struct ralink_port *port, bool ingress,
				       u64 rate, u32 burst)
{
	return -EOPNOTSUPP;
}

static inline void ralink_gsw_ppe_enable(struct ralink_gsw *gsw, bool enable)
{
}

static inline int ralink_gsw_init(struct ralink_fe_priv *priv)
{
	return -ENODEV;
}
#endif

#if IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV)
int ralink_gsw_switchdev_init(struct ralink_fe_priv *priv);
void ralink_gsw_switchdev_quiesce(struct ralink_fe_priv *priv);
int ralink_gsw_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb,
			struct net_device *dev, struct net_device *filter_dev,
			int *idx);
#else
static inline void ralink_gsw_switchdev_quiesce(struct ralink_fe_priv *priv)
{
}

static inline int ralink_gsw_switchdev_init(struct ralink_fe_priv *priv)
{
	return 0;
}
#endif

#endif /* _RALINK_GSW_H_ */
