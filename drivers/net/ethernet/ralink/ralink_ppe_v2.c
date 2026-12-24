// SPDX-License-Identifier: GPL-2.0

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/kernel.h>

#include "ralink_ppe.h"
#include "ralink_ppe_offload.h"
#include "ralink_ppe_v2_foe.h"
#include "ralink_ppe_v2_regs.h"

#include "ralink_fe.h"
#include "ralink_gsw.h"

/*
 * HNATv2 policy defaults.
 *
 * The initial implementation deliberately follows the PPEv1 hardware
 * learning model:
 *
 *   MISS -> CPU + build UNBIND
 *        -> HIT_UNBIND_RATE_REACH
 *        -> Linux authorizes exact tuple
 *        -> software promotes learned FOE slot to BIND
 */
#define RALINK_PPE_V2_BIND_RATE_PPS		30

#define RALINK_PPE_V2_KA_TIMER_VAL		1
#define RALINK_PPE_V2_TCP_KA_VAL		1
#define RALINK_PPE_V2_UDP_KA_VAL		1

#define RALINK_PPE_V2_UNBIND_TIMEOUT	3
#define RALINK_PPE_V2_UNBIND_MIN_PACKETS	1000

#define RALINK_PPE_V2_TCP_TIMEOUT		5
#define RALINK_PPE_V2_UDP_TIMEOUT		5
#define RALINK_PPE_V2_FIN_TIMEOUT		5
#define RALINK_PPE_V2_NTU_TIMEOUT		5

/*
 * Keep the same conservative occupancy policy as PPEv1.
 *
 * These values are software policy rather than part of the HNATv2
 * descriptor ABI.
 */
#define RALINK_PPE_V2_QUARTER_LIMIT		100
#define RALINK_PPE_V2_HALF_LIMIT		50
#define RALINK_PPE_V2_FULL_LIMIT		25

struct ralink_ppe_v2_foe_config {
	enum ralink_ppe_v2_tbl_size tbl_size;
};

static int
ralink_ppe_v2_get_foe_config(u32 entries, struct ralink_ppe_v2_foe_config *cfg)
{
	switch (entries) {
	case 1024:
		cfg->tbl_size = RALINK_PPE_V2_TBL_1K;
		break;
	case 2048:
		cfg->tbl_size = RALINK_PPE_V2_TBL_2K;
		break;
	case 4096:
		cfg->tbl_size = RALINK_PPE_V2_TBL_4K;
		break;
	case 8192:
		cfg->tbl_size = RALINK_PPE_V2_TBL_8K;
		break;
	case 16384:
		cfg->tbl_size = RALINK_PPE_V2_TBL_16K;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static void ralink_ppe_v2_clear_table(struct ralink_ppe *ppe)
{
	size_t size = (size_t)ppe->foe_entries * ppe->foe_entry_size;

	memset(ppe->foe_table, 0, size);
	dma_wmb();
}

static void ralink_ppe_v2_config_ip_prot(struct ralink_ppe *ppe)
{
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_IP_PROT_CHK, 0xffffffff);
}

static void ralink_ppe_v2_set_bind_rate(struct ralink_ppe *ppe, u32 pps)
{
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_BNDR,
		   FIELD_PREP(RALINK_PPE_V2_BIND_RATE, pps));
}

static void
ralink_ppe_v2_set_entry_limits(struct ralink_ppe *ppe, u16 full,
			   u16 half, u16 quarter)
{
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_BIND_LMT_0,
		   FIELD_PREP(RALINK_PPE_V2_BIND_LMT0_QUARTER, quarter) |
		   FIELD_PREP(RALINK_PPE_V2_BIND_LMT0_HALF, half));

	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_BIND_LMT_1,
		   FIELD_PREP(RALINK_PPE_V2_BIND_LMT1_FULL, full));
}

static void
ralink_ppe_v2_set_ka_interval(struct ralink_ppe *ppe, u16 timer,
			  u8 tcp, u8 udp)
{
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_KA,
		   FIELD_PREP(RALINK_PPE_V2_KA_TIMER, timer) |
		   FIELD_PREP(RALINK_PPE_V2_KA_TCP, tcp) |
		   FIELD_PREP(RALINK_PPE_V2_KA_UDP, udp));
}

static void
ralink_ppe_v2_set_unbind_age(struct ralink_ppe *ppe, u16 min_packets,
			 u8 timeout)
{
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_UNB_AGE,
		   FIELD_PREP(RALINK_PPE_V2_UNB_AGE_MIN_PKT, min_packets) |
		   FIELD_PREP(RALINK_PPE_V2_UNB_AGE_DELTA, timeout));
}

static void
ralink_ppe_v2_set_bind_age(struct ralink_ppe *ppe, u16 tcp_timeout,
		       u16 udp_timeout, u16 ntu_timeout,
		       u16 fin_timeout)
{
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_BND_AGE_0,
		   FIELD_PREP(RALINK_PPE_V2_BND_AGE0_UDP, udp_timeout) |
		   FIELD_PREP(RALINK_PPE_V2_BND_AGE0_NTU, ntu_timeout));

	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_BND_AGE_1,
		   FIELD_PREP(RALINK_PPE_V2_BND_AGE1_TCP, tcp_timeout) |
		   FIELD_PREP(RALINK_PPE_V2_BND_AGE1_FIN, fin_timeout));
}

static void
ralink_ppe_v2_config_table(struct ralink_ppe *ppe,
		       const struct ralink_ppe_v2_foe_config *cfg)
{
	u32 val;

	val = FIELD_PREP(RALINK_PPE_V2_TB_ENTRY_NUM, cfg->tbl_size) |
	      RALINK_PPE_V2_TB_ENTRY_SIZE |
	      FIELD_PREP(RALINK_PPE_V2_TB_MISS_ACTION,
			 RALINK_PPE_V2_MISS_CPU_BUILD) |
	      RALINK_PPE_V2_TB_UNB_AGE_EN |
	      RALINK_PPE_V2_TB_TCP_AGE_EN |
	      RALINK_PPE_V2_TB_UDP_AGE_EN |
	      RALINK_PPE_V2_TB_FIN_AGE_EN |
	      FIELD_PREP(RALINK_PPE_V2_TB_KA_CFG,
			 RALINK_PPE_V2_KA_DUP_OLD_HDR) |
	      FIELD_PREP(RALINK_PPE_V2_TB_HASH_MODE,
			 RALINK_PPE_V2_HASH_MODE_1);

	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_TB_CFG, val);
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_HASH_SEED,
		   RALINK_PPE_V2_HASH_SEED);
}

static void ralink_ppe_v2_config_fp_bmap(struct ralink_ppe *ppe)
{
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_FP_BMAP_0, 0x00020001);
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_FP_BMAP_1, 0x00080004);
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_FP_BMAP_2, 0x00200010);
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_FP_BMAP_3, 0x00800040);
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_FP_BMAP_4, 0x003f0000);
}

void ralink_ppe_v2_cache_clear(struct ralink_ppe *ppe)
{
	ralink_ppe_m32(ppe, RALINK_V2_REG_PPE_CAH_CTRL,
		   RALINK_PPE_V2_CAH_CTRL_CLEAR,
		   RALINK_PPE_V2_CAH_CTRL_CLEAR);

	ralink_ppe_m32(ppe, RALINK_V2_REG_PPE_CAH_CTRL,
		   RALINK_PPE_V2_CAH_CTRL_CLEAR, 0);
}

static void ralink_ppe_v2_config_cache(struct ralink_ppe *ppe, bool enable)
{
	u32 val;

	ralink_ppe_v2_cache_clear(ppe);

	val = ralink_ppe_r32(ppe, RALINK_V2_REG_PPE_CAH_CTRL);

	if (enable)
		val |= RALINK_PPE_V2_CAH_CTRL_EN;
	else
		val &= ~RALINK_PPE_V2_CAH_CTRL_EN;

	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_CAH_CTRL, val);
}

static void ralink_ppe_v2_config_global(struct ralink_ppe *ppe)
{
	/*
	 * MT7620 reference configuration does not set GLO_CFG.EN.
	 * TTL=0 packets are returned to CPU.
	 */
	ralink_ppe_m32(ppe, RALINK_V2_REG_PPE_GLO_CFG,
		   RALINK_PPE_V2_TTL0_DROP, 0);
}

static void ralink_ppe_v2_config_mt7620_fe(struct ralink_ppe *ppe)
{
	u32 val;

	val = ralink_ppe_r32(ppe, 0x0d00);
	val &= ~0x7777;
	ralink_ppe_w32(ppe, 0x0d00, val);
}

static void ralink_ppe_v2_enable_flows(struct ralink_ppe *ppe)
{
	u32 val;

	/* Enable only the IPv4 unicast modes used during bring-up. */
	val = RALINK_PPE_V2_FUC_FOE |
	      RALINK_PPE_V2_IPV4_NAT_EN |
	      RALINK_PPE_V2_IPV4_NAPT_EN;

	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_FLOW_CFG, val);
}

static void ralink_ppe_v2_disable_flows(struct ralink_ppe *ppe)
{
	/*
	 * PPE is quiescent here. Use a full write so bootloader state
	 * cannot leave unrelated flow modes enabled.
	 */
	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_FLOW_CFG, 0);
}

static int ralink_ppe_v2_start(struct ralink_ppe *ppe)
{
	if (!ppe->fe->gsw)
		return -ENODEV;

	ralink_gsw_ppe_enable(ppe->fe->gsw, true);

	return 0;
}

static void ralink_ppe_v2_stop(struct ralink_ppe *ppe)
{
	if (ppe->fe->gsw)
		ralink_gsw_ppe_enable(ppe->fe->gsw, false);
}

static int ralink_ppe_v2_hw_init(struct ralink_ppe *ppe)
{
	struct ralink_ppe_v2_foe_config cfg;
	int err;

	err = ralink_ppe_v2_get_foe_config(ppe->foe_entries, &cfg);
	if (err) {
		dev_err(ppe->dev,
			"unsupported PPEv2 FOE table size: %u\n",
			ppe->foe_entries);
		return err;
	}

	if (WARN_ON_ONCE(upper_32_bits((u64)ppe->foe_phys)))
		return -ERANGE;

	/* Nothing may enter PPE while its global state is incomplete. */
	ralink_ppe_v2_disable_flows(ppe);

	ralink_ppe_w32(ppe, RALINK_V2_REG_PPE_TB_BASE,
		   lower_32_bits(ppe->foe_phys));

	ralink_ppe_v2_clear_table(ppe);
	ralink_ppe_v2_config_table(ppe, &cfg);

	ralink_ppe_v2_config_ip_prot(ppe);

	ralink_ppe_v2_set_bind_rate(ppe, RALINK_PPE_V2_BIND_RATE_PPS);

	ralink_ppe_v2_set_entry_limits(ppe,
				   RALINK_PPE_V2_FULL_LIMIT,
				   RALINK_PPE_V2_HALF_LIMIT,
				   RALINK_PPE_V2_QUARTER_LIMIT);

	ralink_ppe_v2_set_ka_interval(ppe,
				  RALINK_PPE_V2_KA_TIMER_VAL,
				  RALINK_PPE_V2_TCP_KA_VAL,
				  RALINK_PPE_V2_UDP_KA_VAL);

	ralink_ppe_v2_set_unbind_age(ppe,
				 RALINK_PPE_V2_UNBIND_MIN_PACKETS,
				 RALINK_PPE_V2_UNBIND_TIMEOUT);

	ralink_ppe_v2_set_bind_age(ppe,
			       RALINK_PPE_V2_TCP_TIMEOUT,
			       RALINK_PPE_V2_UDP_TIMEOUT,
			       RALINK_PPE_V2_NTU_TIMEOUT,
			       RALINK_PPE_V2_FIN_TIMEOUT);

	ralink_ppe_v2_config_fp_bmap(ppe);

	/* Preserve the known-working bring-up configuration. */
	ralink_ppe_v2_config_cache(ppe, false);
	ralink_ppe_v2_config_mt7620_fe(ppe);
	ralink_ppe_v2_config_global(ppe);

	/* Enable packet processing last. */
	ralink_ppe_v2_enable_flows(ppe);

	dma_wmb();

	dev_info(ppe->dev,
		 "Ralink PPEv2 initialized, FOE table=%u entries\n",
		 ppe->foe_entries);

	return 0;
}

static void ralink_ppe_v2_hw_deinit(struct ralink_ppe *ppe)
{
	if (!ppe)
		return;

	/*
	 * GSW steering must already have been disabled before the FOE table
	 * can be released.
	 */
	ralink_ppe_v2_disable_flows(ppe);

	ralink_ppe_offload_reset(ppe);
}

const struct ralink_ppe_ops ralink_ppe_v2_ops = {
	.init			= ralink_ppe_v2_hw_init,
	.deinit			= ralink_ppe_v2_hw_deinit,
	.start			= ralink_ppe_v2_start,
	.stop			= ralink_ppe_v2_stop,
	.offload		= &ralink_ppe_v2_offload_ops,
	.foe_entry_size		= sizeof(struct ralink_ppe_v2_foe_entry),
	.cpu_reason_unbind_rate	= RALINK_PPE_V2_REASON_HIT_UNBIND_RATE_REACH,
	.cpu_reason_keepalive	= RALINK_PPE_V2_REASON_HIT_BIND_KA_DUP_OLD_HDR,
	.cpu_reason_force_cpu	= RALINK_PPE_V2_REASON_HIT_BIND_FORCE_TO_CPU,
};
