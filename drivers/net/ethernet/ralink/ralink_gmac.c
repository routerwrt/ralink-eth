// SPDX-License-Identifier: GPL-2.0
/*
 * Ralink GMAC
 * Copyright (c) 2026 Richard van Schagen <richard@routerwrt.org>
 */

#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/phylink.h>

#include "ralink_fe.h"
#include "ralink_gmac.h"

static int ralink_gmac_mdio_wait(struct ralink_fe_priv *priv, u32 *val)
{
	return readl_poll_timeout(priv->base + FE_MDIO_ACCESS, *val,
				  !(*val & FE_MDIO_CMD_TRG),
				  1, RALINK_GMAC_MDIO_TIMEOUT_US);
}

static int ralink_gmac_mdio_read(struct mii_bus *bus, int phy, int reg)
{
	struct ralink_fe_priv *priv = bus->priv;
	u32 cmd, val;
	int ret;

	ret = ralink_gmac_mdio_wait(priv, &val);
	if (ret)
		return ret;

	cmd = FIELD_PREP(FE_MDIO_PHY_ADDR, phy) |
	      FIELD_PREP(FE_MDIO_REG_ADDR, reg);

	/*
	 * Preserve the known working RT2880 sequence:
	 * program command first, then assert CMD_TRG.
	 */
	ralink_fe_w32(priv, FE_MDIO_ACCESS, cmd);
	ralink_fe_w32(priv, FE_MDIO_ACCESS, cmd | FE_MDIO_CMD_TRG);

	ret = ralink_gmac_mdio_wait(priv, &val);
	if (ret)
		return ret;

	return FIELD_GET(FE_MDIO_DATA, val);
}

static int ralink_gmac_mdio_write(struct mii_bus *bus, int phy,
                  int reg, u16 data)
{
    struct ralink_fe_priv *priv = bus->priv;
    u32 cmd, val;
    int ret;

    ret = ralink_gmac_mdio_wait(priv, &val);
    if (ret)
        return ret;

    cmd = FE_MDIO_WRITE |
          FIELD_PREP(FE_MDIO_PHY_ADDR, phy) |
          FIELD_PREP(FE_MDIO_REG_ADDR, reg) |
          FIELD_PREP(FE_MDIO_DATA, data);

    ralink_fe_w32(priv, FE_MDIO_ACCESS, cmd);
    ralink_fe_w32(priv, FE_MDIO_ACCESS, cmd | FE_MDIO_CMD_TRG);

    return ralink_gmac_mdio_wait(priv, &val);
}

static int ralink_gmac_mdio_register(struct ralink_fe_priv *priv)
{
    struct device_node *mdio_np;
    struct mii_bus *bus;
    int ret;

    mdio_np = of_get_available_child_by_name(priv->dev->of_node,
                          "mdio");
    if (!mdio_np)
        mdio_np = of_get_available_child_by_name(priv->dev->of_node,
                              "mdio-bus");
    if (!mdio_np)
        return 0;

    bus = devm_mdiobus_alloc(priv->dev);
    if (!bus) {
        of_node_put(mdio_np);
        return -ENOMEM;
    }

    bus->name = "ralink-gmac-mdio";
    bus->read = ralink_gmac_mdio_read;
    bus->write = ralink_gmac_mdio_write;
    bus->parent = priv->dev;
    bus->priv = priv;

    snprintf(bus->id, MII_BUS_ID_SIZE, "%s-mdio",
         dev_name(priv->dev));

    ret = devm_of_mdiobus_register(priv->dev, bus, mdio_np);
    of_node_put(mdio_np);

    if (ret)
        return dev_err_probe(priv->dev, ret,
                     "failed to register GMAC MDIO bus\n");

    return 0;
}

static void ralink_gmac_force_down(struct ralink_fe_priv *priv, u32 id)
{
    u32 reg = FE_MDIO_CFG(id);
    u32 val;

    val = ralink_fe_r32(priv, reg);
    val &= ~FE_MDIO_CFG_AUTO_POLL;
    val |= FE_MDIO_CFG_FRC_EN | FE_MDIO_CFG_LNK_DWN;

    ralink_fe_w32(priv, reg, val);
}

static void
ralink_gmac_mac_config(struct phylink_config *config, unsigned int mode,
               const struct phylink_link_state *state)
{
    /* Interface mux and pin configuration are handled by the platform. */
}

static void
ralink_gmac_mac_link_down(struct phylink_config *config, unsigned int mode,
              phy_interface_t interface)
{
    struct ralink_port *port =
        container_of(config, struct ralink_port, phylink_config);

    ralink_gmac_force_down(port->fe, port->id);
}

static void
ralink_gmac_mac_link_up(struct phylink_config *config,
            struct phy_device *phydev, unsigned int mode,
            phy_interface_t interface, int speed, int duplex,
            bool tx_pause, bool rx_pause)
{
    struct ralink_port *port =
        container_of(config, struct ralink_port, phylink_config);
    struct ralink_fe_priv *priv = port->fe;
    u32 reg = FE_MDIO_CFG(port->id);
    u32 mask, val;

    mask = FE_MDIO_CFG_AUTO_POLL |
           FE_MDIO_CFG_FRC_EN |
           FE_MDIO_CFG_SPEED |
           FE_MDIO_CFG_DUPLEX |
           FE_MDIO_CFG_FC_TX |
           FE_MDIO_CFG_FC_RX |
           FE_MDIO_CFG_LNK_DWN;

    val = FE_MDIO_CFG_FRC_EN;

    switch (speed) {
    case SPEED_1000:
        val |= FIELD_PREP(FE_MDIO_CFG_SPEED,
                  FE_MDIO_CFG_SPEED_1000);
        break;
    case SPEED_100:
        val |= FIELD_PREP(FE_MDIO_CFG_SPEED,
                  FE_MDIO_CFG_SPEED_100);
        break;
    case SPEED_10:
        val |= FIELD_PREP(FE_MDIO_CFG_SPEED,
                  FE_MDIO_CFG_SPEED_10);
        break;
    default:
        return;
    }

    if (duplex == DUPLEX_FULL)
        val |= FE_MDIO_CFG_DUPLEX;

    if (tx_pause)
        val |= FE_MDIO_CFG_FC_TX;

    if (rx_pause)
        val |= FE_MDIO_CFG_FC_RX;

    /*
     * Preserve clock and skew configuration.
     * Phylink owns speed, duplex, pause and link state.
     */
    ralink_fe_w32(priv, reg,
              (ralink_fe_r32(priv, reg) & ~mask) | val);
}

static const struct phylink_mac_ops ralink_gmac_phylink_mac_ops = {
    .mac_config    = ralink_gmac_mac_config,
    .mac_link_down    = ralink_gmac_mac_link_down,
    .mac_link_up    = ralink_gmac_mac_link_up,
};

static int ralink_gmac_add_port(struct ralink_fe_priv *priv,
                   struct device_node *np, u32 id)
{
    struct net_device *ndev;
    struct ralink_port *port;
    struct phylink_config *config;
    phy_interface_t interface;
    int ret;

    ret = of_get_phy_mode(np, &interface);
    if (ret)
        return dev_err_probe(priv->dev, ret,
                     "invalid GMAC%u phy-mode\n", id);

    ndev = ralink_fe_alloc_port(priv, np, id);
    if (IS_ERR(ndev))
        return PTR_ERR(ndev);

    port = netdev_priv(ndev);

    port->interface = interface;
    port->mac_ops = &ralink_gmac_phylink_mac_ops;

    /*
     * GMAC IDs are zero-based in software.
     * Hardware PN/SP encodings are one-based.
     */
	port->sp = id + 1;
	port->tx_info = TX4_DMA_PN(id + 1);

    config = &port->phylink_config;

    config->mac_capabilities =
        MAC_SYM_PAUSE | MAC_ASYM_PAUSE |
        MAC_10 | MAC_100 | MAC_1000FD;

    __set_bit(PHY_INTERFACE_MODE_MII,
          config->supported_interfaces);

    __set_bit(PHY_INTERFACE_MODE_RMII,
          config->supported_interfaces);

    phy_interface_set_rgmii(config->supported_interfaces);

    return register_netdev(ndev);
}

int ralink_gmac_init(struct ralink_fe_priv *priv)
{
    struct device_node *np;
    u32 id;
    int ret;

    /*
     * Disable hardware PHY auto-polling and force both
     * available MACs down before registering the MDIO bus.
     */
    for (id = 0; id < priv->soc->num_gmacs; id++)
        ralink_gmac_force_down(priv, id);

    ret = ralink_gmac_mdio_register(priv);
    if (ret)
        return ret;

    for_each_available_child_of_node(priv->dev->of_node, np) {
        if (!of_node_name_eq(np, "port"))
            continue;

        ret = of_property_read_u32(np, "reg", &id);
        if (ret)
            goto err_put_node;

        if (id >= priv->soc->num_gmacs) {
            ret = dev_err_probe(priv->dev, -EINVAL,
                        "invalid GMAC port %u\n", id);
            goto err_put_node;
        }

        ret = ralink_gmac_add_port(priv, np, id);
        if (ret)
            goto err_put_node;
    }

    return 0;

err_put_node:
    of_node_put(np);

    return ret;
}
