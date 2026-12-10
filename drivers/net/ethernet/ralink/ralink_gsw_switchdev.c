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
#include <linux/etherdevice.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/netlink.h>
#include <net/rtnetlink.h>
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
	bool internal;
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
	struct mutex table_mutex; /* VTCR/VAWD and ATC access */
	struct workqueue_struct *fdb_wq;
	spinlock_t work_lock; /* Protect work submission against teardown */
	bool stopping;
	u32 generation[RALINK_GSW_MAX_BRIDGES + 1];
	u32 port_generation[RALINK_GSW_NUM_PORTS];
	u16 internal_vid[RALINK_GSW_MAX_BRIDGES + 1];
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
		if (!swdev->vlans[slot].internal &&
		    swdev->vlans[slot].vid == vid &&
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
		(vlan->internal ? RALINK_VAWD1_EG_CON :
		 RALINK_VAWD1_VTAG_EN | RALINK_VAWD1_IVL_MAC) |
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
		pvid = swdev->internal_vid[swdev->ports[port].fid];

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
	dev_err(gsw->dev, "GSW VLAN/FDB table state unknown; ports disabled until reset\n");
}

struct ralink_gsw_fdb {
	u8 mac[ETH_ALEN];
	u16 vid;
	u8 fid;
	u8 ports;
	u8 status;
	bool ivl;
};

struct ralink_gsw_fdb_work {
	struct work_struct work;
	struct ralink_gsw_switchdev *swdev;
	struct net_device *dev;
	struct net_device *bridge;
	u32 generation;
	u32 port_generation;
	u16 vid;
	u8 mac[ETH_ALEN];
	u8 fid;
	u8 port;
	bool add;
	bool local;
};

static int ralink_gsw_fdb_cmd_locked(struct ralink_gsw_switchdev *swdev,
				    u8 cmd, u8 match, u32 *response)
{
	struct ralink_gsw *gsw = swdev->fe->gsw;
	u32 val;
	int err;

	lockdep_assert_held(&swdev->table_mutex);
	err = readl_poll_timeout(gsw->base + RALINK_GSW_ATC, val,
				 !(val & RALINK_ATC_BUSY), 10, 20000);
	if (!err) {
		ralink_gsw_w32(gsw, RALINK_GSW_ATC, RALINK_ATC_BUSY |
			       FIELD_PREP(RALINK_ATC_MATCH, match) | cmd);
		err = readl_poll_timeout(gsw->base + RALINK_GSW_ATC, val,
					 !(val & RALINK_ATC_BUSY), 10, 20000);
	}
	if (err) {
		swdev->table_failed = true;
		return err;
	}
	if (response)
		*response = val;
	return 0;
}

static void ralink_gsw_fdb_stage_locked(struct ralink_gsw *gsw,
				       const struct ralink_gsw_fdb *fdb)
{
	ralink_gsw_w32(gsw, RALINK_GSW_ATA1, get_unaligned_be32(fdb->mac));
	ralink_gsw_w32(gsw, RALINK_GSW_ATA2,
		       (u32)get_unaligned_be16(fdb->mac + 4) << 16 |
		       (fdb->ivl ? RALINK_ATA2_IVL : 0) |
		       FIELD_PREP(RALINK_ATA2_FID, fdb->fid) |
		       FIELD_PREP(RALINK_ATA2_VID, fdb->vid));
	ralink_gsw_w32(gsw, RALINK_GSW_ATWD,
		       FIELD_PREP(RALINK_ATWD_AGE, 0xff) |
		       FIELD_PREP(RALINK_ATWD_PORT_MAP, fdb->ports) |
		       FIELD_PREP(RALINK_ATWD_STATUS, fdb->status));
}

static void ralink_gsw_fdb_read_result(struct ralink_gsw *gsw,
				      struct ralink_gsw_fdb *fdb)
{
	u32 a = ralink_gsw_r32(gsw, RALINK_GSW_TSRA1);
	u32 b = ralink_gsw_r32(gsw, RALINK_GSW_TSRA2);
	u32 d = ralink_gsw_r32(gsw, RALINK_GSW_ATRD);

	put_unaligned_be32(a, fdb->mac);
	put_unaligned_be16(b >> 16, fdb->mac + 4);
	fdb->ivl = !!(b & RALINK_ATA2_IVL);
	fdb->fid = FIELD_GET(RALINK_ATA2_FID, b);
	fdb->vid = FIELD_GET(RALINK_ATA2_VID, b);
	fdb->ports = FIELD_GET(RALINK_ATWD_PORT_MAP, d);
	fdb->status = FIELD_GET(RALINK_ATWD_STATUS, d);
}

static int ralink_gsw_fdb_write_locked(struct ralink_gsw_switchdev *swdev,
				      const struct ralink_gsw_fdb *fdb)
{
	u32 response;
	int err;

	ralink_gsw_fdb_stage_locked(swdev->fe->gsw, fdb);
	err = ralink_gsw_fdb_cmd_locked(swdev, RALINK_FDB_WRITE, 0,
				       &response);
	if (!err && (response & RALINK_ATC_INVALID))
		err = -ENOSPC;
	return err;
}

/* Do not delete an entry which has moved to another port. */
static int ralink_gsw_fdb_delete_locked(struct ralink_gsw_switchdev *swdev,
				       struct ralink_gsw_fdb *key, bool static_only)
{
	struct ralink_gsw_fdb old;
	u32 response;
	int err;

	ralink_gsw_fdb_stage_locked(swdev->fe->gsw, key);
	err = ralink_gsw_fdb_cmd_locked(swdev, RALINK_FDB_READ, 0, &response);
	if (err || (response & RALINK_ATC_INVALID))
		return err;
	ralink_gsw_fdb_read_result(swdev->fe->gsw, &old);
	if (!(old.ports & key->ports) ||
	    (static_only && old.status != RALINK_FDB_STATIC))
		return 0;

	key->ports = old.ports & ~key->ports;
	key->status = key->ports ? old.status : RALINK_FDB_EMPTY;
	return ralink_gsw_fdb_write_locked(swdev, key);
}

static bool ralink_gsw_fdb_in_domain_locked(struct ralink_gsw_switchdev *swdev,
					    const struct ralink_gsw_fdb *fdb,
					    u8 fid)
{
	int slot;

	if (!fdb->ivl)
		return fdb->fid == fid;
	slot = ralink_gsw_vlan_find_locked(swdev, fdb->vid, fid);
	return slot >= 0 && swdev->vlans[slot].active;
}

/* Snapshot matching keys before modifying the hardware search cursor. */
static int ralink_gsw_fdb_purge_locked(struct ralink_gsw_switchdev *swdev,
				      u8 fid, u8 ports, bool match_vid, u16 vid)
{
	struct ralink_gsw_fdb *entries, fdb;
	unsigned int i, n = 0;
	u32 response;
	int err;

	entries = kcalloc(RALINK_FDB_ENTRIES, sizeof(*entries), GFP_KERNEL);
	if (!entries)
		return -ENOMEM;

	err = ralink_gsw_fdb_cmd_locked(swdev, RALINK_FDB_START, 0, &response);
	for (i = 0; !err && i < RALINK_FDB_ENTRIES; i++) {
		if (response & RALINK_ATC_SEARCH_HIT) {
			ralink_gsw_fdb_read_result(swdev->fe->gsw, &fdb);
			if (fdb.status &&
			    ralink_gsw_fdb_in_domain_locked(swdev, &fdb, fid) &&
			    (fdb.ports & ports) &&
			    (!match_vid || (fdb.ivl && fdb.vid == vid))) {
				fdb.ports &= ports;
				entries[n++] = fdb;
			}
		}
		if (response & RALINK_ATC_SEARCH_END)
			break;
		if (i + 1 == RALINK_FDB_ENTRIES)
			break;
		err = ralink_gsw_fdb_cmd_locked(swdev, RALINK_FDB_NEXT, 0,
					       &response);
	}
	for (i = 0; !err && i < n; i++)
		err = ralink_gsw_fdb_delete_locked(swdev, &entries[i], false);
	kfree(entries);
	return err;
}

static int ralink_gsw_fdb_fast_age(struct ralink_gsw_switchdev *swdev)
{
	int err;

	mutex_lock(&swdev->table_mutex);
	err = ralink_gsw_fdb_cmd_locked(swdev, RALINK_FDB_FLUSH,
				       RALINK_FDB_MATCH_DYNAMIC, NULL);
	mutex_unlock(&swdev->table_mutex);
	ralink_gsw_vlan_fail_closed(swdev);
	return err;
}

/* A transparent bridge uses one private SVL VID to select its FID. */
static int ralink_gsw_internal_vlan_locked(struct ralink_gsw_switchdev *swdev,
					   u8 fid, u8 members)
{
	struct ralink_gsw_switchdev_vlan *vlan;
	unsigned int i;
	int slot = -1, vid, err;

	for_each_set_bit(i, swdev->vlan_slots, RALINK_GSW_NUM_VLANS)
		if (swdev->vlans[i].internal && swdev->vlans[i].fid == fid) {
			slot = i;
			break;
		}

	if (!members) {
		if (slot < 0)
			return 0;
		err = ralink_gsw_vlan_deactivate_locked(swdev, slot);
		if (!err) {
			ralink_gsw_vlan_free_locked(swdev, slot);
			swdev->internal_vid[fid] = 0;
		}
		return err;
	}

	if (slot < 0) {
		for (vid = VLAN_VID_MASK - 1; vid > 0; vid--) {
			for_each_set_bit(i, swdev->vlan_slots, RALINK_GSW_NUM_VLANS)
				if (swdev->vlans[i].vid == vid)
					break;
			if (i == RALINK_GSW_NUM_VLANS)
				break;
		}
		if (!vid)
			return -ENOSPC;
		slot = ralink_gsw_vlan_alloc_locked(swdev, vid, fid);
		if (slot < 0)
			return slot;
		swdev->vlans[slot].internal = true;
		swdev->internal_vid[fid] = vid;
	}
	vlan = &swdev->vlans[slot];
	vlan->members = members | BIT(swdev->fe->gsw->cpu_port);
	return ralink_gsw_vlan_activate_locked(swdev, slot, NULL);
}

static u8 ralink_gsw_domain_members(struct ralink_gsw_switchdev *swdev,
				    u8 fid)
{
	unsigned int i;
	u8 members = 0;

	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++)
		if (swdev->ports[i].bridge && swdev->ports[i].fid == fid)
			members |= BIT(i);
	return members;
}

static void ralink_gsw_fdb_leave(struct ralink_gsw_switchdev *swdev, int port)
{
	struct ralink_gsw_bridge_port *p = &swdev->ports[port];
	u8 remaining = ralink_gsw_domain_members(swdev, p->fid) & ~BIT(port);
	int err = 0;

	swdev->port_generation[port]++;
	if (!remaining)
		swdev->generation[p->fid]++;
	mutex_lock(&swdev->table_mutex);
	if (!swdev->table_failed)
		err = ralink_gsw_fdb_purge_locked(swdev, p->fid,
					       remaining ? BIT(port) : 0xff,
					       false, 0);
	if (!err && !swdev->table_failed && !p->vlan_filtering)
		err = ralink_gsw_internal_vlan_locked(swdev, p->fid, remaining);
	if (err)
		swdev->table_failed = true;
	mutex_unlock(&swdev->table_mutex);
	ralink_gsw_vlan_fail_closed(swdev);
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
	unsigned int i;
	int slot, err = 0;

	if (!vlan->vid || vlan->vid >= VLAN_VID_MASK)
		return -EINVAL;
	if (swdev->table_failed)
		return -EIO;

	mutex_lock(&swdev->table_mutex);
	for_each_set_bit(i, swdev->vlan_slots, RALINK_GSW_NUM_VLANS) {
		if (swdev->vlans[i].internal && swdev->vlans[i].vid == vlan->vid) {
			NL_SET_ERR_MSG_MOD(extack, "VID reserved for an unaware hardware bridge");
			err = -EBUSY;
			goto out;
		}
	}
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
	if (entry->active) {
		u8 remaining = entry->members & ~(BIT(port) | BIT(gsw->cpu_port));

		err = ralink_gsw_fdb_purge_locked(swdev, p->fid,
					       remaining ? BIT(port) : 0xff,
					       true, vid);
		if (err) {
			swdev->table_failed = true;
			goto out;
		}
	}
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
			if (swdev->vlans[i].fid != fid || swdev->vlans[i].internal)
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

	if (!enable && bitmap_full(swdev->vlan_slots, RALINK_GSW_NUM_VLANS)) {
		err = -ENOSPC;
		goto out;
	}

	/* Stop forwarding in the domain during the table/mode transition. */
	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		if (swdev->ports[i].bridge != bridge)
			continue;
		ralink_gsw_port_stp_state_set(swdev->fe->gsw, i, BR_STATE_DISABLED);
	}

	swdev->generation[fid]++;
	err = ralink_gsw_fdb_purge_locked(swdev, fid, 0xff, false, 0);
	if (err)
		goto failed;
	if (enable) {
		err = ralink_gsw_internal_vlan_locked(swdev, fid, 0);
		if (err)
			goto failed;
	}

	for_each_set_bit(i, swdev->vlan_slots, RALINK_GSW_NUM_VLANS) {
		if (swdev->vlans[i].internal || swdev->vlans[i].fid != fid ||
		    swdev->vlans[i].active == enable)
			continue;
		if (enable)
			err = ralink_gsw_vlan_activate_locked(swdev, i, extack);
		else
			err = ralink_gsw_vlan_deactivate_locked(swdev, i);
		if (err)
			goto failed;
	}
	if (!enable) {
		err = ralink_gsw_internal_vlan_locked(swdev, fid,
					ralink_gsw_domain_members(swdev, fid));
		if (err)
			goto failed;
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
	goto out;
failed:
	swdev->table_failed = true;
out:
	mutex_unlock(&swdev->table_mutex);
	ralink_gsw_vlan_fail_closed(swdev);
	if (!err) {
		for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
			struct ralink_port *port = swdev->fe->ports[i];

			if (!port || swdev->ports[i].bridge != bridge)
				continue;
			err = switchdev_bridge_port_replay(port->ndev, port->ndev,
					port, &swdev->switchdev_nb, NULL, extack);
			if (err)
				break;
		}
		if (err) {
			swdev->table_failed = true;
			ralink_gsw_vlan_fail_closed(swdev);
		}
	}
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
		if (!test_bit(i, swdev->vlan_slots) || swdev->vlans[i].internal ||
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
	swdev->port_generation[port->id]++;
	p->fid = fid;
	p->vlan_filtering = br_vlan_enabled(bridge);
	p->stp_state = BR_STATE_DISABLED;
	WRITE_ONCE(p->bridge, bridge);
	if (!p->vlan_filtering) {
		mutex_lock(&swdev->table_mutex);
		err = ralink_gsw_internal_vlan_locked(swdev, fid,
					ralink_gsw_domain_members(swdev, fid));
		mutex_unlock(&swdev->table_mutex);
		if (err) {
			memset(p, 0, sizeof(*p));
			ralink_gsw_vlan_fail_closed(swdev);
			return err;
		}
	}
	ralink_gsw_port_stp_state_set(gsw, port->id, p->stp_state);
	ralink_gsw_port_set_vlan_mode(swdev, port->id, p->vlan_filtering);

	err = switchdev_bridge_port_offload(port->ndev, port->ndev, port,
					    &swdev->switchdev_nb,
					    &swdev->blocking_nb, false, extack);
	if (err) {
		ralink_gsw_fdb_leave(swdev, port->id);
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

	ralink_gsw_fdb_leave(swdev, port->id);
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

static void ralink_gsw_fdb_work(struct work_struct *work)
{
	struct ralink_gsw_fdb_work *w = container_of(work,
						      struct ralink_gsw_fdb_work, work);
	struct ralink_gsw_switchdev *swdev = w->swdev;
	struct ralink_gsw *gsw = swdev->fe->gsw;
	struct ralink_gsw_fdb fdb = {};
	struct ralink_gsw_bridge_port *p = NULL;
	struct switchdev_notifier_fdb_info info = {};
	unsigned int i;
	int err = 0, slot;
	bool programmed = false;

	rtnl_lock();
	if (READ_ONCE(swdev->stopping) || swdev->table_failed ||
	    w->generation != swdev->generation[w->fid])
		goto out;

	for (i = 0; i < RALINK_GSW_NUM_PORTS; i++) {
		if (swdev->ports[i].bridge != w->bridge ||
		    swdev->ports[i].fid != w->fid)
			continue;
		if (!w->local && (i != w->port ||
		    w->port_generation != swdev->port_generation[i]))
			continue;
		p = &swdev->ports[i];
		break;
	}
	if (!p)
		goto out;

	fdb.fid = p->fid;
	fdb.ivl = p->vlan_filtering;
	fdb.vid = fdb.ivl ? w->vid : swdev->internal_vid[p->fid];
	fdb.ports = BIT(w->local ? gsw->cpu_port : w->port);
	fdb.status = RALINK_FDB_STATIC;
	ether_addr_copy(fdb.mac, w->mac);

	mutex_lock(&swdev->table_mutex);
	if (fdb.ivl) {
		slot = ralink_gsw_vlan_find_locked(swdev, fdb.vid, fdb.fid);
		if (slot < 0 || !swdev->vlans[slot].active ||
		    !(swdev->vlans[slot].members & fdb.ports))
			goto unlock;
	}
	if (w->add)
		err = ralink_gsw_fdb_write_locked(swdev, &fdb);
	else
		err = ralink_gsw_fdb_delete_locked(swdev, &fdb, true);
	if (err)
		swdev->table_failed = true;
	else
		programmed = true;
unlock:
	mutex_unlock(&swdev->table_mutex);
	if (err) {
		dev_err(gsw->dev, "FDB %s %pM vid %u failed: %d\n",
			w->add ? "add" : "del", w->mac, w->vid, err);
		ralink_gsw_vlan_fail_closed(swdev);
	} else if (programmed && w->add && !w->local) {
		info.addr = w->mac;
		info.vid = w->vid;
		info.offloaded = true;
		call_switchdev_notifiers(SWITCHDEV_FDB_OFFLOADED, w->dev,
					 &info.info, NULL);
	}
out:
	rtnl_unlock();
	dev_put(w->bridge);
	dev_put(w->dev);
	kfree(w);
}

static int ralink_gsw_fdb_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	struct ralink_gsw_switchdev *swdev =
		container_of(nb, struct ralink_gsw_switchdev, switchdev_nb);
	struct switchdev_notifier_fdb_info *info = ptr;
	struct net_device *dev = switchdev_notifier_info_to_dev(ptr);
	struct ralink_gsw_fdb_work *w;
	struct net_device *bridge;
	struct ralink_port *port;
	unsigned int i;
	unsigned long flags;
	u8 fid;

	if (event != SWITCHDEV_FDB_ADD_TO_DEVICE &&
	    event != SWITCHDEV_FDB_DEL_TO_DEVICE)
		return NOTIFY_DONE;
	if (READ_ONCE(swdev->stopping))
		return NOTIFY_DONE;
	if (!info->is_local && !info->added_by_user)
		return NOTIFY_DONE;
	if (!is_valid_ether_addr(info->addr))
		return NOTIFY_DONE;
	if (info->info.ctx && event == SWITCHDEV_FDB_DEL_TO_DEVICE)
		return NOTIFY_DONE;

	if (ralink_gsw_port_dev_check(swdev->fe, dev)) {
		port = netdev_priv(dev);
		i = port->id;
		if (info->info.ctx && info->info.ctx != port)
			return NOTIFY_DONE;
		bridge = netdev_master_upper_dev_get_rcu(dev);
		if (bridge != READ_ONCE(swdev->ports[i].bridge))
			return NOTIFY_DONE;
	} else if (info->is_local && netif_is_bridge_master(dev)) {
		bridge = dev;
		for (i = 0; i < RALINK_GSW_NUM_PORTS; i++)
			if (READ_ONCE(swdev->ports[i].bridge) == bridge)
				break;
		if (i == RALINK_GSW_NUM_PORTS)
			return NOTIFY_DONE;
	} else {
		return NOTIFY_DONE;
	}
	if (!bridge)
		return NOTIFY_DONE;
	fid = READ_ONCE(swdev->ports[i].fid);
	if (!fid)
		return NOTIFY_DONE;

	w = kzalloc(sizeof(*w), GFP_ATOMIC);
	if (!w)
		return notifier_from_errno(-ENOMEM);
	INIT_WORK(&w->work, ralink_gsw_fdb_work);
	w->swdev = swdev;
	w->dev = dev;
	w->bridge = bridge;
	w->fid = fid;
	w->port = i;
	w->generation = READ_ONCE(swdev->generation[fid]);
	w->port_generation = READ_ONCE(swdev->port_generation[i]);
	w->vid = info->vid;
	w->add = event == SWITCHDEV_FDB_ADD_TO_DEVICE;
	w->local = info->is_local;
	ether_addr_copy(w->mac, info->addr);
	dev_hold(dev);
	dev_hold(bridge);

	spin_lock_irqsave(&swdev->work_lock, flags);
	if (!swdev->stopping) {
		queue_work(swdev->fdb_wq, &w->work);
		spin_unlock_irqrestore(&swdev->work_lock, flags);
		return NOTIFY_OK;
	}
	spin_unlock_irqrestore(&swdev->work_lock, flags);
	dev_put(bridge);
	dev_put(dev);
	kfree(w);
	return NOTIFY_DONE;
}

static int ralink_gsw_switchdev_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	int ret;

	rcu_read_lock();
	ret = ralink_gsw_fdb_event(nb, event, ptr);
	rcu_read_unlock();

	return ret;
}

int ralink_gsw_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb,
			struct net_device *dev, struct net_device *filter_dev,
			int *idx)
{
	struct ralink_port *port = netdev_priv(dev);
	struct ralink_fe_priv *fe = port->fe;
	struct ralink_gsw_switchdev *swdev;
	struct ralink_gsw_fdb fdb;
	struct ndo_fdb_dump_context *ctx = (void *)cb->ctx;
	struct nlmsghdr *nlh;
	struct ndmsg *ndm;
	u32 response;
	unsigned int i;
	int err;

	if (!fe->gsw || !fe->gsw->swdev ||
	    !ralink_gsw_port_dev_check(fe, dev))
		return ndo_dflt_fdb_dump(skb, cb, dev, filter_dev, idx);
	swdev = fe->gsw->swdev;
	if (!swdev->ports[port->id].bridge)
		return ndo_dflt_fdb_dump(skb, cb, dev, filter_dev, idx);
	mutex_lock(&swdev->table_mutex);
	if (swdev->table_failed) {
		err = -EIO;
		goto out;
	}
	err = ralink_gsw_fdb_cmd_locked(swdev, RALINK_FDB_START, 0, &response);
	for (i = 0; !err && i < RALINK_FDB_ENTRIES; i++) {
		if (!(response & RALINK_ATC_SEARCH_HIT))
			goto next;
		ralink_gsw_fdb_read_result(fe->gsw, &fdb);
		if (!fdb.status || !(fdb.ports & BIT(port->id)) ||
		    !ralink_gsw_fdb_in_domain_locked(swdev, &fdb,
							swdev->ports[port->id].fid))
			goto next;
		if (*idx < ctx->fdb_idx)
			goto skip;
		nlh = nlmsg_put(skb, NETLINK_CB(cb->skb).portid,
				cb->nlh->nlmsg_seq, RTM_NEWNEIGH,
				sizeof(*ndm), NLM_F_MULTI);
		if (!nlh) {
			err = -EMSGSIZE;
			break;
		}
		ndm = nlmsg_data(nlh);
		memset(ndm, 0, sizeof(*ndm));
		ndm->ndm_family = AF_BRIDGE;
		ndm->ndm_ifindex = dev->ifindex;
		ndm->ndm_state = fdb.status == RALINK_FDB_STATIC ?
				 NUD_NOARP : NUD_REACHABLE;
		ndm->ndm_flags = NTF_SELF;
		if (nla_put(skb, NDA_LLADDR, ETH_ALEN, fdb.mac) ||
		    (fdb.ivl && nla_put_u16(skb, NDA_VLAN, fdb.vid))) {
			nlmsg_cancel(skb, nlh);
			err = -EMSGSIZE;
			break;
		}
		nlmsg_end(skb, nlh);
skip:
		(*idx)++;
next:
		if ((response & RALINK_ATC_SEARCH_END) ||
		    i + 1 == RALINK_FDB_ENTRIES)
			break;
		err = ralink_gsw_fdb_cmd_locked(swdev, RALINK_FDB_NEXT, 0, &response);
	}
out:
	mutex_unlock(&swdev->table_mutex);
	ralink_gsw_vlan_fail_closed(swdev);
	return err;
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
	case SWITCHDEV_ATTR_ID_PORT_STP_STATE: {
		u8 old_state = p->stp_state;

		p->stp_state = info->attr->u.stp_state;

		ralink_gsw_port_stp_state_set(swdev->fe->gsw,
					      port->id, p->stp_state);
		ralink_gsw_update_port_matrices(swdev);

		if ((old_state == BR_STATE_FORWARDING || old_state == BR_STATE_LEARNING) &&
		    p->stp_state != BR_STATE_FORWARDING &&
		    p->stp_state != BR_STATE_LEARNING) {
			int err = ralink_gsw_fdb_fast_age(swdev);

			if (err)
				return notifier_from_errno(err);
		}
		netdev_dbg(ndev, "GSW STP state %u\n", p->stp_state);
		break;
	}
	case SWITCHDEV_ATTR_ID_PORT_PRE_BRIDGE_FLAGS:
		if (info->attr->u.brport_flags.mask & ~BR_LEARNING)
			return notifier_from_errno(-EINVAL);
		break;
	case SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS:
		if (info->attr->u.brport_flags.mask & BR_LEARNING) {
			bool learning = info->attr->u.brport_flags.val & BR_LEARNING;

			ralink_gsw_port_set_learning(swdev->fe->gsw, port->id,
						     learning);
			if (!learning) {
				int err = ralink_gsw_fdb_fast_age(swdev);

				if (err)
					return notifier_from_errno(err);
			}
		}
		break;
	default:
		return NOTIFY_DONE;
	}

	info->handled = true;

	return NOTIFY_OK;
}

void ralink_gsw_switchdev_quiesce(struct ralink_fe_priv *priv)
{
	struct ralink_gsw_switchdev *swdev;
	unsigned long flags;

	if (!priv->gsw || !priv->gsw->swdev)
		return;
	swdev = priv->gsw->swdev;
	spin_lock_irqsave(&swdev->work_lock, flags);
	if (swdev->stopping) {
		spin_unlock_irqrestore(&swdev->work_lock, flags);
		return;
	}
	swdev->stopping = true;
	spin_unlock_irqrestore(&swdev->work_lock, flags);
	destroy_workqueue(swdev->fdb_wq);
}

static void ralink_gsw_switchdev_exit(void *data)
{
	struct ralink_gsw_switchdev *swdev = data;

	ralink_gsw_switchdev_quiesce(swdev->fe);
	unregister_netdevice_notifier(&swdev->netdevice_nb);
	unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
	unregister_switchdev_notifier(&swdev->switchdev_nb);
	swdev->fe->gsw->swdev = NULL;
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
	spin_lock_init(&swdev->work_lock);
	swdev->fdb_wq = alloc_ordered_workqueue("ralink-gsw-fdb", 0);
	if (!swdev->fdb_wq)
		return -ENOMEM;

	mutex_lock(&swdev->table_mutex);
	err = ralink_gsw_fdb_cmd_locked(swdev, RALINK_FDB_FLUSH, 0, NULL);
	mutex_unlock(&swdev->table_mutex);
	if (err)
		goto err_wq;
	swdev->netdevice_nb.notifier_call = ralink_gsw_netdevice_event;
	swdev->switchdev_nb.notifier_call = ralink_gsw_switchdev_event;
	swdev->blocking_nb.notifier_call = ralink_gsw_switchdev_blocking_event;

	err = register_switchdev_notifier(&swdev->switchdev_nb);
	if (err)
		goto err_wq;

	err = register_switchdev_blocking_notifier(&swdev->blocking_nb);
	if (err)
		goto err_switchdev;

	err = register_netdevice_notifier(&swdev->netdevice_nb);
	if (err)
		goto err_blocking;

	priv->gsw->swdev = swdev;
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
err_wq:
	destroy_workqueue(swdev->fdb_wq);

	return err;
}
