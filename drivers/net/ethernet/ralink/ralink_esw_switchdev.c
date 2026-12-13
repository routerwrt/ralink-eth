// SPDX-License-Identifier: GPL-2.0
/*
 * RT305x ESW bridge, access VLAN and FDB offload.
 *
 * The private per-port VLANs are permanent directed TX destinations.
 * Shared VLAN slots describe hardware forwarding domains. The RT305x
 * has per-port egress untagging; trunks retain software bridging.
 */
#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/netlink.h>
#include <net/rtnetlink.h>
#include <net/switchdev.h>

#include "ralink_fe.h"
#include "ralink_esw.h"

struct ralink_esw_bridge_port {
	struct net_device *bridge;
	DECLARE_BITMAP(vlans, VLAN_N_VID);
	u16 pvid;
	u16 proto;
	u8 stp_state;
	bool learning;
	bool filtering;
	bool pvid_untagged;
	bool offloaded;
};

struct ralink_esw_domain {
	struct net_device *bridge;
	u16 vid;
	u8 members;
	bool filtering;
};

struct ralink_esw_fdb {
	struct list_head list;
	struct net_device *bridge;
	int ifindex;
	u8 mac[ETH_ALEN];
	u16 vid;
	u8 port;
	bool local;
	bool offloaded;
};

struct ralink_esw_switchdev {
	struct ralink_fe_priv *fe;
	struct notifier_block netdevice_nb;
	struct notifier_block blocking_nb;
	struct notifier_block fdb_nb;
	struct ralink_esw_bridge_port ports[RALINK_ESW_CPU_PORT];
	struct ralink_esw_domain domains[RALINK_ESW_NUM_VLANS];
	struct list_head fdb;
	struct mutex table_lock;
	struct workqueue_struct *fdb_wq;
	spinlock_t work_lock;
	unsigned int generation[RALINK_ESW_CPU_PORT];
	unsigned int fdb_count;
	bool stopping;
	bool replaying;
	bool table_failed;
};

struct ralink_esw_fdb_work {
	struct work_struct work;
	struct ralink_esw_switchdev *swdev;
	struct net_device *bridge;
	struct net_device *dev;
	u8 mac[ETH_ALEN];
	u16 vid;
	u8 port;
	unsigned int generation;
	bool add;
	bool local;
};

struct ralink_esw_atu_entry {
	u8 mac[ETH_ALEN];
	u16 hash;
	u8 slot;
	u8 ports;
	u8 age;
	bool mc;
};

static int ralink_esw_atu_idle(struct ralink_esw *esw)
{
	u32 val;

	return readl_poll_timeout(esw->base + RALINK_ESW_WMAD0, val,
				 val & RALINK_ESW_WMAD0_AT_CFG_IDLE,
				 1, RALINK_ESW_ATU_TIMEOUT_US);
}

/* Read one search result, including the final valid entry at table end. */
static int ralink_esw_atu_next(struct ralink_esw *esw,
			       struct ralink_esw_atu_entry *e,
			       bool first, bool *end)
{
	u32 ats, word1, word2, cmd;
	int err;

	if (first) {
		err = ralink_esw_atu_idle(esw);
		if (err)
			return err;
	}

	cmd = first ? RALINK_ESW_ATS_BEGIN_SEARCH_ADDR :
		      RALINK_ESW_ATS_SEARCH_NEXT_ADDR;
	readl_relaxed(esw->base + RALINK_ESW_ATS0);
	writel_relaxed(cmd, esw->base + RALINK_ESW_ATS);
	err = readl_poll_timeout(esw->base + RALINK_ESW_ATS0, ats,
				 ats & (RALINK_ESW_ATS0_SEARCH_RDY |
					RALINK_ESW_ATS0_AT_TABLE_END),
				 1, RALINK_ESW_ATU_TIMEOUT_US);
	if (err)
		return err;

	*end = ats & RALINK_ESW_ATS0_AT_TABLE_END;
	if (!(ats & RALINK_ESW_ATS0_SEARCH_RDY) ||
	    !(ats & RALINK_ESW_ATS0_R_AGE_FIELD))
		return 0;

	e->hash = FIELD_GET(RALINK_ESW_ATS0_HASH_ADD_LU, ats);
	e->slot = FIELD_GET(RALINK_ESW_ATS0_R_VID, ats);
	e->ports = FIELD_GET(RALINK_ESW_ATS0_R_PORT_MAP, ats);
	e->age = FIELD_GET(RALINK_ESW_ATS0_R_AGE_FIELD, ats);
	e->mc = ats & RALINK_ESW_ATS0_R_MC_INGRESS;
	word1 = readl_relaxed(esw->base + RALINK_ESW_ATS1);
	word2 = readl_relaxed(esw->base + RALINK_ESW_ATS2);
	e->mac[0] = word2 >> 24;
	e->mac[1] = word2 >> 16;
	e->mac[2] = word2 >> 8;
	e->mac[3] = word2;
	e->mac[4] = word1 >> 8;
	e->mac[5] = word1;

	return 1;
}

static int ralink_esw_atu_write(struct ralink_esw *esw,
				const struct ralink_esw_atu_entry *e)
{
	const u8 *mac = e->mac;
	u32 val;
	int err;

	err = ralink_esw_atu_idle(esw);
	if (err)
		return err;

	val = FIELD_PREP(RALINK_ESW_WMAD0_HASH_ADD_CFG, e->hash) |
	      FIELD_PREP(RALINK_ESW_WMAD0_W_INDEX, e->slot) |
	      FIELD_PREP(RALINK_ESW_WMAD0_W_PORT_MAP, e->ports) |
	      FIELD_PREP(RALINK_ESW_WMAD0_W_AGE_FIELD, e->age) |
	      RALINK_ESW_WMAD0_W_MAC_CMD;
	if (e->mc)
		val |= RALINK_ESW_WMAD0_W_MC_INGRESS;

	writel_relaxed(((u32)mac[4] << 8) | mac[5],
		       esw->base + RALINK_ESW_WMAD1);
	writel_relaxed(((u32)mac[0] << 24) | ((u32)mac[1] << 16) |
		       ((u32)mac[2] << 8) | mac[3],
		       esw->base + RALINK_ESW_WMAD2);
	writel(val, esw->base + RALINK_ESW_WMAD0);
	err = readl_poll_timeout(esw->base + RALINK_ESW_WMAD0, val,
				 val & RALINK_ESW_WMAD0_W_MAC_DONE,
				 1, RALINK_ESW_ATU_TIMEOUT_US);
	readl_relaxed(esw->base + RALINK_ESW_WMAD0);

	return err;
}

/* ATU keys contain a VLAN slot index. Flush before recycling that slot. */
static int ralink_esw_atu_flush_slot(struct ralink_esw *esw, u8 slot)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(500);
	struct ralink_esw_atu_entry e;
	unsigned int removed, scanned;
	bool end;
	int ret;

	for (removed = 0; removed <= RALINK_ESW_ATU_HASH_MASK + 1; removed++) {
		for (scanned = 0; scanned <= RALINK_ESW_ATU_HASH_MASK + 1;
		     scanned++) {
			if (time_after(jiffies, deadline))
				return -ETIMEDOUT;

			ret = ralink_esw_atu_next(esw, &e, !scanned, &end);
			if (ret < 0)
				return ret;
			if (ret && e.slot == slot)
				break;
			if (end)
				return 0;
		}
		if (scanned > RALINK_ESW_ATU_HASH_MASK + 1)
			return -EIO;

		e.ports = 0;
		e.age = RALINK_ESW_ATU_AGE_INVALID;
		ret = ralink_esw_atu_write(esw, &e);
		if (ret)
			return ret;
		/* A delete invalidates the search cursor. */
	}

	return -EIO;
}

/* The old ESW uses a direct 10-bit MAC hash for software ATU writes. */
static int ralink_esw_fdb_write(struct ralink_esw *esw, u8 slot,
			       const u8 *mac, u8 ports, bool add)
{
	struct ralink_esw_atu_entry e;
	u16 hash = ((mac[4] & 3) << 8) | mac[5];
	bool busy = false, found = false, end;
	int ret, i;

	/* Never guess a hash if the boot/reset configuration differs. */
	if (readl_relaxed(esw->base + RALINK_ESW_SGC) &
	    RALINK_ESW_SGC_ADDR_HASH_ALG)
		return -EOPNOTSUPP;

	for (i = 0; i <= RALINK_ESW_ATU_HASH_MASK + 1; i++) {
		ret = ralink_esw_atu_next(esw, &e, !i, &end);
		if (ret < 0)
			return ret;
		if (ret) {
			if (e.hash == hash)
				busy = true;
			if (e.slot == slot && !e.mc &&
			    ether_addr_equal(e.mac, mac)) {
				if (!add && (e.age != RALINK_ESW_ATU_AGE_STATIC ||
					     e.ports != ports))
					return 0;
				hash = e.hash;
				found = true;
				break;
			}
		}
		if (end)
			break;
	}
	if (i > RALINK_ESW_ATU_HASH_MASK + 1)
		return -EIO;
	if (!found && (!add || busy))
		return add ? -ENOSPC : 0;

	e.hash = hash;
	e.slot = slot;
	e.ports = add ? ports : 0;
	e.age = add ? RALINK_ESW_ATU_AGE_STATIC : RALINK_ESW_ATU_AGE_INVALID;
	e.mc = false;
	ether_addr_copy(e.mac, mac);

	return ralink_esw_atu_write(esw, &e);
}

static void ralink_esw_port_learning(struct ralink_esw *esw, int id,
				    bool enable)
{
	u32 mask = RALINK_ESW_POC1_DIS_LRNING_BIT(id);

	ralink_esw_rmw(esw, RALINK_ESW_POC1, mask, enable ? 0 : mask);
}

static void ralink_esw_port_filtering(struct ralink_esw *esw, int id,
				      bool enable)
{
	u32 mask = RALINK_ESW_PFC1_EN_VLAN_BIT(id);

	ralink_esw_rmw(esw, RALINK_ESW_PFC1, mask, enable ? mask : 0);
	mask = RALINK_ESW_SGC2_DOUBLE_TAG_EN_BIT(id);
	ralink_esw_rmw(esw, RALINK_ESW_SGC2, mask, enable ? 0 : mask);
}

static void ralink_esw_port_isolate(struct ralink_esw *esw, int id)
{
	ralink_esw_port_learning(esw, id, false);
	ralink_esw_port_filtering(esw, id, false);
	ralink_esw_port_pvid_set(esw, id, RALINK_ESW_PORT_VID(id));
	WRITE_ONCE(esw->bridge_vid[id], 0);
}

static void ralink_esw_learning_restore(struct ralink_esw_switchdev *swdev)
{
	struct ralink_esw *esw = swdev->fe->esw;
	int i;

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++) {
		if (esw->user_port_mask & BIT(i))
			ralink_esw_port_learning(esw, i,
				swdev->ports[i].learning &&
				READ_ONCE(esw->bridge_vid[i]) != 0);
	}
}

static void ralink_esw_learning_disable(struct ralink_esw *esw)
{
	ralink_esw_rmw(esw, RALINK_ESW_POC1,
		       RALINK_ESW_POC1_DIS_LRNING,
		       RALINK_ESW_POC1_DIS_LRNING);
}

/* All dynamic slots can be disconnected without touching directed TX. */
static void ralink_esw_bridge_fail(struct ralink_esw_switchdev *swdev,
				   int err)
{
	struct ralink_esw *esw = swdev->fe->esw;
	int i;

	if (swdev->table_failed)
		return;
	swdev->table_failed = true;

	for (i = 0; i < RALINK_ESW_NUM_VLANS; i++)
		if (!(esw->user_port_mask & BIT(i)))
			ralink_esw_vlan_write(esw, i, 0, 0);

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++)
		if (esw->user_port_mask & BIT(i))
			ralink_esw_port_isolate(esw, i);

	memset(swdev->domains, 0, sizeof(swdev->domains));
	dev_warn(esw->dev, "ESW table error %d; hardware bridge disabled\n", err);
}

/*
 * RT305x has one egress tag policy per port. With fixed private TX slots
 * only access VLANs can safely share a hardware forwarding domain.
 * If any port needs a trunk/hybrid, keep the whole bridge in software.
 */
static bool ralink_esw_bridge_eligible(struct ralink_esw_switchdev *swdev,
				       struct net_device *bridge)
{
	int i;

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++) {
		struct ralink_esw_bridge_port *p = &swdev->ports[i];

		if (p->bridge != bridge || !p->offloaded || !p->filtering)
			continue;
		if (p->proto != ETH_P_8021Q)
			return false;
		if (bitmap_empty(p->vlans, VLAN_N_VID))
			continue;
		if (!p->pvid || p->pvid >= RALINK_ESW_PRIVATE_VID_MIN ||
		    !test_bit(p->pvid, p->vlans) ||
		    !p->pvid_untagged ||
		    bitmap_weight(p->vlans, VLAN_N_VID) != 1)
			return false;
	}

	return true;
}

static void ralink_esw_plan(struct ralink_esw_switchdev *swdev,
			    struct ralink_esw_domain *domains,
			    unsigned long blocked)
{
	struct ralink_esw *esw = swdev->fe->esw;
	int i, j, k, slot;
	unsigned long seen = 0;

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++) {
		struct net_device *bridge = swdev->ports[i].bridge;

		if (!bridge || (seen & BIT(i)))
			continue;
		for (j = i; j < RALINK_ESW_CPU_PORT; j++)
			if (swdev->ports[j].bridge == bridge)
				seen |= BIT(j);
		if ((blocked & BIT(i)) ||
		    !ralink_esw_bridge_eligible(swdev, bridge))
			continue;

		for (j = i; j < RALINK_ESW_CPU_PORT; j++) {
			struct ralink_esw_bridge_port *p = &swdev->ports[j];
			u16 vid;

			if (p->bridge != bridge || !p->offloaded ||
			    p->stp_state != BR_STATE_FORWARDING)
				continue;
			if (p->filtering && !p->pvid)
				continue;

			vid = p->filtering ? p->pvid : RALINK_ESW_BRIDGE_VID(i);
			slot = -1;
			for (k = 0; k < RALINK_ESW_NUM_VLANS; k++) {
				if (esw->user_port_mask & BIT(k))
					continue;
				if (!domains[k].bridge) {
					if (slot < 0)
						slot = k;
					continue;
				}
				if (domains[k].vid != vid)
					continue;
				/* No FID field: a real VID cannot span bridges. */
				if (domains[k].bridge != bridge)
					goto fallback;
				slot = k;
				break;
			}
			if (slot < 0)
				goto fallback;
			domains[slot].bridge = bridge;
			domains[slot].vid = vid;
			domains[slot].members |= BIT(j);
			domains[slot].filtering = p->filtering;
		}
		continue;

fallback:
		for (k = 0; k < RALINK_ESW_NUM_VLANS; k++)
			if (domains[k].bridge == bridge)
				memset(&domains[k], 0, sizeof(domains[k]));
	}
}

static int ralink_esw_fdb_program(struct ralink_esw_switchdev *swdev,
				  const struct ralink_esw_fdb *fdb, bool add)
{
	struct ralink_esw *esw = swdev->fe->esw;
	int i, err;

	for (i = 0; i < RALINK_ESW_NUM_VLANS; i++) {
		struct ralink_esw_domain *d = &swdev->domains[i];
		u8 ports;

		if (d->bridge != fdb->bridge)
			continue;
		if (d->filtering ? d->vid != fdb->vid : fdb->vid != 0)
			continue;

		/* If STP blocks this destination, let Linux enforce STP. */
		ports = fdb->port == esw->cpu_port ||
			!(d->members & BIT(fdb->port)) ?
			BIT(esw->cpu_port) : BIT(fdb->port);
		err = ralink_esw_fdb_write(esw, i, fdb->mac, ports, add);
		if (err)
			return err;
	}

	return 0;
}

static void ralink_esw_fdb_notify(struct ralink_esw_switchdev *swdev,
				  struct ralink_esw_fdb *fdb, bool enabled)
{
	struct switchdev_notifier_fdb_info info = {};
	struct ralink_port *port;

	if (fdb->local || fdb->port >= RALINK_ESW_CPU_PORT ||
	    fdb->offloaded == enabled)
		return;
	port = swdev->fe->ports[fdb->port];
	if (!port || port->ndev->ifindex != fdb->ifindex)
		return;

	fdb->offloaded = enabled;
	info.addr = fdb->mac;
	info.vid = fdb->vid;
	info.offloaded = enabled;
	call_switchdev_notifiers(SWITCHDEV_FDB_OFFLOADED, port->ndev,
				 &info.info, NULL);
}

static void ralink_esw_fdb_notify_all(struct ralink_esw_switchdev *swdev)
{
	struct ralink_esw_fdb *fdb;
	int i;

	list_for_each_entry(fdb, &swdev->fdb, list) {
		bool enabled = false;

		for (i = 0; i < RALINK_ESW_NUM_VLANS; i++) {
			struct ralink_esw_domain *d = &swdev->domains[i];

			if (d->bridge == fdb->bridge &&
			    (d->filtering ? d->vid == fdb->vid : !fdb->vid) &&
			    (d->members & BIT(fdb->port))) {
				enabled = true;
				break;
			}
		}
		ralink_esw_fdb_notify(swdev, fdb, enabled);
	}
}

/* RTNL serializes bridge state; table_lock also excludes FDB dumps. */
static void ralink_esw_bridge_update(struct ralink_esw_switchdev *swdev,
				     bool force)
{
	struct ralink_esw_domain next[RALINK_ESW_NUM_VLANS];
	unsigned long blocked = 0;
	struct ralink_esw *esw = swdev->fe->esw;
	struct ralink_esw_fdb *fdb;
	int i, j, err;

	ASSERT_RTNL();
	if (swdev->replaying || swdev->table_failed)
		return;

	mutex_lock(&swdev->table_lock);
retry:
	memset(next, 0, sizeof(next));
	ralink_esw_plan(swdev, next, blocked);
	if (!force && !memcmp(next, swdev->domains, sizeof(next))) {
		ralink_esw_learning_restore(swdev);
		goto out;
	}

	ralink_esw_learning_disable(esw);
	/* Disconnect old domains before changing PVIDs or recycling slots. */
	for (i = 0; i < RALINK_ESW_NUM_VLANS; i++)
		if (swdev->domains[i].bridge)
			ralink_esw_vlan_write(esw, i, swdev->domains[i].vid, 0);
	for (i = 0; i < RALINK_ESW_CPU_PORT; i++)
		if (esw->user_port_mask & BIT(i))
			ralink_esw_port_isolate(esw, i);

	for (i = 0; i < RALINK_ESW_NUM_VLANS; i++) {
		if (!swdev->domains[i].bridge && !next[i].bridge)
			continue;
		err = ralink_esw_atu_flush_slot(esw, i);
		if (err)
			goto fail;
		ralink_esw_vlan_write(esw, i, next[i].vid, 0);
	}
	memcpy(swdev->domains, next, sizeof(next));

	/* Restore configured entries before allowing hardware forwarding. */
	list_for_each_entry(fdb, &swdev->fdb, list) {
		err = ralink_esw_fdb_program(swdev, fdb, true);
		if (err == -ENOSPC) {
			/* The direct hash cannot represent both static entries.
			 * Isolate only this bridge, not the whole switch.
			 */
			for (i = 0; i < RALINK_ESW_CPU_PORT; i++)
				if (swdev->ports[i].bridge == fdb->bridge)
					blocked |= BIT(i);
			dev_dbg(esw->dev, "ESW FDB hash conflict on %s, software bridge\n",
				fdb->bridge->name);
			force = true;
			goto retry;
		}
		if (err)
			goto fail;
	}
	for (i = 0; i < RALINK_ESW_NUM_VLANS; i++) {
		struct ralink_esw_domain *d = &next[i];

		if (!d->bridge)
			continue;
		for (j = 0; j < RALINK_ESW_CPU_PORT; j++) {
			if (!(d->members & BIT(j)))
				continue;
			ralink_esw_port_pvid_set(esw, j, d->vid);
			WRITE_ONCE(esw->bridge_vid[j], d->vid);
			ralink_esw_port_filtering(esw, j, d->filtering);
		}
		/* Only now may traffic leave this domain in hardware. */
		ralink_esw_vlan_write(esw, i, d->vid,
				      d->members | BIT(esw->cpu_port));
	}
	ralink_esw_learning_restore(swdev);
	goto out;
fail:
	ralink_esw_bridge_fail(swdev, err);
out:
	ralink_esw_fdb_notify_all(swdev);
	mutex_unlock(&swdev->table_lock);
}

static void ralink_esw_fdb_free(struct ralink_esw_switchdev *swdev,
			       struct ralink_esw_fdb *fdb)
{
	list_del(&fdb->list);
	kfree(fdb);
	swdev->fdb_count--;
}

/*
 * User/local entries survive VLAN slot changes. Learned entries age
 * in the ESW and are exposed through ndo_fdb_dump.
 */
static void ralink_esw_fdb_work(struct work_struct *work)
{
	struct ralink_esw_fdb_work *w =
		container_of(work, struct ralink_esw_fdb_work, work);
	struct ralink_esw_switchdev *swdev = w->swdev;
	struct ralink_esw *esw = swdev->fe->esw;
	struct ralink_esw_fdb *fdb, *match = NULL;
	int i, err = 0;

	rtnl_lock();
	if (READ_ONCE(swdev->stopping) || swdev->table_failed)
		goto out;
	if (w->port < RALINK_ESW_CPU_PORT &&
	    (w->generation != swdev->generation[w->port] ||
	     swdev->ports[w->port].bridge != w->bridge))
		goto out;
	if (w->add && w->port == RALINK_ESW_CPU_PORT &&
	    w->dev != w->bridge &&
	    netdev_master_upper_dev_get(w->dev) != w->bridge)
		goto out;

	for (i = 0; i < RALINK_ESW_CPU_PORT; i++)
		if (swdev->ports[i].bridge == w->bridge)
			break;
	if (i == RALINK_ESW_CPU_PORT)
		goto out;

	list_for_each_entry(fdb, &swdev->fdb, list) {
		if (fdb->bridge == w->bridge && fdb->vid == w->vid &&
		    ether_addr_equal(fdb->mac, w->mac)) {
			match = fdb;
			break;
		}
	}
	mutex_lock(&swdev->table_lock);
	ralink_esw_learning_disable(esw);
	if (w->add) {
		if (!match) {
			if (swdev->fdb_count >= RALINK_ESW_ATU_HASH_MASK + 1) {
				err = -E2BIG;
				goto done;
			}
			match = kzalloc(sizeof(*match), GFP_KERNEL);
			if (!match) {
				err = -ENOMEM;
				goto done;
			}
			match->bridge = w->bridge;
			match->ifindex = w->dev->ifindex;
			match->vid = w->vid;
			ether_addr_copy(match->mac, w->mac);
			list_add_tail(&match->list, &swdev->fdb);
			swdev->fdb_count++;
		} else if (match->ifindex != w->dev->ifindex) {
			ralink_esw_fdb_notify(swdev, match, false);
		}
		match->ifindex = w->dev->ifindex;
		match->local = w->local;
		match->port = w->local ? esw->cpu_port : w->port;
		err = ralink_esw_fdb_program(swdev, match, true);
	} else if (match && match->ifindex == w->dev->ifindex) {
		err = ralink_esw_fdb_program(swdev, match, false);
		ralink_esw_fdb_notify(swdev, match, false);
		ralink_esw_fdb_free(swdev, match);
	}
done:
	if (err && err != -ENOSPC)
		ralink_esw_bridge_fail(swdev, err);
	else if (!err)
		ralink_esw_learning_restore(swdev);
	if (err != -ENOSPC)
		ralink_esw_fdb_notify_all(swdev);
	mutex_unlock(&swdev->table_lock);
	/* A delete can make a previously conflicting bridge eligible again. */
	if (err == -ENOSPC || !w->add)
		ralink_esw_bridge_update(swdev, err == -ENOSPC);
out:
	rtnl_unlock();
	dev_put(w->dev);
	dev_put(w->bridge);
	kfree(w);
}

static int ralink_esw_fdb_event(struct notifier_block *nb,
			       unsigned long event, void *ptr)
{
	struct ralink_esw_switchdev *swdev =
		container_of(nb, struct ralink_esw_switchdev, fdb_nb);
	struct switchdev_notifier_fdb_info *info = ptr;
	struct net_device *dev = switchdev_notifier_info_to_dev(ptr);
	struct ralink_esw_fdb_work *w;
	struct net_device *bridge;
	struct ralink_port *port;
	unsigned long flags;
	int i, id = RALINK_ESW_CPU_PORT;

	if (event != SWITCHDEV_FDB_ADD_TO_DEVICE &&
	    event != SWITCHDEV_FDB_DEL_TO_DEVICE)
		return NOTIFY_DONE;
	if (READ_ONCE(swdev->stopping) || READ_ONCE(swdev->table_failed) ||
	    (!info->added_by_user && !info->is_local) ||
	    !is_valid_ether_addr(info->addr))
		return NOTIFY_DONE;
	if (info->info.ctx && event == SWITCHDEV_FDB_DEL_TO_DEVICE)
		return NOTIFY_DONE;

	rcu_read_lock();
	port = ralink_fe_find_port(swdev->fe, dev);
	if (port && port->id < RALINK_ESW_CPU_PORT) {
		if (info->info.ctx && info->info.ctx != port)
			goto ignore;
		id = port->id;
		bridge = READ_ONCE(swdev->ports[id].bridge);
	} else if (netif_is_bridge_master(dev) && info->is_local) {
		bridge = dev;
	} else {
		/* A static destination on a software-only bridge port is CPU. */
		bridge = netdev_master_upper_dev_get_rcu(dev);
	}
	if (!bridge)
		goto ignore;
	for (i = 0; i < RALINK_ESW_CPU_PORT; i++)
		if (READ_ONCE(swdev->ports[i].bridge) == bridge)
			break;
	if (i == RALINK_ESW_CPU_PORT)
		goto ignore;

	w = kzalloc(sizeof(*w), GFP_ATOMIC);
	if (!w) {
		rcu_read_unlock();
		return notifier_from_errno(-ENOMEM);
	}
	INIT_WORK(&w->work, ralink_esw_fdb_work);
	w->swdev = swdev;
	w->dev = dev;
	w->bridge = bridge;
	w->vid = info->vid;
	w->port = id;
	if (id < RALINK_ESW_CPU_PORT)
		w->generation = READ_ONCE(swdev->generation[id]);
	w->add = event == SWITCHDEV_FDB_ADD_TO_DEVICE;
	w->local = info->is_local;
	ether_addr_copy(w->mac, info->addr);
	dev_hold(bridge);
	dev_hold(dev);
	rcu_read_unlock();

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
ignore:
	rcu_read_unlock();
	return NOTIFY_DONE;
}

static int ralink_esw_bridge_join(struct ralink_esw_switchdev *swdev,
				  struct ralink_port *port,
				  struct net_device *bridge,
				  struct netlink_ext_ack *extack)
{
	struct ralink_esw_bridge_port *p = &swdev->ports[port->id];
	int err;

	if (p->bridge)
		return 0;

	switchdev_deferred_process();
	p->bridge = bridge;
	p->stp_state = br_port_get_stp_state(port->ndev);
	p->learning = br_port_flag_is_set(port->ndev, BR_LEARNING);
	p->filtering = br_vlan_enabled(bridge);
	if (br_vlan_get_proto(bridge, &p->proto))
		p->proto = ETH_P_8021Q;

	/* Replay VLAN state and queue existing local/static FDB entries. */
	p->offloaded = true;
	swdev->replaying = true;
	err = switchdev_bridge_port_offload(port->ndev, port->ndev, port,
					    &swdev->fdb_nb, &swdev->blocking_nb,
					    false, extack);
	swdev->replaying = false;
	if (err) {
		swdev->generation[port->id]++;
		memset(p, 0, sizeof(*p));
		return err;
	}

	ralink_esw_bridge_update(swdev, false);
	ralink_fe_port_set_tx_profile(port, RA_TX_BRIDGED);
	ralink_fe_port_set_queues(port, true);

	return 0;
}

static void ralink_esw_bridge_leave(struct ralink_esw_switchdev *swdev,
				    struct ralink_port *port)
{
	struct ralink_esw_bridge_port *p = &swdev->ports[port->id];
	struct net_device *bridge = p->bridge;
	struct ralink_esw_fdb *fdb, *tmp;
	bool last = true, removed = false;
	int i;

	if (!bridge)
		return;

	swdev->generation[port->id]++;
	p->offloaded = false;
	for (i = 0; i < RALINK_ESW_CPU_PORT; i++)
		if (i != port->id && swdev->ports[i].bridge == bridge)
			last = false;

	list_for_each_entry_safe(fdb, tmp, &swdev->fdb, list) {
		if (fdb->bridge == bridge &&
		    (last || fdb->ifindex == port->ndev->ifindex)) {
			ralink_esw_fdb_notify(swdev, fdb, false);
			ralink_esw_fdb_free(swdev, fdb);
			removed = true;
		}
	}

	/* Disconnect hardware before dropping the bridge's offload context. */
	ralink_esw_bridge_update(swdev, removed);
	swdev->replaying = true;
	switchdev_bridge_port_unoffload(port->ndev, port, &swdev->fdb_nb,
					&swdev->blocking_nb);
	swdev->replaying = false;
	memset(p, 0, sizeof(*p));
	ralink_fe_port_set_tx_profile(port, RA_TX_STANDALONE);
	ralink_fe_port_set_queues(port, false);
}

static int ralink_esw_netdevice_event(struct notifier_block *nb,
				      unsigned long event, void *ptr)
{
	struct ralink_esw_switchdev *swdev =
		container_of(nb, struct ralink_esw_switchdev, netdevice_nb);
	struct netdev_notifier_changeupper_info *info = ptr;
	struct net_device *ndev;
	struct ralink_port *port;
	int err = 0;

	if (event != NETDEV_CHANGEUPPER && event != NETDEV_PRECHANGEUPPER)
		return NOTIFY_DONE;

	ndev = netdev_notifier_info_to_dev(ptr);
	port = ralink_fe_find_port(swdev->fe, ndev);
	if (!netif_is_bridge_master(info->upper_dev))
		return NOTIFY_DONE;
	if (!port) {
		struct ralink_esw_fdb *fdb, *tmp;
		bool removed = false;

		if (event != NETDEV_PRECHANGEUPPER || info->linking)
			return NOTIFY_DONE;
		list_for_each_entry_safe(fdb, tmp, &swdev->fdb, list) {
			if (fdb->bridge == info->upper_dev &&
			    fdb->ifindex == ndev->ifindex) {
				ralink_esw_fdb_free(swdev, fdb);
				removed = true;
			}
		}
		if (removed)
			ralink_esw_bridge_update(swdev, true);
		return NOTIFY_DONE;
	}
	if (port->id >= RALINK_ESW_CPU_PORT ||
	    !(swdev->fe->esw->user_port_mask & BIT(port->id)))
		return NOTIFY_DONE;

	if (event == NETDEV_CHANGEUPPER && info->linking)
		err = ralink_esw_bridge_join(swdev, port, info->upper_dev,
					     netdev_notifier_info_to_extack(ptr));
	else if (event == NETDEV_PRECHANGEUPPER && !info->linking)
		ralink_esw_bridge_leave(swdev, port);

	return notifier_from_errno(err);
}

static int ralink_esw_vlan_event(struct ralink_esw_switchdev *swdev,
				 unsigned long event,
				 struct switchdev_notifier_port_obj_info *info)
{
	const struct switchdev_obj *obj = info->obj;
	const struct switchdev_obj_port_vlan *vlan;
	struct ralink_port *port;
	struct ralink_esw_bridge_port *p;
	u16 vid;
	int i;

	if (obj->id != SWITCHDEV_OBJ_ID_PORT_VLAN)
		return NOTIFY_DONE;

	vlan = SWITCHDEV_OBJ_PORT_VLAN(obj);
	vid = vlan->vid;
	if (vid >= VLAN_N_VID)
		return notifier_from_errno(-EINVAL);
	if (netif_is_bridge_master(obj->orig_dev)) {
		for (i = 0; i < RALINK_ESW_CPU_PORT; i++)
			if (swdev->ports[i].bridge == obj->orig_dev)
				break;
		if (i == RALINK_ESW_CPU_PORT)
			return NOTIFY_DONE;
		/* CPU is always tagged; Linux owns the bridge's self VLANs. */
		if (vid >= RALINK_ESW_PRIVATE_VID_MIN &&
		    event == SWITCHDEV_PORT_OBJ_ADD)
			goto reserved;
		info->handled = true;
		return NOTIFY_OK;
	}

	port = ralink_fe_find_port(swdev->fe, obj->orig_dev);
	if (!port || port->id >= RALINK_ESW_CPU_PORT)
		return NOTIFY_DONE;
	p = &swdev->ports[port->id];
	if (!p->bridge || (info->info.ctx && info->info.ctx != port))
		return NOTIFY_DONE;

	info->handled = true;
	if (event == SWITCHDEV_PORT_OBJ_ADD) {
		if (vid >= RALINK_ESW_PRIVATE_VID_MIN)
			goto reserved;
		set_bit(vid, p->vlans);
		if (vlan->flags & BRIDGE_VLAN_INFO_PVID) {
			p->pvid = vid;
			p->pvid_untagged = vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED;
		} else if (p->pvid == vid) {
			p->pvid = 0;
			p->pvid_untagged = false;
		}
	} else {
		clear_bit(vid, p->vlans);
		if (p->pvid == vid) {
			p->pvid = 0;
			p->pvid_untagged = false;
		}
	}
	ralink_esw_bridge_update(swdev, false);
	return NOTIFY_OK;

reserved:
	NL_SET_ERR_MSG_MOD(info->info.extack,
			   "ESW VIDs 4080-4094 are reserved for port steering");
	return notifier_from_errno(-EINVAL);
}

static int ralink_esw_switchdev_event(struct notifier_block *nb,
				    unsigned long event, void *ptr)
{
	struct ralink_esw_switchdev *swdev =
		container_of(nb, struct ralink_esw_switchdev, blocking_nb);
	struct switchdev_notifier_port_attr_info *info = ptr;
	struct ralink_esw_bridge_port *p;
	struct ralink_port *port;
	const struct switchdev_attr *attr;
	int i;

	if (event == SWITCHDEV_PORT_OBJ_ADD || event == SWITCHDEV_PORT_OBJ_DEL)
		return ralink_esw_vlan_event(swdev, event, ptr);
	if (event != SWITCHDEV_PORT_ATTR_SET)
		return NOTIFY_DONE;

	attr = info->attr;
	if (attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING ||
	    attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_PROTOCOL) {
		for (i = 0; i < RALINK_ESW_CPU_PORT; i++) {
			p = &swdev->ports[i];
			if (p->bridge != attr->orig_dev)
				continue;

			if (attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING)
				p->filtering = attr->u.vlan_filtering;
			else
				p->proto = attr->u.vlan_protocol;
			info->handled = true;
		}
		if (!info->handled)
			return NOTIFY_DONE;

		ralink_esw_bridge_update(swdev, false);
		return NOTIFY_OK;
	}

	port = ralink_fe_find_port(swdev->fe, switchdev_notifier_info_to_dev(ptr));
	if (!port || port->id >= RALINK_ESW_CPU_PORT)
		return NOTIFY_DONE;

	p = &swdev->ports[port->id];
	if (!p->bridge)
		return NOTIFY_DONE;

	switch (attr->id) {
	case SWITCHDEV_ATTR_ID_PORT_STP_STATE:
		p->stp_state = attr->u.stp_state;
		ralink_esw_bridge_update(swdev, false);
		break;
	case SWITCHDEV_ATTR_ID_PORT_PRE_BRIDGE_FLAGS:
		if (attr->u.brport_flags.mask & ~BR_LEARNING) {
			NL_SET_ERR_MSG_MOD(info->info.extack,
					   "Only ESW bridge learning flag is supported");
			return notifier_from_errno(-EINVAL);
		}
		break;
	case SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS:
		if (attr->u.brport_flags.mask & BR_LEARNING) {
			p->learning = attr->u.brport_flags.val & BR_LEARNING;
			ralink_esw_bridge_update(swdev, false);
		}
		break;
	default:
		return NOTIFY_DONE;
	}

	info->handled = true;
	return NOTIFY_OK;
}

/* Dump hardware-learned and static MACs with the user-visible VID. */
int ralink_esw_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb,
			struct net_device *dev, struct net_device *filter_dev,
			int *idx)
{
	struct ralink_port *port = netdev_priv(dev);
	struct ralink_esw *esw = port->fe->esw;
	struct ralink_esw_switchdev *swdev = esw->swdev;
	struct ndo_fdb_dump_context *ctx = (void *)cb->ctx;
	struct ralink_esw_atu_entry e;
	bool end;
	int i, ret = 0;

	if (!swdev || port->id >= RALINK_ESW_CPU_PORT)
		return ndo_dflt_fdb_dump(skb, cb, dev, filter_dev, idx);

	mutex_lock(&swdev->table_lock);
	if (swdev->table_failed || !READ_ONCE(esw->bridge_vid[port->id])) {
		mutex_unlock(&swdev->table_lock);
		return ndo_dflt_fdb_dump(skb, cb, dev, filter_dev, idx);
	}

	for (i = 0; i <= RALINK_ESW_ATU_HASH_MASK + 1; i++) {
		struct ralink_esw_domain *d;
		struct nlmsghdr *nlh;
		struct ndmsg *ndm;

		ret = ralink_esw_atu_next(esw, &e, !i, &end);
		if (ret < 0)
			goto out;
		if (!ret || e.mc || !(e.ports & BIT(port->id)))
			goto next;

		d = &swdev->domains[e.slot];
		if (!(d->members & BIT(port->id)))
			goto next;
		if (*idx < ctx->fdb_idx)
			goto skip;

		nlh = nlmsg_put(skb, NETLINK_CB(cb->skb).portid,
				cb->nlh->nlmsg_seq, RTM_NEWNEIGH,
				sizeof(*ndm), NLM_F_MULTI);
		if (!nlh) {
			ret = -EMSGSIZE;
			goto out;
		}
		ndm = nlmsg_data(nlh);
		memset(ndm, 0, sizeof(*ndm));
		ndm->ndm_family = AF_BRIDGE;
		ndm->ndm_ifindex = dev->ifindex;
		ndm->ndm_state = e.age == RALINK_ESW_ATU_AGE_STATIC ?
				 NUD_NOARP : NUD_REACHABLE;
		ndm->ndm_flags = NTF_SELF;
		if (nla_put(skb, NDA_LLADDR, ETH_ALEN, e.mac) ||
		    (d->filtering && nla_put_u16(skb, NDA_VLAN, d->vid))) {
			nlmsg_cancel(skb, nlh);
			ret = -EMSGSIZE;
			goto out;
		}
		nlmsg_end(skb, nlh);
skip:
		(*idx)++;
next:
		if (end)
			break;
	}
	ret = i > RALINK_ESW_ATU_HASH_MASK + 1 ? -EIO : 0;
out:
	mutex_unlock(&swdev->table_lock);
	return ret;
}

void ralink_esw_switchdev_quiesce(struct ralink_fe_priv *priv)
{
	struct ralink_esw_switchdev *swdev;
	unsigned long flags;

	if (!priv->esw || !priv->esw->swdev)
		return;
	swdev = priv->esw->swdev;
	spin_lock_irqsave(&swdev->work_lock, flags);
	if (swdev->stopping) {
		spin_unlock_irqrestore(&swdev->work_lock, flags);
		return;
	}
	swdev->stopping = true;
	spin_unlock_irqrestore(&swdev->work_lock, flags);
	destroy_workqueue(swdev->fdb_wq);
}

static void ralink_esw_switchdev_exit(void *data)
{
	struct ralink_esw_switchdev *swdev = data;
	struct ralink_esw_fdb *fdb, *tmp;

	ralink_esw_switchdev_quiesce(swdev->fe);
	unregister_netdevice_notifier(&swdev->netdevice_nb);
	unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
	unregister_switchdev_notifier(&swdev->fdb_nb);
	list_for_each_entry_safe(fdb, tmp, &swdev->fdb, list)
		ralink_esw_fdb_free(swdev, fdb);
	swdev->fe->esw->swdev = NULL;
}

int ralink_esw_switchdev_init(struct ralink_fe_priv *priv)
{
	struct ralink_esw_switchdev *swdev;
	int err;

	if (priv->esw->passthrough)
		return 0;

	swdev = devm_kzalloc(priv->dev, sizeof(*swdev), GFP_KERNEL);
	if (!swdev)
		return -ENOMEM;

	swdev->fe = priv;
	mutex_init(&swdev->table_lock);
	spin_lock_init(&swdev->work_lock);
	INIT_LIST_HEAD(&swdev->fdb);
	swdev->fdb_wq = alloc_ordered_workqueue("ralink-esw-fdb", 0);
	if (!swdev->fdb_wq)
		return -ENOMEM;
	swdev->netdevice_nb.notifier_call = ralink_esw_netdevice_event;
	swdev->blocking_nb.notifier_call = ralink_esw_switchdev_event;
	swdev->fdb_nb.notifier_call = ralink_esw_fdb_event;

	err = register_switchdev_notifier(&swdev->fdb_nb);
	if (err)
		goto err_wq;
	err = register_switchdev_blocking_notifier(&swdev->blocking_nb);
	if (err)
		goto err_fdb;
	err = register_netdevice_notifier(&swdev->netdevice_nb);
	if (err)
		goto err_blocking;

	priv->esw->swdev = swdev;
	err = devm_add_action_or_reset(priv->dev, ralink_esw_switchdev_exit,
				       swdev);
	if (err)
		return err;

	dev_info(priv->dev, "ESW switchdev bridge/VLAN/FDB offload registered\n");
	return 0;

err_blocking:
	unregister_switchdev_blocking_notifier(&swdev->blocking_nb);
err_fdb:
	unregister_switchdev_notifier(&swdev->fdb_nb);
err_wq:
	destroy_workqueue(swdev->fdb_wq);
	return err;
}
