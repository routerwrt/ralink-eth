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
#include <net/dsa.h>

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
#define RALINK_GSW_GPC1			0x7014
#define RALINK_GSW_GPC2			0x701c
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

enum ralink_gsw_port_role {
	RALINK_GSW_PORT_UNUSED,
	RALINK_GSW_PORT_EPHY,
	RALINK_GSW_PORT_CPU,
	RALINK_GSW_PORT_PPE,
	RALINK_GSW_PORT_EXT_MAC,
	RALINK_GSW_PORT_EXT_PHY,
	RALINK_GSW_PORT_DSA_LINK,
};

struct ralink_gsw_port {
	enum ralink_gsw_port_role	role;
	phy_interface_t			interface;
	u16 pvid;
	u8 fid;
	bool vlan_filtering;
};

struct ralink_gsw_vlan {
	u16 vid;
	u8 members;
	u8 untagged;
	u8 fid;
};

struct ralink_gsw_soc_data {
	const char			*name;
};

struct ralink_gsw {
	struct device			*dev;
	void __iomem			*base;
	struct regmap			*sysctl;

	struct clk			*clk;
	struct reset_control		*rst_gsw;
	struct reset_control		*rst_ephy;

	const struct ralink_gsw_soc_data *soc;

	struct mutex			reg_mutex;
	struct mutex			mdio_lock;
	struct mutex			table_mutex;

	struct dsa_switch		*ds;
	struct ralink_gsw_port		ports[RALINK_GSW_NUM_PORTS];

	u8				user_port_mask;
	u8				ephy_base;
	u8				cpu_port;
	u8				ppe_port;

	DECLARE_BITMAP(vlan_slots, RALINK_GSW_NUM_VLANS);
	DECLARE_BITMAP(cpu_untagged, VLAN_N_VID);
	struct ralink_gsw_vlan		vlans[RALINK_GSW_NUM_VLANS];

	bool				ppe_enabled;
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

#if IS_ENABLED(CONFIG_NET_DSA)
int ralink_gsw_dsa_register(struct ralink_gsw *gsw);
void ralink_gsw_dsa_unregister(struct ralink_gsw *gsw);
#else
static inline int ralink_gsw_dsa_register(struct ralink_gsw *gsw) { return 0; }
static inline void ralink_gsw_dsa_unregister(struct ralink_gsw *gsw) {}
#endif

#endif /* _RALINK_GSW_H_ */
