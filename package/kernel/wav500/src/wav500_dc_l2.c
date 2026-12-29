// SPDX-License-Identifier: GPL-2.0-only
/*
 * DirectConnect, probe77: frames bridged between the cable ports and the
 * stations of the DC radio without the processor, by static entries in the MAC
 * table of the routing switch (GSWIP-R), the way the stock system does it
 * (LANWIFI.md). Nothing is written until "on" is given to dc_l2.
 *
 * - to a station: cable port (unknown to GSWIP-L) -> relayed into port N of
 *   GSWIP-R -> entry (station's address -> port 8, sub-interface) -> port 8's
 *   egress table, redirected by mixed mode -> queue 32 -> card.
 * - from a station: port 8 -> entry (cabled device's address -> port N) ->
 *   GSWIP-L port N.
 *
 * Several SSIDs of a radio, and only some of them in br-lan (a guest network):
 * they share the radio's port, but the switch knows the SSID of a frame, bits
 * 11:8 of its sub-interface. The cabled devices' entries are in a domain of
 * their own, into which only a rule for each SSID that is in br-lan leads. What
 * has no such rule is looked up in the port's own domain, where nothing is: it
 * goes to the processor, to the bridge and the firewall. So a rule that comes
 * late or not at all costs speed, not the separation; one that has to go does so
 * before its SSID starts or ends, or as it leaves the bridge. See l2_split_on().
 *
 * Safety: no entry in the WAN port's domain; none for a multicast address, an
 * address of the router, a station as a cabled device, or a station of an SSID
 * that is not in br-lan; only while the cable ports are in br-lan without VLAN
 * filtering or isolated ports; a station's entry goes before the firmware is
 * told that it leaves; all go before mixed mode stops announcing, or at once
 * after it has. An entry that goes only sends the frames to the processor again.
 *
 * probe78:
 *  - "auto 1" keeps "on" and "sta 1" in force and learns the devices on the
 *    cable ports from the cable switch's table, so that no address is typed.
 *  - two radios in DirectConnect: one lock for both, a station's address is in
 *    the tables of one radio only. Each radio's cabled entries are in its own
 *    port's domain.
 *  - an entry that could not be removed stays listed and is tried again.
 *
 * No hardware address is printed by this file.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/dsa.h>
#include <net/net_namespace.h>

#include "lantiq_gswip.h"
#include "wav500.h"
#include "wav500_dc_hw.h"
#include "wav500_dc_rx.h"

#define L2_LAN_FIRST	3	/* lan3, lan2, lan1: ports 3..5 of both macros */
#define L2_LAN_LAST	5
/* the domain the switch driver gives the WAN port while it is on its own */
#define L2_WAN_FID	(GSWIP_FID_STANDALONE_BASE + 15)
#define L2_FIDS		4	/* a station: domain 0 and one per cable port */
#define L2_ENTS		64
#define L2_TABLE_SIZE	2048
#define L2_HITS		8
#define L2_KEYS		8
#define L2_VALS		5
#define L2_WATCH_MS	2000
#define L2_AUTO_SCAN	5	/* "auto": the cable table every 5th watch */
#define L2_LEARN_MAX	4	/* new cabled entries of one scan */
/*
 * Rows of the flow table of slot @s, before those of the routing (32 up): one
 * for each SSID in br-lan, and behind these the port's own rule, which is in the
 * row of the port's number while this file does not use it. The lowest row that
 * matches a frame gives its domain.
 */
#define L2_ROW_VAP(s, v)	(16 + (s) * WAV500_MAX_VAPS + (v))
#define L2_ROW_REST(s)		(24 + (s))
/* the domain of the cabled devices' entries, above those of the ports */
#define L2_BR_FID(s)		(GSWIP_FID_STANDALONE_BASE + 16 + (s))
static_assert(L2_ROW_VAP(DC_SLOTS - 1, WAV500_MAX_VAPS - 1) < L2_ROW_REST(0));
static_assert(L2_BR_FID(DC_SLOTS - 1) < GSWIP_FID_MAX);
#define L2_SEEN		256	/* addresses of one scan */
/* word 1 of a static entry: static, valid, and from bit 3 the sub-interface */
#define L2_VAL1_MASK	0xfffb

static bool dc_l2_verify = true;
module_param(dc_l2_verify, bool, 0644);
MODULE_PARM_DESC(dc_l2_verify,
		 "DC probe77: read the MAC table back after every write (Y)");

struct l2_raw {
	u16 key[L2_KEYS];
	u16 val[L2_VALS];
	bool valid;
};

enum { L2_FREE, L2_STA, L2_WIRED, L2_TEST };
static const char * const l2_kind[] = { "free", "station", "cabled", "test" };
static const char * const l2_lan[] = { "lan1", "lan2", "lan3" };
/* with the switch port that has no socket: any of them may be set up */
static const char * const l2_lan_all[] = { "lan1", "lan2", "lan3", "lan4" };

struct l2_ent {
	u8 kind, port, nfid;
	bool learned;		/* cabled, by "auto" */
	bool stuck;		/* a delete failed: tried again */
	u8 fid[L2_FIDS];
	u8 mac[ETH_ALEN] __aligned(2);
	u8 peer[ETH_ALEN] __aligned(2);	/* L2_TEST: whose sub-interface */
	u16 subif;
};

struct wav500_dc_l2 {
	struct wav500_priv *priv;
	u8 swport;		/* the slot's port of GSWIP-R */
	bool on, sta;		/* read without the lock by the hooks */
	bool gone;		/* the radio stops: not on again */
	bool autoreg;		/* "auto 1" */
	bool auto_on, auto_sta;	/* ... is what turned these on */
	const char *auto_why;	/* why "on" was refused last */
	u32 passes;		/* watch runs since the cable table was read */
	struct gswip_priv *r, *l;
	u8 fid_p8;		/* port 8's own domain: nothing is in there */
	u8 fid_br;		/* where the cabled devices are */
	u8 vaps;		/* the SSIDs with a rule into fid_br */
	bool split;		/* the port's own rule is in L2_ROW_REST */
	struct notifier_block nb;
	u8 fid_sta[L2_FIDS];	/* a station's entry goes into these */
	u8 nfid_sta;
	struct l2_ent ent[L2_ENTS];
	struct delayed_work watch;
	u32 added, removed, failed;
	const char *off_why;
};

#define l2_log(l2, fmt, ...)						\
	dev_info(&(l2)->priv->pdev->dev, "DC6: L2: " fmt "\n", ##__VA_ARGS__)

/*
 * Everything of every instance; outer to the PCE table's lock. The instances
 * that have their file are listed by port, 8 first.
 */
static DEFINE_MUTEX(l2_lock);
static struct wav500_dc_l2 *l2_all[DC_SLOTS];

/* ---- the MAC table, as the switch driver reaches its tables ---- */

static int l2_idle(struct gswip_priv *g)
{
	u32 ctrl;

	return regmap_read_poll_timeout(g->gswip, GSWIP_PCE_TBL_CTRL, ctrl,
					!(ctrl & GSWIP_PCE_TBL_CTRL_BAS),
					20, 50000);
}

/* by index */
static int l2_read(struct gswip_priv *g, u32 index, struct l2_raw *r)
{
	unsigned int i;
	u32 v = 0;
	int err;

	mutex_lock(&g->pce_table_lock);
	err = l2_idle(g);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_ADDR, index);
	if (!err)
		err = regmap_write_bits(g->gswip, GSWIP_PCE_TBL_CTRL,
					GSWIP_PCE_TBL_CTRL_ADDR_MASK |
					GSWIP_PCE_TBL_CTRL_OPMOD_MASK |
					GSWIP_PCE_TBL_CTRL_BAS,
					GSWIP_TABLE_MAC_BRIDGE |
					GSWIP_PCE_TBL_CTRL_OPMOD_ADRD |
					GSWIP_PCE_TBL_CTRL_BAS);
	if (!err)
		err = l2_idle(g);
	for (i = 0; !err && i < L2_KEYS; i++) {
		err = regmap_read(g->gswip, GSWIP_PCE_TBL_KEY(i), &v);
		r->key[i] = v;
	}
	for (i = 0; !err && i < L2_VALS; i++) {
		err = regmap_read(g->gswip, GSWIP_PCE_TBL_VAL(i), &v);
		r->val[i] = v;
	}
	if (!err)
		err = regmap_read(g->gswip, GSWIP_PCE_TBL_CTRL, &v);
	r->valid = !err && (v & GSWIP_PCE_TBL_CTRL_VLD);
	mutex_unlock(&g->pce_table_lock);
	return err;
}

/* by key, the sequence of gswip_pce_table_entry_write() */
static int l2_write(struct gswip_priv *g, const struct l2_raw *r)
{
	unsigned int i;
	u32 ctrl = 0;
	int err;

	mutex_lock(&g->pce_table_lock);
	err = l2_idle(g);
	if (err)
		goto out;
	regmap_write(g->gswip, GSWIP_PCE_TBL_ADDR, 0);
	regmap_write_bits(g->gswip, GSWIP_PCE_TBL_CTRL,
			  GSWIP_PCE_TBL_CTRL_ADDR_MASK |
			  GSWIP_PCE_TBL_CTRL_OPMOD_MASK,
			  GSWIP_TABLE_MAC_BRIDGE |
			  GSWIP_PCE_TBL_CTRL_OPMOD_KSWR);
	for (i = 0; i < L2_KEYS; i++)
		regmap_write(g->gswip, GSWIP_PCE_TBL_KEY(i), r->key[i]);
	for (i = 0; i < L2_VALS; i++)
		regmap_write(g->gswip, GSWIP_PCE_TBL_VAL(i), r->val[i]);
	regmap_write_bits(g->gswip, GSWIP_PCE_TBL_CTRL,
			  GSWIP_PCE_TBL_CTRL_ADDR_MASK |
			  GSWIP_PCE_TBL_CTRL_OPMOD_MASK,
			  GSWIP_TABLE_MAC_BRIDGE |
			  GSWIP_PCE_TBL_CTRL_OPMOD_KSWR);
	regmap_write(g->gswip, GSWIP_PCE_TBL_MASK, 0);
	regmap_read(g->gswip, GSWIP_PCE_TBL_CTRL, &ctrl);
	ctrl &= ~(GSWIP_PCE_TBL_CTRL_TYPE | GSWIP_PCE_TBL_CTRL_VLD |
		  GSWIP_PCE_TBL_CTRL_GMAP_MASK);
	if (r->valid)
		ctrl |= GSWIP_PCE_TBL_CTRL_VLD;
	regmap_write(g->gswip, GSWIP_PCE_TBL_CTRL,
		     ctrl | GSWIP_PCE_TBL_CTRL_BAS);
	err = l2_idle(g);
out:
	mutex_unlock(&g->pce_table_lock);
	return err;
}

static void l2_key(struct l2_raw *r, const u8 *mac, u8 fid)
{
	r->key[0] = mac[5] | mac[4] << 8;
	r->key[1] = mac[3] | mac[2] << 8;
	r->key[2] = mac[1] | mac[0] << 8;
	r->key[3] = FIELD_PREP(GSWIP_TABLE_MAC_BRIDGE_KEY3_FID, fid);
}

/* the valid entries of @mac, in any domain: how many were put into @hit */
static int l2_find(struct gswip_priv *g, const u8 *mac, struct l2_raw *hit)
{
	struct l2_raw r, k = { };
	int i, n = 0, err;

	l2_key(&k, mac, 0);
	for (i = 0; i < L2_TABLE_SIZE; i++) {
		err = l2_read(g, i, &r);
		if (err)
			return err;
		if (r.valid && r.key[0] == k.key[0] && r.key[1] == k.key[1] &&
		    r.key[2] == k.key[2] && n < L2_HITS)
			hit[n++] = r;
		if (!(i & 127))
			cond_resched();
	}
	return n;
}

/* ---- entries, l2_lock held ---- */

static u16 l2_val1(u16 subif)
{
	return (subif & 0x1fff) << 3 | GSWIP_TABLE_MAC_BRIDGE_VAL1_STATIC |
	       GSWIP_TABLE_MAC_BRIDGE_VAL1_VALID;
}

static int l2_put(struct wav500_dc_l2 *l2, const struct l2_ent *e, bool add)
{
	int err = 0, ret;
	unsigned int i;
	struct l2_raw r;

	for (i = 0; i < e->nfid; i++) {
		memset(&r, 0, sizeof(r));
		l2_key(&r, e->mac, e->fid[i]);
		if (add) {
			r.val[0] = BIT(e->port);
			r.val[1] = l2_val1(e->subif);
			r.valid = true;
		}
		ret = l2_write(l2->r, &r);
		err = err ?: ret;
	}
	return err;
}

/*
 * With @add every domain of @e holds it as written; without, none of them has a
 * static entry of its address.
 */
static int l2_verify(struct wav500_dc_l2 *l2, const struct l2_ent *e, bool add)
{
	struct l2_raw hit[L2_HITS];
	unsigned int i;
	int n, k;

	n = l2_find(l2->r, e->mac, hit);
	if (n < 0)
		return n;
	for (i = 0; i < e->nfid; i++) {
		bool found = false;

		for (k = 0; k < n; k++) {
			if (FIELD_GET(GSWIP_TABLE_MAC_BRIDGE_KEY3_FID,
				      hit[k].key[3]) != e->fid[i] ||
			    !(hit[k].val[1] &
			      GSWIP_TABLE_MAC_BRIDGE_VAL1_STATIC))
				continue;
			if (!add || (hit[k].val[0] == BIT(e->port) &&
				     (hit[k].val[1] & L2_VAL1_MASK) ==
				     l2_val1(e->subif)))
				found = true;
		}
		if (found != add)
			goto bad;
	}
	return 0;
bad:
	l2_log(l2, "the table does not hold what was written: domain 0x%02x, want port %u subif 0x%04x present=%d; %d entries of the address",
	       e->fid[i], e->port, e->subif, add, n);
	for (k = 0; k < n; k++)
		l2_log(l2, "  key3 %04x val0 %04x val1 %04x", hit[k].key[3],
		       hit[k].val[0], hit[k].val[1]);
	return -EIO;
}

static void l2_del(struct wav500_dc_l2 *l2, struct l2_ent *e, const char *why)
{
	int err;

	if (e->kind == L2_FREE)
		return;
	err = l2_put(l2, e, false);
	if (!err && dc_l2_verify)
		err = l2_verify(l2, e, false);
	if (err) {
		/* once per entry; it stays listed and the watch tries again */
		if (!e->stuck) {
			e->stuck = true;
			l2->failed++;
			l2_log(l2, "a %s entry was NOT removed (%d), tried again; reboot if it stays",
			       l2_kind[e->kind], err);
		}
		return;
	}
	l2->removed++;
	l2_log(l2, "removed %s entry, port %u subif 0x%04x: %s",
	       l2_kind[e->kind], e->port, e->subif, why);
	e->kind = L2_FREE;
}

static bool l2_stuck(const struct wav500_dc_l2 *l2)
{
	unsigned int i;

	for (i = 0; i < L2_ENTS; i++)
		if (l2->ent[i].kind != L2_FREE && l2->ent[i].stuck)
			return true;
	return false;
}

static struct l2_ent *l2_lookup(struct wav500_dc_l2 *l2, const u8 *mac)
{
	unsigned int i;

	for (i = 0; i < L2_ENTS; i++)
		if (l2->ent[i].kind != L2_FREE &&
		    ether_addr_equal(l2->ent[i].mac, mac))
			return &l2->ent[i];
	return NULL;
}

static int l2_add(struct wav500_dc_l2 *l2, u8 kind, const u8 *mac, u8 port,
		  u16 subif, const u8 *fid, u8 nfid, const u8 *peer)
{
	struct l2_ent *e = l2_lookup(l2, mac);
	unsigned int i;
	int err;

	if (e) {
		if (!e->stuck && e->kind == kind && e->port == port &&
		    e->subif == subif)
			return 0;
		/* a station's entry has the right of way */
		if (kind != L2_STA && e->kind == L2_STA && !e->stuck)
			return -EBUSY;
		l2_del(l2, e, "replaced");
		if (e->kind != L2_FREE)
			return -EBUSY;
	}
	for (i = 0, e = NULL; i < L2_ENTS && !e; i++)
		if (l2->ent[i].kind == L2_FREE)
			e = &l2->ent[i];
	if (!e)
		return -ENOSPC;
	memset(e, 0, sizeof(*e));
	e->kind = kind;
	e->port = port;
	e->subif = subif;
	e->nfid = nfid;
	memcpy(e->fid, fid, nfid);
	ether_addr_copy(e->mac, mac);
	if (peer)
		ether_addr_copy(e->peer, peer);
	err = l2_put(l2, e, true);
	if (!err && dc_l2_verify)
		err = l2_verify(l2, e, true);
	if (err) {
		l2_put(l2, e, false);
		e->kind = L2_FREE;
		l2->failed++;
		l2_log(l2, "a %s entry was not added (%d)", l2_kind[kind], err);
		return err;
	}
	l2->added++;
	l2_log(l2, "added %s entry: port %u subif 0x%04x, %u domains",
	       l2_kind[kind], port, subif, nfid);
	return 0;
}

/* ---- who is who ---- */

/* 0 and the station's sub-interface, -ENOENT if not there or not authorized */
static int l2_station(struct wav500_priv *priv, const u8 *mac, u16 *subif)
{
	unsigned long flags;
	int i, ret = -ENOENT;

	spin_lock_irqsave(&priv->sta_lock, flags);
	for (i = 0; i < WAV500_MAX_STAS; i++) {
		const struct wav500_sta_entry *s = &priv->stas[i];

		/* not the access point a client has joined: it is no station
		 * of the LAN
		 */
		if (s->used && s->authorized && ether_addr_equal(s->mac, mac) &&
		    !wav500_vap_is_client(priv, s->vap_id)) {
			*subif = s->vap_id << 8 | (s->sid & 0xff);
			ret = 0;
			break;
		}
	}
	spin_unlock_irqrestore(&priv->sta_lock, flags);
	return ret;
}

/* probe78: a station of a DirectConnect radio other than @priv. l2_lock */
static bool l2_other_station(const struct wav500_priv *priv, const u8 *mac)
{
	unsigned int i;
	u16 subif;

	for (i = 0; i < DC_SLOTS; i++)
		if (l2_all[i] && l2_all[i]->priv != priv &&
		    !l2_station(l2_all[i]->priv, mac, &subif))
			return true;
	return false;
}

/* NULL, or why @mac gets no entry as anything but a station. l2_lock */
static const char *l2_mac_refusal(struct wav500_priv *priv, const u8 *mac)
{
	const char *why = NULL;
	struct net_device *dev;
	u16 subif;

	if (!is_valid_ether_addr(mac))
		return "not a unicast address";
	rcu_read_lock();
	for_each_netdev_rcu(&init_net, dev)
		if (dev->addr_len == ETH_ALEN &&
		    ether_addr_equal(dev->dev_addr, mac))
			why = "an address of the router";
	rcu_read_unlock();
	if (!why && (!l2_station(priv, mac, &subif) ||
		     l2_other_station(priv, mac)))
		why = "a station's address";
	return why;
}

/* under rcu_read_lock */
static const char *l2_port_check(struct net_device *dev,
				 struct net_device **br)
{
	struct net_device *up = netdev_master_upper_dev_get_rcu(dev);

	if (!up || !netif_is_bridge_master(up))
		return "a cable interface is not a bridge port";
	if (*br && up != *br)
		return "a cable interface is in another bridge";
	if (br_port_flag_is_set(dev, BR_ISOLATED))
		return "a bridge port is isolated";
	*br = up;
	return NULL;
}

/* under rcu_read_lock: a cable port, an access point, or the LAN bridge */
static bool dc_net_on_lan(struct net_device *dev, struct net_device *br)
{
	unsigned int i;

	if (dev == br || dev->ieee80211_ptr)
		return true;
	for (i = 0; i < ARRAY_SIZE(l2_lan); i++)
		if (!strcmp(dev->name, l2_lan[i]))
			return true;
	return false;
}

/*
 * NULL, or why the hardware must not forward anything by itself. What was
 * tried on the hardware is one plain bridge br-lan with the cable ports, and
 * SSIDs in it or in other networks (l2_vaps_sync()); with VLANs or another
 * network on a cable port every frame goes to the processor, where the bridge
 * and the firewall decide. Process context or softirq; takes the RCU read lock
 * itself.
 */
const char *wav500_dc_net_why(void)
{
	struct net_device *br, *dev;
	const char *why = NULL;
	unsigned int i;

	rcu_read_lock();
	br = dev_get_by_name_rcu(&init_net, "br-lan");
	if (!br || !netif_is_bridge_master(br))
		why = "there is no bridge br-lan";
	else if (br_vlan_enabled(br))
		why = "br-lan filters VLANs";
	for_each_netdev_rcu(&init_net, dev) {
		if (why)
			break;
		if (is_vlan_dev(dev)) {
			if (dc_net_on_lan(vlan_dev_real_dev(dev), br))
				why = "a VLAN interface on the LAN or the Wi-Fi";
		}
	}
	/*
	 * A cable port that is up outside br-lan is another network too: a
	 * guest bridge, or a port of its own. A port nothing uses is down.
	 */
	for (i = 0; !why && i < ARRAY_SIZE(l2_lan_all); i++) {
		dev = dev_get_by_name_rcu(&init_net, l2_lan_all[i]);
		if (dev && netif_running(dev) &&
		    netdev_master_upper_dev_get_rcu(dev) != br)
			why = "a LAN port is not in br-lan";
	}
	rcu_read_unlock();
	return why;
}

static int dc_net_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%s\n", wav500_dc_net_why() ?: "ok");
}

static const struct kernel_param_ops dc_net_ops = {
	.get = dc_net_get,
};
module_param_cb(dc_net, &dc_net_ops, NULL, 0444);
MODULE_PARM_DESC(dc_net,
		 "DC: ok, or why the hardware forwards nothing by itself (VLAN, another network on a cable port)");

static u8 l2_vaps_in_br(struct wav500_priv *priv);

static const char *l2_bridge_check(struct wav500_priv *priv)
{
	struct net_device *br = NULL, *dev;
	const char *why = wav500_dc_net_why();
	u8 vaps = l2_vaps_in_br(priv);
	unsigned int i;

	if (why)
		return why;
	if (!vaps)
		return "no access point is in br-lan";
	rcu_read_lock();
	for (i = 0; !why && i < WAV500_MAX_VAPS; i++) {
		struct wav500_vif *vif = READ_ONCE(priv->vifs[i]);

		if ((vaps & BIT(i)) && vif && vif->ndev)
			why = l2_port_check(vif->ndev, &br);
	}
	if (!why && !br)
		why = "no access point is in br-lan";
	for (i = 0; !why && i < ARRAY_SIZE(l2_lan); i++) {
		dev = dev_get_by_name_rcu(&init_net, l2_lan[i]);
		if (dev)
			why = l2_port_check(dev, &br);
	}
	dev = dev_get_by_name_rcu(&init_net, "wan");
	if (!why && dev && netdev_master_upper_dev_get_rcu(dev))
		why = "the WAN port is a bridge port";
	if (!why && br_vlan_enabled(br))
		why = "the bridge filters VLANs";
	rcu_read_unlock();
	return why;
}

/* the switch driver's data of the macro a cable port is on */
static struct gswip_priv *l2_cable_switch(void)
{
	struct net_device *dev = dev_get_by_name(&init_net, l2_lan[0]);
	struct gswip_priv *g = NULL;
	struct dsa_port *dp;

	if (!dev)
		return NULL;
	dp = dsa_port_from_netdev(dev);
	if (!IS_ERR(dp) && dp->ds->priv) {
		g = dp->ds->priv;
		if (g->ds != dp->ds || !g->dev ||
		    !of_device_is_compatible(g->dev->of_node,
					     "lantiq,xrx500-gswip"))
			g = NULL;
	}
	dev_put(dev);
	return g;
}

/* is the netdev of cable port @port there and has it a link? */
static bool l2_cable_up(u8 port)
{
	struct net_device *dev;
	struct dsa_port *dp;
	bool up = false;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(l2_lan); i++) {
		dev = dev_get_by_name(&init_net, l2_lan[i]);
		if (!dev)
			continue;
		dp = dsa_port_from_netdev(dev);
		if (!IS_ERR(dp) && dp->index == port)
			up = netif_running(dev) && netif_carrier_ok(dev);
		dev_put(dev);
	}
	return up;
}

/* the cable port GSWIP-L has learned @mac on, or a negative error */
static int l2_wired_port(struct wav500_dc_l2 *l2, const u8 *mac)
{
	struct l2_raw hit[L2_HITS];
	int n, k, p, port = -ENOENT;

	n = l2_find(l2->l, mac, hit);
	if (n < 0)
		return n;
	for (k = 0; k < n; k++) {
		/* put there by the router, not learned */
		if (hit[k].val[1] & GSWIP_TABLE_MAC_BRIDGE_VAL1_STATIC)
			return -EPERM;
		p = FIELD_GET(GSWIP_TABLE_MAC_BRIDGE_VAL0_PORT, hit[k].val[0]);
		if (p < L2_LAN_FIRST || p > L2_LAN_LAST)
			return -ERANGE;
		if (port >= 0 && port != p)
			return -EAGAIN;
		port = p;
	}
	return port;
}

/* ---- the upload rules of both radios ---- */

/*
 * A frame an upload rule matches is looked up in the rule's domain, and the
 * stations' entries of every radio are in domain 0: while any radio has
 * entries in, every radio's rules are in its own port's domain. l2_lock.
 */
static bool l2_any_on(void)
{
	unsigned int i;

	for (i = 0; i < DC_SLOTS; i++)
		if (l2_all[i] && l2_all[i]->on)
			return true;
	return false;
}

/*
 * probe78: the rules of the radios but @self that are not on themselves: with
 * @r into their ports' domains, without back into domain 0. A radio whose
 * receive path is not up has no rule yet; the watch comes back to it.
 */
static int l2_rules_others(const struct wav500_dc_l2 *self,
			   struct gswip_priv *r)
{
	int err = 0, ret;
	unsigned int i;

	for (i = 0; i < DC_SLOTS; i++) {
		struct wav500_dc_l2 *o = l2_all[i];
		u8 own = 0;

		/* no receive path: no rule, and its port's row is not read */
		if (!o || o == self || o->on || o->gone ||
		    !wav500_dc_has_rxe(o->priv))
			continue;
		ret = 0;
		if (r) {
			ret = wav500_dc_r_port_fid(r, o->swport, &own);
			if (!ret && (!own || own == L2_WAN_FID))
				ret = -EIO;
		}
		if (!ret)
			ret = wav500_dc_route_fid(o->priv, own);
		if (ret != -ENODEV)
			err = err ?: ret;
	}
	return err;
}

/* @self is not on: if nothing else is, every rule goes back into domain 0 */
static void l2_rules_restore(struct wav500_dc_l2 *self)
{
	if (l2_any_on())
		return;
	if (wav500_dc_route_fid(self->priv, 0) ||
	    l2_rules_others(self, NULL))
		l2_log(self, "the upload rules were NOT put back into domain 0");
}

/* ---- which SSIDs are in br-lan ---- */

static void l2_sta_all_locked(struct wav500_dc_l2 *l2);

static unsigned int l2_slot(const struct wav500_dc_l2 *l2)
{
	return l2->swport - DC_SLOT_EP(0);
}

static u8 l2_vaps_in_br(struct wav500_priv *priv)
{
	struct net_device *br;
	unsigned int i;
	u8 vaps = 0;

	rcu_read_lock();
	br = dev_get_by_name_rcu(&init_net, "br-lan");
	for (i = 0; br && i < WAV500_MAX_VAPS; i++) {
		struct wav500_vif *vif = READ_ONCE(priv->vifs[i]);

		if (vif && vif->ndev && READ_ONCE(vif->ap_started) &&
		    netdev_master_upper_dev_get_rcu(vif->ndev) == br)
			vaps |= BIT(i);
	}
	rcu_read_unlock();
	return vaps;
}

/*
 * The port's own rule back into its row, then the others out. Nothing is in the
 * domain it gives, before and after.
 */
static int l2_split_off(struct wav500_dc_l2 *l2, struct gswip_priv *r)
{
	unsigned int v, s = l2_slot(l2);
	int err = 0, ret;
	u8 own = 0;

	if (!l2->split)
		return 0;
	/* it is still there if l2_split_on() did not get that far */
	if (wav500_dc_r_port_fid(r, l2->swport, &own) || own != l2->fid_p8)
		err = wav500_dc_r_rule_copy(r, L2_ROW_REST(s), l2->swport,
					    l2->swport, DC_VAP_ANY, l2->fid_p8);
	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		ret = wav500_dc_r_rule_drop(r, L2_ROW_VAP(s, v), l2->swport);
		if (!ret)
			l2->vaps &= ~BIT(v);
		err = err ?: ret;
	}
	if (!err)
		err = wav500_dc_r_rule_drop(r, L2_ROW_REST(s), l2->swport);
	if (!err)
		l2->split = false;
	return err;
}

/* the own rule goes behind the rows of the SSIDs, which are still empty */
static int l2_split_on(struct wav500_dc_l2 *l2, struct gswip_priv *r)
{
	unsigned int v, s = l2_slot(l2);
	int err = 0;

	for (v = 0; !err && v < WAV500_MAX_VAPS; v++)
		err = wav500_dc_r_rule_drop(r, L2_ROW_VAP(s, v), l2->swport);
	if (err)
		return err;
	l2->vaps = 0;
	l2->split = true;
	err = wav500_dc_r_rule_copy(r, l2->swport, L2_ROW_REST(s), l2->swport,
				    DC_VAP_ANY, l2->fid_p8);
	if (!err)
		err = wav500_dc_r_rule_drop(r, l2->swport, l2->swport);
	return err;
}

/*
 * The rules as the SSIDs are now, those that go first, with their stations'
 * entries. An error: something may still lead to the cable ports. l2_lock.
 */
static int l2_vaps_sync(struct wav500_dc_l2 *l2)
{
	unsigned int i, v, s = l2_slot(l2);
	u8 want = l2_vaps_in_br(l2->priv), had = l2->vaps;
	int err, ret = 0;

	if (want == had)
		return 0;
	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		if (!(had & ~want & BIT(v)))
			continue;
		for (i = 0; i < L2_ENTS; i++)
			if ((l2->ent[i].kind == L2_STA ||
			     l2->ent[i].kind == L2_TEST) &&
			    l2->ent[i].subif >> 8 == v)
				l2_del(l2, &l2->ent[i],
				       "its SSID is no longer in br-lan");
		err = wav500_dc_r_rule_drop(l2->r, L2_ROW_VAP(s, v),
					    l2->swport);
		if (err)
			ret = err;
		else
			l2->vaps &= ~BIT(v);
	}
	for (v = 0; !ret && v < WAV500_MAX_VAPS; v++) {
		if (!(want & ~had & BIT(v)))
			continue;
		ret = wav500_dc_r_rule_copy(l2->r, L2_ROW_REST(s),
					    L2_ROW_VAP(s, v), l2->swport, v,
					    l2->fid_br);
		if (!ret)
			l2->vaps |= BIT(v);
	}
	l2_log(l2, "SSIDs in br-lan: 0x%x, was 0x%x, rc=%d", l2->vaps, had, ret);
	if (!ret && l2->sta && (l2->vaps & ~had))
		l2_sta_all_locked(l2);
	return ret;
}

/* ---- on, off and the watch ---- */

static void l2_off_locked(struct wav500_dc_l2 *l2, const char *why)
{
	unsigned int i;

	if (!l2->on)
		return;
	WRITE_ONCE(l2->on, false);
	WRITE_ONCE(l2->sta, false);
	for (i = 0; i < L2_ENTS; i++)
		l2_del(l2, &l2->ent[i], why);
	if (l2_stuck(l2) && !l2->gone)
		schedule_delayed_work(&l2->watch,
				      msecs_to_jiffies(L2_WATCH_MS));
	l2->off_why = why;
	if (l2_split_off(l2, l2->r))
		l2_log(l2, "the port's rules were NOT put back; its frames go to the processor");
	l2_rules_restore(l2);
	l2_log(l2, "off: %s", why);
}

/* NULL: on. Else why not; @quiet: the caller says it, if at all */
static const char *l2_try_on(struct wav500_dc_l2 *l2, bool quiet)
{
	struct wav500_priv *priv = l2->priv;
	u8 fid[L2_FIDS], nfid = 0, own = 0;
	struct gswip_priv *r, *l;
	const char *why;
	int p, ret;

	if (l2->on)
		return NULL;
	why = l2->gone ? "the radio stops" :
	      wav500_dc_mix_running(priv) ? l2_bridge_check(priv) :
		"mixed mode is not announcing";
	if (why)
		goto refuse;
	r = wav500_dc_r_switch();
	l = l2_cable_switch();
	why = "the switches were not found";
	if (!r || !l || r == l)
		goto refuse;
	why = "the port's rules could not be put back";
	if (l2_split_off(l2, r))
		goto refuse;

	/*
	 * Every domain is read from the port's own rule, and none may be the
	 * WAN port's.
	 */
	why = "a port's own rule is not as expected";
	fid[nfid++] = 0;
	for (p = L2_LAN_FIRST; p <= L2_LAN_LAST; p++) {
		ret = wav500_dc_r_port_fid(r, p, &own);
		if (ret || !own || own == L2_WAN_FID) {
			if (!quiet)
				l2_log(l2, "rule %d: rc=%d domain 0x%02x", p,
				       ret, own);
			goto refuse;
		}
		fid[nfid++] = own;
	}
	ret = wav500_dc_r_port_fid(r, l2->swport, &own);
	if (ret || !own || own == L2_WAN_FID || memchr(fid, own, nfid)) {
		if (!quiet)
			l2_log(l2, "rule %d: rc=%d domain 0x%02x", l2->swport,
			       ret, own);
		goto refuse;
	}
	l2->fid_p8 = own;

	/*
	 * The upload rules name domain 0, where the other stations' entries
	 * are. The rows before them have the say, but should none match, it is
	 * not to be that one.
	 */
	ret = wav500_dc_route_fid(priv, l2->fid_p8);
	if (!ret)
		ret = l2_rules_others(l2, r);
	why = "the upload rules could not be moved";
	if (ret) {
		l2_rules_restore(l2);
		goto refuse;
	}

	l2->r = r;
	l2->l = l;
	l2->fid_br = L2_BR_FID(l2_slot(l2));
	ret = l2_split_on(l2, r);
	if (!ret)
		ret = l2_vaps_sync(l2);
	why = "the rules of the SSIDs could not be written";
	if (ret) {
		if (l2_split_off(l2, r))
			l2_log(l2, "the port's rules were NOT put back");
		l2_rules_restore(l2);
		goto refuse;
	}

	memcpy(l2->fid_sta, fid, sizeof(fid));
	l2->nfid_sta = nfid;
	l2->off_why = NULL;
	WRITE_ONCE(l2->on, true);
	schedule_delayed_work(&l2->watch, msecs_to_jiffies(L2_WATCH_MS));
	l2_log(l2, "on: stations in domains 0 0x%02x 0x%02x 0x%02x, cabled devices in 0x%02x",
	       fid[1], fid[2], fid[3], l2->fid_br);
	return NULL;
refuse:
	return why;
}

static int l2_on_locked(struct wav500_dc_l2 *l2)
{
	const char *why = l2_try_on(l2, false);

	if (why)
		l2_log(l2, "refused: %s", why);
	return why ? -EPERM : 0;
}

static void l2_sta_add_locked(struct wav500_dc_l2 *l2, const u8 *mac)
{
	struct l2_ent *e;
	u16 subif;

	if (!l2->on || !l2->sta || l2_station(l2->priv, mac, &subif))
		return;
	/* on an SSID of another network: the processor brings it its frames */
	if (!(l2->vaps & BIT(subif >> 8))) {
		e = l2_lookup(l2, mac);
		if (e && e->kind == L2_STA)
			l2_del(l2, e, "not on an SSID in br-lan now");
		return;
	}
	l2_add(l2, L2_STA, mac, l2->swport, subif, l2->fid_sta, l2->nfid_sta,
	       NULL);
}

static void l2_sta_all_locked(struct wav500_dc_l2 *l2)
{
	struct wav500_priv *priv = l2->priv;
	u8 mac[ETH_ALEN] __aligned(2);
	unsigned long flags;
	bool used;
	int i;

	for (i = 0; i < WAV500_MAX_STAS; i++) {
		spin_lock_irqsave(&priv->sta_lock, flags);
		used = priv->stas[i].used && priv->stas[i].authorized &&
		       !wav500_vap_is_client(priv, priv->stas[i].vap_id);
		if (used)
			ether_addr_copy(mac, priv->stas[i].mac);
		spin_unlock_irqrestore(&priv->sta_lock, flags);
		/* listed on both radios: the one it authorized with last
		 * has put its entry, or will when it is heard there
		 */
		if (used && !l2_other_station(priv, mac))
			l2_sta_add_locked(l2, mac);
	}
}

/* ---- the cable switch's table, read once for all cabled entries ---- */

struct l2_seen {
	u8 mac[ETH_ALEN] __aligned(2);
	s8 port;	/* a cable port; -1: static, elsewhere or on two */
};

/* every address it has, up to L2_SEEN (@full: more); their number or an error */
static int l2_scan(struct gswip_priv *g, struct l2_seen *seen, bool *full)
{
	u8 mac[ETH_ALEN] __aligned(2);
	struct l2_raw r;
	int i, k, n = 0, port, err;

	*full = false;
	for (i = 0; i < L2_TABLE_SIZE; i++) {
		err = l2_read(g, i, &r);
		if (err)
			return err;
		if (!(i & 127))
			cond_resched();
		if (!r.valid)
			continue;
		mac[0] = r.key[2] >> 8;
		mac[1] = r.key[2];
		mac[2] = r.key[1] >> 8;
		mac[3] = r.key[1];
		mac[4] = r.key[0] >> 8;
		mac[5] = r.key[0];
		port = -1;
		if (!(r.val[1] & GSWIP_TABLE_MAC_BRIDGE_VAL1_STATIC)) {
			port = FIELD_GET(GSWIP_TABLE_MAC_BRIDGE_VAL0_PORT,
					 r.val[0]);
			if (port < L2_LAN_FIRST || port > L2_LAN_LAST)
				port = -1;
		}
		for (k = 0; k < n; k++)
			if (ether_addr_equal(seen[k].mac, mac))
				break;
		if (k < n) {
			if (seen[k].port != port)
				seen[k].port = -1;
		} else if (n < L2_SEEN) {
			ether_addr_copy(seen[n].mac, mac);
			seen[n++].port = port;
		} else {
			*full = true;
		}
	}
	return n;
}

/*
 * Cabled entries whose device is not where they say go; with "auto", a few of
 * the devices that have none get one.
 */
static void l2_cable_table(struct wav500_dc_l2 *l2)
{
	struct l2_seen *seen;
	unsigned int i, added = 0;
	bool full;
	int k, n;

	seen = kmalloc_array(L2_SEEN, sizeof(*seen), GFP_KERNEL);
	if (!seen)
		return;
	n = l2_scan(l2->l, seen, &full);
	if (n < 0) {
		/* nothing is known then: cabled entries go */
		for (i = 0; i < L2_ENTS; i++)
			if (l2->ent[i].kind == L2_WIRED)
				l2_del(l2, &l2->ent[i],
				       "the cable table could not be read");
		goto out;
	}
	for (i = 0; i < L2_ENTS; i++) {
		struct l2_ent *e = &l2->ent[i];

		if (e->kind != L2_WIRED)
			continue;
		for (k = 0; k < n; k++)
			if (ether_addr_equal(seen[k].mac, e->mac))
				break;
		/* not found in a list that is not complete: left alone */
		if (k == n ? !full : seen[k].port != e->port)
			l2_del(l2, e, "the device is not on that port");
	}
	for (k = 0; l2->autoreg && k < n && added < L2_LEARN_MAX; k++) {
		struct l2_ent *e;

		if (seen[k].port < 0 || l2_lookup(l2, seen[k].mac) ||
		    l2_mac_refusal(l2->priv, seen[k].mac) ||
		    !l2_cable_up(seen[k].port))
			continue;
		if (l2_add(l2, L2_WIRED, seen[k].mac, seen[k].port, 0,
			   &l2->fid_br, 1, NULL))
			break;
		e = l2_lookup(l2, seen[k].mac);
		if (e)
			e->learned = true;
		added++;
	}
out:
	kfree(seen);
}

/* "auto": what is off of "on" and "sta 1" comes on, when it can. l2_lock */
static void l2_auto_apply(struct wav500_dc_l2 *l2)
{
	const char *why;

	if (!l2->on) {
		why = l2_try_on(l2, true);
		if (why) {
			if (why != l2->auto_why)
				l2_log(l2, "auto: waits: %s", why);
			l2->auto_why = why;
			return;
		}
		l2->auto_on = true;
		l2->passes = L2_AUTO_SCAN;	/* the cable table at once */
	}
	l2->auto_why = NULL;
	if (!l2->sta) {
		WRITE_ONCE(l2->sta, true);
		l2->auto_sta = true;
		l2_sta_all_locked(l2);
	}
}

static void l2_watch(struct work_struct *w)
{
	struct wav500_dc_l2 *l2 = container_of(to_delayed_work(w),
					       struct wav500_dc_l2, watch);
	bool cabled = false;
	const char *why;
	unsigned int i;
	u16 subif;

	mutex_lock(&l2_lock);
	if (l2->gone)
		goto unlock;
	/* what a delete could not remove before */
	for (i = 0; i < L2_ENTS; i++)
		if (l2->ent[i].stuck)
			l2_del(l2, &l2->ent[i], "tried again");
	if (l2->autoreg)
		l2_auto_apply(l2);
	if (!l2->on)
		goto out;
	why = wav500_dc_mix_running(l2->priv) ? l2_bridge_check(l2->priv) :
		"mixed mode is not announcing";
	/* a radio whose receive path came up after "on" */
	if (!why && l2_rules_others(l2, l2->r))
		why = "the other radio's upload rules could not be moved";
	if (!why && l2_vaps_sync(l2))
		why = "the rules of the SSIDs could not be written";
	if (why) {
		l2_off_locked(l2, why);
		goto out;
	}
	for (i = 0; i < L2_ENTS; i++) {
		struct l2_ent *e = &l2->ent[i];

		switch (e->kind) {
		case L2_STA:
		case L2_TEST:
			if (l2_station(l2->priv, e->kind == L2_STA ? e->mac :
				       e->peer, &subif) || subif != e->subif)
				l2_del(l2, e, "the station is not there");
			break;
		case L2_WIRED:
			if (!l2_cable_up(e->port))
				l2_del(l2, e, "the cable port is down");
			else
				cabled = true;
			break;
		}
	}
	/* without "auto" every time there is an entry to check, as before */
	if (l2->autoreg ? ++l2->passes >= L2_AUTO_SCAN : cabled) {
		l2->passes = 0;
		l2_cable_table(l2);
	}
out:
	if (l2->on || l2->autoreg || l2_stuck(l2))
		schedule_delayed_work(&l2->watch,
				      msecs_to_jiffies(L2_WATCH_MS));
unlock:
	mutex_unlock(&l2_lock);
}

/* ---- the hooks ---- */

/*
 * Entries are in, or "auto" may put them in at any time: a station that goes
 * is made unauthorized first.
 */
bool wav500_dc_l2_on(struct wav500_priv *priv)
{
	return priv->dcl2 && (READ_ONCE(priv->dcl2->on) ||
			      READ_ONCE(priv->dcl2->autoreg));
}

/*
 * probe78: @mac is a station of @priv's radio now: no other radio's table may
 * lead anywhere with it. l2_lock.
 */
static void l2_drop_elsewhere(const struct wav500_priv *priv, const u8 *mac)
{
	struct l2_ent *e;
	unsigned int i;

	for (i = 0; i < DC_SLOTS; i++) {
		if (!l2_all[i] || l2_all[i]->priv == priv)
			continue;
		e = l2_lookup(l2_all[i], mac);
		if (e)
			l2_del(l2_all[i], e, "a station of another radio now");
	}
}

/*
 * A station has been authorized; process context. Also from a radio that is
 * not in DirectConnect.
 */
void wav500_dc_l2_sta_add(struct wav500_priv *priv, const u8 *addr)
{
	struct wav500_dc_l2 *l2 = priv->dcl2;
	u8 mac[ETH_ALEN] __aligned(2);

	memcpy(mac, addr, ETH_ALEN);
	mutex_lock(&l2_lock);
	l2_drop_elsewhere(priv, mac);
	if (l2)
		l2_sta_add_locked(l2, mac);
	mutex_unlock(&l2_lock);
}

/*
 * An SSID is about to start or has stopped: its number may be another
 * network's now, and must not inherit the rule. Process context.
 */
void wav500_dc_l2_vaps(struct wav500_priv *priv)
{
	struct wav500_dc_l2 *l2 = priv->dcl2;

	if (!l2)
		return;
	mutex_lock(&l2_lock);
	if (l2->on && l2_vaps_sync(l2))
		l2_off_locked(l2, "the rules of the SSIDs could not be written");
	mutex_unlock(&l2_lock);
}

/*
 * An SSID joins or leaves a bridge: its rule goes before the bridge can be told
 * anything else. A cable port of br-lan: the watch looks, at once. Under RTNL,
 * which nothing takes with l2_lock held.
 */
static int l2_netdev_event(struct notifier_block *nb, unsigned long event,
			   void *ptr)
{
	struct wav500_dc_l2 *l2 = container_of(nb, struct wav500_dc_l2, nb);
	struct netdev_notifier_changeupper_info *info = ptr;

	if (event != NETDEV_CHANGEUPPER)
		return NOTIFY_DONE;
	if (wav500_netdev_vap(l2->priv, netdev_notifier_info_to_dev(ptr)) >= 0)
		wav500_dc_l2_vaps(l2->priv);
	else if (strcmp(netdev_name(info->upper_dev), "br-lan"))
		return NOTIFY_DONE;
	wav500_dc_l2_kick(l2->priv);
	return NOTIFY_DONE;
}

/* a station is no longer authorized, or about to go; its entry is gone on return */
void wav500_dc_l2_sta_del(struct wav500_priv *priv, const u8 *mac)
{
	struct wav500_dc_l2 *l2 = priv->dcl2;
	unsigned int i;

	if (!l2)
		return;
	mutex_lock(&l2_lock);
	for (i = 0; i < L2_ENTS; i++) {
		struct l2_ent *e = &l2->ent[i];

		if ((e->kind == L2_STA &&
		     ether_addr_equal_unaligned(e->mac, mac)) ||
		    (e->kind == L2_TEST &&
		     ether_addr_equal_unaligned(e->peer, mac)))
			l2_del(l2, e, "the station leaves");
	}
	mutex_unlock(&l2_lock);
}

/* process context */
void wav500_dc_l2_off(struct wav500_priv *priv, const char *why)
{
	struct wav500_dc_l2 *l2 = priv->dcl2;

	if (!l2)
		return;
	mutex_lock(&l2_lock);
	l2_off_locked(l2, why);
	mutex_unlock(&l2_lock);
}

/* any context: mixed mode may have stopped, look at once */
void wav500_dc_l2_kick(struct wav500_priv *priv)
{
	struct wav500_dc_l2 *l2 = priv->dcl2;

	if (l2 && READ_ONCE(l2->on))
		mod_delayed_work(system_wq, &l2->watch, 0);
}

/* the radio stops; process context */
void wav500_dc_l2_destroy(struct wav500_priv *priv)
{
	struct wav500_dc_l2 *l2 = priv->dcl2;
	unsigned int i;

	if (!l2)
		return;
	mutex_lock(&l2_lock);
	l2->gone = true;
	l2->autoreg = false;
	l2_off_locked(l2, "the radio stops");
	/* what would not go: one more try */
	for (i = 0; i < L2_ENTS; i++)
		if (l2->ent[i].stuck)
			l2_del(l2, &l2->ent[i], "the radio stops");
	mutex_unlock(&l2_lock);
	cancel_delayed_work_sync(&l2->watch);
}

/* ---- the dc_l2 file ---- */

static ssize_t dc_l2_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc_l2 *l2 = priv->dcl2;
	unsigned long flags;
	unsigned int i;
	int n;

	mutex_lock(&l2_lock);
	/* fid_p8: the domain of the slot's port, 8 or 9 */
	n = sysfs_emit(buf,
		       "l2 on=%d sta=%d fid_p8=0x%02x fid_br=0x%02x ssids=0x%x added=%u removed=%u failed=%u auto=%d why=%s\n",
		       l2->on, l2->sta, l2->on ? l2->fid_p8 : 0,
		       l2->on ? l2->fid_br : 0, l2->vaps, l2->added,
		       l2->removed, l2->failed, l2->autoreg,
		       l2->autoreg && !l2->on && l2->auto_why ? l2->auto_why :
		       l2->off_why ?: "-");
	for (i = 0; i < L2_ENTS; i++) {
		const struct l2_ent *e = &l2->ent[i];

		/* a long list is cut off rather than the stations below */
		if (e->kind != L2_FREE && n < PAGE_SIZE / 2)
			n += sysfs_emit_at(buf, n,
				"l2 entry kind=%s port=%u subif=0x%04x domains=%u%s%s\n",
				l2_kind[e->kind], e->port, e->subif, e->nfid,
				e->learned ? " learned=1" : "",
				e->stuck ? " stuck=1" : "");
	}
	spin_lock_irqsave(&priv->sta_lock, flags);
	for (i = 0; i < WAV500_MAX_STAS && i < 64; i++) {
		const struct wav500_sta_entry *s = &priv->stas[i];

		if (s->used)
			n += sysfs_emit_at(buf, n,
				"l2 station vap=%u sid=%u subif=0x%04x authorized=%d\n",
				s->vap_id, s->sid,
				s->vap_id << 8 | (s->sid & 0xff),
				s->authorized);
	}
	spin_unlock_irqrestore(&priv->sta_lock, flags);
	mutex_unlock(&l2_lock);
	return n;
}

/* l2_lock held: an entry for a made-up address, to a real station */
static int l2_test_locked(struct wav500_dc_l2 *l2, const u8 *mac,
			  const u8 *sta)
{
	const char *why;
	u16 subif = 0;

	if (!l2->on)
		return -EPERM;
	why = l2_mac_refusal(l2->priv, mac);
	if (!why && !is_local_ether_addr(mac))
		why = "a test address has to be locally administered";
	/* the card only ever gets the sub-interface of a station that is there */
	if (!why && l2_station(l2->priv, sta, &subif))
		why = "no such authorized station";
	if (!why && !(l2->vaps & BIT(subif >> 8)))
		why = "its SSID is not in br-lan";
	if (why) {
		l2_log(l2, "test entry refused: %s", why);
		return -EPERM;
	}
	return l2_add(l2, L2_TEST, mac, l2->swport, subif, l2->fid_sta,
		      l2->nfid_sta, sta);
}

static int l2_wired_locked(struct wav500_dc_l2 *l2, const u8 *mac)
{
	const char *why;
	int port = 0;

	if (!l2->on)
		return -EPERM;
	why = l2_mac_refusal(l2->priv, mac);
	if (!why) {
		port = l2_wired_port(l2, mac);
		if (port < 0)
			why = "the cable switch has not learned it on one cable port";
		else if (!l2_cable_up(port))
			why = "that cable port is down";
	}
	if (why) {
		l2_log(l2, "cabled entry refused: %s (%d)", why, port);
		return -EPERM;
	}
	return l2_add(l2, L2_WIRED, mac, port, 0, &l2->fid_br, 1, NULL);
}

static void l2_drop_kind(struct wav500_dc_l2 *l2, u8 kind, const char *why)
{
	unsigned int i;

	for (i = 0; i < L2_ENTS; i++)
		if (l2->ent[i].kind == kind)
			l2_del(l2, &l2->ent[i], why);
}

/* l2_lock held: the watch does the rest, and waits while it cannot */
static int l2_auto_start_locked(struct wav500_dc_l2 *l2)
{
	if (l2->gone)
		return -ENODEV;
	if (!l2->autoreg) {
		l2->autoreg = true;
		l2->auto_on = l2->auto_sta = false;
		l2->auto_why = NULL;
		l2->passes = L2_AUTO_SCAN;
		l2_log(l2, "auto on");
		mod_delayed_work(system_wq, &l2->watch, 0);
	}
	return 0;
}

/* probe79, dc_auto */
void wav500_dc_l2_auto(struct wav500_priv *priv)
{
	if (!priv->dcl2)
		return;
	mutex_lock(&l2_lock);
	l2_auto_start_locked(priv->dcl2);
	mutex_unlock(&l2_lock);
}

/*
 * "on" / "off"
 * "sta 1" / "sta 0": entries for the authorized stations, also later ones
 * "wired <address>" / "wired 0": a device on a cable port
 * "test <made-up address> <station address>" / "test 0"
 * "auto 1" / "auto 0" (probe78): "on" and "sta 1" are kept, when they can be,
 * and cabled devices get their entries by themselves; "off" ends it too
 */
static ssize_t dc_l2_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc_l2 *l2 = priv->dcl2;
	u8 mac[ETH_ALEN] __aligned(2), sta[ETH_ALEN] __aligned(2);
	char a[18] = "", b[18] = "";
	int err = 0;

	if (mutex_lock_interruptible(&l2_lock))
		return -ERESTARTSYS;
	if (sysfs_streq(buf, "on")) {
		err = l2_on_locked(l2);
	} else if (sysfs_streq(buf, "off")) {
		l2->autoreg = l2->auto_on = l2->auto_sta = false;
		l2_off_locked(l2, "asked");
	} else if (sysfs_streq(buf, "auto 1")) {
		err = l2_auto_start_locked(l2);
	} else if (sysfs_streq(buf, "auto 0")) {
		if (l2->autoreg) {
			unsigned int i;

			l2->autoreg = false;
			for (i = 0; i < L2_ENTS; i++)
				if (l2->ent[i].kind == L2_WIRED &&
				    l2->ent[i].learned)
					l2_del(l2, &l2->ent[i], "auto off");
			if (l2->auto_sta) {
				WRITE_ONCE(l2->sta, false);
				l2_drop_kind(l2, L2_STA, "auto off");
			}
			if (l2->auto_on)
				l2_off_locked(l2, "auto off");
			l2->auto_on = l2->auto_sta = false;
			l2_log(l2, "auto off");
		}
	} else if (sysfs_streq(buf, "sta 1")) {
		if (!l2->on) {
			err = -EPERM;
		} else {
			WRITE_ONCE(l2->sta, true);
			l2_sta_all_locked(l2);
		}
	} else if (sysfs_streq(buf, "sta 0")) {
		WRITE_ONCE(l2->sta, false);
		l2_drop_kind(l2, L2_STA, "asked");
	} else if (sysfs_streq(buf, "wired 0")) {
		l2_drop_kind(l2, L2_WIRED, "asked");
	} else if (sysfs_streq(buf, "test 0")) {
		l2_drop_kind(l2, L2_TEST, "asked");
	} else if (sscanf(buf, "wired %17s", a) == 1) {
		err = mac_pton(a, mac) ? l2_wired_locked(l2, mac) : -EINVAL;
	} else if (sscanf(buf, "test %17s %17s", a, b) == 2) {
		err = mac_pton(a, mac) && mac_pton(b, sta) ?
		      l2_test_locked(l2, mac, sta) : -EINVAL;
	} else {
		err = -EINVAL;
	}
	mutex_unlock(&l2_lock);
	return err ? err : count;
}
static DEVICE_ATTR_RW(dc_l2);

int wav500_dc_l2_create(struct wav500_priv *priv, u8 port)
{
	struct wav500_dc_l2 *l2;

	l2 = devm_kzalloc(&priv->pdev->dev, sizeof(*l2), GFP_KERNEL);
	if (!l2)
		return -ENOMEM;
	l2->priv = priv;
	l2->swport = port;
	INIT_DELAYED_WORK(&l2->watch, l2_watch);
	priv->dcl2 = l2;
	return 0;
}

void wav500_dc_l2_register_sysfs(struct wav500_priv *priv)
{
	if (!priv->dcl2)
		return;
	mutex_lock(&l2_lock);
	l2_all[priv->dcl2->swport - DC_SLOT_EP(0)] = priv->dcl2;
	mutex_unlock(&l2_lock);
	if (device_create_file(&priv->pdev->dev, &dev_attr_dc_l2))
		dev_warn(&priv->pdev->dev, "DC6: dc_l2 file missing\n");
	/* without it the watch sees a change within two seconds */
	priv->dcl2->nb.notifier_call = l2_netdev_event;
	if (register_netdevice_notifier(&priv->dcl2->nb))
		priv->dcl2->nb.notifier_call = NULL;
}

void wav500_dc_l2_unregister_sysfs(struct wav500_priv *priv)
{
	if (!priv->dcl2)
		return;
	device_remove_file(&priv->pdev->dev, &dev_attr_dc_l2);
	if (priv->dcl2->nb.notifier_call)
		unregister_netdevice_notifier(&priv->dcl2->nb);
	priv->dcl2->nb.notifier_call = NULL;
	/*
	 * Also a radio that never ran DirectConnect, for which
	 * wav500_dc_stop() leaves early: no entry, no watch left behind.
	 */
	wav500_dc_l2_destroy(priv);
	mutex_lock(&l2_lock);
	l2_all[priv->dcl2->swport - DC_SLOT_EP(0)] = NULL;
	mutex_unlock(&l2_lock);
}
