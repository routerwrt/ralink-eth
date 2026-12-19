/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RALINK_PPE_V1_REGS_H
#define _RALINK_PPE_V1_REGS_H

#include <linux/bits.h>

/*
 * Ralink PPEv1 / HNATv1
 *
 * Register offsets are relative to RALINK_FRAME_ENGINE_BASE.
 *
 * PPEv1 supports IPv4 NAT/NAPT only.  Do not reuse these definitions
 * for HNATv2/PPEv2; several register layouts and bit definitions differ.
 */

#define RALINK_REG_FOE_TS			0x001c

#define RALINK_REG_GDMA1_FWD_CFG		0x0020
#define RALINK_REG_GDMA2_FWD_CFG		0x0060

#define RALINK_REG_PPE_GLO_CFG		0x0200
#define RALINK_REG_PPE_FLOW_SET		0x0214
#define RALINK_REG_PPE_FOE_CFG		0x0230
#define RALINK_REG_PPE_FOE_BASE		0x0234
#define RALINK_REG_PPE_FOE_USE		0x0238
#define RALINK_REG_PPE_FOE_BNDR		0x023c
#define RALINK_REG_PPE_FOE_LMT1		0x0240
#define RALINK_REG_PPE_FOE_LMT2		0x0244
#define RALINK_REG_PPE_FOE_KA		0x0248
#define RALINK_REG_PPE_FOE_UNB_AGE		0x024c
#define RALINK_REG_PPE_FOE_BND_AGE0		0x0250
#define RALINK_REG_PPE_FOE_BND_AGE1		0x0254

/* PPE_GLO_CFG */
#define RALINK_PPE_GLO_EN			BIT(0)
#define RALINK_PPE_TTL0_DROP		BIT(4)
#define RALINK_PPE_VPRI_EN			BIT(8)
#define RALINK_PPE_DPRI_EN			BIT(9)
#define RALINK_PPE_REG_VPRI			BIT(10)
#define RALINK_PPE_REG_DSCP			BIT(11)
#define RALINK_PPE_RED_MODE_MASK		GENMASK(13, 12)
#define RALINK_PPE_ACL_PRI_EN		BIT(14)

/* PPE_FLOW_SET, PPEv1 */
#define RALINK_PPE_FBC_FOE			BIT(2)
#define RALINK_PPE_FMC_FOE			BIT(10)
#define RALINK_PPE_FUC_FOE			BIT(18)
#define RALINK_PPE_IPV6_FOE_EN		BIT(24)
#define RALINK_PPE_IPV6_PE_EN		BIT(25)
#define RALINK_PPE_IPV4_NAT_EN		BIT(26)
#define RALINK_PPE_IPV4_NAPT_EN		BIT(27)

/*
 * GDMA forwarding configuration.
 *
 * Each destination field is three bits wide.  Destination 6 routes
 * traffic through PPEv1.
 */
#define RALINK_GDM_FWD_CPU			0
#define RALINK_GDM_FWD_GDMA1		1
#define RALINK_GDM_FWD_PPE			6

#define RALINK_GDM_OFRC_SHIFT		0
#define RALINK_GDM_MFRC_SHIFT		4
#define RALINK_GDM_BFRC_SHIFT		8
#define RALINK_GDM_UFRC_SHIFT		12

#define RALINK_GDM_FRC_MASK(_shift)		GENMASK((_shift) + 2, (_shift))
#define RALINK_GDM_FRC_VAL(_val, _shift)	((_val) << (_shift))

#define RALINK_GDM_ALL_FRC_MASK					\
	(RALINK_GDM_FRC_MASK(RALINK_GDM_OFRC_SHIFT) |			\
	 RALINK_GDM_FRC_MASK(RALINK_GDM_MFRC_SHIFT) |			\
	 RALINK_GDM_FRC_MASK(RALINK_GDM_BFRC_SHIFT) |			\
	 RALINK_GDM_FRC_MASK(RALINK_GDM_UFRC_SHIFT))

#define RALINK_GDM_ALL_FRC_PPE					\
	(RALINK_GDM_FRC_VAL(RALINK_GDM_FWD_PPE, RALINK_GDM_OFRC_SHIFT) |	\
	 RALINK_GDM_FRC_VAL(RALINK_GDM_FWD_PPE, RALINK_GDM_MFRC_SHIFT) |	\
	 RALINK_GDM_FRC_VAL(RALINK_GDM_FWD_PPE, RALINK_GDM_BFRC_SHIFT) |	\
	 RALINK_GDM_FRC_VAL(RALINK_GDM_FWD_PPE, RALINK_GDM_UFRC_SHIFT))

/* PPE_FOE_CFG */
#define RALINK_FOE_TBL_SIZE_MASK		GENMASK(2, 0)
#define RALINK_FOE_HASH_MODE		BIT(3)
#define RALINK_FOE_MISS_MASK		GENMASK(5, 4)

#define RALINK_FOE_UNB_AGE_EN		BIT(8)
#define RALINK_FOE_TCP_AGE_EN		BIT(9)
#define RALINK_FOE_UDP_AGE_EN		BIT(10)
#define RALINK_FOE_FIN_AGE_EN		BIT(11)

/*
 * PPEv1 bit 12 selects the keepalive packet header:
 *
 *   0 = rewritten/new header
 *   1 = original header
 *
 * Keepalive generation itself is enabled separately by bit 13.
 *
 * HNATv2 expands the header mode field to two bits, so these definitions
 * are intentionally PPEv1-specific.
 */
#define RALINK_FOE_KA_ORIGINAL_HEADER	BIT(12)
#define RALINK_FOE_KA_EN			BIT(13)

#define RALINK_FOE_MISS_DROP		0
#define RALINK_FOE_MISS_FORWARD		1
#define RALINK_FOE_MISS_CPU			2
#define RALINK_FOE_MISS_CPU_BUILD		3

/* PPE_FOE_LMT1 */
#define RALINK_FOE_LMT1_QUARTER_MASK	GENMASK(13, 0)
#define RALINK_FOE_LMT1_HALF_MASK		GENMASK(29, 16)

/* PPE_FOE_LMT2 */
#define RALINK_FOE_LMT2_FULL_MASK		GENMASK(13, 0)

/*
 * Throttle creation of new UNBIND entries as the FOE table fills.
 *
 * These values match the original vendor Kconfig defaults.  Unlike the
 * vendor build, which later disabled this throttling by programming the
 * maximum 14-bit value, retaining the limits helps prevent transient or
 * unauthorized traffic from exhausting the hardware table.
 */
#define RALINK_PPE_FOE_QUARTER_LIMIT	100
#define RALINK_PPE_FOE_HALF_LIMIT		50
#define RALINK_PPE_FOE_FULL_LIMIT		25

/*
 * PPE_FOE_KA
 *
 * PPE scans FOE entries using KA_TIMER in millisecond units.
 * The effective per-entry keepalive interval additionally depends on
 * the configured FOE table size.
 */
#define RALINK_FOE_KA_TIMER_MASK		GENMASK(15, 0)
#define RALINK_FOE_KA_TCP_MASK		GENMASK(23, 16)
#define RALINK_FOE_KA_UDP_MASK		GENMASK(31, 24)

/*
 * PPE_FOE_UNB_AGE
 *
 * An UNBIND entry whose packet count is below MIN_PACKETS and whose idle
 * time exceeds DELTA is eligible for aging.
 */
#define RALINK_FOE_UNB_AGE_DELTA_MASK	GENMASK(7, 0)
#define RALINK_FOE_UNB_AGE_MIN_PKT_MASK	GENMASK(31, 16)

/* PPE_FOE_BND_AGE0 */
#define RALINK_FOE_BND_AGE0_UDP_MASK	GENMASK(15, 0)

/* PPE_FOE_BND_AGE1 */
#define RALINK_FOE_BND_AGE1_TCP_MASK	GENMASK(15, 0)
#define RALINK_FOE_BND_AGE1_FIN_MASK	GENMASK(31, 16)

enum ralink_foe_tbl_size {
	RALINK_FOE_TBL_1K,
	RALINK_FOE_TBL_2K,
	RALINK_FOE_TBL_4K,
	RALINK_FOE_TBL_8K,
	RALINK_FOE_TBL_16K,
};

enum ralink_ppe_v1_cpu_reason {
	RALINK_PPE_V1_REASON_TTL_0			= 0x80,
	RALINK_PPE_V1_REASON_NOT_IPV4_HLEN5		= 0x90,
	RALINK_PPE_V1_REASON_NOT_TCP_UDP_L4_READY	= 0x91,
	RALINK_PPE_V1_REASON_TCP_SYN_FIN_RST	= 0x92,
	RALINK_PPE_V1_REASON_UN_HIT			= 0x93,
	RALINK_PPE_V1_REASON_HIT_UNBIND		= 0x94,
	RALINK_PPE_V1_REASON_HIT_UNBIND_RATE_REACH	= 0x95,
	RALINK_PPE_V1_REASON_HIT_FIN		= 0x96,
	RALINK_PPE_V1_REASON_HIT_BIND_TTL_1		= 0x97,
	RALINK_PPE_V1_REASON_HIT_BIND_KEEPALIVE	= 0x98,
	RALINK_PPE_V1_REASON_HIT_BIND_FORCE_TO_CPU	= 0x99,
	RALINK_PPE_V1_REASON_ACL_FOE_TBL_ERR	= 0x9a,
	RALINK_PPE_V1_REASON_ACL_TBL_TTL_1		= 0x9b,
	RALINK_PPE_V1_REASON_ACL_ALERT_CPU		= 0x9c,
	RALINK_PPE_V1_REASON_NO_FORCE_DEST_PORT	= 0xa0,
	RALINK_PPE_V1_REASON_EXCEED_MTU		= 0xa1,
};

#define RALINK_REG_PPE_PRE_ACL      0x0218
#define RALINK_REG_UP_RES           0x0288
#define RALINK_REG_UP_MAP_VPRI      0x028c
#define RALINK_REG_POLICY_TABLE     0x1000

#define RALINK_REG_DSCP0_7_MAP_UP	0x0260
#define RALINK_REG_UP_MAP_AC	0x02a0

#define RALINK_PPE_FBC_ACL          BIT(5)
#define RALINK_PPE_FMC_ACL          BIT(13)
#define RALINK_PPE_FUC_ACL          BIT(21)

#define RALINK_ACL_RANGE_MASK       (GENMASK(24, 16) | GENMASK(8, 0))

#define RALINK_REG_PPE_PRE_MTR       0x021c
#define RALINK_REG_PPE_PRE_AC        0x0220
#define RALINK_REG_PPE_POST_MTR      0x0224
#define RALINK_REG_PPE_POST_AC       0x0228

#define RALINK_UP_PUP_MASK		GENMASK(2, 0)
#define RALINK_UP_VUP_MASK		GENMASK(6, 4)
#define RALINK_UP_DUP_MASK		GENMASK(10, 8)
#define RALINK_UP_AUP_MASK		GENMASK(14, 12)
#define RALINK_UP_FUP_MASK		GENMASK(18, 16)
/* UP_RES */
#define RALINK_UP_ATP_MASK		GENMASK(22, 20)

#define RALINK_REG_AUTO_UP_CFG1       0x0280
#define RALINK_REG_AUTO_UP_CFG2       0x0284

/* AUTO_UP_CFG1 */
#define RALINK_AUTO_UP0_MASK          GENMASK(2, 0)
#define RALINK_AUTO_UP1_MASK          GENMASK(6, 4)
#define RALINK_AUTO_UP2_MASK          GENMASK(10, 8)
#define RALINK_AUTO_UP3_MASK          GENMASK(14, 12)
#define RALINK_AUTO_LEN1_MASK         GENMASK(29, 16)

/* AUTO_UP_CFG2 */
#define RALINK_AUTO_LEN2_MASK         GENMASK(13, 0)
#define RALINK_AUTO_LEN3_MASK         GENMASK(29, 16)


#endif /* _RALINK_PPE_V1_REGS_H */
