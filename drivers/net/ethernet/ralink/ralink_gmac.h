/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __RALINK_GMAC_H
#define __RALINK_GMAC_H

#include <linux/bits.h>

struct ralink_fe_priv;

/* FE MDIO registers */
#define FE_MDIO_ACCESS            0x0000
#define FE_MDIO_CFG1            0x0004
#define FE_MDIO_CFG2            0x0018

#define FE_MDIO_CFG(id)            ((id) ? FE_MDIO_CFG2 : FE_MDIO_CFG1)

/* MDIO access */
#define FE_MDIO_CMD_TRG            BIT(31)
#define FE_MDIO_WRITE            BIT(30)
#define FE_MDIO_PHY_ADDR        GENMASK(28, 24)
#define FE_MDIO_REG_ADDR        GENMASK(20, 16)
#define FE_MDIO_DATA            GENMASK(15, 0)

/* GMAC configuration */
#define FE_MDIO_CFG_AUTO_POLL        BIT(29)
#define FE_MDIO_CFG_PHY_ADDR        GENMASK(28, 24)
#define FE_MDIO_CFG_BP_EN        BIT(16)
#define FE_MDIO_CFG_FRC_EN        BIT(15)
#define FE_MDIO_CFG_SPEED        GENMASK(14, 13)
#define FE_MDIO_CFG_DUPLEX        BIT(12)
#define FE_MDIO_CFG_FC_TX        BIT(11)
#define FE_MDIO_CFG_FC_RX        BIT(10)
#define FE_MDIO_CFG_LNK_DWN        BIT(9)

#define FE_MDIO_CFG_SPEED_10        0
#define FE_MDIO_CFG_SPEED_100        1
#define FE_MDIO_CFG_SPEED_1000        2

#define RALINK_GMAC_MDIO_TIMEOUT_US    1000

int ralink_gmac_init(struct ralink_fe_priv *priv);

#endif /* __RALINK_GMAC_H */
