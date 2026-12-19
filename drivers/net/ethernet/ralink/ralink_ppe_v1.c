// SPDX-License-Identifier: GPL-2.0

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/kernel.h>

#include "ralink_fe.h"
#include "ralink_esw.h"
#include "ralink_ppe.h"
#include "ralink_ppe_offload.h"
#include "ralink_ppe_v1_foe.h"
#include "ralink_ppe_v1_regs.h"
/*
 * PPEv1 policy defaults from the original Ralink HNAT driver.
 *
 * These remain driver-local rather than Kconfig options. FOE table size
 * itself is selected by SoC data.
 */
#define RALINK_PPE_BIND_RATE_PPS		30

#define RALINK_PPE_KA_TIMER			1

#define RALINK_PPE_UNBIND_TIMEOUT		3
#define RALINK_PPE_UNBIND_MIN_PACKETS	1000

#define RALINK_PPE_TCP_TIMEOUT		5
#define RALINK_PPE_UDP_TIMEOUT		5
#define RALINK_PPE_FIN_TIMEOUT		5

struct ralink_ppe_v1_foe_config {
	enum ralink_foe_tbl_size tbl_size;

	/*
	 * Vendor TCP/UDP KA multiplier for this table size.
	 *
	 * Effective nominal intervals with KA_TIMER=1 are:
	 *
	 *	1K	5 seconds
	 *	2K	6 seconds
	 *	4K	4 seconds
	 *	8K	8 seconds
	 *	16K	16 seconds
	 */
	u8 ka_interval;
};

static int
ralink_ppe_v1_get_foe_config(u32 entries,
			 struct ralink_ppe_v1_foe_config *cfg)
{
	switch (entries) {
	case 1024:
		cfg->tbl_size = RALINK_FOE_TBL_1K;
		cfg->ka_interval = 5;
		break;
	case 2048:
		cfg->tbl_size = RALINK_FOE_TBL_2K;
		cfg->ka_interval = 3;
		break;
	case 4096:
		cfg->tbl_size = RALINK_FOE_TBL_4K;
		cfg->ka_interval = 1;
		break;
	case 8192:
		cfg->tbl_size = RALINK_FOE_TBL_8K;
		cfg->ka_interval = 1;
		break;
	case 16384:
		cfg->tbl_size = RALINK_FOE_TBL_16K;
		cfg->ka_interval = 1;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static void ralink_ppe_v1_set_gdma_fwd(struct ralink_ppe *ppe, bool enable)
{
	ralink_ppe_m32(ppe, RALINK_REG_GDMA1_FWD_CFG,
		   RALINK_GDM_ALL_FRC_MASK,
		   enable ? RALINK_GDM_ALL_FRC_PPE : 0);

	if (ppe->fe->soc->num_gmacs > 1)
		ralink_ppe_m32(ppe, RALINK_REG_GDMA2_FWD_CFG,
			   RALINK_GDM_ALL_FRC_MASK,
			   enable ? RALINK_GDM_ALL_FRC_PPE : 0);
}

static void ralink_ppe_v1_enable_foe(struct ralink_ppe *ppe, bool enable)
{
	u32 mask;

	/*
	 * PPEv1 offload supported by this driver is IPv4 NAT/NAPT only.
	 * IPv6 support belongs to PPEv2/HNATv2 and must not leak into
	 * the PPEv1 implementation.
	 */
	mask = RALINK_PPE_IPV4_NAPT_EN |
	       RALINK_PPE_IPV4_NAT_EN |
	       RALINK_PPE_FUC_FOE |
	       RALINK_PPE_FMC_FOE |
	       RALINK_PPE_FBC_FOE;

	ralink_ppe_m32(ppe, RALINK_REG_PPE_FLOW_SET,
		   mask, enable ? mask : 0);
}

static void ralink_ppe_v1_config_engine(struct ralink_ppe *ppe)
{
	u32 mask, val;
	int i;

	/* DSCP -> UP, eight consecutive DSCP values per UP. */
	for (i = 0; i < 8; i++)
		ralink_ppe_w32(ppe, RALINK_REG_DSCP0_7_MAP_UP + i * 4,
			   i * 0x11111111U);

	/* Priority resolution: ACL > FOE > DSCP > VLAN > port. */
	ralink_ppe_w32(ppe, RALINK_REG_UP_RES,
		   FIELD_PREP(RALINK_UP_AUP_MASK, 7) |
		   FIELD_PREP(RALINK_UP_FUP_MASK, 6) |
		   FIELD_PREP(RALINK_UP_DUP_MASK, 5) |
		   FIELD_PREP(RALINK_UP_VUP_MASK, 4) |
		   FIELD_PREP(RALINK_UP_PUP_MASK, 3));

	/* UP -> PCP, identity mapping. */
	ralink_ppe_w32(ppe, RALINK_REG_UP_MAP_VPRI, 0x76543210);

	/* PPE uses GDMA queues 0-2, leaving Q3 available. */
	ralink_ppe_w32(ppe, RALINK_REG_UP_MAP_AC, 0x0000a500);

	mask = RALINK_PPE_TTL0_DROP |
	       RALINK_PPE_VPRI_EN |
	       RALINK_PPE_DPRI_EN |
	       RALINK_PPE_REG_VPRI |
	       RALINK_PPE_REG_DSCP |
	       RALINK_PPE_RED_MODE_MASK;

	val = RALINK_PPE_VPRI_EN |
	      RALINK_PPE_DPRI_EN |
	      FIELD_PREP(RALINK_PPE_RED_MODE_MASK, 1);

	if (ppe->fe->esw && !ppe->fe->esw->passthrough)
		val |= RALINK_PPE_REG_VPRI;

	ralink_ppe_m32(ppe, RALINK_REG_PPE_GLO_CFG, mask, val);
}

static void ralink_ppe_v1_enable_engine(struct ralink_ppe *ppe, bool enable)
{
	ralink_ppe_m32(ppe, RALINK_REG_PPE_GLO_CFG,
		   RALINK_PPE_GLO_EN,
		   enable ? RALINK_PPE_GLO_EN : 0);
}

static void ralink_ppe_v1_set_bind_rate(struct ralink_ppe *ppe, u32 pps)
{
	/*
	 * PPE_FOE_BNDR is the packet-per-second threshold which causes an
	 * UNBIND entry to report HIT_UNBIND_RATE_REACH.
	 */
	ralink_ppe_w32(ppe, RALINK_REG_PPE_FOE_BNDR, pps);
}

static void
ralink_ppe_v1_set_max_entry_limit(struct ralink_ppe *ppe, u16 full,
			      u16 half, u16 quarter)
{
	ralink_ppe_w32(ppe, RALINK_REG_PPE_FOE_LMT1,
		   FIELD_PREP(RALINK_FOE_LMT1_QUARTER_MASK, quarter) |
		   FIELD_PREP(RALINK_FOE_LMT1_HALF_MASK, half));

	ralink_ppe_w32(ppe, RALINK_REG_PPE_FOE_LMT2,
		   FIELD_PREP(RALINK_FOE_LMT2_FULL_MASK, full));
}

static void
ralink_ppe_v1_set_ka_interval(struct ralink_ppe *ppe, u16 timer,
			  u8 tcp, u8 udp)
{
	u32 mask, val;

	mask = RALINK_FOE_KA_TIMER_MASK |
	       RALINK_FOE_KA_TCP_MASK |
	       RALINK_FOE_KA_UDP_MASK;

	val = FIELD_PREP(RALINK_FOE_KA_TIMER_MASK, timer) |
	      FIELD_PREP(RALINK_FOE_KA_TCP_MASK, tcp) |
	      FIELD_PREP(RALINK_FOE_KA_UDP_MASK, udp);

	ralink_ppe_m32(ppe, RALINK_REG_PPE_FOE_KA, mask, val);
}

static void
ralink_ppe_v1_set_unbind_age(struct ralink_ppe *ppe, u16 min_packets,
			 u8 timeout)
{
	u32 mask, val;

	mask = RALINK_FOE_UNB_AGE_MIN_PKT_MASK |
	       RALINK_FOE_UNB_AGE_DELTA_MASK;

	val = FIELD_PREP(RALINK_FOE_UNB_AGE_MIN_PKT_MASK, min_packets) |
	      FIELD_PREP(RALINK_FOE_UNB_AGE_DELTA_MASK, timeout);

	ralink_ppe_m32(ppe, RALINK_REG_PPE_FOE_UNB_AGE, mask, val);
}

static void
ralink_ppe_v1_set_bind_age(struct ralink_ppe *ppe, u16 tcp_timeout,
		       u16 udp_timeout, u16 fin_timeout)
{
	u32 val;

	ralink_ppe_m32(ppe, RALINK_REG_PPE_FOE_BND_AGE0,
		   RALINK_FOE_BND_AGE0_UDP_MASK,
		   FIELD_PREP(RALINK_FOE_BND_AGE0_UDP_MASK,
			      udp_timeout));

	val = FIELD_PREP(RALINK_FOE_BND_AGE1_TCP_MASK, tcp_timeout) |
	      FIELD_PREP(RALINK_FOE_BND_AGE1_FIN_MASK, fin_timeout);

	ralink_ppe_m32(ppe, RALINK_REG_PPE_FOE_BND_AGE1,
		   RALINK_FOE_BND_AGE1_TCP_MASK |
		   RALINK_FOE_BND_AGE1_FIN_MASK,
		   val);
}

static void
ralink_ppe_v1_config_foe(struct ralink_ppe *ppe,
		     const struct ralink_ppe_v1_foe_config *cfg)
{
	u32 mask, val;

	/*
	 * PPEv1 learning model:
	 *
	 *   packet miss
	 *        |
	 *        v
	 *   CPU + build UNBIND
	 *        |
	 *        v
	 *   hardware measures flow rate
	 *        |
	 *        v
	 *   HIT_UNBIND_RATE_REACH
	 *        |
	 *        v
	 *   Linux verifies exact flow authorization
	 *        |
	 *        v
	 *   promote learned FOE entry to BIND
	 *
	 * Software deliberately does not reproduce the undocumented PPE
	 * hashing/collision algorithm. Hardware supplies the FOE index.
	 */

	mask = RALINK_FOE_TBL_SIZE_MASK |
	       RALINK_FOE_HASH_MODE |
	       RALINK_FOE_MISS_MASK |
	       RALINK_FOE_UNB_AGE_EN |
	       RALINK_FOE_TCP_AGE_EN |
	       RALINK_FOE_UDP_AGE_EN |
	       RALINK_FOE_FIN_AGE_EN |
	       RALINK_FOE_KA_ORIGINAL_HEADER |
	       RALINK_FOE_KA_EN;

	val = FIELD_PREP(RALINK_FOE_TBL_SIZE_MASK, cfg->tbl_size) |
	      RALINK_FOE_HASH_MODE |
	      FIELD_PREP(RALINK_FOE_MISS_MASK, RALINK_FOE_MISS_CPU_BUILD) |
	      RALINK_FOE_UNB_AGE_EN |
	      RALINK_FOE_TCP_AGE_EN |
	      RALINK_FOE_UDP_AGE_EN |
	      RALINK_FOE_FIN_AGE_EN |
	      RALINK_FOE_KA_EN;

	/*
	 * RALINK_FOE_KA_ORIGINAL_HEADER deliberately remains clear.
	 *
	 * PPEv1 vendor default:
	 *
	 *	0 = keepalive packet with rewritten/new header
	 *	1 = keepalive packet with original header
	 */
	ralink_ppe_m32(ppe, RALINK_REG_PPE_FOE_CFG, mask, val);

	ralink_ppe_v1_set_bind_rate(ppe, RALINK_PPE_BIND_RATE_PPS);

	ralink_ppe_v1_set_max_entry_limit(ppe,
				      RALINK_PPE_FOE_FULL_LIMIT,
				      RALINK_PPE_FOE_HALF_LIMIT,
				      RALINK_PPE_FOE_QUARTER_LIMIT);

	ralink_ppe_v1_set_ka_interval(ppe, RALINK_PPE_KA_TIMER,
				  cfg->ka_interval,
				  cfg->ka_interval);

	ralink_ppe_v1_set_unbind_age(ppe,
				 RALINK_PPE_UNBIND_MIN_PACKETS,
				 RALINK_PPE_UNBIND_TIMEOUT);

	ralink_ppe_v1_set_bind_age(ppe,
			       RALINK_PPE_TCP_TIMEOUT,
			       RALINK_PPE_UDP_TIMEOUT,
			       RALINK_PPE_FIN_TIMEOUT);
}

static void ralink_ppe_v1_foe_clear_all(struct ralink_ppe *ppe)
{
	size_t size;

	size = (size_t)ppe->foe_entries * ppe->foe_entry_size;

	memset(ppe->foe_table, 0, size);
	dma_wmb();
}

static int ralink_ppe_v1_start(struct ralink_ppe *ppe)
{
	struct ralink_ppe_v1_foe_config cfg;
	int err;

	if (!ppe || !ppe->foe_table)
		return -EINVAL;

	err = ralink_ppe_v1_get_foe_config(ppe->foe_entries, &cfg);
	if (err) {
		dev_err(ppe->dev, "unsupported PPEv1 FOE table size: %u\n",
			ppe->foe_entries);
		return err;
	}

	/*
	 * Begin from a quiescent hardware state. This also makes start()
	 * independent of firmware/bootloader leftovers.
	 */
	ralink_ppe_v1_set_gdma_fwd(ppe, false);
	ralink_ppe_v1_enable_engine(ppe, false);
	ralink_ppe_v1_enable_foe(ppe, false);

	/*
	 * Any previous FOE index association is invalid after this clear.
	 * Keep Linux's authorized exact tuples, but forget their old hardware
	 * slots so they can be learned and rebound after restart.
	 */
	ralink_ppe_offload_reset(ppe);

	ralink_ppe_v1_foe_clear_all(ppe);

	if (WARN_ON_ONCE(upper_32_bits((u64)ppe->foe_phys)))
		return -ERANGE;

	ralink_ppe_w32(ppe, RALINK_REG_PPE_FOE_BASE,
		   lower_32_bits(ppe->foe_phys));

	ralink_ppe_v1_config_foe(ppe, &cfg);
	ralink_ppe_v1_config_engine(ppe);

	/*
	 * Ensure coherent table initialization is globally visible before
	 * PPE can consume it.
	 */
	dma_wmb();

	ralink_ppe_v1_enable_foe(ppe, true);
	ralink_ppe_v1_enable_engine(ppe, true);

	/*
	 * Last step: once GDMA forwards packets to PPE, RX may immediately
	 * start reporting PPE CPU reasons and learned FOE indices.
	 */
	ralink_ppe_v1_set_gdma_fwd(ppe, true);

	dev_info(ppe->dev,
		 "Ralink PPEv1 started, FOE table=%u entries\n",
		 ppe->foe_entries);

	return 0;
}

static void ralink_ppe_v1_stop(struct ralink_ppe *ppe)
{
	if (!ppe)
		return;

	/*
	 * Prevent new packets from entering PPE before changing engine state.
	 */
	ralink_ppe_v1_set_gdma_fwd(ppe, false);

	ralink_ppe_v1_enable_engine(ppe, false);
	ralink_ppe_v1_enable_foe(ppe, false);

	/*
	 * Hardware FOE indices must not survive a stop/start cycle as valid
	 * software associations.
	 */
	ralink_ppe_offload_reset(ppe);
}

const struct ralink_ppe_ops ralink_ppe_v1_ops = {
	.start			= ralink_ppe_v1_start,
	.stop			= ralink_ppe_v1_stop,
	.offload		= &ralink_ppe_v1_offload_ops,
	.foe_entry_size		= sizeof(struct ralink_ppe_v1_foe_entry),
	.cpu_reason_unbind_rate	= RALINK_PPE_V1_REASON_HIT_UNBIND_RATE_REACH,
	.cpu_reason_keepalive	= RALINK_PPE_V1_REASON_HIT_BIND_KEEPALIVE,
	.cpu_reason_force_cpu	= RALINK_PPE_V1_REASON_HIT_BIND_FORCE_TO_CPU,
};
