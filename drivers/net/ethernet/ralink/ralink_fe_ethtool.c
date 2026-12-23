// SPDX-License-Identifier: GPL-2.0
#include <linux/ethtool.h>
#include <linux/netdevice.h>
#include <linux/phylink.h>
#include <linux/string.h>
#include <linux/u64_stats_sync.h>

#include "ralink_fe.h"

static void ralink_fe_get_drvinfo(struct net_device *ndev,
				 struct ethtool_drvinfo *info)
{
	struct ralink_port *port = netdev_priv(ndev);

	strscpy(info->driver, "ralink-eth");
	strscpy(info->bus_info, dev_name(port->fe->dev));
}

static u32 ralink_fe_get_msglevel(struct net_device *ndev)
{
	struct ralink_fe_priv *priv = ralink_fe_netdev_priv(ndev);

	return priv->msg_enable;
}

static void ralink_fe_set_msglevel(struct net_device *ndev, u32 value)
{
	struct ralink_fe_priv *priv = ralink_fe_netdev_priv(ndev);

	priv->msg_enable = value;
}

static void ralink_fe_get_ringparam(struct net_device *ndev,
			struct ethtool_ringparam *ring,
			struct kernel_ethtool_ringparam *kernel_ring,
			struct netlink_ext_ack *extack)
{
	ring->rx_max_pending = RALINK_FE_RX_RING_SIZE;
	ring->tx_max_pending = RALINK_FE_TX_RING_SIZE;
	ring->rx_pending = RALINK_FE_RX_RING_SIZE;
	ring->tx_pending = RALINK_FE_TX_RING_SIZE;
}

static void
ralink_fe_get_pdma_strings(struct net_device *ndev, u8 *data)
{
	struct ralink_fe_priv *priv = ralink_fe_netdev_priv(ndev);
	unsigned int q;

	for (q = 0; q < priv->txqs; q++) {
		ethtool_sprintf(&data, "pdma_tx_queue_%u_packets", q);
		ethtool_sprintf(&data, "pdma_tx_queue_%u_bytes", q);
		ethtool_sprintf(&data, "pdma_tx_queue_%u_errors", q);
		ethtool_sprintf(&data, "pdma_tx_queue_%u_dropped", q);
		ethtool_sprintf(&data, "pdma_tx_queue_%u_ring_full", q);
	}

	for (q = 0; q < priv->rxqs; q++) {
		ethtool_sprintf(&data, "pdma_rx_queue_%u_packets", q);
		ethtool_sprintf(&data, "pdma_rx_queue_%u_bytes", q);
		ethtool_sprintf(&data, "pdma_rx_queue_%u_dropped", q);
		ethtool_sprintf(&data, "pdma_rx_queue_%u_refill_fail", q);
	}
}

static void ralink_fe_get_pdma_stats(struct net_device *ndev,
				     u64 *data)
{
	struct ralink_fe_priv *priv = ralink_fe_netdev_priv(ndev);
	unsigned int q, i = 0;

	for (q = 0; q < priv->txqs; q++) {
		struct ralink_fe_tx_stats *tstats =
			&priv->tx_ring[q].tstats;
		unsigned int start;
		u64 pkts, bytes, errors, dropped;

		do {
			start = u64_stats_fetch_begin(&tstats->syncp);
			pkts = tstats->packets;
			bytes = tstats->bytes;
			errors = tstats->errors;
			dropped = tstats->dropped;
		} while (u64_stats_fetch_retry(&tstats->syncp, start));

		data[i++] = pkts;
		data[i++] = bytes;
		data[i++] = errors;
		data[i++] = dropped;
		data[i++] = READ_ONCE(tstats->ring_full);
	}

	for (q = 0; q < priv->rxqs; q++) {
		struct ralink_fe_rx_stats *rstats =
			&priv->rx_ring[q].rstats;
		unsigned int start;
		u64 pkts, bytes, dropped;

		do {
			start = u64_stats_fetch_begin(&rstats->syncp);
			pkts = rstats->packets;
			bytes = rstats->bytes;
			dropped = rstats->dropped;
		} while (u64_stats_fetch_retry(&rstats->syncp, start));

		data[i++] = pkts;
		data[i++] = bytes;
		data[i++] = dropped;
		data[i++] = READ_ONCE(rstats->refill_fail);
	}
}

static int ralink_fe_get_sset_count(struct net_device *ndev, int sset)
{
	struct ralink_port *port = netdev_priv(ndev);
	struct ralink_fe_priv *priv = port->fe;
	int count = 0;

	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;

	if (port->stats_ops)
		count = port->stats_ops->get_sset_count(port);

	if (IS_ENABLED(CONFIG_RALINK_FE_DMA_STATS))
		count += priv->txqs * 5 + priv->rxqs * 4;

	return count;
}

static void ralink_fe_get_strings(struct net_device *ndev,
				 u32 sset, u8 *data)
{
	struct ralink_port *port = netdev_priv(ndev);

	if (sset != ETH_SS_STATS)
		return;

	if (port->stats_ops) {
		port->stats_ops->get_strings(port, data);
		data += port->stats_ops->get_sset_count(port) *
			ETH_GSTRING_LEN;
	}

	if (IS_ENABLED(CONFIG_RALINK_FE_DMA_STATS))
		ralink_fe_get_pdma_strings(ndev, data);
}

static void ralink_fe_get_ethtool_stats(struct net_device *ndev,
				       struct ethtool_stats *stats,
				       u64 *data)
{
	struct ralink_port *port = netdev_priv(ndev);

	if (port->stats_ops) {
		port->stats_ops->get_stats(port, data);
		data += port->stats_ops->get_sset_count(port);
	}

	if (IS_ENABLED(CONFIG_RALINK_FE_DMA_STATS))
		ralink_fe_get_pdma_stats(ndev, data);
}

static void
ralink_fe_get_pauseparam(struct net_device *ndev,
			 struct ethtool_pauseparam *pause)
{
	struct ralink_port *port = netdev_priv(ndev);

	phylink_ethtool_get_pauseparam(port->phylink, pause);
}

static int
ralink_fe_set_pauseparam(struct net_device *ndev,
			 struct ethtool_pauseparam *pause)
{
	struct ralink_port *port = netdev_priv(ndev);

	return phylink_ethtool_set_pauseparam(port->phylink, pause);
}

static void ralink_fe_get_channels(struct net_device *dev,
				   struct ethtool_channels *ch)
{
	ch->max_rx = 1;
	ch->max_tx = dev->num_tx_queues;
	ch->rx_count = 1;
	ch->tx_count = dev->real_num_tx_queues;
}

static int ralink_fe_set_channels(struct net_device *dev,
				  struct ethtool_channels *ch)
{
	if (ch->rx_count != 1 || ch->combined_count || ch->other_count)
		return -EINVAL;

	if (!ch->tx_count || ch->tx_count > dev->num_tx_queues)
		return -EINVAL;

	if (ch->tx_count == dev->real_num_tx_queues)
		return 0;

	if (netdev_get_num_tc(dev))
		return -EBUSY;

	return netif_set_real_num_tx_queues(dev, ch->tx_count);
}

const struct ethtool_ops ralink_fe_ethtool_ops = {
	.get_drvinfo		= ralink_fe_get_drvinfo,
	.get_msglevel		= ralink_fe_get_msglevel,
	.set_msglevel		= ralink_fe_set_msglevel,
	.get_link		= ethtool_op_get_link,
	.get_pauseparam		= ralink_fe_get_pauseparam,
	.set_pauseparam		= ralink_fe_set_pauseparam,
	.get_ringparam		= ralink_fe_get_ringparam,
	.get_sset_count		= ralink_fe_get_sset_count,
	.get_strings		= ralink_fe_get_strings,
	.get_ethtool_stats	= ralink_fe_get_ethtool_stats,
	.get_channels		= ralink_fe_get_channels,
	.set_channels		= ralink_fe_set_channels,
};
