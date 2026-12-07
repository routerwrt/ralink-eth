// SPDX-License-Identifier: GPL-2.0
/*
 * DSA integration for the Ralink/MediaTek embedded switch fabric.
 */

#include <linux/bitfield.h>
#include <linux/if_bridge.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <net/dsa.h>
#include <net/switchdev.h>

#include "ralink_gsw.h"
#include "ralink_gsw_dsa.h"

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
			       RALINK_PMCR_FORCE | RALINK_PMCR_LINK,
			       RALINK_PMCR_FORCE);
		return;
	}

	spd = ralink_gsw_pmcr_speed(speed);
	if (spd < 0) {
		dev_err(gsw->dev, "port %d: unsupported speed %d\n",
			port, speed);
		return;
	}

	val = RALINK_PMCR_FORCE |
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
		       RALINK_PMCR_FORCE |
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
}

static void ralink_gsw_mac_link_down(struct phylink_config *config,
				     unsigned int mode,
				     phy_interface_t interface)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct ralink_gsw *gsw = dp->ds->priv;

	ralink_gsw_pmcr_write_link(gsw, dp->index, false,
				   SPEED_UNKNOWN, DUPLEX_UNKNOWN,
				   false, false);
}

static void ralink_gsw_mac_link_up(struct phylink_config *config,
				   struct phy_device *phydev,
				   unsigned int mode,
				   phy_interface_t interface,
				   int speed, int duplex,
				   bool tx_pause, bool rx_pause)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct ralink_gsw *gsw = dp->ds->priv;

	ralink_gsw_pmcr_write_link(gsw, dp->index, true, speed, duplex,
				   tx_pause, rx_pause);
}

static const struct phylink_mac_ops ralink_gsw_phylink_mac_ops = {
	.mac_config	= ralink_gsw_mac_config,
	.mac_link_down	= ralink_gsw_mac_link_down,
	.mac_link_up	= ralink_gsw_mac_link_up,
};

static int ralink_gsw_port_max_mtu(struct dsa_switch *ds, int port)
{
	return RALINK_GSW_MAX_MTU;
}

static void ralink_gsw_phylink_get_caps(struct dsa_switch *ds, int port,
					struct phylink_config *config)
{
	bitmap_zero(config->supported_interfaces, PHY_INTERFACE_MODE_MAX);

	switch (port) {
	case 0 ... 4:
		__set_bit(PHY_INTERFACE_MODE_MII,
			  config->supported_interfaces);

		config->mac_capabilities =
			MAC_10HD | MAC_10FD |
			MAC_100HD | MAC_100FD |
			MAC_SYM_PAUSE | MAC_ASYM_PAUSE;
		break;

	case 6:
		phy_interface_set_rgmii(config->supported_interfaces);

		config->mac_capabilities =
			MAC_10HD | MAC_10FD |
			MAC_100HD | MAC_100FD |
			MAC_1000FD |
			MAC_SYM_PAUSE | MAC_ASYM_PAUSE;
		break;
	}
}

static void ralink_gsw_port_set_matrix(struct ralink_gsw *gsw, int port,
				       u8 matrix)
{
	ralink_gsw_rmw(gsw, RALINK_GSW_PCR(port),
		       RALINK_PCR_PORT_MATRIX,
		       FIELD_PREP(RALINK_PCR_PORT_MATRIX, matrix));
}

static void ralink_gsw_update_port_matrices(struct dsa_switch *ds)
{
	struct ralink_gsw *gsw = ds->priv;
	struct dsa_port *dp, *other_dp;
	u8 cpu_matrix = 0;

	dsa_switch_for_each_user_port(dp, ds) {
		u8 matrix = BIT(gsw->cpu_port);

		if (dp->stp_state == BR_STATE_FORWARDING &&
		    !gsw->ports[dp->index].vlan_filtering) {
			cpu_matrix |= BIT(dp->index);

			dsa_switch_for_each_user_port(other_dp, ds) {
				if (dp == other_dp)
					continue;

				if (other_dp->stp_state != BR_STATE_FORWARDING)
					continue;

				if (gsw->ports[other_dp->index].vlan_filtering)
					continue;

				if (dsa_port_bridge_same(dp, other_dp))
					matrix |= BIT(other_dp->index);
			}
		}

		ralink_gsw_port_set_matrix(gsw, dp->index, matrix);
	}

	ralink_gsw_port_set_matrix(gsw, gsw->cpu_port, cpu_matrix);
}

static int ralink_gsw_port_enable(struct dsa_switch *ds, int port,
				  struct phy_device *phy)
{
	struct ralink_gsw *gsw = ds->priv;

	if (!dsa_is_user_port(ds, port))
		return 0;

	ralink_gsw_rmw(gsw, RALINK_GSW_PMCR(port),
		       RALINK_PMCR_MAC_TX_EN | RALINK_PMCR_MAC_RX_EN,
		       RALINK_PMCR_MAC_TX_EN | RALINK_PMCR_MAC_RX_EN);

	return 0;
}

static void ralink_gsw_port_disable(struct dsa_switch *ds, int port)
{
	struct ralink_gsw *gsw = ds->priv;

	if (!dsa_is_user_port(ds, port))
		return;

	ralink_gsw_rmw(gsw, RALINK_GSW_PMCR(port),
		       RALINK_PMCR_FORCE |
		       RALINK_PMCR_MAC_TX_EN |
		       RALINK_PMCR_MAC_RX_EN |
		       RALINK_PMCR_LINK,
		       RALINK_PMCR_FORCE);
}

static void ralink_gsw_port_stp_state_set(struct dsa_switch *ds, int port,
					  u8 state)
{
	struct ralink_gsw *gsw = ds->priv;
	u8 gsw_state;
	u32 mask = 0;
	u32 val = 0;
	int fid;

	if (!dsa_is_user_port(ds, port))
		return;

	switch (state) {
	case BR_STATE_DISABLED:
		gsw_state = RALINK_GSW_STP_DISABLED;
		break;
	case BR_STATE_BLOCKING:
	case BR_STATE_LISTENING:
		gsw_state = RALINK_GSW_STP_BLOCKING;
		break;
	case BR_STATE_LEARNING:
		gsw_state = RALINK_GSW_STP_LEARNING;
		break;
	case BR_STATE_FORWARDING:
		gsw_state = RALINK_GSW_STP_FORWARDING;
		break;
	default:
		return;
	}

	for (fid = 0; fid < 8; fid++) {
		mask |= GENMASK(1, 0) << (fid * 2);
		val |= gsw_state << (fid * 2);
	}

	ralink_gsw_rmw(gsw, RALINK_GSW_SSC(port), mask, val);
	ralink_gsw_update_port_matrices(ds);
}

static void ralink_gsw_port_set_learning(struct ralink_gsw *gsw, int port,
					 bool enable)
{
	ralink_gsw_rmw(gsw, RALINK_GSW_PSC(port), RALINK_PSC_SA_DIS,
		       enable ? 0 : RALINK_PSC_SA_DIS);
}

static int
ralink_gsw_port_pre_bridge_flags(struct dsa_switch *ds, int port,
				 struct switchdev_brport_flags flags,
				 struct netlink_ext_ack *extack)
{
	if (flags.mask & ~BR_LEARNING) {
		NL_SET_ERR_MSG_MOD(extack,
				   "Only BR_LEARNING flag is supported");
		return -EOPNOTSUPP;
	}

	return 0;
}

static int
ralink_gsw_port_bridge_flags(struct dsa_switch *ds, int port,
			     struct switchdev_brport_flags flags,
			     struct netlink_ext_ack *extack)
{
	struct ralink_gsw *gsw = ds->priv;

	if (flags.mask & BR_LEARNING)
		ralink_gsw_port_set_learning(gsw, port,
					     flags.val & BR_LEARNING);

	return 0;
}

static int
ralink_gsw_port_bridge_join(struct dsa_switch *ds, int port,
			    struct dsa_bridge bridge,
			    bool *tx_fwd_offload,
			    struct netlink_ext_ack *extack)
{
	struct ralink_gsw *gsw = ds->priv;

	gsw->ports[port].fid = bridge.num;
	*tx_fwd_offload = true;

	ralink_gsw_update_port_matrices(ds);

	return 0;
}

static void
ralink_gsw_port_bridge_leave(struct dsa_switch *ds, int port,
			     struct dsa_bridge bridge)
{
	struct ralink_gsw *gsw = ds->priv;

	gsw->ports[port].fid = RALINK_GSW_FID_STANDALONE;
	ralink_gsw_update_port_matrices(ds);
}

static int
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

static int
ralink_gsw_vlan_find_locked(struct ralink_gsw *gsw, u16 vid, u8 fid)
{
	unsigned int slot;

	lockdep_assert_held(&gsw->table_mutex);

	for_each_set_bit(slot, gsw->vlan_slots, RALINK_GSW_NUM_VLANS) {
		if (gsw->vlans[slot].vid == vid &&
		    gsw->vlans[slot].fid == fid)
			return slot;
	}

	return -ENOENT;
}

static int
ralink_gsw_vlan_alloc_locked(struct ralink_gsw *gsw, u16 vid, u8 fid)
{
	unsigned int slot;

	lockdep_assert_held(&gsw->table_mutex);

	slot = find_first_zero_bit(gsw->vlan_slots, RALINK_GSW_NUM_VLANS);
	if (slot >= RALINK_GSW_NUM_VLANS)
		return -ENOSPC;

	__set_bit(slot, gsw->vlan_slots);

	memset(&gsw->vlans[slot], 0, sizeof(gsw->vlans[slot]));
	gsw->vlans[slot].vid = vid;
	gsw->vlans[slot].fid = fid;

	return slot;
}

static void
ralink_gsw_vlan_free_locked(struct ralink_gsw *gsw, unsigned int slot)
{
	lockdep_assert_held(&gsw->table_mutex);

	if (WARN_ON(slot >= RALINK_GSW_NUM_VLANS))
		return;

	__clear_bit(slot, gsw->vlan_slots);
	memset(&gsw->vlans[slot], 0, sizeof(gsw->vlans[slot]));
}

static void
ralink_gsw_vlan_set_slot_vid_locked(struct ralink_gsw *gsw,
				    unsigned int slot, u16 vid)
{
	u32 shift = (slot & 1) * 12;
	u32 mask = RALINK_VTIM_VID << shift;

	lockdep_assert_held(&gsw->table_mutex);

	ralink_gsw_rmw(gsw, RALINK_GSW_VTIM(slot),
		       mask, (u32)vid << shift);
}

static u32
ralink_gsw_vlan_egress_mode(struct ralink_gsw *gsw,
			    const struct ralink_gsw_vlan *vlan,
			    int port)
{
	if ((vlan->members & BIT(port)) &&
	    (vlan->untagged & BIT(port)))
		return RALINK_VLAN_EGRESS_UNTAG;

	return RALINK_VLAN_EGRESS_TAG;
}

static int
ralink_gsw_vlan_write_locked(struct ralink_gsw *gsw, unsigned int slot)
{
	const struct ralink_gsw_vlan *vlan;
	u32 vawd1, vawd2 = 0;
	int port;

	lockdep_assert_held(&gsw->table_mutex);

	if (slot >= RALINK_GSW_NUM_VLANS)
		return -EINVAL;

	if (!test_bit(slot, gsw->vlan_slots))
		return -ENOENT;

	vlan = &gsw->vlans[slot];

	vawd1 = RALINK_VAWD1_VALID |
		RALINK_VAWD1_VTAG_EN |
		FIELD_PREP(RALINK_VAWD1_PORT_MEM, vlan->members) |
		FIELD_PREP(RALINK_VAWD1_FID, vlan->fid);

	for (port = 0; port < RALINK_GSW_NUM_PORTS; port++)
		vawd2 |= RALINK_VAWD2_EGRESS(port,
			ralink_gsw_vlan_egress_mode(gsw, vlan, port));

	dev_info(gsw->dev, "vlan add: %d vawd2 %08x\n",
		vlan->vid, vawd2);

	ralink_gsw_w32(gsw, RALINK_GSW_VAWD1, vawd1);
	ralink_gsw_w32(gsw, RALINK_GSW_VAWD2, vawd2);

	return ralink_gsw_table_cmd_locked(gsw,
					   RALINK_GSW_TBL_VLAN_WRITE,
					   slot);
}

static int
ralink_gsw_vlan_sync_port_locked(struct ralink_gsw *gsw, int port)
{
	unsigned int slot;
	int ret;

	lockdep_assert_held(&gsw->table_mutex);

	for_each_set_bit(slot, gsw->vlan_slots, RALINK_GSW_NUM_VLANS) {
		if (!(gsw->vlans[slot].members & BIT(port)))
			continue;

		ret = ralink_gsw_vlan_write_locked(gsw, slot);
		if (ret)
			return ret;
	}

	return 0;
}

static int
ralink_gsw_vlan_sync_cpu_vid_locked(struct ralink_gsw *gsw, u16 vid)
{
	unsigned int slot;
	int ret;

	lockdep_assert_held(&gsw->table_mutex);

	for_each_set_bit(slot, gsw->vlan_slots, RALINK_GSW_NUM_VLANS) {
		struct ralink_gsw_vlan *entry = &gsw->vlans[slot];

		if (entry->vid != vid)
			continue;

		if (test_bit(vid, gsw->cpu_untagged))
			entry->untagged |= BIT(gsw->cpu_port);
		else
			entry->untagged &= ~BIT(gsw->cpu_port);

		ret = ralink_gsw_vlan_write_locked(gsw, slot);
		if (ret)
			return ret;
	}

	return 0;
}

static int
ralink_gsw_vlan_destroy_locked(struct ralink_gsw *gsw, unsigned int slot)
{
	int ret;

	lockdep_assert_held(&gsw->table_mutex);

	if (slot >= RALINK_GSW_NUM_VLANS ||
	    !test_bit(slot, gsw->vlan_slots))
		return -ENOENT;

	ret = ralink_gsw_table_cmd_locked(gsw,
					  RALINK_GSW_TBL_VLAN_INVALID,
					  slot);
	if (ret)
		return ret;

	ralink_gsw_vlan_set_slot_vid_locked(gsw, slot, 0);
	ralink_gsw_vlan_free_locked(gsw, slot);

	return 0;
}

static void
ralink_gsw_port_set_vlan_mode(struct ralink_gsw *gsw, int port,
			      bool vlan_filtering)
{
	u32 pcr, pvc;
	u16 pvid;

	if (vlan_filtering) {
		pvid = gsw->ports[port].pvid;

		pcr = FIELD_PREP(RALINK_PCR_EG_TAG,
				 RALINK_PCR_EG_UNTAGGED) |
		      FIELD_PREP(RALINK_PCR_PORT_VLAN,
				 RALINK_PORT_SECURITY_MODE);

		pvc = FIELD_PREP(RALINK_PVC_VLAN_ATTR,
				 RALINK_PVC_VLAN_ATTR_USER) |
		      FIELD_PREP(RALINK_PVC_EG_TAG,
				 RALINK_PVC_EG_TAG_DISABLED) |
		      FIELD_PREP(RALINK_PVC_ACCEPT_FRAME,
				 pvid ? RALINK_PVC_ACCEPT_ALL :
					RALINK_PVC_ACCEPT_TAGGED);
	} else {
		pvid = 0;

		pcr = FIELD_PREP(RALINK_PCR_EG_TAG,
				 RALINK_PCR_EG_UNTAGGED) |
		      FIELD_PREP(RALINK_PCR_PORT_VLAN,
				 RALINK_PORT_FALLBACK_MODE);

		pvc = FIELD_PREP(RALINK_PVC_VLAN_ATTR,
				 RALINK_PVC_VLAN_ATTR_TRANSPARENT) |
		      FIELD_PREP(RALINK_PVC_EG_TAG,
				 RALINK_PVC_EG_TAG_CONSISTENT) |
		      FIELD_PREP(RALINK_PVC_ACCEPT_FRAME,
				 RALINK_PVC_ACCEPT_ALL);
	}

	ralink_gsw_rmw(gsw, RALINK_GSW_PCR(port),
		       RALINK_PCR_EG_TAG | RALINK_PCR_PORT_VLAN,
		       pcr);

	ralink_gsw_rmw(gsw, RALINK_GSW_PVC(port),
		       RALINK_PVC_VLAN_ATTR |
		       RALINK_PVC_EG_TAG |
		       RALINK_PVC_ACCEPT_FRAME,
		       pvc);

	ralink_gsw_rmw(gsw, RALINK_GSW_PPBV1(port),
		       RALINK_PPBV1_PVID,
		       FIELD_PREP(RALINK_PPBV1_PVID, pvid));
}

static int
ralink_gsw_port_vlan_filtering(struct dsa_switch *ds, int port,
			       bool vlan_filtering,
			       struct netlink_ext_ack *extack)
{
	struct ralink_gsw *gsw = ds->priv;
	bool old_vlan_filtering;
	int ret;

	old_vlan_filtering = gsw->ports[port].vlan_filtering;
	gsw->ports[port].vlan_filtering = vlan_filtering;

	ralink_gsw_port_set_vlan_mode(gsw, port, vlan_filtering);

	mutex_lock(&gsw->table_mutex);
	ret = ralink_gsw_vlan_sync_port_locked(gsw, port);
	mutex_unlock(&gsw->table_mutex);

	if (ret) {
		gsw->ports[port].vlan_filtering = old_vlan_filtering;
		ralink_gsw_port_set_vlan_mode(gsw, port, old_vlan_filtering);

		mutex_lock(&gsw->table_mutex);
		ralink_gsw_vlan_sync_port_locked(gsw, port);
		mutex_unlock(&gsw->table_mutex);

		return ret;
	}

	ralink_gsw_update_port_matrices(ds);

	return 0;
}

static int
ralink_gsw_port_vlan_add(struct dsa_switch *ds, int port,
			 const struct switchdev_obj_port_vlan *vlan,
			 struct netlink_ext_ack *extack)
{
	struct ralink_gsw *gsw = ds->priv;
	struct ralink_gsw_vlan *entry;
	struct ralink_gsw_vlan old;
	bool allocated = false;
	u8 fid;
	int slot;
	int ret = 0;

	if (!vlan->vid || vlan->vid >= VLAN_VID_MASK)
		return -EINVAL;

	mutex_lock(&gsw->table_mutex);

	if (port == gsw->cpu_port) {
		if (vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED)
			__set_bit(vlan->vid, gsw->cpu_untagged);
		else
			__clear_bit(vlan->vid, gsw->cpu_untagged);

		ret = ralink_gsw_vlan_sync_cpu_vid_locked(gsw, vlan->vid);
		goto out;
	}

	fid = gsw->ports[port].fid;

	slot = ralink_gsw_vlan_find_locked(gsw, vlan->vid, fid);
	if (slot < 0) {
		slot = ralink_gsw_vlan_alloc_locked(gsw, vlan->vid, fid);
		if (slot < 0) {
			NL_SET_ERR_MSG_MOD(extack,
					   "RALINK has only 16 VLAN table entries");
			ret = slot;
			goto out;
		}

		allocated = true;
		ralink_gsw_vlan_set_slot_vid_locked(gsw, slot, vlan->vid);
	}

	entry = &gsw->vlans[slot];
	old = *entry;

	entry->members |= BIT(port) | BIT(gsw->cpu_port);

	if (vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED)
		entry->untagged |= BIT(port);
	else
		entry->untagged &= ~BIT(port);

	if (test_bit(vlan->vid, gsw->cpu_untagged))
		entry->untagged |= BIT(gsw->cpu_port);
	else
		entry->untagged &= ~BIT(gsw->cpu_port);

	ret = ralink_gsw_vlan_write_locked(gsw, slot);
	if (ret) {
		if (allocated) {
			ralink_gsw_vlan_set_slot_vid_locked(gsw, slot, 0);
			ralink_gsw_vlan_free_locked(gsw, slot);
		} else {
			*entry = old;
		}

		goto out;
	}

	if (vlan->flags & BRIDGE_VLAN_INFO_PVID) {
		gsw->ports[port].pvid = vlan->vid;
		ralink_gsw_port_set_vlan_mode(gsw, port,
					      gsw->ports[port].vlan_filtering);
	}

	dev_info(gsw->dev,"Vlan: vid %d port %d members: %08x untag: %08x\n",
		vlan->vid, port, entry->members, entry->untagged);
out:
	mutex_unlock(&gsw->table_mutex);

	return ret;
}

static int
ralink_gsw_port_vlan_del(struct dsa_switch *ds, int port,
			 const struct switchdev_obj_port_vlan *vlan)
{
	struct ralink_gsw *gsw = ds->priv;
	struct ralink_gsw_vlan *entry;
	u8 fid;
	int slot;
	int ret = 0;

	mutex_lock(&gsw->table_mutex);

	if (port == gsw->cpu_port) {
		__clear_bit(vlan->vid, gsw->cpu_untagged);
		ret = ralink_gsw_vlan_sync_cpu_vid_locked(gsw, vlan->vid);
		goto out;
	}

	fid = gsw->ports[port].fid;

	slot = ralink_gsw_vlan_find_locked(gsw, vlan->vid, fid);
	if (slot < 0)
		goto out;

	entry = &gsw->vlans[slot];

	entry->members &= ~BIT(port);
	entry->untagged &= ~BIT(port);

	if (!(entry->members & ~BIT(gsw->cpu_port)))
		ret = ralink_gsw_vlan_destroy_locked(gsw, slot);
	else
		ret = ralink_gsw_vlan_write_locked(gsw, slot);

	if (ret)
		goto out;

	if (gsw->ports[port].pvid == vlan->vid) {
		gsw->ports[port].pvid = 0;
		ralink_gsw_port_set_vlan_mode(gsw, port,
					      gsw->ports[port].vlan_filtering);
	}

out:
	mutex_unlock(&gsw->table_mutex);

	return ret;
}

static int ralink_gsw_setup(struct dsa_switch *ds)
{
	struct ralink_gsw *gsw = ds->priv;
	struct dsa_port *dp;
	int port;

	dsa_switch_for_each_user_port(dp, ds) {
		port = dp->index;

		gsw->ports[port].fid = RALINK_GSW_FID_STANDALONE;
		gsw->ports[port].pvid = 0;
		gsw->ports[port].vlan_filtering = false;

		ralink_gsw_rmw(gsw, RALINK_GSW_PCR(port),
			       RALINK_PCR_PORT_MATRIX,
			       FIELD_PREP(RALINK_PCR_PORT_MATRIX,
					  BIT(gsw->cpu_port)));

		ralink_gsw_port_set_vlan_mode(gsw, port, false);
	}

	if (gsw->ppe_enabled) {
		ralink_gsw_rmw(gsw, RALINK_GSW_PCR(gsw->ppe_port),
			       RALINK_PCR_EG_TAG |
			       RALINK_PCR_PORT_MATRIX |
			       RALINK_PCR_PORT_VLAN,
			       FIELD_PREP(RALINK_PCR_EG_TAG,
					  RALINK_PCR_EG_UNTAGGED) |
			       FIELD_PREP(RALINK_PCR_PORT_MATRIX,
					  gsw->user_port_mask |
					  BIT(gsw->cpu_port)) |
			       FIELD_PREP(RALINK_PCR_PORT_VLAN,
					  RALINK_PORT_FALLBACK_MODE));

		ralink_gsw_rmw(gsw, RALINK_GSW_PVC(gsw->ppe_port),
			       RALINK_PVC_VLAN_ATTR |
			       RALINK_PVC_EG_TAG |
			       RALINK_PVC_PORT_SPEC_TAG |
			       RALINK_PVC_ACCEPT_FRAME,
			       FIELD_PREP(RALINK_PVC_VLAN_ATTR,
					  RALINK_PVC_VLAN_ATTR_USER) |
			       FIELD_PREP(RALINK_PVC_EG_TAG,
					  RALINK_PVC_EG_TAG_CONSISTENT) |
			       FIELD_PREP(RALINK_PVC_ACCEPT_FRAME,
					  RALINK_PVC_ACCEPT_ALL));

		ralink_gsw_rmw(gsw, RALINK_GSW_PPBV1(gsw->ppe_port),
			       RALINK_PPBV1_PVID, 0);
	}

	ralink_gsw_rmw(gsw, RALINK_GSW_PCR(gsw->cpu_port),
		       RALINK_PCR_EG_TAG |
		       RALINK_PCR_PORT_MATRIX |
		       RALINK_PCR_PORT_VLAN,
		       FIELD_PREP(RALINK_PCR_EG_TAG,
				  RALINK_PCR_EG_UNTAGGED) |
		       FIELD_PREP(RALINK_PCR_PORT_MATRIX,
				  gsw->user_port_mask) |
		       FIELD_PREP(RALINK_PCR_PORT_VLAN,
				  RALINK_PORT_FALLBACK_MODE));

	ralink_gsw_rmw(gsw, RALINK_GSW_PVC(gsw->cpu_port),
		       RALINK_PVC_VLAN_ATTR |
		       RALINK_PVC_EG_TAG |
		       RALINK_PVC_PORT_SPEC_TAG,
		       FIELD_PREP(RALINK_PVC_VLAN_ATTR,
				  RALINK_PVC_VLAN_ATTR_USER) |
		       FIELD_PREP(RALINK_PVC_EG_TAG,
				  RALINK_PVC_EG_TAG_DISABLED));

	gsw->ports[gsw->cpu_port].pvid = 0;

	ralink_gsw_rmw(gsw, RALINK_GSW_PPBV1(gsw->cpu_port),
		       RALINK_PPBV1_PVID, 0);

	return 0;
}

static enum dsa_tag_protocol
ralink_gsw_get_tag_protocol(struct dsa_switch *ds, int port,
			    enum dsa_tag_protocol mp)
{
	return DSA_TAG_PROTO_RALINK;
}

static const struct dsa_switch_ops ralink_gsw_ops = {
	.get_tag_protocol	= ralink_gsw_get_tag_protocol,
	.setup			= ralink_gsw_setup,

	.port_enable		= ralink_gsw_port_enable,
	.port_disable		= ralink_gsw_port_disable,
	.port_max_mtu		= ralink_gsw_port_max_mtu,

	.port_vlan_filtering	= ralink_gsw_port_vlan_filtering,
	.port_vlan_add		= ralink_gsw_port_vlan_add,
	.port_vlan_del		= ralink_gsw_port_vlan_del,

	.port_bridge_join	= ralink_gsw_port_bridge_join,
	.port_bridge_leave	= ralink_gsw_port_bridge_leave,
	.port_pre_bridge_flags	= ralink_gsw_port_pre_bridge_flags,
	.port_bridge_flags	= ralink_gsw_port_bridge_flags,
	.port_stp_state_set	= ralink_gsw_port_stp_state_set,

	.phylink_get_caps	= ralink_gsw_phylink_get_caps,
};

int ralink_gsw_dsa_register(struct ralink_gsw *gsw)
{
	struct dsa_switch *ds;
	int ret;

	if (!gsw->user_port_mask)
		return 0;

	mutex_init(&gsw->table_mutex);

	ds = devm_kzalloc(gsw->dev, sizeof(*ds), GFP_KERNEL);
	if (!ds)
		return -ENOMEM;

	ds->dev = gsw->dev;
	ds->priv = gsw;
	ds->ops = &ralink_gsw_ops;
	ds->phylink_mac_ops = &ralink_gsw_phylink_mac_ops;
	ds->needs_standalone_vlan_filtering = true;
	ds->max_num_bridges = RALINK_GSW_MAX_BRIDGES;
	ds->num_ports = RALINK_GSW_NUM_PORTS;
	ds->num_tx_queues = 4;

	gsw->ds = ds;

	ret = dsa_register_switch(ds);
	if (ret) {
		gsw->ds = NULL;
		return dev_err_probe(gsw->dev, ret, "dsa_register_switch\n");
	}

	return 0;
}
EXPORT_SYMBOL_GPL(ralink_gsw_dsa_register);

void ralink_gsw_dsa_unregister(struct ralink_gsw *gsw)
{
	if (!gsw->ds)
		return;

	dsa_unregister_switch(gsw->ds);
	gsw->ds = NULL;
}
EXPORT_SYMBOL_GPL(ralink_gsw_dsa_unregister);
