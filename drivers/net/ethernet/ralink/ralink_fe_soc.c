// SPDX-License-Identifier: GPL-2.0

#include "ralink_fe.h"

static void ralink_fe_pdma_sched_init(struct ralink_fe_priv *priv)
{
	const struct ralink_pdma_sched_regs *regs =
	priv->soc->pdma_sched_regs;
	u32 val;

	if (!regs)
		return;

	switch (priv->soc->pdma_sched) {
	case RALINK_PDMA_SCHED_NONE:
		break;
	case RALINK_PDMA_SCHED_WRR:
		val = RALINK_SCH_MODE(RALINK_SCH_MODE_WRR);

		if (!regs->cfg1)
			val |= RALINK_FE_SCH_EQUAL_WRR;

		ralink_fe_w32(priv, regs->cfg0, val);

		if (regs->cfg1)
			ralink_fe_w32(priv, regs->cfg1,
				 RALINK_FE_SCH_EQUAL_WRR);
		break;
	case RALINK_PDMA_SCHED_SHAPER:
		ralink_fe_w32(priv, regs->cfg0, PDMA_SHPR_UNLIMITED_EQUAL);
		ralink_fe_w32(priv, regs->cfg1, PDMA_SHPR_UNLIMITED_EQUAL);
		break;
	}
}

static void ralink_fe_cdm_init(struct ralink_fe_priv *priv)
{
	const struct ralink_cdm_regs *cdm = priv->soc->cdm_regs;
	u32 val;

	if (!cdm)
		return;

	val = ralink_fe_r32(priv, cdm->csg_cfg);
	val |= CDM_ICS_GEN_EN | CDM_UCS_GEN_EN | CDM_TCS_GEN_EN;

	ralink_fe_w32(priv, cdm->csg_cfg, val);

	if (cdm->sch_cfg)
		ralink_fe_w32(priv, cdm->sch_cfg, RALINK_FE_SCH_EQUAL_WRR);
}

static void ralink_fe_gdma_init(struct ralink_fe_priv *priv,
		const struct ralink_gdma_regs *gdm)
{
	u32 val;

	if (!gdm)
		return;

	if (gdm->sch_cfg)
		ralink_fe_w32(priv, gdm->sch_cfg, RALINK_FE_SCH_EQUAL_WRR);

	if (gdm->shpr_cfg) {
		val = ralink_fe_r32(priv, gdm->shpr_cfg);
		val &= ~GDM_SHPR_EN;
		ralink_fe_w32(priv, gdm->shpr_cfg, val);
	}
}

static void ralink_fe_sdm_init(struct ralink_fe_priv *priv)
{
	const struct ralink_sdm_regs *sdm = priv->soc->sdm_regs;
	u32 val;

	if (!sdm)
		return;

	val = ralink_fe_r32(priv, sdm->con);

	/* Source-port-based RX ring selection. */
	val |= SDM_PORT_MAP | SDM_TCI_81xx;

	/*
	 * Report checksum errors in the RX descriptor instead of
	 * dropping the packet in SDM.
	 */
	val &= ~(SDM_UDPCS | SDM_TCPCS | SDM_IPCS);
	/*
	 * Disable SDM TX flow control. On MT7628, enabling flow
	 * control can stall TX DMA and advance the TX0 DMA index
	 * beyond the producer index.
	 */
	val &= ~SDM_PDMA_FC;

	ralink_fe_w32(priv, sdm->con, val);
	/* Disable SDM TX flow-control mapping. */
	ralink_fe_w32(priv, sdm->tring, 0);

	/* Initially direct all source ports to RX ring 0. */
	ralink_fe_w32(priv, sdm->rring, 0);
}

static void ralink_fe_setup_rx_csum_ctrl(struct ralink_fe_priv *priv)
{
	u32 val;

	if (!priv->soc->rx_csum_ctrl)
		return;

	val = ralink_fe_r32(priv, priv->soc->rx_csum_ctrl);
	val |= priv->soc->rx_csum_ctrl_set;
	val &= ~priv->soc->rx_csum_ctrl_clear;
	ralink_fe_w32(priv, priv->soc->rx_csum_ctrl, val);
}

void ralink_fe_soc_init(struct ralink_fe_priv *priv)
{
	const struct ralink_fe_soc_data *soc = priv->soc;

	if (soc->fe_rst_gl) {
		ralink_fe_w32(priv, soc->fe_rst_gl, BIT(0));
		ralink_fe_w32(priv, soc->fe_rst_gl, 0);
	}

	ralink_fe_pdma_sched_init(priv);
	ralink_fe_cdm_init(priv);
	ralink_fe_gdma_init(priv, soc->gdma1_regs);
	ralink_fe_gdma_init(priv, soc->gdma2_regs);
	ralink_fe_sdm_init(priv);
	ralink_fe_setup_rx_csum_ctrl(priv);
}

static const struct ralink_fe_reg_map pdma_v1_regs = {
	.tx_base_ptr = { 0x0110, 0x0120, 0x0140, 0x0150 },
	.tx_max_cnt  = { 0x0114, 0x0124, 0x0144, 0x0154 },
	.tx_cpu_idx  = { 0x0118, 0x0128, 0x0148, 0x0158 },
	.tx_dma_idx  = { 0x011c, 0x012c, 0x014c, 0x015c },

	.rx_base_ptr = { 0x0130 },
	.rx_max_cnt  = { 0x0134 },
	.rx_cpu_idx = { 0x0138 },

	.tx_dly_irq = BIT(1),
	.rx_dly_irq = BIT(0),

	.glo_cfg = 0x0100,
	.rst_idx = 0x0104,
	.dly_int_cfg = 0x010c,
	.int_status = 0x0010,
	.int_enable = 0x0014,
};

static const struct ralink_fe_reg_map pdma_v2_regs = {
	.tx_base_ptr = { 0x0800, 0x0810, 0x0820, 0x0830 },
	.tx_max_cnt  = { 0x0804, 0x0814, 0x0824, 0x0834 },
	.tx_cpu_idx  = { 0x0808, 0x0818, 0x0828, 0x0838 },
	.tx_dma_idx  = { 0x080c, 0x081c, 0x082c, 0x083c },

	.rx_base_ptr = { 0x0900, 0x0910 },
	.rx_max_cnt  = { 0x0904, 0x0914 },
	.rx_cpu_idx = { 0x0908, 0x0918 },

	.tx_dly_irq = BIT(28),
	.rx_dly_irq = BIT(30),

	.glo_cfg = 0x0a04,
	.rst_idx = 0x0a08,
	.dly_int_cfg = 0x0a0c,
	.int_status = 0x0a20,
	.int_enable = 0x0a28,
};

static const struct ralink_pdma_sched_regs pdmav1_wrr_sched_regs = {
	.cfg0 = 0x0108,
};

static const struct ralink_pdma_sched_regs pdmav1_shaper_sched_regs = {
	.cfg0 = 0x01f4,
	.cfg1 = 0x01f8,
};

static const struct ralink_pdma_sched_regs pdmav2_sched_regs = {
	.cfg0 = 0x0a80,
	.cfg1 = 0x0a84,
};

static const struct ralink_cdm_regs cdm_v1_regs = {
	.csg_cfg = 0x0080,
	.sch_cfg = 0x0084,
};

static const struct ralink_gdma_regs gdma1_v1_regs = {
	.fwd_cfg  = 0x0020,
	.sch_cfg  = 0x0024,
	.shpr_cfg = 0x0028,
};

static const struct ralink_gdma_regs gdma2_v1_regs = {
	.fwd_cfg  = 0x0060,
	.sch_cfg  = 0x0064,
	.shpr_cfg = 0x0068,
};

static const struct ralink_cdm_regs mt7620_cdm_regs = {
	.csg_cfg = 0x0400,
};

static const struct ralink_gdma_regs mt7620_gdma_regs = {
	.fwd_cfg  = 0x0600,
	.shpr_cfg = 0x0604,
	/* no sch_cfg */
};

static const struct ralink_gdma_regs mt7620_gdma2_regs = {
	.fwd_cfg  = 0x0d00,
	.shpr_cfg = 0x0d04,
	/* no sch_cfg */
};

static const struct ralink_sdm_regs sdm_regs = {
	.con    = 0x0c00,
	.rring    = 0x0c04,
	.tring    = 0x0c08,
};

static const struct ralink_fe_soc_data rt2880_data = {
	.name = "rt2880",
	.reg_map = &pdma_v1_regs,
	.pdma_flags = PDMA_BT_SIZE_8WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_WRR,
	.pdma_sched_regs = &pdmav1_wrr_sched_regs,
	.cdm_regs   = &cdm_v1_regs,
	.gdma1_regs = &gdma1_v1_regs,
	.gdma2_regs = &gdma2_v1_regs,

	.frontend_ops = RALINK_GMAC_OPS,
	.num_gmacs = 1,
	.txqs = 2,
	.rxqs = 1,

	.tx4_port = RALINK_TX4_PNQN,
	.vlan_id_base = 0xa8,
	/* GDM: enable checksum verification */
	.rx_csum_ctrl = 0x0020,
	.rx_csum_ctrl_set = GDM_ICS_EN | GDM_TCS_EN | GDM_UCS_EN,
	/* BC / MC /UC to CPU */
	.rx_csum_ctrl_clear = 0xffff,
	.rx_csum_valid = RX4_V1_L4FVLD,
	.rx_csum_clear = RX4_V1_L4F | RX4_V1_IPF,

	.mac_adr_l = 0x002c,
	.mac_adr_h = 0x0030,

	.acl_ops = RALINK_ACL_V1_OPS,
	.foe_entries = 1024,
};

static const struct ralink_fe_soc_data rt305x_data = {
	.name = "rt305x",
	.reg_map = &pdma_v1_regs,
	.pdma_flags = PDMA_BT_SIZE_8WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_WRR,
	.pdma_sched_regs = &pdmav1_wrr_sched_regs,
	.cdm_regs = &cdm_v1_regs,
	.gdma1_regs = &gdma1_v1_regs,
	.gdma2_regs = &gdma2_v1_regs,

	.frontend_ops = RALINK_ESW_OPS,
	.txqs = 2,
	.rxqs = 1,

	.tx4_port = RALINK_TX4_PNQN,
	.vlan_id_base = 0xa8,
	/* GDM: enable checksum verification */
	.rx_csum_ctrl = 0x0020,
	.rx_csum_ctrl_set = GDM_TCI_81XX | GDM_ICS_EN | GDM_TCS_EN | GDM_UCS_EN,
	/* BC / MC /UC to CPU */
	.rx_csum_ctrl_clear = 0xffff,
	.rx_csum_valid = RX4_V1_L4FVLD,
	.rx_csum_clear = RX4_V1_L4F | RX4_V1_IPF,

	.mac_adr_l = 0x002c,
	.mac_adr_h = 0x0030,

	.acl_ops = RALINK_ACL_V1_OPS,
	.foe_entries = 4096,
};

static const struct ralink_fe_soc_data rt3883_data = {
	.name = "rt3883",
	.reg_map = &pdma_v1_regs,
	.pdma_flags = PDMA_BT_SIZE_8WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_SHAPER,
	.pdma_sched_regs = &pdmav1_shaper_sched_regs,
	.cdm_regs   = &cdm_v1_regs,
	.gdma1_regs = &gdma1_v1_regs,
	.gdma2_regs = &gdma2_v1_regs,

	.frontend_ops = RALINK_GMAC_OPS,
	.num_gmacs = 2,
	.txqs = 2,
	.rxqs = 1,

	.rx4_sp_direct = true,
	.tx4_port = RALINK_TX4_PNQN,
	.vlan_id_base = 0xa8,
	/* GDM: enable checksum verification */
	.rx_csum_ctrl = 0x0020,
	.rx_csum_ctrl_set = GDM_ICS_EN | GDM_TCS_EN | GDM_UCS_EN,
	/* BC / MC /UC to CPU */
	.rx_csum_ctrl_clear = 0xffff,
	.rx_csum_valid = RX4_V1_L4FVLD,
	.rx_csum_clear = RX4_V1_L4F | RX4_V1_IPF,

	.mac_adr_l = 0x002c,
	.mac_adr_h = 0x0030,

	.acl_ops = RALINK_ACL_V1_OPS,
	.foe_entries = 4096,
};

static const struct ralink_fe_soc_data rt5350_data = {
	.name = "rt5350",
	.reg_map = &pdma_v2_regs,
	.pdma_flags = PDMA_BT_SIZE_8WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_WRR,
	.pdma_sched_regs = &pdmav2_sched_regs,
	.sdm_regs = &sdm_regs,

	.frontend_ops = RALINK_ESW_OPS,
	.txqs = 4,
	.rxqs = 2,

	.rx4_sp_direct = true,
	.tx4_port = RALINK_TX4_NONE,

	/* RT5350 SDM:
	 * clear drop-on-checksum-error bits so errors are reported in RXD.
	 */
	.rx_csum_ctrl = 0x0c00,
	.rx_csum_ctrl_set = 0,
	.rx_csum_ctrl_clear = SDM_IPCS | SDM_TCPCS | SDM_UDPCS,
	.rx_csum_valid = RX4_V1_L4FVLD,
	.rx_csum_clear = RX4_V1_L4F | RX4_V1_IPF,

	.mac_adr_l = 0x0c0c,
	.mac_adr_h = 0x0c10,
};

static const struct ralink_fe_soc_data mt7620_data = {
	.name = "mt7620",
	.reg_map = &pdma_v2_regs,
	.pdma_flags = PDMA_BT_SIZE_16WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_SHAPER,
	.pdma_sched_regs = &pdmav2_sched_regs,
	.cdm_regs   = &mt7620_cdm_regs,
	.gdma1_regs = &mt7620_gdma_regs,
	.gdma2_regs = &mt7620_gdma2_regs,
	.fe_rst_gl = FE_RST_GL,

	.frontend_ops = RALINK_GSW_OPS,
	.txqs = 4,
	.rxqs = 2,

	.rx4_v2 = true,
	.rx4_sp_direct = true,
	.has_tso = true,
	.tx4_port = RALINK_TX4_FP,
	.vlan_id_base = 0x430,
	/* MT7620 GDM: enable checksum verification */
	.rx_csum_ctrl = 0x0600,
	.rx_csum_ctrl_set = GDM_ICS_EN | GDM_TCS_EN | GDM_UCS_EN,
	/* MT7620 GDM forward to CPU */
	.rx_csum_ctrl_clear = 0x7,

	.rx_csum_valid = RX4_V2_PKT_L4_VALID,
	.rx_csum_clear = RX4_V2_PKT_L4_ERR | RX4_V2_PKT_IP_ERR,

	.mac_adr_l = 0x13fe4,
	.mac_adr_h = 0x13ff8,

	.acl_ops = RALINK_ACL_V2_OPS,
	.foe_entries = 4096,
};

static const struct ralink_fe_soc_data mt76x8_data = {
	.name = "mt76x8",
	.reg_map = &pdma_v2_regs,
	.pdma_flags = PDMA_BT_SIZE_16WORDS | RX_2B_OFFSET,

	.pdma_sched = RALINK_PDMA_SCHED_WRR,
	.pdma_sched_regs = &pdmav2_sched_regs,
	.sdm_regs = &sdm_regs,

	.frontend_ops = RALINK_ESW_OPS,
	.txqs = 2,
	.rxqs = 2,

	.rx4_sp_direct = true,
	.tx4_port = RALINK_TX4_NONE,
	/* MT76x8 SDM:
	 * clear drop-on-checksum-error bits so errors are reported in RXD.
	 */
	.rx_csum_ctrl = 0x0c00,
	.rx_csum_ctrl_set = 0,
	.rx_csum_ctrl_clear = SDM_IPCS | SDM_TCPCS | SDM_UDPCS,
	.rx_csum_valid = RX4_V1_L4FVLD,
	.rx_csum_clear = RX4_V1_L4F | RX4_V1_IPF,

	.mac_adr_l = 0x0c0c,
	.mac_adr_h = 0x0c10,
};

const struct of_device_id ralink_fe_of_match[] = {
	{ .compatible = "ralink,rt2880-fe", .data = &rt2880_data },
	{ .compatible = "ralink,rt305x-fe", .data = &rt305x_data },
	{ .compatible = "ralink,rt3883-fe", .data = &rt3883_data },
	{ .compatible = "ralink,rt5350-fe", .data = &rt5350_data },
	{ .compatible = "mediatek,mt7620-fe", .data = &mt7620_data },
	{ .compatible = "mediatek,mt76x8-fe", .data = &mt76x8_data },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, ralink_fe_of_match);
