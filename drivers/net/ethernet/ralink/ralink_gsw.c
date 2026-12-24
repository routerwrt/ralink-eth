// SPDX-License-Identifier: GPL-2.0
/*
 * Ralink/MediaTek GSW standalone Ethernet ports.
 *
 * This file owns the switch MMIO block, syscon muxing, MDIO controller,
 * resets and static port topology. The FE owns all netdevices and DMA.
 */

#include <asm/mach-ralink/ralink_regs.h>
#include <asm/mach-ralink/mt7620.h>

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/ethtool.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/mii.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/of_address.h>
#include <linux/phylink.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include "ralink_gsw.h"
#include "ralink_fe.h"
#include "ralink_acl_v2.h"

void ralink_gsw_rmw(struct ralink_gsw *gsw, u32 reg, u32 mask, u32 set)
{
	u32 val;

	mutex_lock(&gsw->reg_mutex);

	val = ralink_gsw_r32(gsw, reg);
	val &= ~mask;
	val |= set & mask;
	ralink_gsw_w32(gsw, reg, val);

	mutex_unlock(&gsw->reg_mutex);
}

int
ralink_gsw_table_cmd_locked(struct ralink_gsw *gsw,
			    enum RALINK_gsw_table_cmd cmd,
			    unsigned int index)
{
	u32 val;
	int ret;

	lockdep_assert_held(&gsw->table_mutex);

	if (index > FIELD_MAX(RALINK_VTCR_INDEX))
		return -EINVAL;

	val = RALINK_VTCR_BUSY |
	      FIELD_PREP(RALINK_VTCR_FUNC, cmd) |
	      FIELD_PREP(RALINK_VTCR_INDEX, index);

	ralink_gsw_w32(gsw, RALINK_GSW_VTCR, val);

	ret = readl_poll_timeout(gsw->base + RALINK_GSW_VTCR, val,
				 !(val & RALINK_VTCR_BUSY),
				 10, 100000);
	if (ret)
		dev_err(gsw->dev,
			"table command %#x index %u timed out\n",
			cmd, index);

	return ret;
}

static int ralink_gsw_mdio_wait(struct ralink_gsw *gsw)
{
	u32 val;

	return readl_poll_timeout(gsw->base + RALINK_GSW_PIAC, val,
				  !(val & RALINK_PIAC_PHY_ACS_ST),
				  1, RALINK_MDIO_TIMEOUT_US);
}

static int ralink_gsw_phy_read(struct ralink_gsw *gsw, int phy, int reg,
			       u16 *val)
{
	u32 cmd;
	int ret;

	mutex_lock(&gsw->mdio_lock);

	ret = ralink_gsw_mdio_wait(gsw);
	if (ret)
		goto out;

	cmd = RALINK_PIAC_PHY_ACS_ST |
	      FIELD_PREP(RALINK_PIAC_REG_ADDR, reg) |
	      FIELD_PREP(RALINK_PIAC_PHY_ADDR, phy) |
	      FIELD_PREP(RALINK_PIAC_CMD, RALINK_PIAC_CMD_READ) |
	      FIELD_PREP(RALINK_PIAC_ST, RALINK_PIAC_ST_START);

	ralink_gsw_w32(gsw, RALINK_GSW_PIAC, cmd);

	ret = ralink_gsw_mdio_wait(gsw);
	if (ret) {
		dev_err(gsw->dev, "MDIO read timeout: phy=%d reg=%d\n",
			phy, reg);
		goto out;
	}

	*val = FIELD_GET(RALINK_PIAC_DATA,
			 ralink_gsw_r32(gsw, RALINK_GSW_PIAC));

out:
	mutex_unlock(&gsw->mdio_lock);

	return ret;
}

static int ralink_gsw_phy_write(struct ralink_gsw *gsw, int phy, int reg,
				u16 val)
{
	u32 cmd;
	int ret;

	mutex_lock(&gsw->mdio_lock);

	ret = ralink_gsw_mdio_wait(gsw);
	if (ret)
		goto out;

	cmd = RALINK_PIAC_PHY_ACS_ST |
	      FIELD_PREP(RALINK_PIAC_REG_ADDR, reg) |
	      FIELD_PREP(RALINK_PIAC_PHY_ADDR, phy) |
	      FIELD_PREP(RALINK_PIAC_CMD, RALINK_PIAC_CMD_WRITE) |
	      FIELD_PREP(RALINK_PIAC_ST, RALINK_PIAC_ST_START) |
	      FIELD_PREP(RALINK_PIAC_DATA, val);

	ralink_gsw_w32(gsw, RALINK_GSW_PIAC, cmd);

	ret = ralink_gsw_mdio_wait(gsw);
	if (ret)
		dev_err(gsw->dev, "MDIO write timeout: phy=%d reg=%d\n",
			phy, reg);

out:
	mutex_unlock(&gsw->mdio_lock);

	return ret;
}

static int ralink_gsw_mdio_bus_read(struct mii_bus *bus, int addr, int regnum)
{
	struct ralink_gsw *gsw = bus->priv;
	u16 val;
	int ret;

	ret = ralink_gsw_phy_read(gsw, addr, regnum, &val);
	if (ret)
		return ret;

	return val;
}

static int ralink_gsw_mdio_bus_write(struct mii_bus *bus, int addr, int regnum,
				     u16 val)
{
	struct ralink_gsw *gsw = bus->priv;

	return ralink_gsw_phy_write(gsw, addr, regnum, val);
}

static int ralink_gsw_mdio_register(struct ralink_gsw *gsw)
{
	struct device_node *mdio_np;
	struct mii_bus *bus;
	int ret;

	mdio_np = of_get_child_by_name(gsw->np, "mdio");
	if (!mdio_np)
		return 0;

	bus = devm_mdiobus_alloc(gsw->dev);
	if (!bus) {
		of_node_put(mdio_np);
		return -ENOMEM;
	}

	bus->name = "ralink-gsw-mdio";
	bus->read = ralink_gsw_mdio_bus_read;
	bus->write = ralink_gsw_mdio_bus_write;
	bus->parent = gsw->dev;
	bus->priv = gsw;
	snprintf(bus->id, MII_BUS_ID_SIZE, "%s-gsw", dev_name(gsw->dev));

	ret = devm_of_mdiobus_register(gsw->dev, bus, mdio_np);
	of_node_put(mdio_np);
	if (ret)
		return dev_err_probe(gsw->dev, ret,
				"failed to register MDIO bus\n");

	return 0;
}

static int ralink_gsw_set_ge_mode(struct ralink_gsw *gsw, int ge, int mode,
				  bool need_mdio)
{
	u32 mode_mask, mode_val;
	u32 gpio_mask = 0;
	u32 gpio_set = 0;
	int ret;

	switch (ge) {
	case 1:
		mode_mask = RALINK_GE1_MODE;
		mode_val = FIELD_PREP(RALINK_GE1_MODE, mode);
		gpio_mask |= RALINK_GPIOMODE_GE1;
		break;
	case 2:
		mode_mask = RALINK_GE2_MODE;
		mode_val = FIELD_PREP(RALINK_GE2_MODE, mode);
		gpio_mask |= RALINK_GPIOMODE_GE2;

		if (mode == RALINK_GE_MODE_RJ45)
			gpio_set |= RALINK_GPIOMODE_GE2;
		break;
	default:
		return -EINVAL;
	}

	ret = regmap_update_bits(gsw->sysctl, RALINK_SYSCFG1, mode_mask,
				 mode_val);
	if (ret)
		return ret;

	if (need_mdio)
		gpio_mask |= RALINK_GPIOMODE_MDIO;

	/* For normal GE/MDIO operation the corresponding GPIO mode bits are 0. */
	return regmap_update_bits(gsw->sysctl, RALINK_GPIOMODE, gpio_mask,
				  gpio_set);
}

static int ralink_gsw_setup_p5_mux(struct ralink_gsw *gsw)
{
	if (gsw->ports[5].role == RALINK_GSW_PORT_UNUSED)
		return 0;

	switch (gsw->ports[5].interface) {
	case PHY_INTERFACE_MODE_NA:
	case PHY_INTERFACE_MODE_RGMII:
	case PHY_INTERFACE_MODE_RGMII_ID:
	case PHY_INTERFACE_MODE_RGMII_RXID:
	case PHY_INTERFACE_MODE_RGMII_TXID:
		return ralink_gsw_set_ge_mode(gsw, 1, RALINK_GE_MODE_RGMII,
					      true);
	case PHY_INTERFACE_MODE_MII:
		return ralink_gsw_set_ge_mode(gsw, 1, RALINK_GE_MODE_MII,
					      true);
	case PHY_INTERFACE_MODE_RMII:
		return ralink_gsw_set_ge_mode(gsw, 1, RALINK_GE_MODE_RVMII,
					      true);
	default:
		return dev_err_probe(gsw->dev, -EINVAL,
				     "unsupported p5 interface %d\n",
				     gsw->ports[5].interface);
	}
}

static int ralink_gsw_setup_p4_mux(struct ralink_gsw *gsw)
{
	if (gsw->ports[4].role == RALINK_GSW_PORT_UNUSED)
		return 0;

	if (gsw->ports[4].role == RALINK_GSW_PORT_EPHY)
		return ralink_gsw_set_ge_mode(gsw, 2, RALINK_GE_MODE_RJ45,
					      false);

	switch (gsw->ports[4].interface) {
	case PHY_INTERFACE_MODE_NA:
	case PHY_INTERFACE_MODE_RGMII:
	case PHY_INTERFACE_MODE_RGMII_ID:
	case PHY_INTERFACE_MODE_RGMII_RXID:
	case PHY_INTERFACE_MODE_RGMII_TXID:
		return ralink_gsw_set_ge_mode(gsw, 2, RALINK_GE_MODE_RGMII,
					      true);
	case PHY_INTERFACE_MODE_MII:
		return ralink_gsw_set_ge_mode(gsw, 2, RALINK_GE_MODE_MII,
					      true);
	case PHY_INTERFACE_MODE_RMII:
		return ralink_gsw_set_ge_mode(gsw, 2, RALINK_GE_MODE_RVMII,
					      true);
	default:
		return dev_err_probe(gsw->dev, -EINVAL,
				     "unsupported p4 interface %d\n",
				     gsw->ports[4].interface);
	}
}

static void ralink_gsw_setup_ephy_visibility(struct ralink_gsw *gsw)
{
	u32 phy_dis = 0;
	u32 val = 0;
	u16 adv, bmcr;
	bool embedded = false;
	int p, phy, start, end;

	for (p = 0; p <= 4; p++) {
		if (gsw->ports[p].role == RALINK_GSW_PORT_EPHY)
			embedded = true;
		else
			phy_dis |= BIT(p);
	}

	ralink_gsw_rmw(gsw, RALINK_GSW_GPC1,
		       RALINK_GPC1_PHY_DIS | RALINK_GPC1_PHY_BASE,
		       FIELD_PREP(RALINK_GPC1_PHY_DIS, phy_dis) |
		       FIELD_PREP(RALINK_GPC1_PHY_BASE, gsw->ephy_base));

	if (embedded && gsw->rst_ephy) {
		reset_control_assert(gsw->rst_ephy);
		usleep_range(10, 20);
		reset_control_deassert(gsw->rst_ephy);
		usleep_range(10, 20);
	}

	adv = ADVERTISE_CSMA |
		ADVERTISE_10HALF |
		ADVERTISE_10FULL |
		ADVERTISE_100HALF |
		ADVERTISE_100FULL |
		ADVERTISE_PAUSE_CAP;

	val |= RALINK_PPSC_PHY_AP_EN;
	val |= RALINK_PPSC_PHY_PRE_EN;
	val |= FIELD_PREP(RALINK_PPSC_PHY_MDC_CFG, 5);

	if (embedded)
		val |= RALINK_PPSC_EMB_AN_EN;

	start = gsw->ephy_base;
	end = gsw->ephy_base + 4;

	val |= FIELD_PREP(RALINK_PPSC_PHY_ST_ADDR, start);
	val |= FIELD_PREP(RALINK_PPSC_PHY_END_ADDR, end);
	ralink_gsw_w32(gsw, RALINK_GSW_PPSC, val);

	for (p = 0; p <= 4; p++) {
		if (gsw->ports[p].role != RALINK_GSW_PORT_EPHY)
			continue;

		phy = gsw->ephy_base + p;

		ralink_gsw_phy_write(gsw, phy, MII_ADVERTISE, adv);
		if (!ralink_gsw_phy_read(gsw, phy, MII_BMCR, &bmcr)) {
			bmcr |= BMCR_ANRESTART | BMCR_ANENABLE;
			ralink_gsw_phy_write(gsw, phy, MII_BMCR, bmcr);
		}

		/* Disable EEE on the embedded PHY page used by the SDK. */
		ralink_gsw_phy_write(gsw, phy, 31, 0xb000);
		ralink_gsw_phy_write(gsw, phy, 17, 0x0000);
	}
}

static void ralink_gsw_port_force_link(struct ralink_gsw *gsw, int port,
				       int speed, bool fc)
{
	u32 val;

	val = RALINK_PMCR_IPG |
	      RALINK_PMCR_MAC_MODE |
	      RALINK_PMCR_FORCE |
	      RALINK_PMCR_MAC_TX_EN |
	      RALINK_PMCR_MAC_RX_EN |
	      RALINK_PMCR_BACKOFF |
	      RALINK_PMCR_BACKPRES |
	      RALINK_PMCR_DUPLEX |
	      RALINK_PMCR_LINK;

	switch (speed) {
	case SPEED_100:
		val |= RALINK_PMCR_SPEED(1);
		break;
	case SPEED_1000:
	default:
		val |= RALINK_PMCR_SPEED(2);
		break;
	}

	if (fc)
		val |= RALINK_PMCR_RX_FC |
		       RALINK_PMCR_TX_FC;

	ralink_gsw_w32(gsw, RALINK_GSW_PMCR(port), val);
}

static int ralink_gsw_pmcr_speed(int speed)
{
	switch (speed) {
	case SPEED_10:
		return 0;
	case SPEED_100:
		return 1;
	case SPEED_1000:
		return 2;
	default:
		return -EINVAL;
	}
}

static void ralink_gsw_pmcr_write_link(struct ralink_gsw *gsw, int port,
				       bool link, int speed, int duplex,
				       bool tx_pause, bool rx_pause)
{
	u32 val = 0;
	int spd;

	if (port == gsw->cpu_port)
		return;

	if (!link) {
		ralink_gsw_rmw(gsw, RALINK_GSW_PMCR(port),
			       RALINK_PMCR_FORCE | RALINK_PMCR_LINK |
			       RALINK_PMCR_MAC_TX_EN | RALINK_PMCR_MAC_RX_EN,
			       RALINK_PMCR_FORCE);
		return;
	}

	spd = ralink_gsw_pmcr_speed(speed);
	if (spd < 0) {
		dev_err(gsw->dev, "port %d: unsupported speed %d\n",
			port, speed);
		return;
	}

	val = RALINK_PMCR_FORCE | RALINK_PMCR_MAC_MODE |
	      RALINK_PMCR_MAC_TX_EN |
	      RALINK_PMCR_MAC_RX_EN |
	      RALINK_PMCR_LINK |
	      RALINK_PMCR_SPEED(spd);

	if (duplex == DUPLEX_FULL)
		val |= RALINK_PMCR_DUPLEX;

	if (tx_pause)
		val |= RALINK_PMCR_TX_FC;

	if (rx_pause)
		val |= RALINK_PMCR_RX_FC;

	ralink_gsw_rmw(gsw, RALINK_GSW_PMCR(port),
		       RALINK_PMCR_FORCE | RALINK_PMCR_MAC_MODE |
		       RALINK_PMCR_MAC_TX_EN |
		       RALINK_PMCR_MAC_RX_EN |
		       RALINK_PMCR_SPEED_MASK |
		       RALINK_PMCR_DUPLEX |
		       RALINK_PMCR_TX_FC |
		       RALINK_PMCR_RX_FC |
		       RALINK_PMCR_LINK,
		       val);
}


static void ralink_gsw_mac_config(struct phylink_config *config,
				unsigned int mode,
				const struct phylink_link_state *state)
{
	/* Interface muxing is handled during GSW initialization. */
}

static void ralink_gsw_mac_link_down(struct phylink_config *config,
				   unsigned int mode,
				   phy_interface_t interface)
{
	struct ralink_port *port =
		container_of(config, struct ralink_port, phylink_config);

	ralink_gsw_pmcr_write_link(port->fe->gsw, port->id, false,
				 SPEED_UNKNOWN, DUPLEX_UNKNOWN, false, false);
}

static void ralink_gsw_mac_link_up(struct phylink_config *config,
				 struct phy_device *phydev,
				 unsigned int mode,
				 phy_interface_t interface,
				 int speed, int duplex,
				 bool tx_pause, bool rx_pause)
{
	struct ralink_port *port =
		container_of(config, struct ralink_port, phylink_config);

	ralink_gsw_pmcr_write_link(port->fe->gsw, port->id, true,
				 speed, duplex, tx_pause, rx_pause);
}

static const struct phylink_mac_ops ralink_gsw_phylink_mac_ops = {
	.mac_config = ralink_gsw_mac_config,
	.mac_link_down = ralink_gsw_mac_link_down,
	.mac_link_up = ralink_gsw_mac_link_up,
};

static int ralink_gsw_parse_ports(struct ralink_gsw *gsw)
{
	struct device_node *ports, *np;
	int ret = 0;

	gsw->cpu_port = RALINK_GSW_CPU_PORT;
	gsw->ppe_port = RALINK_GSW_PPE_PORT;

	ports = of_get_child_by_name(gsw->np, "ports");
	if (!ports)
		return -EINVAL;

	for_each_available_child_of_node(ports, np) {
		struct ralink_gsw_port *p;
		struct device_node *phy_np;
		u32 id, phy_id;

		ret = of_property_read_u32(np, "reg", &id);
		if (ret || id >= RALINK_GSW_NUM_PORTS) {
			ret = -EINVAL;
			goto err_port;
		}

		if (id == gsw->cpu_port || id == gsw->ppe_port)
			continue;

		/* No cascaded DSA switches in the standalone frontend. */
		if (of_property_present(np, "link") ||
		    of_property_present(np, "ethernet")) {
			ret = -EOPNOTSUPP;
			goto err_port;
		}

		p = &gsw->ports[id];
		ret = of_get_phy_mode(np, &p->interface);
		if (ret) {
			/* Legacy embedded-PHY ports may omit phy-mode. */
			if (id > 4)
				goto err_port;
			p->interface = PHY_INTERFACE_MODE_MII;
			ret = 0;
		}

		if (of_property_present(np, "fixed-link")) {
			p->role = RALINK_GSW_PORT_EXT_MAC;
		} else {
			phy_np = of_parse_phandle(np, "phy-handle", 0);
			if (!phy_np) {
				ret = -EINVAL;
				goto err_port;
			}

			/* Embedded PHYs have matching hardware port/PHY IDs. */
			p->role = RALINK_GSW_PORT_EXT_PHY;
			if (id <= 4 && (p->interface == PHY_INTERFACE_MODE_MII ||
				       p->interface == PHY_INTERFACE_MODE_INTERNAL) &&
			    !of_property_read_u32(phy_np, "reg", &phy_id) &&
			    phy_id == gsw->ephy_base + id)
				p->role = RALINK_GSW_PORT_EPHY;

			of_node_put(phy_np);
		}

		gsw->user_port_mask |= BIT(id);
	}

	of_node_put(ports);
	return gsw->user_port_mask ? 0 : -ENODEV;

err_port:
	of_node_put(np);
	of_node_put(ports);
	return ret;
}

static void ralink_gsw_setup_standalone(struct ralink_gsw *gsw)
{
	u32 flood_ports = gsw->user_port_mask | BIT(gsw->cpu_port);
	int port;

	/* No PPE redirection, VLAN lookup or autonomous switching. */
	ralink_gsw_rmw(gsw, RALINK_GSW_PFC, RALINK_PFC_PPE_EN, 0);

	for (port = 0; port < RALINK_GSW_NUM_PORTS; port++) {
		u32 matrix = 0, pvc = 0;
		u32 mode = RALINK_PORT_MATRIX_MODE;

		ralink_gsw_w32(gsw, RALINK_GSW_TPF(port), 0);
		ralink_gsw_rmw(gsw, RALINK_GSW_PSC(port),
			       RALINK_PSC_SA_DIS, RALINK_PSC_SA_DIS);

		if (port == gsw->cpu_port) {
			matrix = gsw->user_port_mask;
			mode = RALINK_PORT_FALLBACK_MODE;
			pvc = FIELD_PREP(RALINK_PVC_VLAN_ATTR,
					 RALINK_PVC_VLAN_ATTR_USER) |
			      FIELD_PREP(RALINK_PVC_EG_TAG,
					 RALINK_PVC_EG_TAG_DISABLED);
		} else {
			/* Preserve ordinary 802.1Q frames on standalone ports. */
			pvc = FIELD_PREP(RALINK_PVC_VLAN_ATTR,
					 RALINK_PVC_VLAN_ATTR_TRANSPARENT) |
			      FIELD_PREP(RALINK_PVC_EG_TAG,
					 RALINK_PVC_EG_TAG_CONSISTENT);

			if (gsw->user_port_mask & BIT(port))
				matrix = BIT(gsw->cpu_port);

			ralink_gsw_pmcr_write_link(gsw, port, false,
						 SPEED_UNKNOWN, DUPLEX_UNKNOWN,
						 false, false);
		}

		/* Standalone user ports must bypass the VLAN table. */
		ralink_gsw_rmw(gsw, RALINK_GSW_PCR(port),
			       RALINK_PCR_EG_TAG | RALINK_PCR_PORT_MATRIX |
			       RALINK_PCR_PORT_VLAN,
			       FIELD_PREP(RALINK_PCR_PORT_MATRIX, matrix) |
			       FIELD_PREP(RALINK_PCR_PORT_VLAN, mode) |
			       FIELD_PREP(RALINK_PCR_EG_TAG,
					  port == gsw->cpu_port ?
					  RALINK_PCR_EG_UNTAGGED :
					  RALINK_PCR_EG_TAGGED));

		ralink_gsw_rmw(gsw, RALINK_GSW_PVC(port),
			       RALINK_PVC_FORCE_PVID | RALINK_PVC_VLAN_ATTR |
			       RALINK_PVC_EG_TAG | RALINK_PVC_PORT_SPEC_TAG |
			       RALINK_PVC_ACCEPT_FRAME, pvc);

		ralink_gsw_rmw(gsw, RALINK_GSW_PPBV1(port),
			       RALINK_PPBV1_PVID, 0);

		/* All FIDs forward on active topology ports, others disabled. */
		ralink_gsw_rmw(gsw, RALINK_GSW_SSC(port), GENMASK(15, 0),
			       matrix ? GENMASK(15, 0) : 0);
	}

	ralink_gsw_w32(gsw, RALINK_GSW_MFC,
		       FIELD_PREP(RALINK_MFC_BC_FFP, flood_ports) |
		       FIELD_PREP(RALINK_MFC_UNM_FFP, flood_ports) |
		       FIELD_PREP(RALINK_MFC_UNU_FFP, flood_ports) |
		       RALINK_MFC_CPU_EN |
		       FIELD_PREP(RALINK_MFC_CPU_PORT, gsw->cpu_port));
	ralink_gsw_port_force_link(gsw, gsw->cpu_port, SPEED_1000, true);
}

/*
 * P7 is the PPE return path into the GSW, not a Linux network interface.
 * Configure that path before enabling any physical ingress TPF.
 */
void ralink_gsw_ppe_enable(struct ralink_gsw *gsw, bool enable)
{
	u8 ppe = gsw->ppe_port;
	int port;

	if (!enable) {
		for (port = 0; port < RALINK_GSW_NUM_PORTS; port++)
			ralink_gsw_w32(gsw, RALINK_GSW_TPF(port), 0);

		ralink_gsw_rmw(gsw, RALINK_GSW_PFC, RALINK_PFC_PPE_EN, 0);
		ralink_gsw_rmw(gsw, RALINK_GSW_PCR(ppe),
			       RALINK_PCR_PORT_MATRIX, 0);
		ralink_gsw_rmw(gsw, RALINK_GSW_SSC(ppe), GENMASK(15, 0), 0);
		ralink_gsw_pmcr_write_link(gsw, ppe, false, SPEED_UNKNOWN,
					   DUPLEX_UNKNOWN, false, false);
		/* Flush posted writes before the FOE table can be released. */
		ralink_gsw_r32(gsw, RALINK_GSW_PFC);
		return;
	}

	ralink_gsw_rmw(gsw, RALINK_GSW_PCR(ppe),
		       RALINK_PCR_EG_TAG | RALINK_PCR_PORT_MATRIX |
		       RALINK_PCR_PORT_VLAN,
		       FIELD_PREP(RALINK_PCR_EG_TAG, RALINK_PCR_EG_UNTAGGED) |
		       FIELD_PREP(RALINK_PCR_PORT_MATRIX,
				  gsw->user_port_mask | BIT(gsw->cpu_port)) |
		       FIELD_PREP(RALINK_PCR_PORT_VLAN,
				  RALINK_PORT_FALLBACK_MODE));
	ralink_gsw_rmw(gsw, RALINK_GSW_PVC(ppe),
		       RALINK_PVC_VLAN_ATTR | RALINK_PVC_EG_TAG |
		       RALINK_PVC_PORT_SPEC_TAG | RALINK_PVC_ACCEPT_FRAME |
		       RALINK_PVC_FORCE_PVID,
		       FIELD_PREP(RALINK_PVC_VLAN_ATTR,
				  RALINK_PVC_VLAN_ATTR_USER) |
		       FIELD_PREP(RALINK_PVC_EG_TAG,
				  RALINK_PVC_EG_TAG_CONSISTENT));
	ralink_gsw_rmw(gsw, RALINK_GSW_PPBV1(ppe), RALINK_PPBV1_PVID, 0);
	ralink_gsw_rmw(gsw, RALINK_GSW_SSC(ppe), GENMASK(15, 0),
		       GENMASK(15, 0));

	ralink_gsw_port_force_link(gsw, ppe, SPEED_1000, true);
	ralink_gsw_rmw(gsw, RALINK_GSW_PFC,
		       RALINK_PFC_PPE_PORT | RALINK_PFC_PPE_EN,
		       FIELD_PREP(RALINK_PFC_PPE_PORT, ppe) |
		       RALINK_PFC_PPE_EN);

	for (port = 0; port < RALINK_GSW_NUM_PORTS; port++)
		if (gsw->user_port_mask & BIT(port))
			ralink_gsw_w32(gsw, RALINK_GSW_TPF(port),
				      RALINK_TPF_IPV4_PPE_MASK);
}

static void ralink_gsw_setup_control_frames(struct ralink_gsw *gsw)
{
	u32 mask_lo = RALINK_RMC_PORT_FW_LO |
		      RALINK_RMC_EG_TAG_LO |
		      RALINK_RMC_BPDU_FR_LO;
	u32 mask_hi = RALINK_RMC_PORT_FW_HI |
		      RALINK_RMC_EG_TAG_HI |
		      RALINK_RMC_BPDU_FR_HI;
	u32 val_lo = FIELD_PREP(RALINK_RMC_PORT_FW_LO,
			       RALINK_RMC_FW_CPU_ONLY) |
		     FIELD_PREP(RALINK_RMC_EG_TAG_LO,
			       RALINK_RMC_TAG_CONSISTENT) |
		     RALINK_RMC_BPDU_FR_LO;
	u32 val_hi = FIELD_PREP(RALINK_RMC_PORT_FW_HI,
			       RALINK_RMC_FW_CPU_ONLY) |
		     FIELD_PREP(RALINK_RMC_EG_TAG_HI,
			       RALINK_RMC_TAG_CONSISTENT) |
		     RALINK_RMC_BPDU_FR_HI;

	/* BPDU and PAE frames. */
	ralink_gsw_rmw(gsw, RALINK_GSW_BPC,
		       mask_lo | mask_hi, val_lo | val_hi);

	/* LACP and OAM frames; leave PAUSE handling unchanged. */
	ralink_gsw_rmw(gsw, RALINK_GSW_RGAC1,
		       mask_hi, val_hi);

	/* Reserved group address 03 and LLDP frames. */
	ralink_gsw_rmw(gsw, RALINK_GSW_RGAC2,
		       mask_lo | mask_hi, val_lo | val_hi);
}

static int ralink_gsw_hw_init(struct ralink_gsw *gsw)
{
	int ret;

	ret = regmap_update_bits(gsw->sysctl, RALINK_SYSCFG1,
				 RALINK_SYSCFG1_PCIE_RC_MODE,
				 RALINK_SYSCFG1_PCIE_RC_MODE);
	if (ret)
		return ret;

	ralink_gsw_rmw(gsw, RALINK_GSW_CKGCR, GENMASK(5, 4), 0);

	ret = ralink_gsw_setup_p5_mux(gsw);
	if (ret)
		return ret;

	ret = ralink_gsw_setup_p4_mux(gsw);
	if (ret)
		return ret;

	/* setup special handling to control frames */
	ralink_gsw_setup_control_frames(gsw);

	/* MT7620 ECO 5+ requires a longer PPE-to-switch IPG (80 ns). */
	if (mt7620_get_eco() >= 5)
		ralink_gsw_rmw(gsw, RALINK_GSW_GPC2,
			       RALINK_GPC2_FE2SW_IPG,
			       FIELD_PREP(RALINK_GPC2_FE2SW_IPG, 8));

	/* Count all frames without adding wire overhead. */
	ralink_gsw_rmw(gsw, RALINK_GSW_GERLCR,
		       RALINK_GSW_RL_MFRM_EX | RALINK_GSW_RL_IPG_OP |
		       RALINK_GSW_RL_IPG_BYTE, 0);
	ralink_gsw_rmw(gsw, RALINK_GSW_GIRLCR,
		       RALINK_GSW_RL_MFRM_EX | RALINK_GSW_RL_IPG_OP |
		       RALINK_GSW_RL_IPG_BYTE, 0);

	/* Quiesce and isolate all MACs before restarting the PHYs. */
	ralink_gsw_setup_standalone(gsw);
	ralink_gsw_setup_ephy_visibility(gsw);

	return 0;
}

#define RALINK_GSW_TX_QUEUES	4

enum ralink_gsw_tx_profile {
	GSW_TX_ONE,
	GSW_TX_TWO_BRIDGED,
	GSW_TX_FOUR_STANDALONE,
	GSW_TX_FOUR_BRIDGED,
	GSW_TX_PROFILE_COUNT,
};

#define GSW_TXQ(p, q) \
	{ .info4 = FIELD_PREP_CONST(MT7620_FP_BMAP, BIT(p)), .ring = (q) }
#define GSW_TX_PROFILE(p, a, b, c, d) \
	{ GSW_TXQ(p, a), GSW_TXQ(p, b), GSW_TXQ(p, c), GSW_TXQ(p, d) }
#define GSW_TX_PORT(p) { \
	[GSW_TX_ONE] = GSW_TX_PROFILE(p, 0, 0, 0, 0), \
	[GSW_TX_TWO_BRIDGED] = GSW_TX_PROFILE(p, 1, 1, 1, 1), \
	[GSW_TX_FOUR_STANDALONE] = GSW_TX_PROFILE(p, 0, 1, 0, 1), \
	[GSW_TX_FOUR_BRIDGED] = GSW_TX_PROFILE(p, 2, 3, 2, 3), \
}

static const struct ralink_tx_queue
ralink_gsw_tx_profiles[RALINK_GSW_CPU_PORT][GSW_TX_PROFILE_COUNT]
		      [RALINK_GSW_TX_QUEUES] = {
	GSW_TX_PORT(0),
	GSW_TX_PORT(1),
	GSW_TX_PORT(2),
	GSW_TX_PORT(3),
	GSW_TX_PORT(4),
	GSW_TX_PORT(5),
};

static void ralink_gsw_port_tx_init(struct ralink_port *port)
{
	const struct ralink_tx_queue (*profiles)[RALINK_GSW_TX_QUEUES];
	unsigned int standalone, bridged;

	profiles = ralink_gsw_tx_profiles[port->id];

	switch (port->fe->txqs) {
	case 4:
		standalone = GSW_TX_FOUR_STANDALONE;
		bridged = GSW_TX_FOUR_BRIDGED;
		break;
	case 2:
		standalone = GSW_TX_ONE;
		bridged = GSW_TX_TWO_BRIDGED;
		break;
	default:
		standalone = GSW_TX_ONE;
		bridged = GSW_TX_ONE;
		break;
	}

	port->tx_profiles[RALINK_TX_STANDALONE] = profiles[standalone];
	port->tx_profiles[RALINK_TX_BRIDGED] = profiles[bridged];
	port->tx_profile = RALINK_TX_STANDALONE;
}

/* Rates are bytes/sec; hardware uses MAN * 10^EXP kbps. */
static int ralink_gsw_set_rate(struct ralink_port *port, bool ingress,
			 u64 rate, u32 burst)
{
	struct ralink_gsw *gsw = port->fe->gsw;
	u32 val = 0, kbps, man, exp = 0;
	u32 reg;

	if (rate) {
		if (rate < 125 || rate > 12500000)
			return -ERANGE;
		/* No programmable burst field; same experimental policy as TBF. */
		if (ingress && (!burst || burst > U16_MAX))
			return -EOPNOTSUPP;
		kbps = (u32)rate / 125;
		man = kbps;
		while (man > 100) {
			man /= 10;
			exp++;
		}
		val = RALINK_GSW_RL_EN |
		      FIELD_PREP(RALINK_GSW_RL_EXP, exp) |
		      FIELD_PREP(RALINK_GSW_RL_MAN, man);
	}
	reg = ingress ? RALINK_GSW_IRLCR(port->id) :
			RALINK_GSW_ERLCR(port->id);
	ralink_gsw_rmw(gsw, reg, RALINK_GSW_RL_EN |
		       RALINK_GSW_RL_EXP | RALINK_GSW_RL_MAN, val);
	return 0;
}

static bool ralink_gsw_rate_supported(struct ralink_port *port)
{
	struct ralink_gsw *gsw = port->fe->gsw;
	u8 id = port->id;

	return gsw && id < 5 && (gsw->user_port_mask & BIT(id)) &&
	       gsw->ports[id].role == RALINK_GSW_PORT_EPHY;
}

static int ralink_gsw_add_port(struct ralink_fe_priv *priv,
			      struct device_node *np, u32 id)
{
	struct ralink_gsw *gsw = priv->gsw;
	const struct ralink_acl_ops *acl = priv->soc->acl_ops;
	struct phylink_config *config;
	struct net_device *ndev;
	struct ralink_port *port;
	const char *label;

	ndev = ralink_fe_alloc_port(priv, np, id, RALINK_GSW_TX_QUEUES);
	if (IS_ERR(ndev))
		return PTR_ERR(ndev);

	port = netdev_priv(ndev);
	port->interface = gsw->ports[id].interface;
	port->mac_ops = &ralink_gsw_phylink_mac_ops;
	port->gigabit = phy_interface_mode_is_rgmii(port->interface) ||
			port->interface == PHY_INTERFACE_MODE_GMII;

	/* MT7620 RX SP is the physical port number, including port zero. */
	port->sp = id;
	ralink_gsw_port_tx_init(port);

	config = &port->phylink_config;
	config->mac_capabilities = MAC_10 | MAC_100 |
				   MAC_SYM_PAUSE | MAC_ASYM_PAUSE;
	if (gsw->ports[id].role != RALINK_GSW_PORT_EPHY)
		config->mac_capabilities |= MAC_1000FD;
	__set_bit(port->interface, config->supported_interfaces);

	ndev->max_mtu = ETH_DATA_LEN;
	if (!of_property_read_string(np, "label", &label))
		strscpy(ndev->name, label, IFNAMSIZ);
	else
		snprintf(ndev->name, IFNAMSIZ, "lan%u", id);

	if (ralink_gsw_rate_supported(port) ||
	    (acl && acl->supported && acl->supported(port))) {
		ndev->hw_features |= NETIF_F_HW_TC;
		ndev->features |= NETIF_F_HW_TC;
	}

	return register_netdev(ndev);
}

static int ralink_gsw_register_ports(struct ralink_fe_priv *priv)
{
	struct device_node *ports, *np;
	u32 id;
	int ret = 0;

	ports = of_get_child_by_name(priv->gsw->np, "ports");
	if (!ports)
		return -EINVAL;

	for_each_available_child_of_node(ports, np) {
		if (of_property_read_u32(np, "reg", &id) ||
		    id >= RALINK_GSW_NUM_PORTS ||
		    !(priv->gsw->user_port_mask & BIT(id)))
			continue;

		ret = ralink_gsw_add_port(priv, np, id);
		if (ret) {
			of_node_put(np);
			break;
		}
	}

	of_node_put(ports);
	/* On error the FE unregisters all previously registered ports. */
	return ret;
}

static void ralink_gsw_node_put(void *data)
{
	of_node_put(data);
}

static void ralink_gsw_clk_put(void *data)
{
	struct clk *clk = data;

	clk_disable_unprepare(clk);
	clk_put(clk);
}

static void ralink_gsw_reset_put(void *data)
{
	struct reset_control *rst = data;

	reset_control_assert(rst);
	reset_control_put(rst);
}

static int ralink_gsw_get_reset(struct ralink_gsw *gsw, const char *name,
				struct reset_control **out)
{
	struct reset_control *rst;
	int ret;

	if (of_property_match_string(gsw->np, "reset-names", name) < 0)
		return 0;

	rst = of_reset_control_get_exclusive(gsw->np, name);
	if (IS_ERR(rst))
		return PTR_ERR(rst);

	ret = reset_control_reset(rst);
	if (ret) {
		reset_control_put(rst);
		return ret;
	}

	ret = devm_add_action_or_reset(gsw->dev, ralink_gsw_reset_put, rst);
	if (ret)
		return ret;

	*out = rst;
	return 0;
}

static struct device_node *ralink_gsw_find_node(struct device_node *fe)
{
	struct device_node *np;

	np = of_parse_phandle(fe, "ralink,gsw", 0);
	if (np)
		return np;

	/* Legacy MT7620 DTS uses a standalone GSW node. One GSW per SoC. */
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt7620-gsw");
	if (!np)
		np = of_find_compatible_node(NULL, NULL, "ralink,mt7620-gsw-core");

	return np;
}

static int ralink_gsw_init(struct ralink_fe_priv *priv)
{
	struct device *dev = priv->dev;
	struct ralink_gsw *gsw;
	struct resource res;
	int ret;

	gsw = devm_kzalloc(dev, sizeof(*gsw), GFP_KERNEL);
	if (!gsw)
		return -ENOMEM;

	gsw->dev = dev;
	gsw->np = ralink_gsw_find_node(dev->of_node);
	if (!gsw->np)
		return dev_err_probe(dev, -ENODEV, "missing GSW node\n");

	ret = devm_add_action_or_reset(dev, ralink_gsw_node_put, gsw->np);
	if (ret)
		return ret;

	if (!of_device_is_available(gsw->np))
		return -ENODEV;

	mutex_init(&gsw->reg_mutex);
	mutex_init(&gsw->table_mutex);
	mutex_init(&gsw->mdio_lock);

	ret = of_address_to_resource(gsw->np, 0, &res);
	if (ret)
		return ret;

	gsw->base = devm_ioremap_resource(dev, &res);
	if (IS_ERR(gsw->base))
		return PTR_ERR(gsw->base);

	gsw->sysctl = syscon_regmap_lookup_by_phandle(gsw->np, "ralink,sysctl");
	if (IS_ERR(gsw->sysctl))
		return PTR_ERR(gsw->sysctl);

	if (of_property_match_string(gsw->np, "clock-names", "ephy") >= 0) {
		gsw->clk = of_clk_get_by_name(gsw->np, "ephy");
		if (IS_ERR(gsw->clk))
			return PTR_ERR(gsw->clk);

		ret = clk_prepare_enable(gsw->clk);
		if (ret) {
			clk_put(gsw->clk);
			return ret;
		}

		ret = devm_add_action_or_reset(dev, ralink_gsw_clk_put, gsw->clk);
		if (ret)
			return ret;
	}

	ret = ralink_gsw_get_reset(gsw, "ephy", &gsw->rst_ephy);
	if (ret)
		return ret;

	/* PPE remains completely out of the initial GSW datapath. */
	ret = ralink_gsw_parse_ports(gsw);
	if (ret)
		return dev_err_probe(dev, ret, "invalid GSW topology\n");

	ret = ralink_gsw_hw_init(gsw);
	if (ret)
		return ret;

	ret = ralink_gsw_mdio_register(gsw);
	if (ret)
		return ret;

	priv->gsw = gsw;

	if (IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV)) {
		ret = ralink_gsw_switchdev_init(priv);
		if (ret)
			return ret;
	}

	if (IS_ENABLED(CONFIG_RALINK_FE_ACL_V2)) {
		ret = ralink_acl_v2_init(gsw);
		if (ret)
			return ret;
	}

	ret = ralink_gsw_register_ports(priv);
	if (ret)
		return ret;

	return 0;
}
static void ralink_gsw_deinit(struct ralink_fe_priv *priv)
{
	if (IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV))
		ralink_gsw_switchdev_quiesce(priv);
}

const struct ralink_frontend_ops ralink_gsw_ops = {
	.init		= ralink_gsw_init,
	.deinit		= ralink_gsw_deinit,
	.rate_supported	= ralink_gsw_rate_supported,
	.set_rate	= ralink_gsw_set_rate,
};
