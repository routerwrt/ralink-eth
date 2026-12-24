/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __RALINK_FE_H
#define __RALINK_FE_H

#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/phylink.h>
#include <linux/u64_stats_sync.h>

/* --- configurable --- */
#define RALINK_FE_TX_RING_SIZE		128
#define RALINK_FE_RX_RING_SIZE		256

#define RALINK_FE_NAPI_RX		64
#define RALINK_FE_NAPI_TX		64

#define RALINK_FE_TX_STOP_RESERVE	\
	max_t(unsigned int, 16, DIV_ROUND_UP(MAX_SKB_FRAGS + 3, 2))
#define RALINK_FE_TX_WAKE_THRESH	RALINK_FE_TX_STOP_RESERVE

#define RALINK_MAX_PORTS		8
#define RALINK_MAX_TX_RINGS		4
#define RALINK_MAX_TX_QUEUES		4
#define RALINK_FE_VLAN_SLOTS		16

/* Power-of-2 masks */
#define RALINK_FE_RX_RING_MASK		(RALINK_FE_RX_RING_SIZE - 1)

/* explicit headroom, independent from RALINK_FE_MAX_DMA_LEN */
#define RALINK_FE_RX_HEADROOM_BYTES	(64 + NET_IP_ALIGN)
#define RALINK_FE_MAX_DMA_LEN		(1536)
#define RALINK_FE_RX_DMA_SIZE	\
	(RALINK_FE_RX_HEADROOM_BYTES + RALINK_FE_MAX_DMA_LEN)
#define RALINK_FE_MAX_TXQ		4
#define RALINK_FE_MAX_RXQ		2

#define PDMA_RST_DTX_IDX0		BIT(0)
#define PDMA_RST_DTX_IDX1		BIT(1)
#define PDMA_RST_DTX_IDX2		BIT(2)
#define PDMA_RST_DTX_IDX3		BIT(3)
#define PDMA_RST_DRX_IDX0		BIT(16)
#define PDMA_RST_DRX_IDX1		BIT(17)

#define FE_DLY_INT_TX_EN		BIT(31)
#define FE_DLY_INT_TX_PINT		GENMASK(30, 24)
#define FE_DLY_INT_TX_PTIME		GENMASK(23, 16)

#define FE_DLY_INT_RX_EN		BIT(15)
#define FE_DLY_INT_RX_PINT		GENMASK(14, 8)
#define FE_DLY_INT_RX_PTIME		GENMASK(7, 0)

static const u32 tx_rst[] = {
	PDMA_RST_DTX_IDX0,
	PDMA_RST_DTX_IDX1,
	PDMA_RST_DTX_IDX2,
	PDMA_RST_DTX_IDX3,
};

static const u32 rx_rst[] = {
	PDMA_RST_DRX_IDX0,
	PDMA_RST_DRX_IDX1,
};

/* ---- PDMA GLO bits ---- */
#define RX_2B_OFFSET			BIT(31)
#define CSR_CLKGATE			BIT(30)
#define TX_WB_DDONE			BIT(6)
#define RX_DMA_BUSY			BIT(3)
#define RX_DMA_EN			BIT(2)
#define TX_DMA_BUSY			BIT(1)
#define TX_DMA_EN			BIT(0)

#define PDMA_BT_SIZE_8WORDS		(1 << 4)
#define PDMA_BT_SIZE_16WORDS		(2 << 4)

#define RT305x_PDMA_FC_CFG		0x01f0

/* RALINK TX scheduling */
#define RALINK_SCH_MODE_MASK		GENMASK(25, 24)
#define RALINK_SCH_MODE_WRR		0x0
#define RALINK_SCH_MODE(v)		FIELD_PREP(RALINK_SCH_MODE_MASK, (v))
#define RALINK_WRR_WT_Q0_MASK		GENMASK(2, 0)
#define RALINK_WRR_WT_Q1_MASK		GENMASK(6, 4)
#define RALINK_WRR_WT_Q2_MASK		GENMASK(10, 8)
#define RALINK_WRR_WT_Q3_MASK		GENMASK(14, 12)
#define RALINK_WRR_WT_Q0(v)		FIELD_PREP(RALINK_WRR_WT_Q0_MASK, (v))
#define RALINK_WRR_WT_Q1(v)		FIELD_PREP(RALINK_WRR_WT_Q1_MASK, (v))
#define RALINK_WRR_WT_Q2(v)		FIELD_PREP(RALINK_WRR_WT_Q2_MASK, (v))
#define RALINK_WRR_WT_Q3(v)		FIELD_PREP(RALINK_WRR_WT_Q3_MASK, (v))

#define RALINK_FE_WT_1			0

#define RALINK_FE_SCH_EQUAL_WRR		(RALINK_WRR_WT_Q0(RALINK_FE_WT_1) | \
					RALINK_WRR_WT_Q1(RALINK_FE_WT_1) | \
					RALINK_WRR_WT_Q2(RALINK_FE_WT_1) | \
					RALINK_WRR_WT_Q3(RALINK_FE_WT_1))

/* PDMA shaper: two queues per scheduler register */
#define PDMA_SHPR_MAX_BKT_HI		BIT(31)
#define PDMA_SHPR_MAX_RATE_ULMT_HI	BIT(30)
#define PDMA_SHPR_MAX_WEIGHT_HI_MASK	GENMASK(29, 28)
#define PDMA_SHPR_MIN_RATE_HI_MASK	GENMASK(27, 26)
#define PDMA_SHPR_MAX_RATE_HI_MASK	GENMASK(25, 16)

#define PDMA_SHPR_MAX_BKT_LO		BIT(15)
#define PDMA_SHPR_MAX_RATE_ULMT_LO	BIT(14)
#define PDMA_SHPR_MAX_WEIGHT_LO_MASK	GENMASK(13, 12)
#define PDMA_SHPR_MIN_RATE_LO_MASK	GENMASK(11, 10)
#define PDMA_SHPR_MAX_RATE_LO_MASK	GENMASK(9, 0)

#define PDMA_SHPR_MAX_WEIGHT_HI(v)    \
	FIELD_PREP(PDMA_SHPR_MAX_WEIGHT_HI_MASK, (v))
#define PDMA_SHPR_MIN_RATE_HI(v)    \
	FIELD_PREP(PDMA_SHPR_MIN_RATE_HI_MASK, (v))
#define PDMA_SHPR_MAX_RATE_HI(v)    \
	FIELD_PREP(PDMA_SHPR_MAX_RATE_HI_MASK, (v))

#define PDMA_SHPR_MAX_WEIGHT_LO(v)    \
	FIELD_PREP(PDMA_SHPR_MAX_WEIGHT_LO_MASK, (v))
#define PDMA_SHPR_MIN_RATE_LO(v)    \
	FIELD_PREP(PDMA_SHPR_MIN_RATE_LO_MASK, (v))
#define PDMA_SHPR_MAX_RATE_LO(v)    \
	FIELD_PREP(PDMA_SHPR_MAX_RATE_LO_MASK, (v))

#define PDMA_SHPR_WEIGHT_EQUAL        0
#define PDMA_SHPR_MIN_RATE_NONE        3

#define PDMA_SHPR_UNLIMITED_EQUAL                \
	(PDMA_SHPR_MAX_RATE_ULMT_HI |                \
	 PDMA_SHPR_MAX_WEIGHT_HI(PDMA_SHPR_WEIGHT_EQUAL) |    \
	 PDMA_SHPR_MIN_RATE_HI(PDMA_SHPR_MIN_RATE_NONE) |    \
	 PDMA_SHPR_MAX_RATE_ULMT_LO |                \
	 PDMA_SHPR_MAX_WEIGHT_LO(PDMA_SHPR_WEIGHT_EQUAL) |    \
	 PDMA_SHPR_MIN_RATE_LO(PDMA_SHPR_MIN_RATE_NONE))

#define FE_GLO_CFG			0x0008
#define FE_EXT_VLAN			GENMASK(31, 16)
#define FE_US_CYC_CNT_MASK		GENMASK(15, 8)
#define FE_US_CYC_CNT_SET(v)		FIELD_PREP(FE_US_CYC_CNT_MASK, (v))

#define SDM_PDMA_FC			BIT(23)
#define SDM_PORT_MAP			BIT(22)
#define SDM_TCI_81xx			BIT(20)
#define SDM_UDPCS			BIT(18)
#define SDM_TCPCS			BIT(17)
#define SDM_IPCS			BIT(16)

/* GDM */
#define GDM_TCI_81XX			BIT(24)
#define GDM_ICS_EN			BIT(22)
#define GDM_TCS_EN			BIT(21)
#define GDM_UCS_EN			BIT(20)

#define GDM_SHPR_EN			BIT(24)

#define FE_COS_MAP			0x00d8
#define FE_COS_PORT_PRI_EN		BIT(31)
#define FE_COS_EXT_SW_EN		BIT(30)
#define FE_COS_PORT_QUEUE(p, q)		((u32)(q) << (16 + (p) * 2))

/* MT7620 GSW <-> PDMA flow control */
#define FE_G2P_FC			0x0018
#define FE_P2G_FC			0x001c

/* PSE */
#define FE_RST_GL			0x0004
#define FE_RST_PSE			BIT(0)

#define PSE_FQFC_CFG			0x0500
#define PSE_IQ_CFG			0x0504
#define PSE_QUE_STA			0x0508

/* CDM_CSG_CFG */
#define CDM_CSG_CFG			0x0400
#define CDM_CSG_CFG_INS_VLAN_MASK	GENMASK(31, 16)

/* common CDM / SDM port mapping */
#define FE_SP_RING_MASK			GENMASK(15, 8)
#define FE_SP_RING(port)		FIELD_PREP(FE_SP_RING_MASK, BIT(port))

#define CDM_ICS_GEN_EN			BIT(2)
#define CDM_UCS_GEN_EN			BIT(1)
#define CDM_TCS_GEN_EN			BIT(0)

/* ---- descriptors ---- */
struct ralink_fe_tx_desc {
	u32 info1; /* addr0 */
	u32 info2; /* len0/len1/flags/done */
	u32 info3; /* addr1 */
	u32 info4; /* reserved (kept 0 for cross-SoC compatibility) */
};

#define TX2_DMA_SDL1_MASK		GENMASK(13, 0)
#define TX2_DMA_LS1			BIT(14)
#define TX2_DMA_SDL0_MASK		GENMASK(29, 16)
#define TX2_DMA_LS0			BIT(30)
#define TX2_DMA_DONE			BIT(31)

#define TX2_DMA_SDL1(_x)		FIELD_PREP(TX2_DMA_SDL1_MASK, (_x))
#define TX2_DMA_SDL0(_x)		FIELD_PREP(TX2_DMA_SDL0_MASK, (_x))
#define TX2_DMA_SDL1_GET(_x)		FIELD_GET(TX2_DMA_SDL1_MASK, (_x))
#define TX2_DMA_SDL0_GET(_x)		FIELD_GET(TX2_DMA_SDL0_MASK, (_x))

#define TX4_DMA_ICO			BIT(31)
#define TX4_DMA_UCO			BIT(30)
#define TX4_DMA_TCO			BIT(29)
#define TX4_DMA_TSO			BIT(28)

#define TX4_DMA_PN_MASK			GENMASK(26, 24)
#define TX4_DMA_QN_MASK			GENMASK(18, 16)

#define TX4_DMA_INSV			BIT(7)
#define TX4_DMA_VPRI			GENMASK(6, 4)
#define TX4_DMA_VIDX			GENMASK(3, 0)

#define TX4_DMA_PN(_x)			FIELD_PREP(TX4_DMA_PN_MASK, (_x))
#define TX4_DMA_QN(_x)			FIELD_PREP(TX4_DMA_QN_MASK, (_x))

#define MT7620_FP_BMAP			GENMASK(27, 20)
#define TX4_DMA_FP(_x)			FIELD_PREP(MT7620_FP_BMAP, (_x))

struct ralink_fe_rx_desc {
	u32 info1; /* addr */
	u32 info2; /* len/flags/done */
	u32 info3;
	u32 info4; /* checksum flags etc. */
};

#define RX2_DMA_SDL1_MASK		GENMASK(13, 0)
#define RX2_DMA_SDL0_MASK		GENMASK(29, 16)
#define RX2_DMA_LS0			BIT(30)
#define RX2_DMA_DONE			BIT(31)

#define RX2_DMA_SDL1(_x)		FIELD_PREP(RX2_DMA_SDL1_MASK, (_x))
#define RX2_DMA_SDL0(_x)		FIELD_PREP(RX2_DMA_SDL0_MASK, (_x))
#define RX2_DMA_SDL1_GET(_x)		FIELD_GET(RX2_DMA_SDL1_MASK, (_x))
#define RX2_DMA_SDL0_GET(_x)		FIELD_GET(RX2_DMA_SDL0_MASK, (_x))

/*
 * RX4_V1_L4FVLD means the L4 checksum result is valid for this packet
 * (IPv4, no fragments, TCP/UDP). RX4_V1_L4F indicates checksum failure.
 */
#define RX4_V1_IPFVLD			BIT(31)
#define RX4_V1_L4FVLD			BIT(30)
#define RX4_V1_IPF			BIT(29)
#define RX4_V1_L4F			BIT(28)
#define RX4_V1_AIS			BIT(27)
#define RX4_V1_SP_MASK			GENMASK(26, 24)
#define RX4_V1_AI_MASK			GENMASK(23, 16)
#define RX4_V1_FVLD			BIT(14)
#define RX4_V1_FOE_ENTRY		GENMASK(13, 0)

#define RX4_V1_SP_GET(_x)		FIELD_GET(RX4_V1_SP_MASK, (_x))
#define RX4_V1_AI_GET(_x)		FIELD_GET(RX4_V1_AI_MASK, (_x))
#define RX4_V1_FOE_GET(_x)		FIELD_GET(RX4_V1_FOE_ENTRY, (_x))

#define RX4_V2_PKT_INFO			GENMASK(27, 22)
#define RX4_V2_PKT_IPV6			BIT(27)
#define RX4_V2_PKT_IPV4			BIT(26)
#define RX4_V2_PKT_IP_ERR		BIT(25)
#define RX4_V2_PKT_TCP_ACK		BIT(24)
#define RX4_V2_PKT_L4_VALID		BIT(23)
#define RX4_V2_PKT_L4_ERR		BIT(22)
/*
 * When SP == 6, bits 26:22 may instead carry the user-defined field.
 */
#define RX4_V2_UDF			GENMASK(26, 22)
#define RX4_V2_SP			GENMASK(21, 19)
#define RX4_V2_PPE_CPU_REASON		GENMASK(18, 14)
#define RX4_V2_PPE_ENTRY		GENMASK(13, 0)

#define RX4_V2_PPE_ENTRY_INVALID	0x3fff

#define RX4_V2_SP_GET(_x)		FIELD_GET(RX4_V2_SP, (_x))
#define RX4_V2_REASON_GET(_x)		FIELD_GET(RX4_V2_PPE_CPU_REASON, (_x))
#define RX4_V2_FOE_GET(_x)		FIELD_GET(RX4_V2_PPE_ENTRY, (_x))


/* ---- private ---- */
#define RALINK_FE_TX_MAP0_PAGE		BIT(0)
#define RALINK_FE_TX_MAP1_PAGE		BIT(1)
/* The first descriptor borrows both addresses; the suffix owns the head map. */
#define RALINK_FE_TX_MAP_TAG_FIRST	BIT(2)
#define RALINK_FE_TX_MAP_TAG_TAIL	BIT(3)

enum ralink_tx4_port {
	RALINK_TX4_NONE = 0,
	RALINK_TX4_PNQN,
	RALINK_TX4_FP,
};

struct ralink_fe_reg_map {
	u32 tx_base_ptr[RALINK_FE_MAX_TXQ];
	u32 tx_max_cnt[RALINK_FE_MAX_TXQ];
	u32 tx_cpu_idx[RALINK_FE_MAX_TXQ];
	u32 tx_dma_idx[RALINK_FE_MAX_TXQ];

	u32 rx_base_ptr[RALINK_FE_MAX_RXQ];
	u32 rx_max_cnt[RALINK_FE_MAX_RXQ];
	u32 rx_cpu_idx[RALINK_FE_MAX_RXQ];

	u32 tx_dly_irq;
	u32 rx_dly_irq;

	u32 glo_cfg;
	u32 rst_idx;
	u32 dly_int_cfg;
	u32 int_status;
	u32 int_enable;
};

struct ralink_pdma_sched_regs {
	u32 cfg0;
	u32 cfg1;
};

enum ralink_pdma_sched_type {
	RALINK_PDMA_SCHED_NONE,
	RALINK_PDMA_SCHED_WRR,
	RALINK_PDMA_SCHED_SHAPER,
};

struct ralink_cdm_regs {
	u32 csg_cfg;
	u32 sch_cfg;
};

struct ralink_gdma_regs {
	u32 fwd_cfg;
	u32 sch_cfg;
	u32 shpr_cfg;
};

struct ralink_sdm_regs {
	u32 con;
	u32 rring;
	u32 tring;
};

struct ralink_ppe_match_data {
	const struct ralink_ppe_ops *ops;
	const char *name;
};

struct ralink_fe_priv;
struct ralink_acl_v1_state;
struct ralink_gsw;
struct ralink_esw;
struct ralink_port;
struct flow_cls_offload;

struct ralink_acl_ops {
	int (*init)(struct ralink_fe_priv *priv);
	void (*deinit)(struct ralink_fe_priv *priv);

	void (*start)(struct ralink_fe_priv *priv);
	void (*stop)(struct ralink_fe_priv *priv);

	bool (*supported)(struct ralink_port *port);
	int (*flower)(struct ralink_port *port,
		      struct flow_cls_offload *cls, bool nft);

	int (*register_indr)(struct ralink_fe_priv *priv);
	void (*unregister_indr)(struct ralink_fe_priv *priv);

	void (*bridge_refresh)(struct ralink_fe_priv *priv);
	bool (*port_has_rules)(struct ralink_port *port);
};

struct ralink_frontend_ops {
	int 		(*init)(struct ralink_fe_priv *priv);
	void		(*deinit)(struct ralink_fe_priv *priv);
	
	bool		(*rate_supported)(struct ralink_port *port);
	int 		(*set_rate)(struct ralink_port *port, bool ingress,
				    u64 rate, u32 burst);
};

#if IS_ENABLED(CONFIG_RALINK_FE_GMAC)
extern const struct ralink_frontend_ops ralink_gmac_ops;
#define RALINK_GMAC_OPS	(&ralink_gmac_ops)
#else
#define RALINK_GMAC_OPS	NULL
#endif

#if IS_ENABLED(CONFIG_RALINK_FE_ESW)
extern const struct ralink_frontend_ops ralink_esw_ops;
#define RALINK_ESW_OPS	(&ralink_esw_ops)
#else
#define RALINK_ESW_OPS	NULL
#endif

#if IS_ENABLED(CONFIG_RALINK_FE_GSW)
extern const struct ralink_frontend_ops ralink_gsw_ops;
#define RALINK_GSW_OPS	(&ralink_gsw_ops)
#else
#define RALINK_GSW_OPS	NULL
#endif

#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V1)
extern const struct ralink_acl_ops ralink_acl_v1_ops;
#define RALINK_ACL_V1_OPS	(&ralink_acl_v1_ops)
#else
#define RALINK_ACL_V1_OPS	NULL
#endif

#if IS_ENABLED(CONFIG_RALINK_FE_ACL_V2)
extern const struct ralink_acl_ops ralink_acl_v2_ops;
#define RALINK_ACL_V2_OPS	(&ralink_acl_v2_ops)
#else
#define RALINK_ACL_V2_OPS	NULL
#endif

struct ralink_fe_soc_data {
	const char				*name;
	const struct ralink_fe_reg_map		*reg_map;
	u32					pdma_flags;

	const struct ralink_pdma_sched_regs	*pdma_sched_regs;
	enum ralink_pdma_sched_type		pdma_sched;

	const struct ralink_cdm_regs		*cdm_regs;
	const struct ralink_gdma_regs		*gdma1_regs;
	const struct ralink_gdma_regs		*gdma2_regs;
	const struct ralink_sdm_regs		*sdm_regs;
	u32					fe_rst_gl;

	const struct ralink_frontend_ops	*frontend_ops;
	u8					num_gmacs;

	u8					txqs;
	u8					rxqs;

	bool					rx4_v2;
	/* Direct SP-to-netdev lookup. */
	bool					rx4_sp_direct;
	bool					has_tso;
	u32					tx4_port;
	u32					vlan_id_base;

	u32					rx_csum_ctrl;
	u32					rx_csum_ctrl_set;
	u32					rx_csum_ctrl_clear;
	u32					rx_csum_valid;
	u32					rx_csum_clear;

	u32					mac_adr_l;
	u32					mac_adr_h;

	const struct				ralink_acl_ops *acl_ops;
	u32					foe_entries;
};

struct ralink_fe_tx_stats {
	struct u64_stats_sync	syncp;
	u64			packets;
	u64			bytes;
	u64			errors;
	u64			dropped;
	u32			ring_full;
};

struct ralink_fe_tx_buf {
	struct sk_buff *skb;
	u16 vid_ref; /* VID + 1, on last desc */
	u8 map;
	u8 tx_owner; /* port * 8 + qid */
};

struct ralink_fe_tx_ring {
	struct ralink_fe_tx_desc    *desc;
	dma_addr_t            desc_dma;

	void __iomem            *cpu_idx_reg;
	void __iomem            *dma_idx_reg;

	u32                cpu_idx;
	u32                clean_idx;
	u16                mask;
	spinlock_t            lock;

	struct ralink_fe_tx_stats    tstats;

	struct ralink_fe_tx_buf *buf;
};

/* RX buffer (full page) */
struct ralink_fe_rx_buf {
	struct page            *page;
	dma_addr_t            dma;
};

struct ralink_fe_rx_stats {
	struct u64_stats_sync        syncp;
	u64                packets;
	u64                bytes;
	u64                dropped;
	u32                refill_fail;
};

struct ralink_fe_rx_ring {
	struct ralink_fe_rx_desc    *desc;
	dma_addr_t            desc_dma;

	void __iomem            *cpu_idx_reg;

	struct page_pool        *pp;
	u32                cpu_idx;

	struct ralink_fe_rx_stats    rstats;

	struct ralink_fe_rx_buf        buf[RALINK_FE_RX_RING_SIZE];
};

struct ralink_tx_completed {
	u32 packets;
	u32 bytes;
};

enum ralink_tx_profile {
	RALINK_TX_STANDALONE,
	RALINK_TX_BRIDGED,
	RALINK_TX_PROFILES,
};

struct ralink_tx_queue {
	u32 info4;
	u8 ring;
};

struct ralink_port_stats {
	struct u64_stats_sync		rx_syncp;
	u64				rx_packets;
	u64				rx_bytes;
	u64				rx_dropped;

	struct u64_stats_sync		tx_syncp;
	u64				tx_packets;
	u64				tx_bytes;
	atomic64_t			tx_dropped;
};

extern const struct ethtool_ops ralink_fe_ethtool_ops;

struct ralink_stats_ops {
	int (*get_sset_count)(struct ralink_port *port);
	void (*get_strings)(struct ralink_port *port, u8 *data);
	void (*get_stats)(struct ralink_port *port, u64 *data);
};

struct ralink_port {
	struct ralink_fe_priv 		*fe;
	struct net_device		*ndev;
	struct device_node		*np;

	struct phylink			*phylink;
	struct phylink_config		phylink_config;
	const struct phylink_mac_ops	*mac_ops;
	phy_interface_t			interface;
	bool				gigabit;

	bool				active;
	bool				offload_fwd_mark;
	const struct ralink_tx_queue 	*tx_profiles[RALINK_TX_PROFILES];
	u8				tx_profile;
	u8				id;
	u8				sp;

	unsigned long			police_cookie;
	u32				tbf_handle;
	bool				police_active;
	bool				tbf_active;

	const struct ralink_stats_ops	*stats_ops;
	struct ralink_port_stats	stats;
};

struct ralink_fe_priv {
	void __iomem			*base;
	void __iomem			*int_status;
	void __iomem			*int_enable;

	struct device			*dev;
	struct net_device		*dummy_ndev;
	struct ralink_port		*ports[RALINK_MAX_PORTS];
	unsigned int			users;

	struct ralink_gsw		*gsw;
	struct ralink_esw		*esw;
	struct ralink_ppe		*ppe;
	struct ralink_acl_v1_state	*acl_v1;
	spinlock_t			reg_lock;
	u8				ppe_reason_unbind_rate;
	u8				ppe_reason_keepalive;
	u8				ppe_reason_force_cpu;

	u8				rx_fixed_port;
	bool				rx4_v2;
	bool				rx4_sp_direct;
	struct ralink_port 		*(*rx_steer)(struct ralink_fe_priv *priv,
						     struct sk_buff *skb);
	int 				(*tx_prepare)(struct ralink_port *port,
						struct sk_buff **pskb, u32 *info4);

	u8				*vlan_idx;
	u16				*vlan_inflight;
	u8				vlan_next_idx;
	dma_addr_t			tx_tag_dma;
	spinlock_t			vlan_lock;

	const struct ralink_fe_soc_data	*soc;

	struct clk			*clk;
	struct reset_control		*rst_fe;
	struct reset_control		*rst_esw;
	int				irq;
	spinlock_t			irq_lock;
	u32				irq_mask;

	u32				rx_irq_mask;
	u32				tx_irq_mask;
	u32				irq_mask_all;
	int				tx_poll_next;
	u8				txqs;
	u8				rxqs;

	struct mutex			mdio_lock;

	struct phylink			*phylink;
	struct phylink_config		phylink_config;
	bool				gigabit;

	struct ralink_fe_tx_ring	tx_ring[RALINK_FE_MAX_TXQ];
	struct ralink_fe_rx_ring	rx_ring[RALINK_FE_MAX_RXQ];
	struct napi_struct		tx_napi_all;
	struct napi_struct		rx_napi_all;

	struct ralink_tx_completed
			tx_completed[RALINK_MAX_PORTS][RALINK_MAX_TX_QUEUES];

	u32				dly_int_cfg;
	struct ralink_port		*rx_ports[RALINK_MAX_PORTS];
	u32				msg_enable;
};

void ralink_fe_soc_init(struct ralink_fe_priv *priv);
extern const struct of_device_id ralink_fe_of_match[];

u32 ralink_fe_r32(struct ralink_fe_priv *priv, u32 reg);
void ralink_fe_w32(struct ralink_fe_priv *priv, u32 reg, u32 val);
void ralink_fe_m32(struct ralink_fe_priv *priv, u32 reg, u32 mask, u32 val);

void ralink_fe_port_set_queues(struct ralink_port *port, bool bridged);
void ralink_fe_port_set_tx_profile(struct ralink_port *port, u8 profile);

static inline struct ralink_fe_priv *
ralink_fe_netdev_priv(struct net_device *ndev)
{
	struct ralink_port *port = netdev_priv(ndev);

	return port->fe;
}

/* A foreign netdev is never interpreted as struct ralink_port. */
static inline struct ralink_port *
ralink_fe_find_port(struct ralink_fe_priv *priv, const struct net_device *dev)
{
	unsigned int i;

	if (!dev)
		return NULL;

	for (i = 0; i < ARRAY_SIZE(priv->ports); i++) {
		struct ralink_port *port = READ_ONCE(priv->ports[i]);

		if (port && port->ndev == dev)
			return port;
	}

	return NULL;
}

struct net_device *
ralink_fe_alloc_port(struct ralink_fe_priv *priv,
	struct device_node *np, u32 id, unsigned int num_txqs);

int ralink_fe_setup_tc(struct net_device *dev,
			enum tc_setup_type type, void *type_data);


#endif /* __RALINK_FE_H */
