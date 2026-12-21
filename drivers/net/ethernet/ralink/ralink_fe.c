// SPDX-License-Identifier: GPL-2.0
/*
 * Ralink Frame Engine driver
 * Copyright (c) 2026 Richard van Schagen <richard@routerwrt.org>
 */

#include <asm/mach-ralink/ralink_regs.h>
#include <asm/mach-ralink/mt7620.h>
#include <linux/clk.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/phylink.h>
#include <linux/reset.h>
#include <linux/rtnetlink.h>
#include <linux/tcp.h>
#include <linux/u64_stats_sync.h>

#include <net/dsa.h>
#include <net/page_pool/helpers.h>
#include <net/flow_offload.h>

#include "ralink_fe.h"
#include "ralink_gmac.h"
#include "ralink_gsw.h"
#include "ralink_esw.h"
#include "ralink_ppe.h"
#include "ralink_acl_v1.h"
#include "ralink_fe_tc.h"

static const struct net_device_ops ralink_fe_netdev_ops;

u32 ralink_fe_r32(struct ralink_fe_priv *priv, u32 reg)
{
	return readl(priv->base + reg);
}

void ralink_fe_w32(struct ralink_fe_priv *priv, u32 reg, u32 val)
{
	writel(val, priv->base + reg);
}

/* PPE and ACL share FLOW_SET, GLO_CFG and GDMA forwarding registers. */
void ralink_fe_m32(struct ralink_fe_priv *priv, u32 reg, u32 mask, u32 val)
{
	unsigned long flags;
	u32 data;

	spin_lock_irqsave(&priv->reg_lock, flags);
	data = ralink_fe_r32(priv, reg);
	data = (data & ~mask) | (val & mask);
	ralink_fe_w32(priv, reg, data);
	spin_unlock_irqrestore(&priv->reg_lock, flags);
}

static void ralink_fe_irq_enable(struct ralink_fe_priv *priv, u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->irq_mask |= mask;
	writel(priv->irq_mask, priv->int_enable);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
}

static void ralink_fe_irq_disable(struct ralink_fe_priv *priv, u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->irq_mask &= ~mask;
	writel(priv->irq_mask, priv->int_enable);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
}

static int ralink_fe_dma_disable(struct ralink_fe_priv *priv)
{
	u32 val;
	const struct ralink_fe_reg_map *pdma = priv->soc->reg_map;

	val = ralink_fe_r32(priv, pdma->glo_cfg);
	val &= ~(RX_DMA_EN | TX_DMA_EN);
	ralink_fe_w32(priv, pdma->glo_cfg, val);

	return readl_poll_timeout(priv->base + pdma->glo_cfg, val,
		  !(val & (RX_DMA_BUSY | TX_DMA_BUSY)),
		  1000, 200000);
}

static const struct ralink_fe_soc_data mt7620_data;
static const struct ralink_fe_soc_data rt3883_data;

static void ralink_fe_dma_enable(struct ralink_fe_priv *priv)
{
	const struct ralink_fe_reg_map *pdma = priv->soc->reg_map;
	u32 val;

	val = RX_DMA_EN | TX_DMA_EN | priv->soc->pdma_bt_size;

	if (priv->soc == &mt7620_data)
		val |= RX_2B_OFFSET;

	ralink_fe_w32(priv, pdma->glo_cfg, val);
}

void ralink_fe_port_set_queues(struct ralink_port *port, bool bridged)
{
	struct ralink_fe_priv *priv = port->fe;
	u32 reg, val, mask;

	if (priv->rxqs <= 1)
		return;

	reg = priv->soc->sdm_regs ?
	      priv->soc->sdm_regs->rring :
	      priv->soc->cdm_regs->csg_cfg;

	mask = FE_SP_RING(port->id);
	ralink_fe_m32(priv, reg, mask, bridged ? mask : 0);
}

/* RT2880 - RTL8366 1 gbps profiles
static const struct dim_cq_moder ralink_1gb_rx_dim_profiles[] = {
	{ .usec = 20,  .pkts = 4  },
	{ .usec = 40,  .pkts = 8  },
	{ .usec = 80,  .pkts = 16 },
	{ .usec = 160, .pkts = 24 },
	{ .usec = 320, .pkts = 32 },
};

static const struct dim_cq_moder ralink_1gb_tx_dim_profiles[] = {
	{ .usec = 140, .pkts = 40 },
	{ .usec = 170, .pkts = 52 },
	{ .usec = 200, .pkts = 64 },
	{ .usec = 240, .pkts = 76 },
	{ .usec = 280, .pkts = 88 },
};
*/

/* MT7628 interal ESW 100 mbps profile */
static const struct dim_cq_moder ralink_rx_dim_profiles[] = {
	{ .usec = 40,  .pkts = 2  },
	{ .usec = 60,  .pkts = 4  },
	{ .usec = 120, .pkts = 8  },
	{ .usec = 240, .pkts = 12 },
	{ .usec = 480, .pkts = 16 },
};

static const struct dim_cq_moder ralink_tx_dim_profiles[] = {
	{ .usec = 140, .pkts = 8  },
	{ .usec = 180, .pkts = 12 },
	{ .usec = 240, .pkts = 16 },
	{ .usec = 320, .pkts = 24 },
	{ .usec = 400, .pkts = 32 },
};

static void ralink_fe_dim_rx(struct work_struct *work)
{
	struct dim *dim = container_of(work, struct dim, work);
	struct ralink_fe_priv *priv =
	container_of(dim, struct ralink_fe_priv, dim.rx.core);
	const struct ralink_fe_reg_map *pdma = priv->soc->reg_map;
	struct dim_cq_moder profile;
	u32 val, pint, ptime, old;

	profile = net_dim_get_rx_irq_moder(priv->dummy_ndev, dim);

	pint = min_t(u32, profile.pkts,
		 FIELD_MAX(FE_DLY_INT_RX_PINT));

	ptime = min_t(u32, DIV_ROUND_UP(profile.usec, 20),
		  FIELD_MAX(FE_DLY_INT_RX_PTIME));

	spin_lock_bh(&priv->dim.lock);

	old = priv->dim.dly_int_cfg;

	val = old;
	val &= ~(FE_DLY_INT_RX_PINT | FE_DLY_INT_RX_PTIME);
	val |= FE_DLY_INT_RX_EN |
	   FIELD_PREP(FE_DLY_INT_RX_PINT, pint) |
	   FIELD_PREP(FE_DLY_INT_RX_PTIME, ptime);

	if (val != old) {
		priv->dim.dly_int_cfg = val;
		ralink_fe_w32(priv, pdma->dly_int_cfg, val);
	}

	spin_unlock_bh(&priv->dim.lock);

	dim->state = DIM_START_MEASURE;
}

static void ralink_fe_dim_tx(struct work_struct *work)
{
	struct dim *dim = container_of(work, struct dim, work);
	struct ralink_fe_priv *priv =
	container_of(dim, struct ralink_fe_priv, dim.tx.core);
	const struct ralink_fe_reg_map *pdma = priv->soc->reg_map;
	struct dim_cq_moder profile;
	u32 val, old, pint, ptime;

	profile = net_dim_get_tx_irq_moder(priv->dummy_ndev, dim);

	pint = min_t(u32, profile.pkts,
		 FIELD_MAX(FE_DLY_INT_TX_PINT));

	ptime = min_t(u32, DIV_ROUND_UP(profile.usec, 20),
		  FIELD_MAX(FE_DLY_INT_TX_PTIME));

	spin_lock_bh(&priv->dim.lock);

	old = priv->dim.dly_int_cfg;
	val = old;

	val &= ~(FE_DLY_INT_TX_PINT | FE_DLY_INT_TX_PTIME);
	val |= FE_DLY_INT_TX_EN |
	   FIELD_PREP(FE_DLY_INT_TX_PINT, pint) |
	   FIELD_PREP(FE_DLY_INT_TX_PTIME, ptime);

	if (val != old) {
		priv->dim.dly_int_cfg = val;
		ralink_fe_w32(priv, pdma->dly_int_cfg, val);
	}

	spin_unlock_bh(&priv->dim.lock);

	dim->state = DIM_START_MEASURE;
}

static int ralink_fe_dim_init(struct ralink_fe_priv *priv)
{
	struct dim_irq_moder *moder;
	struct dim_cq_moder *rxp, *txp;
	int ret;

	spin_lock_init(&priv->dim.lock);

	INIT_WORK(&priv->dim.rx.core.work, ralink_fe_dim_rx);
	INIT_WORK(&priv->dim.tx.core.work, ralink_fe_dim_tx);

	ret = net_dim_init_irq_moder(priv->dummy_ndev,
			 DIM_PROFILE_RX | DIM_PROFILE_TX,
			 DIM_COALESCE_USEC |
			 DIM_COALESCE_PKTS,
			 DIM_CQ_PERIOD_MODE_START_FROM_EQE,
			 DIM_CQ_PERIOD_MODE_START_FROM_EQE,
			 ralink_fe_dim_rx,
			 ralink_fe_dim_tx);
	if (ret)
		return ret;

	moder = priv->dummy_ndev->irq_moder;

	rxp = rcu_dereference_protected(moder->rx_profile, 1);
	txp = rcu_dereference_protected(moder->tx_profile, 1);

	memcpy(rxp, ralink_rx_dim_profiles,
	   sizeof(ralink_rx_dim_profiles));
	memcpy(txp, ralink_tx_dim_profiles,
	   sizeof(ralink_tx_dim_profiles));

	priv->dim.rx.core.profile_ix = 0;
	priv->dim.tx.core.profile_ix = 2;

	return 0;
}

static void ralink_fe_dim_hw_setup(struct ralink_fe_priv *priv)
{
	const struct ralink_fe_reg_map *pdma = priv->soc->reg_map;
	struct dim_cq_moder rx, tx;
	u32 rx_pint, rx_ptime;
	u32 tx_pint, tx_ptime;

	rx = net_dim_get_rx_irq_moder(priv->dummy_ndev,
			 &priv->dim.rx.core);
	tx = net_dim_get_tx_irq_moder(priv->dummy_ndev,
			 &priv->dim.tx.core);

	rx_pint = min_t(u32, rx.pkts,
		FIELD_MAX(FE_DLY_INT_RX_PINT));
	rx_ptime = min_t(u32, DIV_ROUND_UP(rx.usec, 20),
		 FIELD_MAX(FE_DLY_INT_RX_PTIME));

	tx_pint = min_t(u32, tx.pkts,
		FIELD_MAX(FE_DLY_INT_TX_PINT));
	tx_ptime = min_t(u32, DIV_ROUND_UP(tx.usec, 20),
		 FIELD_MAX(FE_DLY_INT_TX_PTIME));

	priv->dim.dly_int_cfg =
	FE_DLY_INT_RX_EN |
	FIELD_PREP(FE_DLY_INT_RX_PINT, rx_pint) |
	FIELD_PREP(FE_DLY_INT_RX_PTIME, rx_ptime) |
	FE_DLY_INT_TX_EN |
	FIELD_PREP(FE_DLY_INT_TX_PINT, tx_pint) |
	FIELD_PREP(FE_DLY_INT_TX_PTIME, tx_ptime);

	ralink_fe_w32(priv, pdma->dly_int_cfg,
		  priv->dim.dly_int_cfg);
}

static inline void ralink_fe_txq_error(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_tx_stats *tstats = &priv->tx_ring[q].tstats;

	u64_stats_update_begin(&tstats->syncp);
	tstats->errors++;
	u64_stats_update_end(&tstats->syncp);
}

static inline void ralink_fe_rxq_drop(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_rx_stats *rstats = &priv->rx_ring[q].rstats;

	u64_stats_update_begin(&rstats->syncp);
	rstats->dropped++;
	u64_stats_update_end(&rstats->syncp);
}

static inline void ralink_fe_txq_drop(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_tx_stats *tstats = &priv->tx_ring[q].tstats;

	u64_stats_update_begin(&tstats->syncp);
	tstats->dropped++;
	u64_stats_update_end(&tstats->syncp);
}

static void ralink_fe_hw_set_mac(struct ralink_fe_priv *priv, const u8 *mac)
{
	u32 hi, lo;

	hi = ((u32)mac[0] << 8) | mac[1];
	lo = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
	     ((u32)mac[4] << 8) | mac[5];

	ralink_fe_w32(priv, priv->soc->mac_adr_h, hi);
	ralink_fe_w32(priv, priv->soc->mac_adr_l, lo);
}

static void ralink_fe_rx_release_ring(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_rx_ring *ring = &priv->rx_ring[q];
	int i;

	for (i = 0; i < RALINK_FE_RX_RING_SIZE; i++) {
		struct ralink_fe_rx_buf *b = &ring->buf[i];

		if (!b->page)
			continue;

		page_pool_put_full_page(ring->pp, b->page, true);
		b->page = NULL;
		b->dma = 0;
	}

	ring->cpu_idx = 0;
}

static inline void ralink_fe_tx_unmap_desc(struct ralink_fe_priv *priv,
			   struct ralink_fe_tx_desc *d, u8 *map)
{
	u32 info2 = READ_ONCE(d->info2);
	u8 m = *map;

	/*
	 * Both slots of the steering descriptor borrow existing DMA maps.
	 * The suffix descriptor owns the single mapping of the skb head.
	 */
	if (m & RALINK_FE_TX_MAP_TAG_FIRST)
		goto out;

	if (TX2_DMA_SDL0_GET(info2)) {
		dma_addr_t dma = (dma_addr_t)(u32)d->info1;
		u16 len = TX2_DMA_SDL0_GET(info2);

		if (m & RALINK_FE_TX_MAP_TAG_TAIL)
			dma_unmap_single(priv->dev, dma - 2 * ETH_ALEN,
					 len + 2 * ETH_ALEN, DMA_TO_DEVICE);
		else if (m & RALINK_FE_TX_MAP0_PAGE)
			dma_unmap_page(priv->dev, dma, len, DMA_TO_DEVICE);
		else
			dma_unmap_single(priv->dev, dma, len, DMA_TO_DEVICE);
	}

	if (TX2_DMA_SDL1_GET(info2)) {
		dma_addr_t dma = (dma_addr_t)(u32)d->info3;
		u16 len = TX2_DMA_SDL1_GET(info2);

		if (m & RALINK_FE_TX_MAP1_PAGE)
			dma_unmap_page(priv->dev, dma, len, DMA_TO_DEVICE);
		else
			dma_unmap_single(priv->dev, dma, len, DMA_TO_DEVICE);
	}

out:
	*map = 0;
}

/* A reference covers one packet, not one DMA segment. */
static void ralink_fe_vlan_put(struct ralink_fe_priv *priv, u16 ref)
{
	if (!ref)
		return;

	spin_lock_bh(&priv->vlan_lock);
	if (!WARN_ON_ONCE(!priv->vlan_inflight[ref - 1]))
		priv->vlan_inflight[ref - 1]--;
	spin_unlock_bh(&priv->vlan_lock);
}

static inline unsigned int
ralink_fe_tx_avail(struct ralink_fe_tx_ring *ring)
{
	return (ring->clean_idx - ring->cpu_idx - 1) & ring->mask;
}

static void ralink_fe_tx_ring_init(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];
	int i;

	for (i = 0; i <= ring->mask; i++) {
		struct ralink_fe_tx_desc *d = &ring->desc[i];

		ring->buf[i].skb = NULL;
		ring->buf[i].map = 0;
		ring->buf[i].vid_ref = 0;

		d->info1 = 0;
		d->info3 = 0;
		d->info4 = 0;

		/* CPU owns descriptor initially */
		WRITE_ONCE(d->info2, TX2_DMA_DONE);
	}

	ring->cpu_idx = 0;
	ring->clean_idx = 0;
}

static void ralink_fe_program_rings(struct ralink_fe_priv *priv)
{
	int q;
	const struct ralink_fe_reg_map *pdma = priv->soc->reg_map;

	for (q = 0; q < priv->txqs; q++) {
		struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];

		ralink_fe_tx_ring_init(priv, q);
		ralink_fe_w32(priv, pdma->tx_base_ptr[q], ring->desc_dma);
		ralink_fe_w32(priv, pdma->tx_max_cnt[q], ring->mask + 1);
		ralink_fe_w32(priv, pdma->rst_idx, tx_rst[q]);
		writel(0, priv->tx_ring[q].cpu_idx_reg);
	}

	for (q = 0; q < priv->rxqs; q++) {
		struct ralink_fe_rx_ring *ring = &priv->rx_ring[q];

		ring->cpu_idx = RALINK_FE_RX_RING_SIZE - 1;
		ralink_fe_w32(priv, pdma->rx_base_ptr[q], ring->desc_dma);
		ralink_fe_w32(priv, pdma->rx_max_cnt[q],
				RALINK_FE_RX_RING_SIZE);
		ralink_fe_w32(priv, pdma->rst_idx, rx_rst[q]);
		writel(ring->cpu_idx, priv->rx_ring[q].cpu_idx_reg);
	}
}

static int ralink_fe_rx_ring_refill(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_rx_ring *ring = &priv->rx_ring[q];
	int i;

	for (i = 0; i < RALINK_FE_RX_RING_SIZE; i++) {
		struct ralink_fe_rx_desc *d = &ring->desc[i];
		struct ralink_fe_rx_buf *b = &ring->buf[i];
		struct page *page;
		dma_addr_t dma;

		page = page_pool_dev_alloc_pages(ring->pp);
		if (!page)
			return -ENOMEM;

		dma = page_pool_get_dma_addr(page);

		b->page = page;
		b->dma = dma;

		d->info1 = (u32)(dma + RALINK_FE_RX_HEADROOM_BYTES);
		d->info3 = 0;
		d->info4 = 0;
		WRITE_ONCE(d->info2, RX2_DMA_LS0);
	}
	dma_wmb();

	ring->cpu_idx = RALINK_FE_RX_RING_SIZE - 1;

	return 0;
}

static void ralink_fe_tx_ring_reset(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];
	int i;
	u16 didx;

	for (i = 0; i <= ring->mask; i++) {
		struct ralink_fe_tx_desc *d;

		didx = (ring->clean_idx + i) & ring->mask;
		d = &ring->desc[didx];

		ralink_fe_tx_unmap_desc(priv, d, &ring->buf[didx].map);

		if (ring->buf[didx].skb) {
			ralink_fe_vlan_put(priv, ring->buf[didx].vid_ref);
			ring->buf[didx].vid_ref = 0;
			dev_kfree_skb_any(ring->buf[didx].skb);
			ring->buf[didx].skb = NULL;
		}

		d->info1 = 0;
		d->info3 = 0;
		d->info4 = 0;
		WRITE_ONCE(d->info2, TX2_DMA_DONE);
	}

	ring->cpu_idx = 0;
	ring->clean_idx = 0;

	writel(0, ring->cpu_idx_reg);
}

static void ralink_fe_rings_release(struct ralink_fe_priv *priv)
{
	int q;

	for (q = 0; q < priv->txqs; q++)
		ralink_fe_tx_ring_reset(priv, q);

	for (q = 0; q < priv->rxqs; q++)
		ralink_fe_rx_release_ring(priv, q);
}

static void ralink_fe_tx_unwind_sg(struct ralink_fe_priv *priv,
		   struct ralink_fe_tx_ring *ring,
		   u16 first_desc, int needed_desc,
		   const u32 *info2)
{
	int i;

	for (i = 0; i < needed_desc; i++) {
		u16 didx = (first_desc + i) & ring->mask;
		struct ralink_fe_tx_desc *d = &ring->desc[didx];

		/*
		 * Reconstruct descriptor length fields so tx_unmap_desc()
		 * can unmap any segments successfully mapped before failure.
		 * Ownership stays with the CPU.
		 */
		WRITE_ONCE(d->info2, TX2_DMA_DONE | info2[i]);
		ralink_fe_tx_unmap_desc(priv, d, &ring->buf[didx].map);

		ring->buf[didx].skb = NULL;
		d->info1 = 0;
		d->info3 = 0;
		d->info4 = 0;
		WRITE_ONCE(d->info2, TX2_DMA_DONE);
	}
}

static void
ralink_fe_vlan_id_write_locked(struct ralink_fe_priv *priv, u8 idx, u16 vid)
{
	u32 reg, shift, val;

	reg = priv->soc->vlan_id_base + (idx >> 1) * 4;
	shift = (idx & 1) ? 16 : 0;

	val = ralink_fe_r32(priv, reg);
	val &= ~(VLAN_VID_MASK << shift);
	val |= (vid & VLAN_VID_MASK) << shift;
	ralink_fe_w32(priv, reg, val);
}

/* Caller holds vlan_lock; slot reuse is deliberately not enabled yet. */
static u8
ralink_fe_vlan_cache_alloc(struct ralink_fe_priv *priv, u16 vid)
{
	u8 vidx = priv->vlan_idx[vid];

	if (vidx || priv->vlan_next_idx >= RALINK_FE_VLAN_SLOTS)
		return vidx;

	vidx = priv->vlan_next_idx++;
	ralink_fe_vlan_id_write_locked(priv, vidx, vid);
	priv->vlan_idx[vid] = ++vidx;

	return vidx;
}

static int
ralink_fe_tx_prepare_vlan(struct ralink_fe_priv *priv, struct sk_buff **pskb,
			  u32 *txinfo, u16 *ref)
{
	struct sk_buff *skb = *pskb;
	bool tagged = skb_vlan_tag_present(skb);
	u8 vidx = 0;
	u16 vid;

	*ref = 0;

	if (tagged) {
		vid = skb_vlan_tag_get_id(skb);
	} else {
		struct vlan_ethhdr vh, *hdr;

		/* Inspect the DMA frame, including software-inserted tags. */
		hdr = skb_header_pointer(skb, 0, sizeof(vh), &vh);
		if (!hdr || !eth_type_vlan(hdr->h_vlan_proto))
			return 0;

		vid = ntohs(hdr->h_vlan_TCI) & VLAN_VID_MASK;
	}

	/* Acquire the reference and resolve the insertion slot atomically. */
	spin_lock_bh(&priv->vlan_lock);
	priv->vlan_inflight[vid]++;
	*ref = vid + 1;

	if (tagged && skb->vlan_proto == htons(ETH_P_8021Q) &&
		!(skb_vlan_tag_get(skb) & VLAN_CFI_MASK) &&
		priv->soc->tx4_port != RALINK_TX4_NONE)
		vidx = ralink_fe_vlan_cache_alloc(priv, vid);

	spin_unlock_bh(&priv->vlan_lock);

	if (!tagged)
		return 0;

	if (vidx) {
		*txinfo |= TX4_DMA_INSV |
			FIELD_PREP(TX4_DMA_VPRI, skb_vlan_tag_get_prio(skb)) |
			FIELD_PREP(TX4_DMA_VIDX, vidx - 1);
		return 0;
	}

	*pskb = __vlan_hwaccel_push_inside(skb);
	return *pskb ? 0 : -ENOMEM;
}

static inline const struct ralink_tx_queue *
ralink_port_tx_queue(struct ralink_port *port, unsigned int qid)
{
	return &port->tx_profiles[READ_ONCE(port->tx_profile)][qid];
}

static inline unsigned int
ralink_port_tx_ring(struct ralink_port *port, unsigned int qid)
{
	return ralink_port_tx_queue(port, qid)->ring;
}

/* Called with ring->lock held. Stop every logical queue feeding it. */
static void ralink_fe_tx_stop_queues(struct ralink_fe_priv *priv, int q)
{
	int i, qid;

	for (i = 0; i < ARRAY_SIZE(priv->ports); i++) {
		struct ralink_port *port = READ_ONCE(priv->ports[i]);

		if (!port || !READ_ONCE(port->active))
			continue;

		for (qid = 0; qid < port->ndev->real_num_tx_queues; qid++)
			if (ralink_port_tx_ring(port, qid) == q)
				netif_tx_stop_queue(netdev_get_tx_queue(port->ndev,
									qid));
	}
}

#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
/*
 * Change the immutable TX profile while neither xmit nor ring completion
 * can leave a logical queue stopped for its previous ring. BQL ownership
 * remains recorded in each submitted descriptor.
 */
void ralink_fe_port_set_tx_profile(struct ralink_port *port, u8 profile)
{
	struct ralink_fe_priv *priv = port->fe;
	struct net_device *ndev = port->ndev;
	int q, qid;

	if (READ_ONCE(port->tx_profile) == profile)
		return;

	if (!READ_ONCE(port->active)) {
		WRITE_ONCE(port->tx_profile, profile);
		return;
	}

	netif_tx_lock_bh(ndev);
	for (q = 0; q < priv->txqs; q++)
		spin_lock_nested(&priv->tx_ring[q].lock, q);

	WRITE_ONCE(port->tx_profile, profile);

	for (qid = 0; qid < ndev->real_num_tx_queues; qid++) {
		struct netdev_queue *txq = netdev_get_tx_queue(ndev, qid);
		struct ralink_fe_tx_ring *ring;

		q = ralink_port_tx_ring(port, qid);
		ring = &priv->tx_ring[q];

		if (ralink_fe_tx_avail(ring) >= RALINK_FE_TX_WAKE_THRESH)
			netif_tx_wake_queue(txq);
		else
			netif_tx_stop_queue(txq);
	}

	for (q = priv->txqs - 1; q >= 0; q--)
		spin_unlock(&priv->tx_ring[q].lock);
	netif_tx_unlock_bh(ndev);
}
#endif

static netdev_tx_t
ralink_fe_tx_xmit_linear(struct ralink_port *port,
		 struct ralink_fe_tx_ring *ring,
		 struct netdev_queue *txq,
		 struct sk_buff *skb, int q, u32 txinfo, u16 ref, u8 owner)
{
	struct ralink_fe_priv *priv = port->fe;
	u16 first_desc = ring->cpu_idx;
	u16 new_cpu;
	struct ralink_fe_tx_desc *d = &ring->desc[first_desc];
	dma_addr_t dma;
	unsigned int len;
	u32 desc_info2;

	len = skb_headlen(skb);

	if (unlikely(!len || len > FIELD_MAX(TX2_DMA_SDL0_MASK)))
		goto err_drop;

	dma = dma_map_single(priv->dev, skb->data, len, DMA_TO_DEVICE);
	if (unlikely(dma_mapping_error(priv->dev, dma)))
		goto err_drop;

	ring->buf[first_desc].map = 0;
	ring->buf[first_desc].skb = skb;
	ring->buf[first_desc].vid_ref = ref;
	ring->buf[first_desc].tx_owner = owner;

	desc_info2 = TX2_DMA_SDL0(len) | TX2_DMA_LS0;

	d->info1 = (u32)dma;
	d->info3 = 0;
	d->info4 = txinfo;

	dma_wmb();
	WRITE_ONCE(d->info2, desc_info2);

	new_cpu = (first_desc + 1) & ring->mask;
	ring->cpu_idx = new_cpu;

	return __netdev_tx_sent_queue(txq, skb->len,
				     netdev_xmit_more());

err_drop:
	ralink_fe_txq_drop(priv, q);
	ralink_fe_txq_error(priv, q);
	ralink_fe_vlan_put(priv, ref);
	dev_kfree_skb_any(skb);

	return NETDEV_TX_OK;
}

/*
 * SDMA has no CDM VLAN insertion. Use the same fixed VIDX/PCP
 * selectors as the hardware path, with immutable tags in coherent memory.
 */
#define RALINK_FE_TAG_PRIOS 4

struct ralink_fe_dma_tag {
	__be16 tpid;
	__be16 tci;
};

static int ralink_fe_tx_tags_init(struct ralink_fe_priv *priv)
{
	struct ralink_fe_dma_tag (*tag)[RALINK_FE_TAG_PRIOS];
	int vidx, q;

	tag = dmam_alloc_coherent(priv->dev,
				  RALINK_FE_VLAN_SLOTS * sizeof(*tag),
				  &priv->tx_tag_dma, GFP_KERNEL);
	if (!tag)
		return -ENOMEM;

	for (vidx = 0; vidx < RALINK_FE_VLAN_SLOTS; vidx++)
		for (q = 0; q < RALINK_FE_TAG_PRIOS; q++) {
			tag[vidx][q].tpid = htons(ETH_P_8021Q);
			tag[vidx][q].tci = htons(RALINK_ESW_PORT_VID(vidx) |
						  (q << (VLAN_PRIO_SHIFT + 1)));
		}

	return 0;
}

static dma_addr_t ralink_fe_tx_tag_dma(struct ralink_fe_priv *priv,
				      u32 info4)
{
	unsigned int vidx = FIELD_GET(TX4_DMA_VIDX, info4);
	unsigned int q = FIELD_GET(TX4_DMA_VPRI, info4) >> 1;

	return priv->tx_tag_dma +
	       (vidx * RALINK_FE_TAG_PRIOS + q) * sizeof(struct ralink_fe_dma_tag);
}

static netdev_tx_t
ralink_fe_tx_xmit_sg(struct ralink_port *port,
		 struct ralink_fe_tx_ring *ring,
		 struct netdev_queue *txq,
		 struct sk_buff *skb, int q, u32 txinfo, u32 base_info,
		 u16 ref, u8 owner, bool insert_tag)
{
	struct ralink_fe_priv *priv = port->fe;
	struct skb_shared_info *shinfo = skb_shinfo(skb);
	u16 first_desc = ring->cpu_idx;
	u16 new_cpu;
	u16 last_didx;
	u32 info2[DIV_ROUND_UP(MAX_SKB_FRAGS + 3, 2)];
	int nr_frags = shinfo->nr_frags;
	int head_segs = insert_tag ? 3 : 1;
	int segs = head_segs + nr_frags;
	int needed_desc = (segs + 1) >> 1;
	u32 cont_info = txinfo;
	int i, fidx;

	/* TSO, checksum and VLAN insertion describe the first descriptor. */
	if (txinfo & TX4_DMA_TSO)
		cont_info = base_info;

	/*
	 * PDMA supports scatter-gather TX. Each descriptor carries up to
	 * two DMA segments, so a packet may span multiple descriptors.
	 */
	for (i = 0; i < needed_desc; i++) {
		u16 didx = (first_desc + i) & ring->mask;

		ring->buf[didx].map = 0;
		ring->buf[didx].skb = NULL;
		ring->buf[didx].vid_ref = 0;
		ring->desc[didx].info1 = 0;
		ring->desc[didx].info3 = 0;
		info2[i] = 0;
	}

	/* Map the whole skb head once, even when it is split around a tag. */
	{
		struct ralink_fe_tx_desc *d = &ring->desc[first_desc];
		dma_addr_t dma;
		unsigned int len = skb_headlen(skb);

		if (unlikely(!len || len > FIELD_MAX(TX2_DMA_SDL0_MASK) ||
			     (insert_tag && len < ETH_HLEN)))
			goto err_drop;

		dma = dma_map_single(priv->dev, skb->data, len, DMA_TO_DEVICE);
		if (unlikely(dma_mapping_error(priv->dev, dma)))
			goto err_drop;

		d->info1 = (u32)dma;
		d->info4 = txinfo;
		last_didx = first_desc;

		if (insert_tag) {
			u16 didx = (first_desc + 1) & ring->mask;
			struct ralink_fe_tx_desc *tail = &ring->desc[didx];

			d->info3 = (u32)ralink_fe_tx_tag_dma(priv, base_info);
			info2[0] = TX2_DMA_SDL0(2 * ETH_ALEN) |
				   TX2_DMA_SDL1(VLAN_HLEN);
			ring->buf[first_desc].map = RALINK_FE_TX_MAP_TAG_FIRST;

			tail->info1 = (u32)(dma + 2 * ETH_ALEN);
			tail->info4 = cont_info;
			info2[1] = TX2_DMA_SDL0(len - 2 * ETH_ALEN);
			ring->buf[didx].map = RALINK_FE_TX_MAP_TAG_TAIL;
			last_didx = didx;
			if (!nr_frags)
				info2[1] |= TX2_DMA_LS0;
		} else {
			info2[0] = TX2_DMA_SDL0(len);
		}
	}

	for (fidx = 0; fidx < nr_frags; fidx++) {
		skb_frag_t *f = &shinfo->frags[fidx];
		int seg = fidx + head_segs;
		int didx_off = seg >> 1;
		bool last = (fidx == nr_frags - 1);
		u16 didx = (first_desc + didx_off) & ring->mask;
		struct ralink_fe_tx_desc *d = &ring->desc[didx];
		dma_addr_t dma;
		unsigned int len = skb_frag_size(f);

		if (unlikely(!len || len > FIELD_MAX(TX2_DMA_SDL0_MASK)))
			goto err_unwind_sg;

		dma = skb_frag_dma_map(priv->dev, f, 0, len, DMA_TO_DEVICE);
		if (unlikely(dma_mapping_error(priv->dev, dma)))
			goto err_unwind_sg;

		if (seg & 1) {
			ring->buf[didx].map |= RALINK_FE_TX_MAP1_PAGE;
			d->info3 = (u32)dma;
			info2[didx_off] |= TX2_DMA_SDL1(len);
			if (last)
				info2[didx_off] |= TX2_DMA_LS1;
		} else {
			ring->buf[didx].map |= RALINK_FE_TX_MAP0_PAGE;
			d->info1 = (u32)dma;
			info2[didx_off] |= TX2_DMA_SDL0(len);
			if (last)
				info2[didx_off] |= TX2_DMA_LS0;
		}
		d->info4 = didx_off ? cont_info : txinfo;

		if (last)
			last_didx = didx;
	}

	/* Completion frees skb from the last descriptor only. */
	ring->buf[last_didx].skb = skb;
	ring->buf[last_didx].vid_ref = ref;
	ring->buf[last_didx].tx_owner = owner;
	dma_wmb();

	/* Publish in reverse order */
	for (i = needed_desc - 1; i > 0; i--) {
		u16 didx = (first_desc + i) & ring->mask;

		WRITE_ONCE(ring->desc[didx].info2, info2[i]);
	}
	dma_wmb();

	WRITE_ONCE(ring->desc[first_desc].info2, info2[0]);

	new_cpu = (first_desc + needed_desc) & ring->mask;
	ring->cpu_idx = new_cpu;

	return __netdev_tx_sent_queue(txq, skb->len,
				     netdev_xmit_more());

err_unwind_sg:
	ralink_fe_tx_unwind_sg(priv, ring, first_desc, needed_desc, info2);
	ralink_fe_txq_drop(priv, q);
	ralink_fe_txq_error(priv, q);
	ralink_fe_vlan_put(priv, ref);
	dev_kfree_skb_any(skb);

	return NETDEV_TX_OK;

err_drop:
	ralink_fe_txq_drop(priv, q);
	ralink_fe_txq_error(priv, q);
	ralink_fe_vlan_put(priv, ref);
	dev_kfree_skb_any(skb);

	return NETDEV_TX_OK;
}

static netdev_tx_t ralink_fe_start_xmit(struct sk_buff *skb,
					   struct net_device *ndev)
{
	struct ralink_port *port = netdev_priv(ndev);
	struct ralink_fe_priv *priv = port->fe;
	unsigned int qid = skb_get_queue_mapping(skb);
	const struct ralink_tx_queue *queue = ralink_port_tx_queue(port, qid);
	u32 base_info = queue->info4;
	unsigned int q = queue->ring;
	struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];
	struct netdev_queue *txq = netdev_get_tx_queue(ndev, qid);
	unsigned int needed;
	u32 txinfo = base_info;
	u16 ref = 0;
	u8 owner = port->id * RALINK_MAX_TX_QUEUES + qid;
	netdev_tx_t ret = NETDEV_TX_OK;
	bool kick = true;
	bool insert_tag = false;

	spin_lock(&ring->lock);

	/* BUSY is allowed only before changing or consuming the skb. */
	if (unlikely(ralink_fe_tx_avail(ring) < RALINK_FE_TX_STOP_RESERVE)) {
		ring->tstats.ring_full++;
		ralink_fe_tx_stop_queues(priv, q);
		ret = NETDEV_TX_BUSY;
		goto out;
	}

	if (IS_ENABLED(CONFIG_RALINK_FE_ESW) && priv->esw &&
	    !priv->esw->passthrough) {
		if (ralink_esw_tx_prepare(port, &skb, &base_info))
			goto drop;
		txinfo = base_info;
	} else if (ralink_fe_tx_prepare_vlan(priv, &skb, &txinfo, &ref)) {
		goto drop;
	}

	if (priv->soc->tx4_port == RALINK_TX4_NONE) {
		insert_tag = priv->esw && !priv->esw->passthrough &&
			     (base_info & TX4_DMA_INSV);
		txinfo = 0;
	} else if (skb->ip_summed == CHECKSUM_PARTIAL) {
		txinfo |= TX4_DMA_ICO | TX4_DMA_UCO | TX4_DMA_TCO;
	}

	if (skb_put_padto(skb, ETH_ZLEN)) {
		skb = NULL;
		goto drop;
	}

	if (unlikely(skb_has_frag_list(skb) || !skb_headlen(skb))) {
		if (skb_linearize(skb))
			goto drop;
	}

	if (unlikely(skb_is_gso(skb))) {
		unsigned int hlen = skb_transport_offset(skb) + sizeof(struct tcphdr);

		/* The MT7620 CDMA takes the TCP MSS from the checksum field. */
		if (unlikely(!priv->soc->has_tso ||
			     skb->ip_summed != CHECKSUM_PARTIAL ||
			     skb_ensure_writable(skb, hlen)))
			goto drop;

		tcp_hdr(skb)->check = htons(skb_shinfo(skb)->gso_size);
		txinfo |= TX4_DMA_TSO;
	}

	if (insert_tag && unlikely(!pskb_may_pull(skb, ETH_HLEN)))
		goto drop;

	needed = DIV_ROUND_UP(1 + skb_shinfo(skb)->nr_frags +
			      (insert_tag ? 2 : 0), 2);
	if (unlikely(needed > ralink_fe_tx_avail(ring)))
		goto drop;

	if (likely(!insert_tag && !skb_is_nonlinear(skb)))
		kick = ralink_fe_tx_xmit_linear(port, ring, txq, skb, q,
					       txinfo, ref, owner);
	else
		kick = ralink_fe_tx_xmit_sg(port, ring, txq, skb, q,
					   txinfo, base_info, ref, owner, insert_tag);

	if (ralink_fe_tx_avail(ring) < RALINK_FE_TX_STOP_RESERVE) {
		ralink_fe_tx_stop_queues(priv, q);
		kick = true;
	}
	goto out;
drop:
	ralink_fe_vlan_put(priv, ref);
	ralink_fe_txq_drop(priv, q);
	ralink_fe_txq_error(priv, q);
	if (skb)
		dev_kfree_skb_any(skb);

out:
	if (kick)
		writel(ring->cpu_idx, ring->cpu_idx_reg);

	spin_unlock(&ring->lock);
	return ret;
}

static void ralink_fe_setup_netdev(struct net_device *ndev,
		   struct ralink_fe_priv *priv)
{
	struct device *dev = priv->dev;
	int err;

	err = of_get_ethdev_address(dev->of_node, ndev);
	if (err)
		eth_hw_addr_random(ndev);

	ralink_fe_hw_set_mac(priv, ndev->dev_addr);

	ndev->hw_features = NETIF_F_RXCSUM | NETIF_F_SG;

	if (priv->soc->cdm_regs)
		ndev->hw_features |= NETIF_F_IP_CSUM;

	if (priv->soc->tx4_port != RALINK_TX4_NONE)
		ndev->hw_features |= NETIF_F_HW_VLAN_CTAG_TX;

	/* TSO and IPv6 checksum offload are supported from MT7620 ECO 5. */
	if (priv->soc->has_tso && mt7620_get_eco() >= 5)
		ndev->hw_features |= NETIF_F_TSO | NETIF_F_TSO6 |
				     NETIF_F_IPV6_CSUM;

	ndev->features = ndev->hw_features;
	ndev->vlan_features = ndev->hw_features;
	if (priv->ppe || priv->acl_v1) {
		ndev->hw_features |= NETIF_F_HW_TC;
		ndev->features |= NETIF_F_HW_TC;
	}

	ndev->max_mtu = RALINK_FE_MAX_DMA_LEN - VLAN_ETH_HLEN;
	ndev->netdev_ops = &ralink_fe_netdev_ops;
	ndev->ethtool_ops = &ralink_fe_ethtool_ops;

	priv->msg_enable = NETIF_MSG_DRV |
		   NETIF_MSG_PROBE |
		   NETIF_MSG_IFUP;
}

struct net_device *
ralink_fe_alloc_port(struct ralink_fe_priv *priv,
		 struct device_node *np, u32 id, unsigned int num_txqs)
{
	struct net_device *ndev;
	struct ralink_port *port;

	if (id >= ARRAY_SIZE(priv->ports) || priv->ports[id])
		return ERR_PTR(-EINVAL);

	if (!num_txqs || num_txqs > RALINK_MAX_TX_QUEUES)
		return ERR_PTR(-EINVAL);

	ndev = devm_alloc_etherdev_mqs(priv->dev,
			  sizeof(*port), num_txqs, 1);

	if (!ndev)
		return ERR_PTR(-ENOMEM);

	SET_NETDEV_DEV(ndev, priv->dev);
	ndev->dev.of_node = np;
	port = netdev_priv(ndev);

	port->fe = priv;
	port->ndev = ndev;
	port->id = id;
	port->np = np;

	ralink_fe_setup_netdev(ndev, priv);

	return ndev;
}

static int ralink_port_phylink_init(struct ralink_port *port)
{
	struct phylink_config *config = &port->phylink_config;
	int ret;

	config->dev = &port->ndev->dev;
	config->type = PHYLINK_NETDEV;

	port->phylink = phylink_create(config,
			  of_fwnode_handle(port->np),
			  port->interface,
			  port->mac_ops);
	if (IS_ERR(port->phylink)) {
		ret = PTR_ERR(port->phylink);
		port->phylink = NULL;
		return ret;
	}

	ret = phylink_of_phy_connect(port->phylink, port->np, 0);
	if (ret) {
		phylink_destroy(port->phylink);
		port->phylink = NULL;
		return ret;
	}

	return 0;
}

static void ralink_port_phylink_cleanup(struct ralink_port *port)
{
	if (!port->phylink)
		return;

	phylink_disconnect_phy(port->phylink);
	phylink_destroy(port->phylink);
	port->phylink = NULL;
}

static int ralink_port_init(struct net_device *ndev)
{
	struct ralink_port *port = netdev_priv(ndev);
	struct ralink_fe_priv *priv = port->fe;
	int ret;

	netif_carrier_off(ndev);

	ret = ralink_port_phylink_init(port);
	if (ret)
		return ret;

	priv->ports[port->id] = port;
	WRITE_ONCE(priv->rx_ports[port->sp], port);

	ralink_fe_port_set_queues(port, false);

	return 0;
}

static void ralink_port_uninit(struct net_device *ndev)
{
	struct ralink_port *port = netdev_priv(ndev);
	struct ralink_fe_priv *priv = port->fe;

	WRITE_ONCE(priv->rx_ports[port->sp], NULL);
	priv->ports[port->id] = NULL;

	ralink_port_phylink_cleanup(port);
}

static int ralink_fe_start(struct ralink_fe_priv *priv)
{
	int q, err;

	for (q = 0; q < priv->rxqs; q++) {
		err = ralink_fe_rx_ring_refill(priv, q);
		if (err)
			goto err_release_rings;
	}

	if (IS_ENABLED(CONFIG_RALINK_FE_ESW) && priv->esw &&
	    !priv->esw->passthrough) {
		/* SDMA uses immutable in-memory tags instead of CDM slots. */
		if (priv->soc->tx4_port != RALINK_TX4_NONE) {
			spin_lock_bh(&priv->vlan_lock);
			for (q = 0; q < 2 * RALINK_ESW_CPU_PORT; q++)
				ralink_fe_vlan_id_write_locked(priv, q,
							       RALINK_ESW_PORT_VID(q));
			spin_unlock_bh(&priv->vlan_lock);
		}
	} else {
		memset(priv->vlan_idx, 0, VLAN_N_VID);
		priv->vlan_next_idx = 0;
	}

	ralink_fe_program_rings(priv);

	priv->irq_mask = 0;

	net_dim_setting(priv->dummy_ndev, &priv->dim.rx.core, false);
	net_dim_setting(priv->dummy_ndev, &priv->dim.tx.core, true);

	ralink_fe_dim_hw_setup(priv);

	napi_enable(&priv->tx_napi_all);
	napi_enable(&priv->rx_napi_all);

	writel(0xffffffff, priv->int_status);

	if (IS_ENABLED(CONFIG_RALINK_FE_PPE) && priv->ppe) {
		err = ralink_ppe_start(priv->ppe);
		if (err)
			goto err_napi;

		if (priv->gsw)
			ralink_gsw_ppe_enable(priv->gsw, true);
	}

	if (!priv->ppe)
		ralink_acl_v1_start(priv);

	ralink_fe_dma_enable(priv);
	ralink_fe_irq_enable(priv, priv->irq_mask_all);

	return 0;

err_napi:
	if (IS_ENABLED(CONFIG_RALINK_FE_PPE))
		ralink_ppe_stop(priv->ppe);
	napi_disable(&priv->rx_napi_all);
	napi_disable(&priv->tx_napi_all);
err_release_rings:
	ralink_fe_rings_release(priv);

	return err;
}

static void ralink_fe_bql_reset(struct ralink_fe_priv *priv)
{
	int i, q;

	for (i = 0; i < ARRAY_SIZE(priv->ports); i++) {
		struct ralink_port *port = priv->ports[i];

		if (!port)
			continue;

		for (q = 0; q < port->ndev->real_num_tx_queues; q++)
			netdev_tx_reset_queue(
				netdev_get_tx_queue(port->ndev, q));
	}
}

static void ralink_fe_stop(struct ralink_fe_priv *priv)
{
	if (IS_ENABLED(CONFIG_RALINK_FE_PPE) && priv->ppe && priv->gsw)
		ralink_gsw_ppe_enable(priv->gsw, false);

	ralink_fe_irq_disable(priv, priv->irq_mask_all);

	synchronize_irq(priv->irq);

	napi_disable(&priv->tx_napi_all);
	napi_disable(&priv->rx_napi_all);

	cancel_work_sync(&priv->dim.rx.core.work);
	cancel_work_sync(&priv->dim.tx.core.work);

	if (IS_ENABLED(CONFIG_RALINK_FE_PPE) && priv->ppe)
		ralink_ppe_stop(priv->ppe);
	if (!priv->ppe)
		ralink_acl_v1_stop(priv);

	if (ralink_fe_dma_disable(priv)) {
		dev_err(priv->dev, "DMA did not stop cleanly\n");
		return;
	}

	ralink_fe_rings_release(priv);
	ralink_fe_bql_reset(priv);
}

static void ralink_port_start_queues(struct ralink_port *port)
{
	struct ralink_fe_priv *priv = port->fe;
	struct net_device *ndev = port->ndev;
	int qid;

	for (qid = 0; qid < ndev->real_num_tx_queues; qid++) {
		unsigned int q = ralink_port_tx_ring(port, qid);
		struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];
		struct netdev_queue *txq;
		u16 avail;

		txq = netdev_get_tx_queue(ndev, qid);

		spin_lock_bh(&ring->lock);

		avail = ralink_fe_tx_avail(ring);

		if (avail >= RALINK_FE_TX_WAKE_THRESH)
			netif_tx_start_queue(txq);
		else
			netif_tx_stop_queue(txq);

		spin_unlock_bh(&ring->lock);
	}
}

static int ralink_port_open(struct net_device *ndev)
{
	struct ralink_port *port = netdev_priv(ndev);
	struct ralink_fe_priv *priv = port->fe;
	int err;
	u16 tpid = ETH_P_8021Q;

	if (!priv->users) {
		err = ralink_fe_start(priv);
		if (err)
			return err;
	}

	priv->users++;

	if (port->phylink)
		phylink_start(port->phylink);
	else
		netif_carrier_on(ndev);

	WRITE_ONCE(port->active, true);

#if IS_ENABLED(CONFIG_NET_DSA)
	if (priv->ppe && netdev_uses_dsa(ndev)) {
		switch (ndev->dsa_ptr->tag_ops->proto) {
		case DSA_TAG_PROTO_RTL4_9:
		case DSA_TAG_PROTO_RTL4_A:
			tpid = ETH_P_REALTEK;
			break;
		default:
			break;
		}
	}
#endif
	ralink_fe_m32(priv, FE_GLO_CFG,
		FE_EXT_VLAN,
		FIELD_PREP(FE_EXT_VLAN, tpid));

	ralink_port_start_queues(port);

	return 0;
}

static int ralink_port_stop(struct net_device *ndev)
{
	struct ralink_port *port = netdev_priv(ndev);
	struct ralink_fe_priv *priv = port->fe;

	WRITE_ONCE(port->active, false);
	netif_tx_disable(ndev);

	if (port->phylink)
		phylink_stop(port->phylink);
	else
		netif_carrier_off(ndev);

	if (!--priv->users)
		ralink_fe_stop(priv);

	return 0;
}

static int ralink_fe_set_mac_addr(struct net_device *ndev, void *p)
{
	struct ralink_fe_priv *priv = ralink_fe_netdev_priv(ndev);
	int ret;

	ret = eth_mac_addr(ndev, p);
	if (ret)
		return ret;

	ralink_fe_hw_set_mac(priv, ndev->dev_addr);

	return 0;
}

static void ralink_fe_get_stats64(struct net_device *ndev,
		  struct rtnl_link_stats64 *stats)
{
	struct ralink_fe_priv *priv = ralink_fe_netdev_priv(ndev);
	unsigned int start;
	int q;

	for (q = 0; q < priv->rxqs; q++) {
		struct ralink_fe_rx_stats *rstats =
			&priv->rx_ring[q].rstats;
		u64 packets, bytes, dropped;

		do {
			start = u64_stats_fetch_begin(&rstats->syncp);
			packets = rstats->packets;
			bytes   = rstats->bytes;
			dropped = rstats->dropped;
		} while (u64_stats_fetch_retry(&rstats->syncp, start));

		stats->rx_packets += packets;
		stats->rx_bytes   += bytes;
		stats->rx_dropped += dropped;
	}

	for (q = 0; q < priv->txqs; q++) {
		struct ralink_fe_tx_stats *tstats =
			&priv->tx_ring[q].tstats;
		u64 packets, bytes, dropped, errors;

		do {
			start = u64_stats_fetch_begin(&tstats->syncp);
			packets = tstats->packets;
			bytes   = tstats->bytes;
			dropped = tstats->dropped;
			errors  = tstats->errors;
		} while (u64_stats_fetch_retry(&tstats->syncp, start));

		stats->tx_packets += packets;
		stats->tx_bytes   += bytes;
		stats->tx_dropped += dropped;
		stats->tx_errors  += errors;
	}
}


#if IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV) || IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
static int ralink_fe_get_port_parent_id(struct net_device *ndev,
					struct netdev_phys_item_id *ppid)
{
	struct ralink_port *port = netdev_priv(ndev);
	struct ralink_fe_priv *priv = port->fe;
	const char *name = dev_name(priv->dev);
	size_t len = strlen(name);

	if (!(IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV) && priv->gsw &&
	      (priv->gsw->user_port_mask & BIT(port->id))) &&
	    !(IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV) && priv->esw &&
	      !priv->esw->passthrough &&
	      (priv->esw->user_port_mask & BIT(port->id))))
		return -EOPNOTSUPP;

	if (len > sizeof(ppid->id))
		return -EOVERFLOW;

	memcpy(ppid->id, name, len);
	ppid->id_len = len;

	return 0;
}
#endif

static netdev_features_t
ralink_fe_features_check(struct sk_buff *skb, struct net_device *ndev,
			 netdev_features_t features)
{
	const unsigned int max_len = FIELD_MAX(TX2_DMA_SDL0_MASK);
	unsigned int i;

	features = vlan_features_check(skb, features);
	if (!skb_is_gso(skb) || !(features & (NETIF_F_TSO | NETIF_F_TSO6)))
		return features;

	/*
	 * The SG mapper uses one DMA segment per head/frag. Fall back to
	 * software segmentation for GSO packets that would need splitting
	 * an individual segment or are not plain TCP GSO.
	 * Allow room for a possible software-inserted VLAN header.
	 */
	if (skb->encapsulation || skb_has_frag_list(skb) ||
	    skb_headlen(skb) > max_len - VLAN_HLEN ||
	    skb_headlen(skb) < skb_transport_offset(skb) + sizeof(struct tcphdr) ||
	    !(skb_shinfo(skb)->gso_type & (SKB_GSO_TCPV4 | SKB_GSO_TCPV6)))
		return features & ~NETIF_F_GSO_MASK;

	for (i = 0; i < skb_shinfo(skb)->nr_frags; i++)
		if (skb_frag_size(&skb_shinfo(skb)->frags[i]) > max_len)
			return features & ~NETIF_F_GSO_MASK;

	return features;
}

#if IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV) || IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
static int ralink_fe_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb,
			      struct net_device *dev, struct net_device *filter_dev,
			      int *idx)
{
	struct ralink_port *port = netdev_priv(dev);

#if IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	if (port->fe->esw)
		return ralink_esw_fdb_dump(skb, cb, dev, filter_dev, idx);
#endif
#if IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV)
	if (port->fe->gsw)
		return ralink_gsw_fdb_dump(skb, cb, dev, filter_dev, idx);
#endif
	return ndo_dflt_fdb_dump(skb, cb, dev, filter_dev, idx);
}
#endif

static const struct net_device_ops ralink_fe_netdev_ops = {
	.ndo_init		= ralink_port_init,
	.ndo_uninit		= ralink_port_uninit,
	.ndo_open		= ralink_port_open,
	.ndo_stop		= ralink_port_stop,
	.ndo_start_xmit		= ralink_fe_start_xmit,
	.ndo_features_check	= ralink_fe_features_check,
	.ndo_set_mac_address	= ralink_fe_set_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_get_stats64	= ralink_fe_get_stats64,
	.ndo_setup_tc		= ralink_fe_setup_tc,
#if IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV) || IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	.ndo_get_port_parent_id	= ralink_fe_get_port_parent_id,
#endif
#if IS_ENABLED(CONFIG_RALINK_GSW_SWITCHDEV) || IS_ENABLED(CONFIG_RALINK_ESW_SWITCHDEV)
	.ndo_fdb_dump		= ralink_fe_fdb_dump,
#endif
};

static inline int
ralink_fe_rx_consume_one(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_rx_ring *ring = &priv->rx_ring[q];
	const struct ralink_fe_soc_data *soc = priv->soc;
	u16 cpu = (ring->cpu_idx + 1) & RALINK_FE_RX_RING_MASK;
	struct ralink_fe_rx_desc *d = &ring->desc[cpu];
	struct ralink_fe_rx_buf *b = &ring->buf[cpu];
	struct ralink_port *port = NULL;
	struct sk_buff *skb;
	struct page *page;
	dma_addr_t dma;
	u32 rxinfo2, rxinfo4, len;
	u8 sp, reason;
	u16 foe = U16_MAX;
	bool esw_steering = IS_ENABLED(CONFIG_RALINK_FE_ESW) && priv->esw &&
			    !priv->esw->passthrough;
	bool keepalive;
	int ret = 0;

	rxinfo2 = READ_ONCE(d->info2);
	if (!(rxinfo2 & RX2_DMA_DONE))
		return -1;

	dma_rmb();
	rxinfo4 = READ_ONCE(d->info4);
	len = RX2_DMA_SDL0_GET(rxinfo2);

	if (unlikely(len < (esw_steering ? VLAN_ETH_HLEN : ETH_HLEN) ||
		     len > RALINK_FE_MAX_DMA_LEN)) {
		ralink_fe_rxq_drop(priv, q);
		page = b->page;
		dma = b->dma;
		goto rx_rearm;
	}

	if (IS_ENABLED(CONFIG_RALINK_FE_PPE) && priv->ppe) {
		if (priv->rx4_v2) {
			reason = RX4_V2_REASON_GET(rxinfo4);
			foe = RX4_V2_FOE_GET(rxinfo4);
			if (foe == RX4_V2_PPE_ENTRY_INVALID)
				foe = U16_MAX;
		} else {
			reason = RX4_V1_AI_GET(rxinfo4);
			foe = RX4_V1_FOE_GET(rxinfo4);
		}

		keepalive = reason == priv->ppe_reason_keepalive;
		if (foe != U16_MAX &&
		    (keepalive || reason == priv->ppe_reason_unbind_rate))
			ralink_ppe_offload_check(priv->ppe, foe, reason, NULL);

		/* Keepalives are synthetic; rate-reach packets continue RX. */
		if (keepalive) {
			page = b->page;
			dma = b->dma;
			goto rx_rearm;
		}
	}

	/* ESW may need the outer special tag to identify the source port. */
	if (esw_steering)
		goto rx_build_skb;

	/* Resolve the receiving port. */
	if (IS_ENABLED(CONFIG_RALINK_FE_ESW) && priv->esw) {
		/* The only enabled user port in passthrough is P5. */
		port = READ_ONCE(priv->ports[5]);
	} else if (priv->rx4_sp_direct) {
		sp = priv->rx4_v2 ? RX4_V2_SP_GET(rxinfo4) :
			   RX4_V1_SP_GET(rxinfo4);

		port = sp < ARRAY_SIZE(priv->rx_ports) ?
			   READ_ONCE(priv->rx_ports[sp]) : NULL;
	} else {
		port = READ_ONCE(priv->ports[0]);
	}

	if (unlikely(!port || !READ_ONCE(port->active))) {
		ralink_fe_rxq_drop(priv, q);

		page = b->page;
		dma = b->dma;
		goto rx_rearm;
	}

rx_build_skb:
	page = page_pool_dev_alloc_pages(ring->pp);
	if (unlikely(!page)) {
		ring->rstats.refill_fail++;
		ralink_fe_rxq_drop(priv, q);

		page = b->page;
		dma = b->dma;
		goto rx_rearm;
	}

	dma = page_pool_get_dma_addr(page);

	dma_sync_single_for_cpu(priv->dev,
		b->dma + RALINK_FE_RX_HEADROOM_BYTES,
		len, DMA_FROM_DEVICE);

	skb = napi_build_skb(page_address(b->page), PAGE_SIZE);
	if (unlikely(!skb)) {
		ralink_fe_rxq_drop(priv, q);
		page_pool_put_full_page(ring->pp, b->page, true);
		goto rx_rearm;
	}

	skb_mark_for_recycle(skb);
	skb_reserve(skb, RALINK_FE_RX_HEADROOM_BYTES);
	skb_put(skb, len);

	if (esw_steering) {
		port = ralink_esw_rx_port(priv, skb);
		if (unlikely(!port)) {
			ralink_fe_rxq_drop(priv, q);
			dev_kfree_skb_any(skb);
			goto rx_rearm;
		}
	}

	if ((rxinfo4 & soc->rx_csum_valid) == soc->rx_csum_valid &&
		!(rxinfo4 & soc->rx_csum_clear))
		skb->ip_summed = CHECKSUM_UNNECESSARY;
	else
		skb_checksum_none_assert(skb);

	if (IS_ENABLED(CONFIG_RALINK_FE_PPE) && priv->ppe &&
	    reason == priv->ppe_reason_force_cpu) {
		rcu_read_lock();

		if (ralink_ppe_offload_check(priv->ppe, foe, reason, skb) &&
		    likely(skb->dev))
			dev_queue_xmit(skb);
		else
			dev_kfree_skb_any(skb);

		rcu_read_unlock();

		goto rx_rearm;
	}

	skb->protocol = eth_type_trans(skb, port->ndev);
#ifdef CONFIG_NET_SWITCHDEV
	skb->offload_fwd_mark = READ_ONCE(port->offload_fwd_mark);
#endif

	napi_gro_receive(&priv->rx_napi_all, skb);

	ret = len;

rx_rearm:
	b->page = page;
	b->dma = dma;

	d->info1 = (u32)(dma + RALINK_FE_RX_HEADROOM_BYTES);
	d->info3 = 0;
	d->info4 = 0;
	WRITE_ONCE(d->info2, RX2_DMA_LS0);

	ring->cpu_idx = cpu;

	return ret;
}

static int ralink_fe_rx_poll_1q(struct napi_struct *napi, int budget)
{
	struct ralink_fe_priv *priv =
	container_of(napi, struct ralink_fe_priv, rx_napi_all);
	struct ralink_fe_rx_ring *ring = &priv->rx_ring[0];
	struct dim_sample sample = {};
	u32 rx_pkts = 0;
	u32 rx_bytes = 0;
	int work_done = 0;

	while (work_done < budget) {
		int bytes;

		bytes = ralink_fe_rx_consume_one(priv, 0);
		if (bytes < 0)
			break;
		work_done++;
		if (bytes) {
			rx_pkts++;
			rx_bytes += bytes;
		}
	}

	if (work_done) {
		if (rx_pkts) {
			struct ralink_fe_rx_stats *rstats = &ring->rstats;

			u64_stats_update_begin(&rstats->syncp);
			rstats->packets += rx_pkts;
			rstats->bytes += rx_bytes;
			u64_stats_update_end(&rstats->syncp);
		}

		dma_wmb();
		writel(ring->cpu_idx, ring->cpu_idx_reg);
	}

	priv->dim.rx.packets += work_done;
	priv->dim.rx.bytes += rx_bytes;

	dim_update_sample(priv->dim.rx.events,
		  priv->dim.rx.packets,
		  priv->dim.rx.bytes,
		  &sample);

	net_dim(&priv->dim.rx.core, &sample);

	if (work_done < budget) {
		if (napi_complete_done(napi, work_done))
			ralink_fe_irq_enable(priv, priv->rx_irq_mask);
	}

	return work_done;
}

static int ralink_fe_rx_poll_2q(struct napi_struct *napi, int budget)
{
	struct ralink_fe_priv *priv =
	container_of(napi, struct ralink_fe_priv, rx_napi_all);
	struct ralink_fe_rx_ring *ring0 = &priv->rx_ring[0];
	struct ralink_fe_rx_ring *ring1 = &priv->rx_ring[1];
	struct dim_sample sample = {};
	u32 rx_pkts0 = 0, rx_bytes0 = 0;
	u32 rx_pkts1 = 0, rx_bytes1 = 0;
	bool touched0 = false;
	bool touched1 = false;
	int work_done = 0;

	while (work_done < budget) {
		bool did_work = false;
		int bytes;

		bytes = ralink_fe_rx_consume_one(priv, 0);
		if (bytes >= 0) {
			work_done++;
			did_work = true;
			touched0 = true;

			if (bytes) {
				rx_pkts0++;
				rx_bytes0 += bytes;
			}
		}

		if (work_done >= budget)
			break;

		bytes = ralink_fe_rx_consume_one(priv, 1);
		if (bytes >= 0) {
			work_done++;
			did_work = true;
			touched1 = true;

			if (bytes) {
				rx_pkts1++;
				rx_bytes1 += bytes;
			}
		}

		if (!did_work)
			break;
	}

	if (rx_pkts0) {
		struct ralink_fe_rx_stats *rstats = &ring0->rstats;

		u64_stats_update_begin(&rstats->syncp);
		rstats->packets += rx_pkts0;
		rstats->bytes += rx_bytes0;
		u64_stats_update_end(&rstats->syncp);
	}

	if (rx_pkts1) {
		struct ralink_fe_rx_stats *rstats = &ring1->rstats;

		u64_stats_update_begin(&rstats->syncp);
		rstats->packets += rx_pkts1;
		rstats->bytes += rx_bytes1;
		u64_stats_update_end(&rstats->syncp);
	}


	if (touched0 || touched1) {
		dma_wmb();

		if (touched0)
			writel(ring0->cpu_idx, ring0->cpu_idx_reg);

		if (touched1)
			writel(ring1->cpu_idx, ring1->cpu_idx_reg);
	}

	priv->dim.rx.packets += work_done;
	priv->dim.rx.bytes += rx_bytes0 + rx_bytes1;

	dim_update_sample(priv->dim.rx.events,
		  priv->dim.rx.packets,
		  priv->dim.rx.bytes,
		  &sample);

	net_dim(&priv->dim.rx.core, &sample);

	if (work_done < budget) {
		if (napi_complete_done(napi, work_done))
			ralink_fe_irq_enable(priv, priv->rx_irq_mask);
	}

	return work_done;
}

static void
ralink_fe_tx_wake_queues(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];
	u16 avail;
	int i, qid;

	avail = ralink_fe_tx_avail(ring);

	if (avail < RALINK_FE_TX_WAKE_THRESH)
		return;

	for (i = 0; i < ARRAY_SIZE(priv->ports); i++) {
		struct ralink_port *port = priv->ports[i];
		struct net_device *ndev;

		if (!port || !READ_ONCE(port->active))
			continue;

		ndev = port->ndev;

		for (qid = 0; qid < ndev->real_num_tx_queues; qid++) {
			struct netdev_queue *txq;

			if (ralink_port_tx_ring(port, qid) != q)
				continue;

			txq = netdev_get_tx_queue(ndev, qid);

			if (netif_tx_queue_stopped(txq))
				netif_tx_wake_queue(txq);
		}
	}
}

static void ralink_fe_tx_complete(struct ralink_fe_priv *priv)
{
	int i, qid;

	for (i = 0; i < ARRAY_SIZE(priv->ports); i++) {
		struct ralink_port *port = priv->ports[i];

		if (!port)
			continue;

		for (qid = 0; qid < port->ndev->real_num_tx_queues; qid++) {
			struct ralink_tx_completed *c;
			struct netdev_queue *txq;

			c = &priv->tx_completed[i][qid];

			if (!c->packets)
				continue;

			txq = netdev_get_tx_queue(port->ndev, qid);

			netdev_tx_completed_queue(txq, c->packets,
						  c->bytes);

			c->packets = 0;
			c->bytes = 0;
		}
	}
}

static int
ralink_fe_tx_clean_q(struct ralink_fe_priv *priv, int q, int budget)
{
	struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];
	u16 clean;
	u16 dtx;
	int pkts = 0;
	u32 bytes = 0;

	spin_lock(&ring->lock);

	clean = ring->clean_idx & ring->mask;

	dtx = (readl(ring->dma_idx_reg) & 0x0fff) & ring->mask;

	dma_rmb();

	while (clean != dtx && clean != ring->cpu_idx && pkts < budget) {
		struct ralink_fe_tx_desc *d = &ring->desc[clean];
		struct sk_buff *skb;

		ralink_fe_tx_unmap_desc(priv, d, &ring->buf[clean].map);

		WRITE_ONCE(d->info2, TX2_DMA_DONE);

		skb = ring->buf[clean].skb;
		if (skb) {
			u8 owner = ring->buf[clean].tx_owner;
			u8 id = owner / RALINK_MAX_TX_QUEUES;
			u8 qid = owner % RALINK_MAX_TX_QUEUES;
			struct ralink_tx_completed *c;

			c = &priv->tx_completed[id][qid];

			c->packets++;
			c->bytes += skb->len;

			ralink_fe_vlan_put(priv, ring->buf[clean].vid_ref);
			ring->buf[clean].vid_ref = 0;
			ring->buf[clean].skb = NULL;

			bytes += skb->len;
			pkts++;

			consume_skb(skb);
		}

		clean = (clean + 1) & ring->mask;
	}

	ring->clean_idx = clean;

	if (pkts) {
		struct ralink_fe_tx_stats *tstats = &ring->tstats;

		u64_stats_update_begin(&tstats->syncp);
		tstats->packets += pkts;
		tstats->bytes += bytes;
		u64_stats_update_end(&tstats->syncp);

		priv->dim.tx.packets += pkts;
		priv->dim.tx.bytes += bytes;
	}

	ralink_fe_tx_wake_queues(priv, q);

	spin_unlock(&ring->lock);

	return pkts;
}

static int ralink_fe_tx_poll(struct napi_struct *napi, int budget)
{
	struct ralink_fe_priv *priv =
	container_of(napi, struct ralink_fe_priv, tx_napi_all);
	struct dim_sample sample = {};
	int work_done = 0;
	unsigned int q = priv->tx_poll_next;

	while (work_done < budget) {
		bool did_work = false;
		int i;

		for (i = 0; i < priv->txqs && work_done < budget; i++) {
			int cur = (q + i) % priv->txqs;
			int quota;
			int done;

			quota = min_t(int, RALINK_FE_TX_POLL_QUANTUM,
				budget - work_done);

			done = ralink_fe_tx_clean_q(priv, cur, quota);
			if (done) {
				work_done += done;
				did_work = true;
			}
		}

		q++;
		if (q == priv->txqs)
			q = 0;

		if (!did_work)
			break;
	}

	priv->tx_poll_next = q;

	ralink_fe_tx_complete(priv);

	dim_update_sample(priv->dim.tx.events,
		  priv->dim.tx.packets,
		  priv->dim.tx.bytes,
		  &sample);

	net_dim(&priv->dim.tx.core, &sample);

	if (work_done < budget) {
		if (napi_complete_done(napi, work_done))
			ralink_fe_irq_enable(priv, priv->tx_irq_mask);
		}

	return work_done;
}

static irqreturn_t ralink_fe_irq(int irq, void *data)
{
	struct ralink_fe_priv *priv = data;
	u32 st = readl(priv->int_status) & READ_ONCE(priv->irq_mask);

	if (!st)
		return IRQ_NONE;

	ralink_fe_irq_disable(priv, st);
	writel(st, priv->int_status);

	if (st & priv->rx_irq_mask) {
		priv->dim.rx.events++;

		if (napi_schedule_prep(&priv->rx_napi_all))
			__napi_schedule(&priv->rx_napi_all);
	}

	if (st & priv->tx_irq_mask) {
		priv->dim.tx.events++;

		if (napi_schedule_prep(&priv->tx_napi_all))
			__napi_schedule(&priv->tx_napi_all);
	}

	return IRQ_HANDLED;
}

static int ralink_fe_pp_create(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_rx_ring *ring = &priv->rx_ring[q];
	struct page_pool_params pp = {
	.flags     = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
	.order     = 0,
	.pool_size = RALINK_FE_RX_RING_SIZE + (RALINK_FE_RX_RING_SIZE / 2),
	.nid       = NUMA_NO_NODE,
	.dev       = priv->dev,
	.napi      = &priv->rx_napi_all,
	.dma_dir   = DMA_FROM_DEVICE,
	.max_len   = RALINK_FE_MAX_DMA_LEN,
	.offset    = RALINK_FE_RX_HEADROOM_BYTES,
	};

	ring->pp = page_pool_create(&pp);
	if (IS_ERR(ring->pp)) {
		int err = PTR_ERR(ring->pp);

		ring->pp = NULL;
		return err;
	}

	return 0;
}

static void ralink_fe_pp_destroy(struct ralink_fe_priv *priv, int q)
{
	struct ralink_fe_rx_ring *ring = &priv->rx_ring[q];

	if (ring->pp) {
		page_pool_destroy(ring->pp);
		ring->pp = NULL;
	}
}

static int ralink_fe_init_page_pools(struct ralink_fe_priv *priv)
{
	int q, err;

	for (q = 0; q < priv->rxqs; q++) {
		err = ralink_fe_pp_create(priv, q);
		if (err)
			goto err;
	}

	return 0;

err:
	while (--q >= 0)
		ralink_fe_pp_destroy(priv, q);

	return err;
}

static void ralink_fe_cleanup_page_pools(struct ralink_fe_priv *priv)
{
	int q;

	for (q = 0; q < priv->rxqs; q++)
		ralink_fe_pp_destroy(priv, q);
}

static int ralink_fe_alloc_desc(struct ralink_fe_priv *priv)
{
	unsigned int tx_size = RALINK_FE_TX_RING_SIZE;
	int q, err;

	if (priv->soc->tx4_port == RALINK_TX4_NONE) {
		err = ralink_fe_tx_tags_init(priv);
		if (err)
			return err;
		/* double size to accommodate extra tx segment */
		tx_size = min_t(unsigned int, tx_size * 2, 512);
	}

	for (q = 0; q < priv->txqs; q++) {
		struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];

		ring->mask = tx_size - 1;
		ring->buf = devm_kcalloc(priv->dev, tx_size,
					 sizeof(*ring->buf), GFP_KERNEL);
		if (!ring->buf)
			return -ENOMEM;

		ring->desc = dmam_alloc_coherent(priv->dev,
			sizeof(struct ralink_fe_tx_desc) * tx_size,
			&ring->desc_dma, GFP_KERNEL);
		if (!ring->desc)
			return -ENOMEM;
	}

	for (q = 0; q < priv->rxqs; q++) {
		struct ralink_fe_rx_ring *ring = &priv->rx_ring[q];

		ring->desc = dmam_alloc_coherent(priv->dev,
			sizeof(struct ralink_fe_rx_desc) *
			RALINK_FE_RX_RING_SIZE,
			&ring->desc_dma, GFP_KERNEL);
		if (!ring->desc)
			return -ENOMEM;
	}

	return 0;
}

static int ralink_fe_init_queues(struct ralink_fe_priv *priv)
{
	struct net_device *ndev = priv->dummy_ndev;
	int q;

	if (priv->rxqs != 1 && priv->rxqs != 2)
		return -EINVAL;

	for (q = 0; q < priv->rxqs; q++)
		u64_stats_init(&priv->rx_ring[q].rstats.syncp);

	for (q = 0; q < priv->txqs; q++)
		u64_stats_init(&priv->tx_ring[q].tstats.syncp);

	netif_napi_add_tx_weight(ndev, &priv->tx_napi_all,
		 ralink_fe_tx_poll,
		 RALINK_FE_NAPI_TX);

	if (priv->rxqs == 1)
		netif_napi_add_weight(ndev, &priv->rx_napi_all,
				ralink_fe_rx_poll_1q,
				RALINK_FE_NAPI_RX);
	else
		netif_napi_add_weight(ndev, &priv->rx_napi_all,
				ralink_fe_rx_poll_2q,
				RALINK_FE_NAPI_RX);

	return 0;
}

static void ralink_fe_napi_cleanup(struct ralink_fe_priv *priv)
{
	netif_napi_del(&priv->tx_napi_all);
	netif_napi_del(&priv->rx_napi_all);
}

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

	if (priv->soc == &mt7620_data)
		val &= ~CDM_CSG_CFG_SP_RING_MASK;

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

#if IS_ENABLED(CONFIG_RALINK_FE_PPE)
static int
ralink_fe_ppe_init(struct ralink_fe_priv *priv,
	   const struct ralink_ppe_ops *ops)
{
	struct device *dev = priv->dev;
	int err;

	if (!ops)
		return 0;

	priv->ppe = devm_kzalloc(dev, sizeof(*priv->ppe), GFP_KERNEL);
	if (!priv->ppe)
		return -ENOMEM;

	priv->ppe->ops = ops;

	err = ralink_ppe_init(priv);
	if (err) {
		priv->ppe = NULL;
		return err;
	}

	/* Per-port HW_TC advertisement belongs to frontend registration. */
	/*
	 * Cache the CPU reason values used in the RX hot path rather than
	 * following priv->ppe->ops for every packet.
	 */
	priv->ppe_reason_unbind_rate = ops->cpu_reason_unbind_rate;
	priv->ppe_reason_keepalive = ops->cpu_reason_keepalive;
	priv->ppe_reason_force_cpu = ops->cpu_reason_force_cpu;

	return 0;
}
#endif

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

static int ralink_fe_hw_init(struct platform_device *pdev,
		 struct ralink_fe_priv *priv)
{
	struct device *dev = &pdev->dev;
	int err;

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return dev_err_probe(dev, PTR_ERR(priv->base),
				 "failed to map registers");

	priv->irq = platform_get_irq(pdev, 0);
	if (priv->irq < 0)
		return dev_err_probe(dev, priv->irq, "missing IRQ");

	priv->clk = devm_clk_get_optional(dev, "fe");
	if (IS_ERR(priv->clk))
		return dev_err_probe(dev, PTR_ERR(priv->clk),
				 "failed to get fe clock");

	err = clk_prepare_enable(priv->clk);
	if (err)
		return dev_err_probe(dev, err,
				 "failed to enable fe clock");

	priv->rst_fe = devm_reset_control_get_optional_exclusive(dev, "fe");
	if (IS_ERR(priv->rst_fe)) {
		err = dev_err_probe(dev, PTR_ERR(priv->rst_fe),
				    "failed to get fe reset");
		goto err_clk;
	}

	priv->rst_esw = devm_reset_control_get_optional_exclusive(dev, "esw");
	if (IS_ERR(priv->rst_esw)) {
		err = dev_err_probe(dev, PTR_ERR(priv->rst_esw),
				    "failed to get switch reset");
		goto err_clk;
	}

	/* Reset FE and embedded switch together. */
	err = reset_control_assert(priv->rst_fe);
	if (err)
		goto err_clk;

	err = reset_control_assert(priv->rst_esw);
	if (err)
		goto err_clk;

	usleep_range(60, 120);

	err = reset_control_deassert(priv->rst_fe);
	if (err)
		goto err_clk;

	err = reset_control_deassert(priv->rst_esw);
	if (err)
		goto err_clk;

	usleep_range(1000, 1200);

	/* MT7620-specific configuration. */
	if (priv->soc == &mt7620_data) {
		ralink_fe_w32(priv, FE_RST_GL, BIT(0));
		ralink_fe_w32(priv, FE_RST_GL, 0);

		ralink_fe_w32(priv, FE_G2P_FC, 0);
		ralink_fe_w32(priv, FE_P2G_FC, 0);
	}

	ralink_fe_pdma_sched_init(priv);
	ralink_fe_cdm_init(priv);

	if (priv->soc == &rt3883_data)
		ralink_fe_w32(priv, FE_COS_MAP,
			FE_COS_PORT_PRI_EN |
			FE_COS_PORT_QUEUE(1, 0) |
			FE_COS_PORT_QUEUE(2, 1));

	ralink_fe_gdma_init(priv, priv->soc->gdma1_regs);
	ralink_fe_gdma_init(priv, priv->soc->gdma2_regs);
	ralink_fe_sdm_init(priv);

	ralink_fe_setup_rx_csum_ctrl(priv);

	return 0;

err_clk:
	clk_disable_unprepare(priv->clk);
	return err;
}

static void ralink_fe_hw_cleanup(struct ralink_fe_priv *priv)
{
	reset_control_assert(priv->rst_fe);
	reset_control_assert(priv->rst_esw);

	if (priv->clk)
		clk_disable_unprepare(priv->clk);
}

static const struct ralink_ppe_match_data ralink_ppe_v1_data = {
	.ops = RALINK_PPE_V1_OPS,
	.name = "PPEv1",
};

static const struct ralink_ppe_match_data ralink_ppe_v2_data = {
	.ops = RALINK_PPE_V2_OPS,
	.name = "PPEv2",
};

static const struct of_device_id ralink_ppe_of_match[] = {
	{ .compatible = "ralink,rt2880-ppe", .data = &ralink_ppe_v1_data },
	{ .compatible = "ralink,mt7620-ppe", .data = &ralink_ppe_v2_data },
	{ }
};

#if IS_ENABLED(CONFIG_RALINK_FE_PPE)
static const struct of_device_id *
ralink_fe_get_ppe_match(struct ralink_fe_priv *priv,
		struct device_node **ppe_np)
{
	const struct of_device_id *match;
	struct device_node *np;

	for_each_available_child_of_node(priv->dev->of_node, np) {
		match = of_match_node(ralink_ppe_of_match, np);
		if (!match)
			continue;

		*ppe_np = np;
		return match;
	}

	return NULL;
}

static int ralink_fe_ppe_probe(struct ralink_fe_priv *priv)
{
	const struct ralink_ppe_match_data *data;
	const struct of_device_id *match;
	struct device_node *np = NULL;

	match = ralink_fe_get_ppe_match(priv, &np);
	if (!match)
		return 0;

	data = match->data;
	of_node_put(np);

	/* An optional PPE child must correspond to a supported generation. */
	if (!priv->soc->foe_entries ||
	    priv->rx4_v2 != (data == &ralink_ppe_v2_data))
		return -EINVAL;

	return ralink_fe_ppe_init(priv, data->ops);
}
#endif

static void ralink_fe_unregister_ports(struct ralink_fe_priv *priv)
{
	int i;

	ralink_gsw_switchdev_quiesce(priv);
	ralink_esw_switchdev_quiesce(priv);

	rtnl_lock();

	/* Close all ports, stopping the shared FE on the last close. */
	for (i = 0; i < ARRAY_SIZE(priv->ports); i++) {
		struct ralink_port *port = priv->ports[i];

		if (port && netif_running(port->ndev))
			dev_close(port->ndev);
	}

	/* DMA and NAPI are now stopped. */
	for (i = 0; i < ARRAY_SIZE(priv->ports); i++) {
		struct ralink_port *port = priv->ports[i];

		if (port)
			unregister_netdevice(port->ndev);
	}

	rtnl_unlock();
}

static int ralink_fe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct ralink_fe_soc_data *soc;
	const struct ralink_fe_reg_map *pdma;
	struct ralink_fe_priv *priv;
	int err, q;

	soc = of_device_get_match_data(dev);
	if (!soc || !soc->init)
		return dev_err_probe(dev, -EINVAL,
				 "missing match data\n");

	err = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (err)
		return dev_err_probe(dev, err,
				 "failed to set DMA mask\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->soc = soc;
	priv->txqs = soc->txqs;
	priv->rxqs = soc->rxqs;
	priv->rx4_v2 = soc->rx4_v2;
	priv->rx4_sp_direct = soc->rx4_sp_direct;

	platform_set_drvdata(pdev, priv);

	priv->vlan_idx = devm_kcalloc(dev, VLAN_N_VID,
			  sizeof(*priv->vlan_idx),
		GFP_KERNEL);
	if (!priv->vlan_idx)
		return -ENOMEM;

	priv->vlan_inflight = devm_kcalloc(dev, VLAN_N_VID,
					  sizeof(*priv->vlan_inflight), GFP_KERNEL);
	if (!priv->vlan_inflight)
		return -ENOMEM;

	spin_lock_init(&priv->reg_lock);
	spin_lock_init(&priv->vlan_lock);
	spin_lock_init(&priv->irq_lock);

	pdma = soc->reg_map;

	err = ralink_fe_hw_init(pdev, priv);
	if (err)
		return err;

	for (q = 0; q < priv->txqs; q++) {
		struct ralink_fe_tx_ring *ring = &priv->tx_ring[q];

		ring->cpu_idx_reg = priv->base + pdma->tx_cpu_idx[q];
		ring->dma_idx_reg = priv->base + pdma->tx_dma_idx[q];

		spin_lock_init(&ring->lock);
	}

	for (q = 0; q < priv->rxqs; q++) {
		struct ralink_fe_rx_ring *ring = &priv->rx_ring[q];

		ring->cpu_idx_reg = priv->base + pdma->rx_cpu_idx[q];
	}

	priv->int_status = priv->base + pdma->int_status;
	priv->int_enable = priv->base + pdma->int_enable;

	priv->rx_irq_mask = pdma->rx_dly_irq;
	priv->tx_irq_mask = pdma->tx_dly_irq;
	priv->irq_mask_all = priv->rx_irq_mask |
		 priv->tx_irq_mask;

	/* Quiesce hardware before allocating the datapath. */
	writel(0, priv->int_enable);
	priv->irq_mask = 0;

	err = ralink_fe_dma_disable(priv);
	if (err)
		goto err_hw;

	writel(0xffffffff, priv->int_status);

	err = ralink_fe_alloc_desc(priv);
	if (err)
		goto err_hw;

	priv->dummy_ndev = alloc_netdev_dummy(0);
	if (!priv->dummy_ndev) {
		err = -ENOMEM;
		goto err_hw;
	}

	err = ralink_fe_init_queues(priv);
	if (err)
		goto err_hw;

	err = ralink_fe_init_page_pools(priv);
	if (err)
		goto err_napi;

	err = ralink_fe_dim_init(priv);
	if (err)
		goto err_pp;

	err = devm_request_irq(dev, priv->irq, ralink_fe_irq, 0,
		   dev_name(dev), priv);
	if (err) {
		err = dev_err_probe(dev, err,
			"failed to request IRQ\n");
		goto err_dim;
	}

	/* Allocate PPE before exposing per-port ndo_setup_tc callbacks. */
#if IS_ENABLED(CONFIG_RALINK_FE_PPE)
	err = ralink_fe_ppe_probe(priv);
	if (err)
		goto err_irq;
#endif

	/* Policy state has its own lifetime, regardless of FOE allocation. */
	err = ralink_acl_v1_init(priv);
	if (err)
		goto err_irq;

	/* Initialize frontend and register physical netdevs. */
	err = soc->init(priv);
	if (err)
		goto err_irq;

	err = ralink_fe_tc_init(priv);
	if (err)
		goto err_irq;

	dev_info(dev, "Ralink FE: %u TX rings / %u RX rings\n",
		 priv->txqs, priv->rxqs);

	return 0;

err_irq:
	ralink_fe_unregister_ports(priv);
	ralink_acl_v1_deinit(priv);
	if (IS_ENABLED(CONFIG_RALINK_FE_PPE)) {
		ralink_ppe_deinit(priv->ppe);
		priv->ppe = NULL;
	}
	devm_free_irq(dev, priv->irq, priv);

err_dim:
	rtnl_lock();
	net_dim_free_irq_moder(priv->dummy_ndev);
	rtnl_unlock();

err_pp:
	ralink_fe_cleanup_page_pools(priv);

err_napi:
	ralink_fe_napi_cleanup(priv);

err_hw:
	ralink_fe_hw_cleanup(priv);

	return err;
}

static void ralink_fe_remove(struct platform_device *pdev)
{
	struct ralink_fe_priv *priv = platform_get_drvdata(pdev);

	ralink_fe_tc_deinit(priv);
	ralink_fe_unregister_ports(priv);
	ralink_acl_v1_deinit(priv);
	if (IS_ENABLED(CONFIG_RALINK_FE_PPE)) {
		ralink_ppe_deinit(priv->ppe);
		priv->ppe = NULL;
	}

	devm_free_irq(priv->dev, priv->irq, priv);

	rtnl_lock();
	net_dim_free_irq_moder(priv->dummy_ndev);
	rtnl_unlock();

	ralink_fe_cleanup_page_pools(priv);
	ralink_fe_napi_cleanup(priv);
	ralink_fe_hw_cleanup(priv);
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
	.pdma_bt_size = PDMA_BT_SIZE_8WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_WRR,
	.pdma_sched_regs = &pdmav1_wrr_sched_regs,
	.cdm_regs   = &cdm_v1_regs,
	.gdma1_regs = &gdma1_v1_regs,
	.gdma2_regs = &gdma2_v1_regs,

	.init = ralink_gmac_init,
	.num_gmacs = 1,
	.txqs = 1,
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

	.has_acl_v1 = true,
	.foe_entries = 1024,
};

static const struct ralink_fe_soc_data rt305x_data = {
	.name = "rt305x",
	.init = ralink_esw_init,
	.reg_map = &pdma_v1_regs,
	.pdma_bt_size = PDMA_BT_SIZE_8WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_WRR,
	.pdma_sched_regs = &pdmav1_wrr_sched_regs,
	.cdm_regs = &cdm_v1_regs,
	.gdma1_regs = &gdma1_v1_regs,
	.gdma2_regs = &gdma2_v1_regs,

	.txqs = 4,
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

	.has_acl_v1 = true,
	.foe_entries = 4096,
};

static const struct ralink_fe_soc_data rt3883_data = {
	.name = "rt3883",
	.reg_map = &pdma_v1_regs,
	.pdma_bt_size = PDMA_BT_SIZE_8WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_SHAPER,
	.pdma_sched_regs = &pdmav1_shaper_sched_regs,
	.cdm_regs   = &cdm_v1_regs,
	.gdma1_regs = &gdma1_v1_regs,
	.gdma2_regs = &gdma2_v1_regs,

	.init = ralink_gmac_init,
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

	.has_acl_v1 = true,
	.foe_entries = 4096,
};

static const struct ralink_fe_soc_data rt5350_data = {
	.name = "rt5350",
	.init = ralink_esw_init,
	.reg_map = &pdma_v2_regs,
	.pdma_bt_size = PDMA_BT_SIZE_8WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_WRR,
	.pdma_sched_regs = &pdmav2_sched_regs,
	.sdm_regs = &sdm_regs,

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
	.init = ralink_gsw_init,
	.reg_map = &pdma_v2_regs,
	.pdma_bt_size = PDMA_BT_SIZE_16WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_SHAPER,
	.pdma_sched_regs = &pdmav2_sched_regs,
	.cdm_regs   = &mt7620_cdm_regs,
	.gdma1_regs = &mt7620_gdma_regs,
	.gdma2_regs = &mt7620_gdma2_regs,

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

	.foe_entries = 4096,
};

static const struct ralink_fe_soc_data mt76x8_data = {
	.name = "mt76x8",
	.init = ralink_esw_init,
	.reg_map = &pdma_v2_regs,
	.pdma_bt_size = PDMA_BT_SIZE_16WORDS,

	.pdma_sched = RALINK_PDMA_SCHED_WRR,
	.pdma_sched_regs = &pdmav2_sched_regs,
	.sdm_regs = &sdm_regs,

	.txqs = 4,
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

static const struct of_device_id ralink_fe_of_match[] = {
	{ .compatible = "ralink,rt2880-fe", .data = &rt2880_data },
	{ .compatible = "ralink,rt305x-fe", .data = &rt305x_data },
	{ .compatible = "ralink,rt3883-fe", .data = &rt3883_data },
	{ .compatible = "ralink,rt5350-fe", .data = &rt5350_data },
	{ .compatible = "mediatek,mt7620-fe", .data = &mt7620_data },
	{ .compatible = "mediatek,mt76x8-fe", .data = &mt76x8_data },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, ralink_fe_of_match);

static struct platform_driver ralink_fe_driver = {
	.probe = ralink_fe_probe,
	.remove = ralink_fe_remove,
	.driver = {
	.name = "ralink_fe",
	.of_match_table = ralink_fe_of_match,
	},
};
module_platform_driver(ralink_fe_driver);

MODULE_AUTHOR("Richard van Schagen <richard@routerwrt.org>");
MODULE_DESCRIPTION("NIC driver for the Ralink/MediaTek FE");
MODULE_LICENSE("GPL");
