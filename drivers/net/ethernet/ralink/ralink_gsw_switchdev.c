// SPDX-License-Identifier: GPL-2.0
/*
 * Ralink/MediaTek GSW switchdev offload.
 */

#include <linux/device.h>
#include <linux/if_bridge.h>
#include <linux/iopoll.h>
#include <linux/mutex.h>
#include <linux/bitmap.h>
#include <linux/rtnetlink.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/slab.h>
#include <net/switchdev.h>

#include "ralink_fe.h"
#include "ralink_gsw.h"

#define RALINK_GSW_FID_STANDALONE	0
#define RALINK_GSW_MAX_BRIDGES		7

struct ralink_gsw_switchdev_vlan {
	u16 vid;
	u8 members;
	u8 untagged;
	u8 fid;
	bool active;
};

struct ralink_gsw_bridge_port {
	struct net_device *bridge;
	u8 stp_state;
	u8 fid;
	u16 pvid;
	bool vlan_filtering;
};

struct ralink_gsw_switchdev {
	struct ralink_fe_priv *fe;
	struct notifier_block netdevice_nb;
	struct notifier_block switchdev_nb;
	struct notifier_block blocking_nb;
	struct ralink_gsw_bridge_port ports[RALINK_GSW_NUM_PORTS];
	struct mutex table_mutex; /* VTCR/VAWD access */
	DECLARE_BITMAP(vlan_slots, RALINK_GSW_NUM_VLANS);
	struct ralink_gsw_switchdev_vlan vlans[RALINK_GSW_NUM_VLANS];
	bool table_failed;
};

static bool ralink_gsw_port_dev_check(struct ralink_fe_priv *fe,
				      const struct net_device *ndev)
{
	unsigned int id;

	if (ndev->dev.parent != fe->dev)
		return false;

	/* Compare private pointers without dereferencing foreign netdevs. */
	for (id = 0; id < ARRAY_SIZE(fe->ports); id++) {
		if (!(fe->gsw->user_port_mask & BIT(id)))
			continue;

		if (READ_ONCE(fe->ports[id]) == netdev_priv(ndev))
			return true;
	}

	return false;
}

static void ralink_gsw_port_set_matrix(struct ralink_gsw *gsw, int port,
				       u8 matrix)
{
	ralink_gsw_rmw(gsw, RALINK_GSW_PCR(port),
		       RALINK_PCR_PORT_MATRIX,
		       FIELD_PREP(RALINK_PCR_PORT_MATRIX, matrix));
}

static void ralink_gsw_update_port_matrices(struct ralink_gsw_switchdev *swdev)
{
	struct ralink_fe_priv *fe = swdev->fe;
	struct ralink_gsw *gsw = fe->gsw;
	unsigned int i, j;
	u8 matrix;
	bool forward;

	ASSERT_RTNL();

	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		struct ralink_gsw_bridge_port *p = &swdev->ports[i];

		if (!(gsw->user_port_mask & BIT(i)))
			continue;

		matrix = BIT(gsw->cpu_port);
		forward = false;

		if (p->bridge && p->stp_state == BR_STATE_FORWARDING) {
			for (j = 0; j < RALINK_GSW_NUM_PORTS; j++) {
				struct ralink_gsw_bridge_port *other;

				other = &swdev->ports[j];

				if (i == j || !(gsw->user_port_mask & BIT(j)))
					continue;

				if (other->bridge == p->bridge &&
				    other->stp_state == BR_STATE_FORWARDING &&
				    other->vlan_filtering == p->vlan_filtering) {
					forward = true;
					/* SECURITY mode uses the VLAN membership table. */
					if (!p->vlan_filtering)
						matrix |= BIT(j);
				}
			}
		}

		ralink_gsw_port_set_matrix(gsw, i, matrix);
		dev_dbg(gsw->dev, "GSW P%u matrix %#x\n", i, matrix);

		if (fe->ports[i])
			WRITE_ONCE(fe->ports[i]->offload_fwd_mark,
				   forward);
	}

	/* Keep the CPU matrix valid for standalone and directed TX. */
	ralink_gsw_port_set_matrix(gsw, gsw->cpu_port, gsw->user_port_mask);
}

static void ralink_gsw_port_set_learning(struct ralink_gsw *gsw,
					 int port, bool enable)
{
	u32 psc;

	ralink_gsw_rmw(gsw, RALINK_GSW_PSC(port),
		       RALINK_PSC_SA_DIS,
		       enable ? 0 : RALINK_PSC_SA_DIS);

	psc = ralink_gsw_r32(gsw, RALINK_GSW_PSC(port));

	dev_dbg(gsw->dev, "GSW P%d learning %s, PSC=%#010x\n",
		 port, enable ? "on" : "off", psc);
}

static void ralink_gsw_port_stp_state_set(struct ralink_gsw *gsw,
					  int port, u8 state)
{
	u8 gsw_state;
	u32 val = 0;
	int fid;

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

	for (fid = 0; fid < 8; fid++)
		val |= gsw_state << (fid * 2);

	ralink_gsw_rmw(gsw, RALINK_GSW_SSC(port), GENMASK(15, 0), val);
}

static int
ralink_gsw_table_cmd_locked(struct ralink_gsw_switchdev *swdev,
			    enum RALINK_gsw_table_cmd cmd,
			    unsigned int index)
{
	struct ralink_gsw *gsw = swdev->fe->gsw;
	u32 val;
	int ret;

	lockdep_assert_held(&swdev->table_mutex);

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
ralink_gsw_vlan_find_locked(struct ralink_gsw_switchdev *swdev, u16 vid, u8 fid)
{
	unsigned int slot;

	lockdep_assert_held(&swdev->table_mutex);

	for_each_set_bit(slot, swdev->vlan_slots, RALINK_GSW_NUM_VLANS) {
		if (swdev->vlans[slot].vid == vid &&
		    swdev->vlans[slot].fid == fid)
			return slot;
	}

	return -ENOENT;
}

static int
ralink_gsw_vlan_alloc_locked(struct ralink_gsw_switchdev *swdev, u16 vid, u8 fid)
{
	unsigned int slot;

	lockdep_assert_held(&swdev->table_mutex);

	slot = find_first_zero_bit(swdev->vlan_slots, RALINK_GSW_NUM_VLANS);
	if (slot >= RALINK_GSW_NUM_VLANS)
		return -ENOSPC;

	__set_bit(slot, swdev->vlan_slots);

	memset(&swdev->vlans[slot], 0, sizeof(swdev->vlans[slot]));
	swdev->vlans[slot].vid = vid;
	swdev->vlans[slot].fid = fid;

	return slot;
}

static void
ralink_gsw_vlan_free_locked(struct ralink_gsw_switchdev *swdev, unsigned int slot)
{
	lockdep_assert_held(&swdev->table_mutex);

	if (WARN_ON(slot >= RALINK_GSW_NUM_VLANS))
		return;

	__clear_bit(slot, swdev->vlan_slots);
	memset(&swdev->vlans[slot], 0, sizeof(swdev->vlans[slot]));
}

static void
ralink_gsw_vlan_set_slot_vid_locked(struct ralink_gsw_switchdev *swdev,
				    unsigned int slot, u16 vid)
{
	struct ralink_gsw *gsw = swdev->fe->gsw;
	u32 shift = (slot & 1) * 12;
	u32 mask = RALINK_VTIM_VID << shift;

	lockdep_assert_held(&swdev->table_mutex);

	ralink_gsw_rmw(gsw, RALINK_GSW_VTIM(slot),
		       mask, (u32)vid << shift);
}

static u32
ralink_gsw_vlan_egress_mode(const struct ralink_gsw_switchdev_vlan *vlan,
			    int port)
{
	if ((vlan->members & BIT(port)) &&
	    (vlan->untagged & BIT(port)))
		return RALINK_VLAN_EGRESS_UNTAG;

	return RALINK_VLAN_EGRESS_TAG;
}

static int
ralink_gsw_vlan_write_locked(struct ralink_gsw_switchdev *swdev, unsigned int slot)
{
	struct ralink_gsw *gsw = swdev->fe->gsw;
	const struct ralink_gsw_switchdev_vlan *vlan;
	u32 vawd1, vawd2 = 0;
	int port;

	lockdep_assert_held(&swdev->table_mutex);

	if (slot >= RALINK_GSW_NUM_VLANS)
		return -EINVAL;

	if (!test_bit(slot, swdev->vlan_slots))
		return -ENOENT;

	vlan = &swdev->vlans[slot];

	vawd1 = RALINK_VAWD1_VALID |
		RALINK_VAWD1_VTAG_EN |
		FIELD_PREP(RALINK_VAWD1_PORT_MEM, vlan->members) |
		FIELD_PREP(RALINK_VAWD1_FID, vlan->fid);

	for (port = 0; port < RALINK_GSW_NUM_PORTS; port++)
		vawd2 |= RALINK_VAWD2_EGRESS(port,
			ralink_gsw_vlan_egress_mode(vlan, port));

	dev_dbg(gsw->dev, "vlan add: %d vawd2 %08x\n",
		vlan->vid, vawd2);

	ralink_gsw_w32(gsw, RALINK_GSW_VAWD1, vawd1);
	ralink_gsw_w32(gsw, RALINK_GSW_VAWD2, vawd2);

	return ralink_gsw_table_cmd_locked(swdev,
					   RALINK_GSW_TBL_VLAN_WRITE,
					   slot);
}

static void
ralink_gsw_port_set_vlan_mode(struct ralink_gsw_switchdev *swdev, int port,
			      bool vlan_filtering)
{
	struct ralink_gsw *gsw = swdev->fe->gsw;
	u32 pcr, pvc;
	u16 pvid;

	if (vlan_filtering) {
		pvid = swdev->ports[port].pvid;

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

/* The hardware VID lookup is global. Do not install ambiguous VTIM keys. */
static int ralink_gsw_vlan_activate_locked(struct ralink_gsw_switchdev *swdev,
					   unsigned int slot,
					   struct netlink_ext_ack *extack)
{
	struct ralink_gsw_switchdev_vlan *vlan = &swdev->vlans[slot];
	unsigned int i;
	int err;

	for_each_set_bit(i, swdev->vlan_slots, RALINK_GSW_NUM_VLANS) {
		if (i != slot && swdev->vlans[i].active &&
		    swdev->vlans[i].vid == vlan->vid) {
			NL_SET_ERR_MSG_MOD(extack, "VID used by another hardware bridge");
			return -EBUSY;
		}
	}

	ralink_gsw_vlan_set_slot_vid_locked(swdev, slot, vlan->vid);
	err = ralink_gsw_vlan_write_locked(swdev, slot);
	if (!err)
		vlan->active = true;
	else
		swdev->table_failed = true;

	return err;
}

static int ralink_gsw_vlan_deactivate_locked(struct ralink_gsw_switchdev *swdev,
					     unsigned int slot)
{
	int err;

	if (!swdev->vlans[slot].active)
		return 0;

	err = ralink_gsw_table_cmd_locked(swdev, RALINK_GSW_TBL_VLAN_INVALID,
					 slot);
	if (err) {
		swdev->table_failed = true;
		return err;
	}

	ralink_gsw_vlan_set_slot_vid_locked(swdev, slot, 0);
	swdev->vlans[slot].active = false;

	return 0;
}

/* A timed-out indirect write has unknown hardware state. Fail closed. */
static void ralink_gsw_vlan_fail_closed(struct ralink_gsw_switchdev *swdev)
{
	struct ralink_gsw *gsw = swdev->fe->gsw;
	unsigned int i;

	if (!swdev->table_failed)
		return;

	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		if (!(gsw->user_port_mask & BIT(i)))
			continue;

		ralink_gsw_port_set_learning(gsw, i, false);
		ralink_gsw_port_stp_state_set(gsw, i, BR_STATE_DISABLED);
		ralink_gsw_port_set_matrix(gsw, i, 0);
		if (swdev->fe->ports[i])
			WRITE_ONCE(swdev->fe->ports[i]->offload_fwd_mark, false);
	}
	dev_err(gsw->dev, "GSW VLAN table state unknown; ports disabled until reset\n");
}

static int ralink_gsw_port_vlan_add(struct ralink_gsw_switchdev *swdev,
				   int port,
				   const struct switchdev_obj_port_vlan *vlan,
				   struct netlink_ext_ack *extack)
{
	struct ralink_gsw_bridge_port *p = &swdev->ports[port];
	struct ralink_gsw *gsw = swdev->fe->gsw;
	struct ralink_gsw_switchdev_vlan *entry, old;
	bool allocated = false;
	int slot, err = 0;

	if (!vlan->vid || vlan->vid >= VLAN_VID_MASK)
		return -EINVAL;
	if (swdev->table_failed)
		return -EIO;

	mutex_lock(&swdev->table_mutex);
	slot = ralink_gsw_vlan_find_locked(swdev, vlan->vid, p->fid);
	if (slot < 0) {
		slot = ralink_gsw_vlan_alloc_locked(swdev, vlan->vid, p->fid);
		if (slot < 0) {
			NL_SET_ERR_MSG_MOD(extack, "RALINK has only 16 VLAN table entries");
			err = slot;
			goto out;
		}
		allocated = true;
	}

	entry = &swdev->vlans[slot];
	old = *entry;
	entry->members |= BIT(port) | BIT(gsw->cpu_port);
	if (vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED)
		entry->untagged |= BIT(port);
	else
		entry->untagged &= ~BIT(port);

	/* P6 transports the classified VID to Linux, not bridge-self tags. */
	if (p->vlan_filtering) {
		err = ralink_gsw_vlan_activate_locked(swdev, slot, extack);
		if (err) {
			if (!swdev->table_failed) {
				if (allocated)
					ralink_gsw_vlan_free_locked(swdev, slot);
				else
					*entry = old;
			}
			goto out;
		}
	}

	if (vlan->flags & BRIDGE_VLAN_INFO_PVID)
		p->pvid = vlan->vid;
	else if (p->pvid == vlan->vid)
		p->pvid = 0;
	if (p->vlan_filtering)
		ralink_gsw_port_set_vlan_mode(swdev, port, true);
out:
	mutex_unlock(&swdev->table_mutex);
	ralink_gsw_vlan_fail_closed(swdev);
	return err;
}

static int ralink_gsw_port_vlan_del(struct ralink_gsw_switchdev *swdev,
				   int port, u16 vid)
{
	struct ralink_gsw_bridge_port *p = &swdev->ports[port];
	struct ralink_gsw *gsw = swdev->fe->gsw;
	struct ralink_gsw_switchdev_vlan *entry;
	int slot, err = 0;

	if (swdev->table_failed)
		return -EIO;

	mutex_lock(&swdev->table_mutex);
	slot = ralink_gsw_vlan_find_locked(swdev, vid, p->fid);
	if (slot < 0)
		goto out;

	entry = &swdev->vlans[slot];
	if (!(entry->members & BIT(port)))
		goto out;
	entry->members &= ~BIT(port);
	entry->untagged &= ~BIT(port);
	if (!(entry->members & ~BIT(gsw->cpu_port))) {
		err = ralink_gsw_vlan_deactivate_locked(swdev, slot);
		if (!err)
			ralink_gsw_vlan_free_locked(swdev, slot);
	} else if (entry->active) {
		err = ralink_gsw_vlan_write_locked(swdev, slot);
		if (err)
			swdev->table_failed = true;
	}
	if (err)
		goto out;

	if (p->pvid == vid) {
		p->pvid = 0;
		if (p->vlan_filtering)
			ralink_gsw_port_set_vlan_mode(swdev, port, true);
	}
out:
	mutex_unlock(&swdev->table_mutex);
	ralink_gsw_vlan_fail_closed(swdev);
	return err;
}

/* Cache VLANs while filtering is off; do not change the tested L2 path. */
static int ralink_gsw_bridge_vlan_filtering(struct ralink_gsw_switchdev *swdev,
					   struct net_device *bridge,
					   bool enable,
					   struct netlink_ext_ack *extack)
{
	unsigned int i, j;
	u8 fid = 0;
	u16 proto;
	int err = 0;

	if (swdev->table_failed)
		return -EIO;

	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		if (swdev->ports[i].bridge == bridge) {
			if (swdev->ports[i].vlan_filtering == enable)
				return 0;
			fid = swdev->ports[i].fid;
			break;
		}
	}
	if (!fid)
		return -EOPNOTSUPP;
	if (enable && (br_vlan_get_proto(bridge, &proto) ||
		       proto != ETH_P_8021Q)) {
		NL_SET_ERR_MSG_MOD(extack, "Only 802.1Q VLAN filtering is supported");
		return -EINVAL;
	}

	mutex_lock(&swdev->table_mutex);
	/* Check for collisions before any hardware writes. */
	if (enable) {
		for_each_set_bit(i, swdev->vlan_slots, RALINK_GSW_NUM_VLANS) {
			if (swdev->vlans[i].fid != fid)
				continue;
			for_each_set_bit(j, swdev->vlan_slots, RALINK_GSW_NUM_VLANS) {
				if (swdev->vlans[j].fid != fid && swdev->vlans[j].active &&
				    swdev->vlans[j].vid == swdev->vlans[i].vid) {
					NL_SET_ERR_MSG_MOD(extack,
							   "VID used by another hardware bridge");
					err = -EBUSY;
					goto out;
				}
			}
		}
	}

	/* Stop forwarding in the domain during the table/mode transition. */
	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		if (swdev->ports[i].bridge != bridge)
			continue;
		ralink_gsw_port_stp_state_set(swdev->fe->gsw, i, BR_STATE_DISABLED);
	}

	for_each_set_bit(i, swdev->vlan_slots, RALINK_GSW_NUM_VLANS) {
		if (swdev->vlans[i].fid != fid || swdev->vlans[i].active == enable)
			continue;
		if (enable)
			err = ralink_gsw_vlan_activate_locked(swdev, i, extack);
		else
			err = ralink_gsw_vlan_deactivate_locked(swdev, i);
		if (err)
			goto out;
	}

	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		if (swdev->ports[i].bridge != bridge)
			continue;
		swdev->ports[i].vlan_filtering = enable;
		ralink_gsw_port_set_vlan_mode(swdev, i, enable);
	}
	ralink_gsw_update_port_matrices(swdev);
	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		if (swdev->ports[i].bridge == bridge)
			ralink_gsw_port_stp_state_set(swdev->fe->gsw, i,
						      swdev->ports[i].stp_state);
	}
out:
	mutex_unlock(&swdev->table_mutex);
	ralink_gsw_vlan_fail_closed(swdev);
	return err;
}

static int ralink_gsw_bridge_fid(struct ralink_gsw_switchdev *swdev,
				struct net_device *bridge)
{
	unsigned long used = BIT(RALINK_GSW_FID_STANDALONE);
	unsigned int i;

	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		if (swdev->ports[i].bridge == bridge)
			return swdev->ports[i].fid;
		if (swdev->ports[i].bridge)
			__set_bit(swdev->ports[i].fid, &used);
	}

	i = find_first_zero_bit(&used, RALINK_GSW_MAX_BRIDGES + 1);
	return i > RALINK_GSW_MAX_BRIDGES ? -ENOSPC : (int)i;
}

static void ralink_gsw_port_vlan_flush(struct ralink_gsw_switchdev *swdev,
				      int port)
{
	unsigned int i;

	/* RTNL serializes all VLAN changes, including replay. */
	for (i = 0; i < RALINK_GSW_NUM_VLANS; i++) {
		if (!test_bit(i, swdev->vlan_slots) ||
		    !(swdev->vlans[i].members & BIT(port)))
			continue;
		if (ralink_gsw_port_vlan_del(swdev, port, swdev->vlans[i].vid))
			break;
	}
}

static int ralink_gsw_bridge_join(struct ralink_gsw_switchdev *swdev,
				  struct ralink_port *port,
				  struct net_device *bridge,
				  struct netlink_ext_ack *extack)
{
	struct ralink_gsw_bridge_port *p = &swdev->ports[port->id];
	struct ralink_gsw *gsw = swdev->fe->gsw;
	u16 proto;
	int err, fid;

	if (swdev->table_failed)
		return -EIO;

	if (p->bridge)
		return 0;
	if (br_vlan_enabled(bridge) &&
	    (br_vlan_get_proto(bridge, &proto) || proto != ETH_P_8021Q)) {
		NL_SET_ERR_MSG_MOD(extack, "Only 802.1Q VLAN filtering is supported");
		return -EINVAL;
	}

	/* Consume any initial STP events queued before CHANGEUPPER. */
	switchdev_deferred_process();

	fid = ralink_gsw_bridge_fid(swdev, bridge);
	if (fid < 0)
		return fid;

	/* Replay is synchronous: publish the domain before offloading. */
	p->bridge = bridge;
	p->fid = fid;
	p->vlan_filtering = br_vlan_enabled(bridge);
	p->stp_state = BR_STATE_DISABLED;
	ralink_gsw_port_stp_state_set(gsw, port->id, p->stp_state);
	ralink_gsw_port_set_vlan_mode(swdev, port->id, p->vlan_filtering);

	err = switchdev_bridge_port_offload(port->ndev, port->ndev, port,
					    &swdev->switchdev_nb,
					    &swdev->blocking_nb, false, extack);
	if (err) {
		ralink_gsw_port_vlan_flush(swdev, port->id);
		memset(p, 0, sizeof(*p));
		if (!swdev->table_failed) {
			ralink_gsw_port_set_vlan_mode(swdev, port->id, false);
			ralink_gsw_port_stp_state_set(gsw, port->id, BR_STATE_FORWARDING);
			ralink_gsw_update_port_matrices(swdev);
		}
		return err;
	}

	p->stp_state = br_port_get_stp_state(port->ndev);

	ralink_gsw_port_set_learning(gsw, port->id,
				     br_port_flag_is_set(port->ndev, BR_LEARNING));

	ralink_gsw_port_stp_state_set(gsw, port->id, p->stp_state);
	ralink_gsw_update_port_matrices(swdev);

	netdev_dbg(port->ndev, "GSW bridge join %s\n", bridge->name);

	return 0;
}

static void ralink_gsw_bridge_leave(struct ralink_gsw_switchdev *swdev,
				    struct ralink_port *port)
{
	struct ralink_gsw_bridge_port *p = &swdev->ports[port->id];
	struct ralink_gsw *gsw = swdev->fe->gsw;

	if (!p->bridge)
		return;

	netdev_dbg(port->ndev, "GSW bridge leave %s\n", p->bridge->name);

	/* Stop autonomous forwarding before removing the hardware domain. */
	ralink_gsw_port_set_learning(gsw, port->id, false);
	p->stp_state = BR_STATE_DISABLED;
	ralink_gsw_port_stp_state_set(gsw, port->id, p->stp_state);
	if (!swdev->table_failed)
		ralink_gsw_update_port_matrices(swdev);

	switchdev_bridge_port_unoffload(port->ndev, port,
					&swdev->switchdev_nb,
					&swdev->blocking_nb);

	ralink_gsw_port_vlan_flush(swdev, port->id);
	memset(p, 0, sizeof(*p));
	if (swdev->table_failed)
		return;

	/* Restore the standalone port, including direct CPU traffic. */
	ralink_gsw_port_set_vlan_mode(swdev, port->id, false);
	ralink_gsw_update_port_matrices(swdev);
	p->stp_state = BR_STATE_FORWARDING;
	ralink_gsw_port_stp_state_set(gsw, port->id, p->stp_state);
}

static int ralink_gsw_netdevice_event(struct notifier_block *nb,
				      unsigned long event, void *ptr)
{
	struct ralink_gsw_switchdev *swdev;
	struct netdev_notifier_changeupper_info *info;
	struct net_device *ndev;
	struct ralink_port *port;
	int err = 0;

	if (event != NETDEV_CHANGEUPPER && event != NETDEV_PRECHANGEUPPER)
		return NOTIFY_DONE;

	swdev = container_of(nb, struct ralink_gsw_switchdev, netdevice_nb);
	ndev = netdev_notifier_info_to_dev(ptr);
	if (!ralink_gsw_port_dev_check(swdev->fe, ndev))
		return NOTIFY_DONE;

	info = ptr;
	if (!netif_is_bridge_master(info->upper_dev))
		return NOTIFY_DONE;

	port = netdev_priv(ndev);
	if (event == NETDEV_CHANGEUPPER && info->linking)
		err = ralink_gsw_bridge_join(swdev, port, info->upper_dev,
					     netdev_notifier_info_to_extack(ptr));
	else if (event == NETDEV_PRECHANGEUPPER && !info->linking)
		ralink_gsw_bridge_leave(swdev, port);

	return notifier_from_errno(err);
}

static int ralink_gsw_switchdev_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	/* FDB offload is a separate step. */
	return NOTIFY_DONE;
}

static int ralink_gsw_vlan_event(struct ralink_gsw_switchdev *swdev,
				 unsigned long event,
				 struct switchdev_notifier_port_obj_info *info)
{
	const struct switchdev_obj *obj = info->obj;
	struct net_device *orig = obj->orig_dev;
	const struct switchdev_obj_port_vlan *vlan;
	struct ralink_port *port;
	unsigned int i;
	int err;

	if (obj->id != SWITCHDEV_OBJ_ID_PORT_VLAN)
		return NOTIFY_DONE;

	/*
	 * The physical CPU port is always a tagged member of user VLANs.
	 * Bridge-local membership and tag policy are handled by Linux.
	 */
	if (netif_is_bridge_master(orig)) {
		for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
			if (swdev->ports[i].bridge == orig) {
				info->handled = true;
				return NOTIFY_OK;
			}
		}
		return NOTIFY_DONE;
	}

	if (!ralink_gsw_port_dev_check(swdev->fe, orig))
		return NOTIFY_DONE;
	port = netdev_priv(orig);
	if (!swdev->ports[port->id].bridge)
		return NOTIFY_DONE;

	/* Replay walks the whole bridge. Only change the joining/leaving port. */
	if (info->info.ctx && info->info.ctx != port)
		return NOTIFY_DONE;

	vlan = SWITCHDEV_OBJ_PORT_VLAN(obj);
	info->handled = true;
	if (event == SWITCHDEV_PORT_OBJ_ADD)
		err = ralink_gsw_port_vlan_add(swdev, port->id, vlan,
					     info->info.extack);
	else
		err = ralink_gsw_port_vlan_del(swdev, port->id, vlan->vid);

	return notifier_from_errno(err);
}

static int ralink_gsw_switchdev_blocking_event(struct notifier_block *nb,
					      unsigned long event, void *ptr)
{
	struct ralink_gsw_switchdev *swdev;
	struct switchdev_notifier_port_attr_info *info = ptr;
	struct net_device *ndev;
	struct ralink_gsw_bridge_port *p;
	struct ralink_port *port;
	unsigned int i;

	swdev = container_of(nb, struct ralink_gsw_switchdev, blocking_nb);

	if (event == SWITCHDEV_PORT_OBJ_ADD || event == SWITCHDEV_PORT_OBJ_DEL)
		return ralink_gsw_vlan_event(swdev, event, ptr);
	if (event != SWITCHDEV_PORT_ATTR_SET)
		return NOTIFY_DONE;

	ndev = switchdev_notifier_info_to_dev(ptr);

	if (info->attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_PROTOCOL) {
		for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
			if (swdev->ports[i].bridge != info->attr->orig_dev)
				continue;

			info->handled = true;
			if (swdev->ports[i].vlan_filtering &&
			    info->attr->u.vlan_protocol != ETH_P_8021Q) {
				NL_SET_ERR_MSG_MOD(info->info.extack,
						   "Only 802.1Q VLAN filtering is supported");
				return notifier_from_errno(-EINVAL);
			}
			return NOTIFY_OK;
		}
	}

	if (info->attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING) {
		int err;

		for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
			if (swdev->ports[i].bridge != info->attr->orig_dev)
				continue;

			info->handled = true;
			err = ralink_gsw_bridge_vlan_filtering(swdev,
						info->attr->orig_dev,
						info->attr->u.vlan_filtering,
						info->info.extack);
			return notifier_from_errno(err);
		}
	}

	if (!ralink_gsw_port_dev_check(swdev->fe, ndev))
		return NOTIFY_DONE;

	port = netdev_priv(ndev);
	p = &swdev->ports[port->id];
	if (!p->bridge)
		return NOTIFY_DONE;
	if (swdev->table_failed)
		return notifier_from_errno(-EIO);

	switch (info->attr->id) {
	case SWITCHDEV_ATTR_ID_PORT_STP_STATE:
		p->stp_state = info->attr->u.stp_state;

		ralink_gsw_port_stp_state_set(swdev->fe->gsw,
					      port->id, p->stp_state);
		ralink_gsw_update_port_matrices(swdev);

		netdev_dbg(ndev, "GSW STP state %u\n", p->stp_state);
		break;
	case SWITCHDEV_ATTR_ID_PORT_PRE_BRIDGE_FLAGS:
		if (info->attr->u.brport_flags.mask & ~BR_LEARNING)
			return notifier_from_errno(-EINVAL);
		break;
	case SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS:
		if (info->attr->u.brport_flags.mask & BR_LEARNING)
			ralink_gsw_port_set_learning(swdev->fe->gsw,
					port->id,
					info->attr->u.brport_flags.val &
					BR_LEARNING);
		break;
	default:
		return NOTIFY_DONE;
	}

	info->handled = true;

	return NOTIFY_OK;
}

static void ralink_gsw_switchdev_exit(void *data)
{
	struct ralink_gsw_switchdev *swdev = data;

	unregister_netdevice_notifier(&swdev->netdevice_nb);
	unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
	unregister_switchdev_notifier(&swdev->switchdev_nb);
}

int ralink_gsw_switchdev_init(struct ralink_fe_priv *priv)
{
	struct ralink_gsw_switchdev *swdev;
	int err;

	if (!priv->gsw->user_port_mask)
		return 0;

	swdev = devm_kzalloc(priv->dev, sizeof(*swdev), GFP_KERNEL);
	if (!swdev)
		return -ENOMEM;

	swdev->fe = priv;
	mutex_init(&swdev->table_mutex);
	swdev->netdevice_nb.notifier_call = ralink_gsw_netdevice_event;
	swdev->switchdev_nb.notifier_call = ralink_gsw_switchdev_event;
	swdev->blocking_nb.notifier_call = ralink_gsw_switchdev_blocking_event;

	err = register_switchdev_notifier(&swdev->switchdev_nb);
	if (err)
		return err;

	err = register_switchdev_blocking_notifier(&swdev->blocking_nb);
	if (err)
		goto err_switchdev;

	err = register_netdevice_notifier(&swdev->netdevice_nb);
	if (err)
		goto err_blocking;

	err = devm_add_action_or_reset(priv->dev, ralink_gsw_switchdev_exit,
				       swdev);
	if (err)
		return err;

	dev_info(priv->dev, "GSW switchdev notifiers registered\n");

	return 0;

err_blocking:
	unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
err_switchdev:
	unregister_switchdev_notifier(&swdev->switchdev_nb);

	return err;
}
