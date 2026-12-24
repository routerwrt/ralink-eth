// SPDX-License-Identifier: GPL-2.0
/*
 * Ralink embedded switch frontend.
 * Copyright (c) 2026 Richard van Schagen <richard@routerwrt.org>
 */
#include <linux/clk.h>
#include <linux/math64.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/iopoll.h>
#include <linux/of_address.h>
#include <linux/of_clk.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/phylink.h>

#include "ralink_fe.h"
#include "ralink_esw.h"

static inline u32 ralink_esw_r32(struct ralink_esw *esw, u32 reg)
{
	return readl_relaxed(esw->base + reg);
}

static inline void ralink_esw_w32(struct ralink_esw *esw, u32 reg, u32 val)
{
	writel_relaxed(val, esw->base + reg);
}

void ralink_esw_rmw(struct ralink_esw *esw, u32 reg, u32 mask, u32 set)
{
	u32 val;

	mutex_lock(&esw->reg_mutex);

	val = ralink_esw_r32(esw, reg);
	val &= ~mask;
	val |= (set & mask);
	ralink_esw_w32(esw, reg, val);

	mutex_unlock(&esw->reg_mutex);
}

/*
 * PCR1.RD_RDY and PCR1.WT_DONE are read-clear completion bits.
 * Read PCR1 before starting a transaction to drop any stale completion
 * state, then read it again after completion to fetch data / acknowledge
 * completion.
 */
static int ralink_esw_mdio_wait(struct ralink_esw *esw, u32 mask, u32 *val)
{
	return readl_poll_timeout(esw->base + RALINK_ESW_PCR1,
				  *val, *val & mask, 1,
				  RALINK_ESW_MDIO_TIMEOUT_US);
}

static int ralink_esw_mdio_read(struct mii_bus *bus, int phy, int reg)
{
	struct ralink_esw *esw = bus->priv;
	u32 pcr1;
	int ret;

	/* Clear stale read-clear completion bits. */
	ralink_esw_r32(esw, RALINK_ESW_PCR1);

	ralink_esw_w32(esw, RALINK_ESW_PCR0,
		       RALINK_ESW_PCR0_RD_PHY_CMD |
		       FIELD_PREP(RALINK_ESW_PCR0_PHY_REG, reg) |
		       FIELD_PREP(RALINK_ESW_PCR0_PHY_ADDR, phy));

	ret = ralink_esw_mdio_wait(esw, RALINK_ESW_PCR1_RD_RDY, &pcr1);
	if (ret) {
		dev_err(esw->dev, "MDIO read timeout: phy=%d reg=%d\n",
			phy, reg);
		return ret;
	}

	return FIELD_GET(RALINK_ESW_PCR1_RD_DATA, pcr1);
}

static int ralink_esw_mdio_write(struct mii_bus *bus, int phy,
				int reg, u16 val)
{
	struct ralink_esw *esw = bus->priv;
	u32 pcr1;
	int ret;

	/* Clear stale read-clear completion bits. */
	ralink_esw_r32(esw, RALINK_ESW_PCR1);

	ralink_esw_w32(esw, RALINK_ESW_PCR0,
		       RALINK_ESW_PCR0_WT_PHY_CMD |
		       FIELD_PREP(RALINK_ESW_PCR0_WT_DATA, val) |
		       FIELD_PREP(RALINK_ESW_PCR0_PHY_REG, reg) |
		       FIELD_PREP(RALINK_ESW_PCR0_PHY_ADDR, phy));

	ret = ralink_esw_mdio_wait(esw, RALINK_ESW_PCR1_WT_DONE, &pcr1);
	if (ret)
		dev_err(esw->dev, "MDIO write timeout: phy=%d reg=%d\n",
			phy, reg);

	return ret;
}

static int ralink_esw_mdio_register(struct ralink_esw *esw)
{
	struct device_node *mdio_np;
	struct mii_bus *bus;
	int ret;

	mdio_np = of_get_child_by_name(esw->np, "mdio");
	if (!mdio_np)
		return 0;

	bus = devm_mdiobus_alloc(esw->dev);
	if (!bus) {
		of_node_put(mdio_np);
		return -ENOMEM;
	}

	bus->name = "ralink-esw-mdio";
	bus->read = ralink_esw_mdio_read;
	bus->write = ralink_esw_mdio_write;
	bus->parent = esw->dev;
	bus->priv = esw;

	snprintf(bus->id, MII_BUS_ID_SIZE, "%s-esw", dev_name(esw->dev));

	ret = devm_of_mdiobus_register(esw->dev, bus, mdio_np);
	of_node_put(mdio_np);
	if (ret)
		return dev_err_probe(esw->dev, ret,
				"failed to register MDIO bus\n");

	return 0;
}

static inline u32 ralink_esw_port_bit(unsigned int shift, unsigned int port)
{
	return BIT(shift + port);
}

static inline void
ralink_esw_set_port_bit(struct ralink_esw *esw, u32 reg, unsigned int shift,
			unsigned int port, bool enable)
{
	u32 mask = ralink_esw_port_bit(shift, port);

	ralink_esw_rmw(esw, reg, mask, enable ? mask : 0);
}

static inline void
ralink_esw_fpa_set_force_mode(struct ralink_esw *esw, unsigned int port, bool en)
{
	ralink_esw_set_port_bit(esw, RALINK_ESW_FPA,
				RALINK_ESW_FPA_FORCE_MODE_SHIFT,
				port, en);
}

static inline void
ralink_esw_fpa1_set_force_mode(struct ralink_esw *esw, unsigned int port,
			       bool enable)
{
	u32 bit = (port == 5) ? RALINK_ESW_FPA1_FORCE_EN0
			      : RALINK_ESW_FPA1_FORCE_EN1;

	ralink_esw_rmw(esw, RALINK_ESW_FPA1, bit, enable ? bit : 0);
}

static inline void
ralink_esw_fpa_set_link(struct ralink_esw *esw, unsigned int port, bool up)
{
	ralink_esw_set_port_bit(esw, RALINK_ESW_FPA,
				RALINK_ESW_FPA_FORCE_LNK_SHIFT,
				port, up);
}

static inline void
ralink_esw_fpa1_set_link(struct ralink_esw *esw, unsigned int port, bool up)
{
	u32 bit = (port == 5) ? RALINK_ESW_FPA1_FORCE_LNK0
			      : RALINK_ESW_FPA1_FORCE_LNK1;

	ralink_esw_rmw(esw, RALINK_ESW_FPA1, bit, up ? bit : 0);
}

static inline void
ralink_esw_fpa_set_speed(struct ralink_esw *esw, unsigned int port, int speed)
{
	ralink_esw_set_port_bit(esw, RALINK_ESW_FPA,
				RALINK_ESW_FPA_FORCE_SPD_SHIFT,
				port, speed == SPEED_100);
}

static inline void
ralink_esw_fpa1_set_speed(struct ralink_esw *esw, unsigned int port, int speed)
{
	u32 mask  = (port == 5) ? RALINK_ESW_FPA1_FORCE_SPD0
			       : RALINK_ESW_FPA1_FORCE_SPD1;
	u32 shift = (port == 5) ? RALINK_ESW_FPA1_FORCE_SPD0_SHIFT
			       : RALINK_ESW_FPA1_FORCE_SPD1_SHIFT;
	u32 val;

	switch (speed) {
	case SPEED_1000:
		val = 2;
		break;
	case SPEED_100:
		val = 1;
		break;
	default:
		val = 0;
		break;
	}

	ralink_esw_rmw(esw, RALINK_ESW_FPA1, mask, (val << shift) & mask);
}

static inline void
ralink_esw_fpa_set_duplex(struct ralink_esw *esw, unsigned int port, bool full)
{
	ralink_esw_set_port_bit(esw, RALINK_ESW_FPA,
				RALINK_ESW_FPA_FORCE_DPX_SHIFT,
				port, full);
}

static inline void
ralink_esw_fpa1_set_duplex(struct ralink_esw *esw, unsigned int port,
			   bool full)
{
	u32 bit = (port == 5) ? RALINK_ESW_FPA1_FORCE_DPX0
			      : RALINK_ESW_FPA1_FORCE_DPX1;

	ralink_esw_rmw(esw, RALINK_ESW_FPA1, bit, full ? bit : 0);
}

static inline void
ralink_esw_fpa_set_pause(struct ralink_esw *esw, unsigned int port, bool en)
{
	ralink_esw_set_port_bit(esw, RALINK_ESW_FPA,
				RALINK_ESW_FPA_FORCE_XFC_SHIFT,
				port, en);
}

static inline void
ralink_esw_fpa1_set_pause(struct ralink_esw *esw, unsigned int port,
			  bool tx_pause, bool rx_pause)
{
	u32 mask  = (port == 5) ? RALINK_ESW_FPA1_FORCE_XFC0
			       : RALINK_ESW_FPA1_FORCE_XFC1;
	u32 shift = (port == 5) ? RALINK_ESW_FPA1_FORCE_XFC0_SHIFT
			       : RALINK_ESW_FPA1_FORCE_XFC1_SHIFT;
	u32 val = (tx_pause ? 0x2 : 0) | (rx_pause ? 0x1 : 0);

	ralink_esw_rmw(esw, RALINK_ESW_FPA1, mask, (val << shift) & mask);
}

static void ralink_esw_port_set_force_mode(struct ralink_esw *esw, int port,
					   bool enable)
{
	if (port <= 4)
		ralink_esw_fpa_set_force_mode(esw, port, enable);
	else
		ralink_esw_fpa1_set_force_mode(esw, port, enable);
}

static void ralink_esw_port_set_link(struct ralink_esw *esw, int port, bool up)
{
	if (port <= 4)
		ralink_esw_fpa_set_link(esw, port, up);
	else
		ralink_esw_fpa1_set_link(esw, port, up);
}

static void ralink_esw_port_set_speed(struct ralink_esw *esw, int port, int speed)
{
	if (port <= 4)
		ralink_esw_fpa_set_speed(esw, port, speed);
	else
		ralink_esw_fpa1_set_speed(esw, port, speed);
}

static void ralink_esw_port_set_duplex(struct ralink_esw *esw, int port, bool full)
{
	if (port <= 4)
		ralink_esw_fpa_set_duplex(esw, port, full);
	else
		ralink_esw_fpa1_set_duplex(esw, port, full);
}

static void ralink_esw_port_set_pause(struct ralink_esw *esw, int port,
				      bool tx_pause, bool rx_pause)
{
	if (port <= 4)
		ralink_esw_fpa_set_pause(esw, port, tx_pause && rx_pause);
	else
		ralink_esw_fpa1_set_pause(esw, port, tx_pause, rx_pause);
}

static void ralink_esw_mac_config(struct phylink_config *config,
				  unsigned int mode,
				  const struct phylink_link_state *state)
{
	/* Nothing to program until link-up/link-down. */
}

static void ralink_esw_mac_link_down(struct phylink_config *config,
				     unsigned int mode,
				     phy_interface_t interface)
{
	struct ralink_port *port =
		container_of(config, struct ralink_port, phylink_config);
	struct ralink_esw *esw = port->fe->esw;

	ralink_esw_port_set_force_mode(esw, port->id, true);
	ralink_esw_port_set_link(esw, port->id, false);
}

static void ralink_esw_mac_link_up(struct phylink_config *config,
				   struct phy_device *phydev,
				   unsigned int mode,
				   phy_interface_t interface,
				   int speed, int duplex,
				   bool tx_pause, bool rx_pause)
{
	struct ralink_port *port =
		container_of(config, struct ralink_port, phylink_config);
	struct ralink_esw *esw = port->fe->esw;

	ralink_esw_port_set_force_mode(esw, port->id, true);
	ralink_esw_port_set_speed(esw, port->id, speed);
	ralink_esw_port_set_duplex(esw, port->id, duplex == DUPLEX_FULL);
	ralink_esw_port_set_pause(esw, port->id, tx_pause, rx_pause);
	ralink_esw_port_set_link(esw, port->id, true);
}

static const struct phylink_mac_ops ralink_esw_phylink_mac_ops = {
	.mac_config	= ralink_esw_mac_config,
	.mac_link_down	= ralink_esw_mac_link_down,
	.mac_link_up	= ralink_esw_mac_link_up,
};

static const char ralink_esw_stats_strings[][ETH_GSTRING_LEN] = {
	"rx_good_pkts",
	"rx_bad_pkts",
	"tx_good_pkts",
	"tx_collisions",
};

static int ralink_esw_get_sset_count(struct ralink_port *port)
{
	struct ralink_esw *esw = port->fe->esw;

	return esw->soc->has_tx_cntr ?
		ARRAY_SIZE(ralink_esw_stats_strings) : 2;
}

static void ralink_esw_get_strings(struct ralink_port *port, u8 *data)
{
	memcpy(data, ralink_esw_stats_strings,
	       ralink_esw_get_sset_count(port) * ETH_GSTRING_LEN);
}

static void ralink_esw_get_stats(struct ralink_port *port, u64 *data)
{
	struct ralink_esw *esw = port->fe->esw;
	struct ralink_esw_port_stats *stats = &esw->stats[port->id];

	mutex_lock(&esw->stats_mutex);

	data[0] = stats->rx_good_pkts;
	data[1] = stats->rx_bad_pkts;

	if (esw->soc->has_tx_cntr) {
		data[2] = stats->tx_good_pkts;
		data[3] = stats->tx_collisions;
	}

	mutex_unlock(&esw->stats_mutex);
}

#define RALINK_ESW_STATS_INTERVAL	msecs_to_jiffies(250)

static void ralink_esw_stats_update(struct ralink_esw *esw)
{
	struct ralink_esw_port_stats *stats;
	u32 val;
	int port;

	mutex_lock(&esw->stats_mutex);

	for (port = 0; port < RALINK_ESW_CPU_PORT; port++) {
		if (!(esw->user_port_mask & BIT(port)))
			continue;

		stats = &esw->stats[port];

		val = ralink_esw_r32(esw, RALINK_ESW_P0PC + port * 4);

		stats->rx_good_pkts +=
			(u16)((u16)val - (u16)stats->prev_rx);
		stats->rx_bad_pkts +=
			(u16)((val >> 16) - (stats->prev_rx >> 16));

		stats->prev_rx = val;

		if (!esw->soc->has_tx_cntr)
			continue;

		val = ralink_esw_r32(esw, RALINK_ESW_P0TPC + port * 4);

		stats->tx_good_pkts +=
			(u16)((u16)val - (u16)stats->prev_tx);
		stats->tx_collisions +=
			(u16)((val >> 16) - (stats->prev_tx >> 16));

		stats->prev_tx = val;
	}

	mutex_unlock(&esw->stats_mutex);
}

static void ralink_esw_stats_work(struct work_struct *work)
{
	struct ralink_esw *esw;

	esw = container_of(to_delayed_work(work),
			   struct ralink_esw, stats_work);

	ralink_esw_stats_update(esw);

	schedule_delayed_work(&esw->stats_work,
			      RALINK_ESW_STATS_INTERVAL);
}

static void ralink_esw_stats_init(struct ralink_esw *esw)
{
	int port;

	for (port = 0; port < RALINK_ESW_CPU_PORT; port++) {
		if (!(esw->user_port_mask & BIT(port)))
			continue;

		esw->stats[port].prev_rx =
			ralink_esw_r32(esw, RALINK_ESW_P0PC + port * 4);

		if (esw->soc->has_tx_cntr)
			esw->stats[port].prev_tx =
				ralink_esw_r32(esw, RALINK_ESW_P0TPC + port * 4);
	}

	schedule_delayed_work(&esw->stats_work,
			      RALINK_ESW_STATS_INTERVAL);
}

static const struct ralink_stats_ops ralink_esw_stats_ops = {
	.get_sset_count	= ralink_esw_get_sset_count,
	.get_strings	= ralink_esw_get_strings,
	.get_stats	= ralink_esw_get_stats,
};

static inline void ralink_esw_set_field(struct ralink_esw *esw, u32 base,
					u16 idx, u16 width, u16 per_reg,
					u32 val)
{
	u32 reg = ralink_esw_tbl_reg(base, idx, per_reg);
	u16 shift = (idx % per_reg) * width;
	u32 mask = GENMASK(width - 1, 0) << shift;
	u32 set = (val << shift) & mask;

	ralink_esw_rmw(esw, reg, mask, set);
}

void ralink_esw_port_pvid_set(struct ralink_esw *esw, int port, u16 vid)
{
	ralink_esw_set_field(esw, RALINK_ESW_PVIDC_BASE, port,
			     RALINK_ESW_TBL_WID_VID,
			     RALINK_ESW_TBL_PER_REG_2, vid);
}

static inline void ralink_esw_set_vlan_vid(struct ralink_esw *esw,
					   int idx, u16 vid)
{
	ralink_esw_set_field(esw, RALINK_ESW_VLANI_BASE, idx,
			     RALINK_ESW_TBL_WID_VID,
			     RALINK_ESW_TBL_PER_REG_2, vid);
}

static inline void ralink_esw_set_vlan_members(struct ralink_esw *esw,
					       int idx, u8 members)
{
	ralink_esw_set_field(esw, RALINK_ESW_VMSC_BASE, idx,
			     RALINK_ESW_TBL_WID_MSC,
			     RALINK_ESW_TBL_PER_REG_4, members);
}

/*
 * Keep steering VLAN slots separate from bridge policy. Remove membership
 * before changing a slot, so a stale slot cannot connect unrelated ports.
 */
void ralink_esw_vlan_write(struct ralink_esw *esw, int slot, u16 vid,
			   u8 members, u8 untag)
{
	ralink_esw_set_vlan_members(esw, slot, 0);
	ralink_esw_set_vlan_vid(esw, slot, vid);
	if (esw->soc->per_vlan_untag)
		ralink_esw_set_field(esw, RALINK_ESW_VUB_BASE, slot,
				     RALINK_ESW_TBL_WID_UTG,
				     RALINK_ESW_TBL_PER_REG_4, untag);
	ralink_esw_set_vlan_members(esw, slot, members);
}

static int ralink_esw_parse_ports(struct ralink_esw *esw)
{
	struct device_node *ports, *np;
	bool cpu = false;
	int ret = 0;

	ports = of_get_child_by_name(esw->np, "ports");
	if (!ports)
		return -EINVAL;

	for_each_available_child_of_node(ports, np) {
		u32 id;

		ret = of_property_read_u32(np, "reg", &id);
		if (ret || id >= RALINK_ESW_NUM_PORTS) {
			ret = -EINVAL;
			goto err_node;
		}

		if (id == RALINK_ESW_CPU_PORT) {
			struct device_node *fixed;
			u32 speed;

			if (cpu) {
				ret = -EINVAL;
				goto err_node;
			}

			fixed = of_get_child_by_name(np, "fixed-link");
			if (fixed) {
				ret = of_property_read_u32(fixed, "speed", &speed);
				of_node_put(fixed);
				if (ret)
					goto err_node;
				if (speed != SPEED_100 && speed != SPEED_1000) {
					ret = -EINVAL;
					goto err_node;
				}
				esw->cpu_speed = speed;
			}
			cpu = true;
			continue;
		}

		/* Other CPU-port encodings are not native FE topologies. */
		if (of_property_present(np, "ethernet") ||
		    of_property_present(np, "link") ||
		    (esw->user_port_mask & BIT(id))) {
			ret = -EINVAL;
			goto err_node;
		}

		ret = of_get_phy_mode(np, &esw->interface[id]);
		if (ret) {
			if (id > 4)
				goto err_node;
			esw->interface[id] = PHY_INTERFACE_MODE_MII;
			ret = 0;
		}
		if (!of_property_present(np, "phy-handle") &&
		    !of_property_present(np, "fixed-link")) {
			ret = -EINVAL;
			goto err_node;
		}

		esw->user_port_mask |= BIT(id);
	}

	of_node_put(ports);
	if (!cpu || !esw->user_port_mask)
		return -EINVAL;

	esw->cpu_port = RALINK_ESW_CPU_PORT;
	if (!esw->cpu_speed)
		esw->cpu_speed = SPEED_1000;
	/* The p5-only topology can also be used as an external-switch conduit. */
	esw->passthrough = esw->user_port_mask == BIT(5);
	return 0;

err_node:
	of_node_put(np);
	of_node_put(ports);
	return ret;
}

static void ralink_esw_setup_standalone(struct ralink_esw *esw)
{
	u8 cpu = BIT(esw->cpu_port);
	u8 ports = esw->user_port_mask;
	u8 untag = ports;
	u8 double_tag = ports;
	u32 special_tag = RALINK_ESW_SGC2_CPU_TPID_EN |
		FIELD_PREP(RALINK_ESW_SGC2_TX_CPU_TPID_BIT_MAP, cpu);
	u32 poc2, pfc1, pfc1_mask;
	int i;

	/*
	 * P5-only conduit: insert and remove the private outer PVID
	 * inside the switch in both directions. Preserve customer tags.
	 * No CPU special TPID or in-band steering is required.
	 */
	if (esw->passthrough) {
		untag |= cpu;
		double_tag |= cpu;
		special_tag = 0;
	}

	/* Disable all ports during table initialization. */
	ralink_esw_rmw(esw, RALINK_ESW_POC0,
		       RALINK_ESW_POC0_DIS_PORT_MASK,
		       RALINK_ESW_POC0_DIS_PORT_MASK);

	/*
	 * Initialize buffer thresholds.
	 * Increase the per-port threshold to allow effective WRR
	 * scheduling with flow control enabled.
	 */
	ralink_esw_w32(esw, RALINK_ESW_FCT0,
		       FIELD_PREP(RALINK_ESW_FC_RLS_TH, 255) |
		       FIELD_PREP(RALINK_ESW_FC_SET_TH, 200) |
		       FIELD_PREP(RALINK_ESW_DROP_RLS_TH, 110) |
		       FIELD_PREP(RALINK_ESW_DROP_SET_TH, 90));

	ralink_esw_w32(esw, RALINK_ESW_FCT1,
		       FIELD_PREP(RALINK_ESW_PORT_TH, 80));

	/* Equal-weight WRR, retain flow control for all priorities. */
	ralink_esw_w32(esw, RALINK_ESW_PFC0,
		       FIELD_PREP(RALINK_ESW_MTCC_LMT, 15) |
		       FIELD_PREP(RALINK_ESW_WRR_VO, 1) |
		       FIELD_PREP(RALINK_ESW_WRR_CL, 1) |
		       FIELD_PREP(RALINK_ESW_WRR_BE, 1) |
		       FIELD_PREP(RALINK_ESW_WRR_BK, 1));

	/* Minimum buffer allocation per CoS queue. */
	ralink_esw_w32(esw, RALINK_ESW_PFC2,
		       FIELD_PREP(RALINK_ESW_MIN_VO, 3) |
		       FIELD_PREP(RALINK_ESW_MIN_CL, 3) |
		       FIELD_PREP(RALINK_ESW_MIN_BE, 3) |
		       FIELD_PREP(RALINK_ESW_MIN_BK, 3));

	/* Internal CPU port 6; keep the working host flooding policy. */
	ralink_esw_w32(esw, RALINK_ESW_SOCPC,
		      RALINK_ESW_SOCPC_CRC_PADDING);

	/*
	 * External ports insert an outer PVID, preserving customer tags.
	 * Steering mode uses the RX special TPID to identify the source port.
	 *
	 * All ports are initially standalone. LAN_PMAP is updated
	 * when ports join or leave a bridge.
	 */
	ralink_esw_rmw(esw, RALINK_ESW_SGC2,
		       RALINK_ESW_SGC2_P6_RXFC_QUE_EN |
		       RALINK_ESW_SGC2_P6_TXFC_WL_EN |
		       RALINK_ESW_SGC2_P6_TXFC_QUE_EN |
		       RALINK_ESW_SGC2_LAN_PMAP |
		       RALINK_ESW_SGC2_CPU_TPID_EN |
		       RALINK_ESW_SGC2_TX_CPU_TPID_BIT_MAP |
		       RALINK_ESW_SGC2_DOUBLE_TAG_EN,
		       RALINK_ESW_SGC2_P6_RXFC_QUE_EN |
		       RALINK_ESW_SGC2_P6_TXFC_WL_EN |
		       RALINK_ESW_SGC2_P6_TXFC_QUE_EN |
		       special_tag |
		       FIELD_PREP(RALINK_ESW_SGC2_DOUBLE_TAG_EN,
				  double_tag));

	/*
	 * Use best-effort port priority by default.
	 * Disable DSCP classification and preserve all CPU egress queues.
	 * Enable PCP-based classification on CPU ingress in steering mode.
	 *
	 * User-port VLAN classification follows bridge VLAN filtering.
	 */
	pfc1_mask = RALINK_ESW_PFC1_CPU_USE_Q1_EN |
		    RALINK_ESW_PFC1_EN_TOS |
		    RALINK_ESW_PFC1_EN_VLAN |
		    RALINK_ESW_PFC1_IGMP_SNOOP;

	pfc1 = esw->passthrough ? 0 :
		FIELD_PREP(RALINK_ESW_PFC1_EN_VLAN, cpu);

	for (i = 0; i < RALINK_ESW_NUM_PORTS; i++) {
		if (!((ports | cpu) & BIT(i)))
			continue;

		pfc1_mask |= RALINK_ESW_PFC1_PORT_PRI_MASK(i);
		pfc1 |= RALINK_ESW_PFC1_PORT_PRI_VAL(i, 1);
	}

	ralink_esw_rmw(esw, RALINK_ESW_PFC1, pfc1_mask, pfc1);

	ralink_esw_rmw(esw, RALINK_ESW_SGC,
		       RALINK_ESW_SGC_BKOFF_ALG |
		       RALINK_ESW_SGC_LEN_ERR_CHK |
		       RALINK_ESW_SGC_IP_MULT_RULE |
		       RALINK_ESW_SGC_RMC_RULE |
		       RALINK_ESW_SGC_DIS_PKT_TX_ABORT |
		       RALINK_ESW_SGC_PKT_MAX_LEN |
		       RALINK_ESW_SGC_BC_STORM_PROT |
		       RALINK_ESW_SGC_AGING_INTERVAL,
		       RALINK_ESW_SGC_BKOFF_ALG |
		       RALINK_ESW_SGC_LEN_ERR_CHK |
		       FIELD_PREP(RALINK_ESW_SGC_RMC_RULE, 1) |
		       FIELD_PREP(RALINK_ESW_SGC_AGING_INTERVAL, 1));

	/* Standalone ports never learn or forward to each other. */
	ralink_esw_rmw(esw, RALINK_ESW_POC1,
		       RALINK_ESW_POC1_DIS_IPMC2CPU |
		       RALINK_ESW_POC1_BLOCKING |
		       RALINK_ESW_POC1_DIS_LRNING |
		       RALINK_ESW_POC1_SA_SECURE_PORT,
		       RALINK_ESW_POC1_DIS_IPMC2CPU |
		       RALINK_ESW_POC1_DIS_LRNING);

	poc2 = RALINK_ESW_POC2_ENAGING;
	if (esw->soc->per_vlan_untag)
		poc2 |= RALINK_ESW_POC2_PER_VLAN_UNTAG_EN;
	else
		poc2 |= FIELD_PREP(RALINK_ESW_POC2_UNTAG_EN, untag);

	ralink_esw_rmw(esw, RALINK_ESW_POC2,
		       RALINK_ESW_POC2_DIS_UC_PAUSE |
		       RALINK_ESW_POC2_PER_VLAN_UNTAG_EN |
		       RALINK_ESW_POC2_ENAGING |
		       RALINK_ESW_POC2_UNTAG_EN |
		       RALINK_ESW_POC2_MLD2CPU_EN |
		       RALINK_ESW_POC2_IPV6_MULT_RULE, poc2);

	for (i = 0; i < RALINK_ESW_NUM_VLANS; i++)
		ralink_esw_vlan_write(esw, i, 0, 0, 0);

	for (i = 0; i < RALINK_ESW_NUM_PORTS; i++) {
		ralink_esw_port_pvid_set(esw, i, 0);

		if (!(ports & BIT(i)))
			continue;

		ralink_esw_vlan_write(esw, i, RALINK_ESW_PORT_VID(i),
				      cpu | BIT(i), untag & (cpu | BIT(i)));
		ralink_esw_port_pvid_set(esw, i, RALINK_ESW_PORT_VID(i));
		ralink_esw_port_set_force_mode(esw, i, true);
		ralink_esw_port_set_link(esw, i, false);
	}

	if (esw->passthrough)
		ralink_esw_port_pvid_set(esw, esw->cpu_port,
				       RALINK_ESW_PORT_VID(5));

	ralink_esw_port_set_force_mode(esw, esw->cpu_port, true);
	ralink_esw_port_set_speed(esw, esw->cpu_port, esw->cpu_speed);
	ralink_esw_port_set_duplex(esw, esw->cpu_port, true);
	ralink_esw_port_set_pause(esw, esw->cpu_port, true, true);
	ralink_esw_port_set_link(esw, esw->cpu_port, true);

	ralink_esw_rmw(esw, RALINK_ESW_POC0,
		       RALINK_ESW_POC0_DIS_PORT_MASK,
		       FIELD_PREP(RALINK_ESW_POC0_DIS_PORT_MASK,
				  ~(ports | cpu) & 0x7f));

	/* Default to autonomous link and activity indication. */
	ralink_esw_rmw(esw, RALINK_ESW_SGC,
		       RALINK_ESW_SGC_LED_FLASH_TIME,
		       FIELD_PREP(RALINK_ESW_SGC_LED_FLASH_TIME, 1));

	for (i = 0; i < 5; i++) {
		if (!(ports & BIT(i)))
			continue;

		ralink_esw_rmw(esw, RALINK_ESW_PLED(i),
			       RALINK_ESW_PLED_MODE,
			       FIELD_PREP(RALINK_ESW_PLED_MODE,
					  RALINK_ESW_LED_LINK_ACTIVITY));
	}
}


static struct ralink_port *
ralink_esw_rx_slow(struct ralink_fe_priv *priv, struct sk_buff *skb)
{
	struct vlan_ethhdr *vh = (void *)skb->data;
	struct ralink_port *port;
	u16 vid = ntohs(vh->h_vlan_TCI) & VLAN_VID_MASK;
	unsigned int id = RALINK_ESW_VID_PORT(vid);

	if (id >= RALINK_ESW_CPU_PORT) {
#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
		return ralink_esw_switchdev_rx(priv, skb, vid);
#else
		return NULL;
#endif
	}

	port = READ_ONCE(priv->rx_ports[id]);
	if (!port || !READ_ONCE(port->active))
		return NULL;

	memmove(skb->data + VLAN_HLEN, skb->data, 2 * ETH_ALEN);
	skb_pull(skb, VLAN_HLEN);

	return port;
}

static struct ralink_port *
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

	if (IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV))
		skb->offload_fwd_mark =
			!!READ_ONCE(priv->esw->bridge_vid[sp]);

	return port;
}

/* Fixed CDM slot per physical port; retain PCP mapping. */
#define ESW_TXQ(p, pn, q, r) { \
	.info4 = FIELD_PREP_CONST(TX4_DMA_PN_MASK, pn) | \
		 FIELD_PREP_CONST(TX4_DMA_QN_MASK, q) | \
		 TX4_DMA_INSV | \
		 FIELD_PREP_CONST(TX4_DMA_VIDX, p) | \
		 FIELD_PREP_CONST(TX4_DMA_VPRI, (q) << 1), \
	.ring = (r), \
}

#define ESW_TX_PORT(p, s0, s1, b0, b1) { \
	[RALINK_TX_STANDALONE] = { \
		ESW_TXQ(p, 2, 0, s0), ESW_TXQ(p, 2, 1, s1), \
		ESW_TXQ(p, 2, 2, s0), ESW_TXQ(p, 2, 3, s1), \
	}, \
	[RALINK_TX_BRIDGED] = { \
		ESW_TXQ(p, 1, 0, b0), ESW_TXQ(p, 1, 1, b1), \
		ESW_TXQ(p, 1, 2, b0), ESW_TXQ(p, 1, 3, b1), \
	}, \
}

#define ESW_TX_PORTS(s0, s1, b0, b1) { \
	ESW_TX_PORT(0, s0, s1, b0, b1), \
	ESW_TX_PORT(1, s0, s1, b0, b1), \
	ESW_TX_PORT(2, s0, s1, b0, b1), \
	ESW_TX_PORT(3, s0, s1, b0, b1), \
	ESW_TX_PORT(4, s0, s1, b0, b1), \
	ESW_TX_PORT(5, s0, s1, b0, b1), \
}

/* TX ring profiles indexed by ilog2(txqs). */
static const struct ralink_tx_queue
ralink_esw_tx_profiles[3][RALINK_ESW_CPU_PORT]
		      [RALINK_TX_PROFILES][RALINK_MAX_TX_QUEUES] = {
	[0] = ESW_TX_PORTS(0, 0, 0, 0),
	[1] = ESW_TX_PORTS(0, 0, 1, 1),
	[2] = ESW_TX_PORTS(0, 1, 2, 3),
};

/* A transparent P5 conduit is a normal Ethernet netdev, not a switch port. */
static const struct ralink_tx_queue ralink_esw_passthrough_txq[] = {
	{
		.info4 = FIELD_PREP_CONST(TX4_DMA_PN_MASK, 2) |
			 FIELD_PREP_CONST(TX4_DMA_QN_MASK, 0),
		.ring = 0,
	},
};

/* Rates are bytes/sec; choose the finest representable tick. */
static int ralink_esw_set_rate(struct ralink_port *port, bool ingress,
			u64 rate, u32 burst)
{
	static const u16 ticks[] = { 512, 128, 32, 8 };
	struct ralink_esw *esw = port->fe->esw;
	u32 shift = (port->id & 1) * 16;
	u32 mask, val = 0, reg, token = 0;
	int i;

	if (rate > 12500000 || (ingress && rate && (!burst || burst > U16_MAX)))
		return -ERANGE;

	if (rate) {
		for (i = 0; i < ARRAY_SIZE(ticks); i++) {
			token = div_u64(rate * ticks[i], 1000000);
			if (token && token <= FIELD_MAX(RALINK_ESW_RL_TOKEN))
				break;
		}
		if (i == ARRAY_SIZE(ticks))
			return -ERANGE;
		val = FIELD_PREP(RALINK_ESW_RL_TOKEN, token) |
		      FIELD_PREP(RALINK_ESW_RL_TICK, i);
	}

	mask = RALINK_ESW_RL_TOKEN | RALINK_ESW_RL_TICK;
	if (ingress) {
		reg = RALINK_ESW_P01_ING_CTRL;
		mask |= RALINK_ESW_INGRESS_CTRL | RALINK_ESW_INGRESS_FLOW_CTRL |
			RALINK_ESW_INGRESS_MGMT_BYPASS;
		if (rate) {
			val |= RALINK_ESW_INGRESS_CTRL;
			/* Preserve the legacy threshold programming. */
			ralink_esw_rmw(esw, RALINK_ESW_P0_ING_THRES + port->id * 4,
					RALINK_ESW_INGRESS_FC_ON_THRES, burst);
		}
	} else {
		reg = RALINK_ESW_P01_EG_CTRL;
		mask |= RALINK_ESW_EGRESS_CTRL;
		if (rate)
			val |= RALINK_ESW_EGRESS_CTRL;
	}

	ralink_esw_rmw(esw, reg + (port->id / 2) * 4,
			mask << shift, val << shift);
	return 0;
}

static bool ralink_esw_rate_supported(struct ralink_port *port)
{
	struct ralink_esw *esw = port->fe->esw;
	u8 id = port->id;

	return esw && esw->soc->has_rate_limit &&
	       id < 5 && (esw->user_port_mask & BIT(id));
}

static int ralink_esw_add_port(struct ralink_fe_priv *priv,
			       struct device_node *np, u32 id)
{
	struct ralink_esw *esw = priv->esw;
	struct phylink_config *config;
	struct net_device *ndev;
	struct ralink_port *port;
	const char *label;
	u32 profile = ilog2(priv->txqs);

	ndev = ralink_fe_alloc_port(priv, np, id,
				   esw->passthrough ? 1 : priv->txqs);
	if (IS_ERR(ndev))
		return PTR_ERR(ndev);

	port = netdev_priv(ndev);
	port->interface = esw->interface[id];
	port->sp = id;
	port->stats_ops = &ralink_esw_stats_ops;
	port->mac_ops = &ralink_esw_phylink_mac_ops;
	port->gigabit = phy_interface_mode_is_rgmii(port->interface) ||
			port->interface == PHY_INTERFACE_MODE_GMII;

	if (esw->passthrough) {
		port->tx_profiles[RALINK_TX_STANDALONE] =
			ralink_esw_passthrough_txq;
		port->tx_profiles[RALINK_TX_BRIDGED] =
			ralink_esw_passthrough_txq;
	} else {
		port->tx_profiles[RALINK_TX_STANDALONE] =
			ralink_esw_tx_profiles[profile][id][RALINK_TX_STANDALONE];
		port->tx_profiles[RALINK_TX_BRIDGED] =
			ralink_esw_tx_profiles[profile][id][RALINK_TX_BRIDGED];
	}

	port->tx_profile = RALINK_TX_STANDALONE;

	config = &port->phylink_config;
	config->mac_capabilities = MAC_10 | MAC_100 | MAC_SYM_PAUSE;
	if (id == 5)
		config->mac_capabilities |= MAC_1000FD | MAC_ASYM_PAUSE;
	__set_bit(port->interface, config->supported_interfaces);

	/*
	 * In steering mode customer tags are inserted by the stack;
	 * CDM is reserved for steering. In passthrough it can insert CTAGs.
	 */
	if (!esw->passthrough) {
		ndev->hw_features &= ~NETIF_F_HW_VLAN_CTAG_TX;
		ndev->features &= ~NETIF_F_HW_VLAN_CTAG_TX;
		ndev->vlan_features &= ~NETIF_F_HW_VLAN_CTAG_TX;
		ndev->max_mtu = ETH_DATA_LEN;
	} else {
		/* Leave room for the switch's private outer tag and the FCS. */
		ndev->max_mtu = RALINK_ESW_MAX_MTU;
	}
	if (!of_property_read_string(np, "label", &label))
		strscpy(ndev->name, label, IFNAMSIZ);
	else if (!esw->passthrough)
		snprintf(ndev->name, IFNAMSIZ, "lan%u", id);

	if (id <= 4) {
		ndev->hw_features |= NETIF_F_HW_TC;
		ndev->features |= NETIF_F_HW_TC;
	}

	return register_netdev(ndev);
}

static int ralink_esw_register_ports(struct ralink_fe_priv *priv)
{
	struct device_node *ports, *np;
	int ret = 0;

	ports = of_get_child_by_name(priv->esw->np, "ports");
	if (!ports)
		return -EINVAL;

	for_each_available_child_of_node(ports, np) {
		u32 id;

		if (of_property_read_u32(np, "reg", &id) ||
		    id >= RALINK_ESW_CPU_PORT ||
		    !(priv->esw->user_port_mask & BIT(id)))
			continue;

		ret = ralink_esw_add_port(priv, np, id);
		if (ret) {
			of_node_put(np);
			break;
		}
	}
	of_node_put(ports);

	return ret;
}

static void ralink_esw_node_put(void *data)
{
	of_node_put(data);
}

static void ralink_esw_clk_put(void *data)
{
	struct clk *clk = data;

	clk_disable_unprepare(clk);
	clk_put(clk);
}

static const struct ralink_esw_soc_data rt305x_data = {
	.per_vlan_untag = false,
	.has_tx_cntr = false,
	.has_rate_limit = false,
};

static const struct ralink_esw_soc_data rt5350_data = {
	.per_vlan_untag = true,
	.has_tx_cntr = true,
	.has_rate_limit = true,
};

static const struct of_device_id ralink_esw_of_match[] = {
	{ .compatible = "ralink,rt305x-esw", .data = &rt305x_data },
	{ .compatible = "ralink,rt5350-esw", .data = &rt5350_data },
	{ .compatible = "mediatek,mt76x8-esw", .data = &rt5350_data },
	{ }
};

static struct device_node *ralink_esw_find_node(struct device_node *fe)
{
	struct device_node *np;

	np = of_parse_phandle(fe, "ralink,esw", 0);
	if (!np)
		return of_find_matching_node(NULL, ralink_esw_of_match);

	if (!of_match_node(ralink_esw_of_match, np)) {
		of_node_put(np);
		return NULL;
	}

	return np;
}

static void ralink_esw_cdm_init(struct ralink_fe_priv *priv)
{
	int i;

	if (!priv->soc->vlan_id_base)
		return;

	for (i = 0; i < 2 * RALINK_ESW_CPU_PORT; i++) {
		u32 reg = priv->soc->vlan_id_base + (i >> 1) * 4;
		u32 shift = (i & 1) * 16;
		u32 vid = RALINK_ESW_PORT_VID(i);

		ralink_fe_m32(priv, reg, VLAN_VID_MASK << shift,
			      vid << shift);
	}
}

static int ralink_esw_init(struct ralink_fe_priv *priv)
{
	struct device *dev = priv->dev;
	struct ralink_esw *esw;
	struct resource res;
	struct clk *clk;
	int ret;

	esw = devm_kzalloc(dev, sizeof(*esw), GFP_KERNEL);
	if (!esw)
		return -ENOMEM;

	esw->dev = dev;
	esw->np = ralink_esw_find_node(dev->of_node);
	if (!esw->np)
		return dev_err_probe(dev, -ENODEV, "missing ESW node\n");

	esw->soc = of_match_node(ralink_esw_of_match, esw->np)->data;
	ret = devm_add_action_or_reset(dev, ralink_esw_node_put, esw->np);
	if (ret)
		return ret;
	if (!of_device_is_available(esw->np))
		return -ENODEV;

	mutex_init(&esw->reg_mutex);
	mutex_init(&esw->stats_mutex);
	INIT_DELAYED_WORK(&esw->stats_work, ralink_esw_stats_work);

	ret = of_address_to_resource(esw->np, 0, &res);
	if (ret)
		return ret;

	esw->base = devm_ioremap_resource(dev, &res);
	if (IS_ERR(esw->base))
		return PTR_ERR(esw->base);

	if (of_property_match_string(esw->np, "clock-names", "ephy") >= 0) {
		clk = of_clk_get_by_name(esw->np, "ephy");
		if (IS_ERR(clk))
			return PTR_ERR(clk);
		ret = clk_prepare_enable(clk);
		if (ret) {
			clk_put(clk);
			return ret;
		}
		ret = devm_add_action_or_reset(dev, ralink_esw_clk_put, clk);
		if (ret)
			return ret;
	}

	/* FE owns the shared FE + ESW reset. Preserve EPHY state as before. */
	ret = ralink_esw_parse_ports(esw);
	if (ret)
		return dev_err_probe(dev, ret, "invalid ESW topology\n");

	priv->esw = esw;

	if (esw->passthrough) {
		priv->rx4_sp_direct = false;
		priv->rx_fixed_port = 5;

		/* In passthrough the FE receives ordinary 802.1Q frames. */
		if (priv->soc->rx_csum_ctrl_set & GDM_TCI_81XX)
			ralink_fe_m32(priv, priv->soc->rx_csum_ctrl,
				      GDM_TCI_81XX, 0);
	} else {
		priv->rx_steer = ralink_esw_rx_port;
		ralink_esw_cdm_init(priv);
	}

	ralink_esw_setup_standalone(esw);

	ret = ralink_esw_mdio_register(esw);
	if (ret)
		return ret;

	if (IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)) {
		ret = ralink_esw_switchdev_init(priv);
		if (ret)
			return ret;
	}

	ret = ralink_esw_register_ports(priv);
	if (ret)
		return ret;

	if (IS_ENABLED(CONFIG_RALINK_ESW_LEDS))
		ralink_esw_leds_probe(priv);

	ralink_esw_stats_init(esw);

	return 0;
}

static void ralink_esw_deinit(struct ralink_fe_priv *priv)
{
	struct ralink_esw *esw = priv->esw;

	cancel_delayed_work_sync(&esw->stats_work);

	if (IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV))
		ralink_esw_switchdev_quiesce(priv);

	if (IS_ENABLED(CONFIG_RALINK_ESW_LEDS))
		ralink_esw_leds_remove(priv);
}

const struct ralink_frontend_ops ralink_esw_ops = {
	.init		= ralink_esw_init,
	.deinit		= ralink_esw_deinit,
	.rate_supported	= ralink_esw_rate_supported,
	.set_rate	= ralink_esw_set_rate,
};
