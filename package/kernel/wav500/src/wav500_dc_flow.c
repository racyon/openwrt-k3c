// SPDX-License-Identifier: GPL-2.0-only
/*
 * DirectConnect, stage 6-3a: have the packet engine route one chosen flow
 * towards switch port 8 (probe78: the radio's slot's port, 8 or 9) and watch
 * what comes out. The card takes no part: port
 * 8 of the packet MAC still leads to the CPU's receive ring (channel 0), where
 * the rewritten frames are dropped. SO THE CHOSEN FLOW'S DATA DOES NOT REACH
 * THE STATION WHILE ITS SESSION IS IN.
 *
 * Nothing happens unless asked. "udp|tcp <server address> <server port>" in
 * dc_flow registers a flow_add hook with the conduit, which takes one routed
 * flow from that server to a station of this radio; "0" unregisters it, which
 * also removes the session. Without the hook the conduit behaves as before.
 *
 * probe76: "all", "all tcp" or "all udp" takes every routed flow to an
 * authorized station of this radio instead. Only while mixed mode announces:
 * a frame the packet engine sends to port 8 at any other time is dropped. The
 * conduit keeps the sessions; only counts are kept here.
 *
 * A station that leaves (or loses its authorisation) has the flow flushed,
 * after the station table was changed; flow_add refuses it from then on.
 *
 * flow_add and flow_del run under the conduit's flow mutex and take no lock
 * here, so register and unregister may be called with f->lock held, and the
 * flush from the cfg80211 station operations.
 */

#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/gswip_xrx500_rt.h>
#include <linux/in.h>
#include <linux/inet.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/xrx500_dc.h>
#include <net/flow_offload.h>

#include "wav500.h"

#define DC_FLOW_LOGS	16	/* lines per arming */
#define DC_FLOW_SIDS	256
#define DC_FLOW_STA_LINES 4	/* stations named in dc_flow */

/*
 * Stage 6-4 step 0: give the session this subif instead of the station's own,
 * to see whether the packet engine copies it into descriptor word 0. Such
 * frames must never reach the card: once used, "ann" is refused.
 */
static uint dc_test_subif;
module_param(dc_test_subif, uint, 0644);
MODULE_PARM_DESC(dc_test_subif,
		 "DC test: subif (16 bits) of the next session instead of the station's (0: the station's); \"ann\" is refused for the rest of the boot");

struct wav500_dc_flow {
	struct wav500_priv *priv;
	u8 swport;		/* the slot's switch port */
	struct mutex lock;	/* the sysfs file against radio stop */
	bool registered;	/* the hook is with the conduit */

	/* the server of the chosen flow; changes only while not registered */
	__be32 server;
	u16 port;
	u8 proto;
	bool all;		/* every flow; proto 0: TCP and UDP */

	/* written under the conduit's flow mutex, read without for dc_stats */
	bool active;		/* a flow is ours */
	unsigned long cookie;
	struct gswip_xrx500_rt_flow flow;	/* the last one taken */
	u32 calls;		/* flow_add calls, any flow */
	u32 offered;		/* ... from the chosen server */
	u32 added, deleted, rejected, busy, wrong_dev, from_wifi;
	char wrong_name[IFNAMSIZ];
	u32 logged;
	/* "all": sessions in now, the most there were, and by protocol */
	u32 live, peak, added_tcp, added_udp;
	/* by station id (the low byte of the subif); for a second station */
	u16 sta_live[DC_FLOW_SIDS];
	u32 sta_added[DC_FLOW_SIDS];

	u32 flushed;		/* under the wiphy lock */
	u32 sta_left;		/* departures (a removal counts twice); wiphy lock */
	bool test_subif_used;
};

static bool dc_flow_may_log(struct wav500_dc_flow *f)
{
	if (f->logged >= DC_FLOW_LOGS)
		return false;
	f->logged++;
	return true;
}

/*
 * From one SSID to another, routed and allowed by the firewall: on one radio the
 * frame would have to leave by the port it came in on, which the switch is not
 * known to do here. The processor carries these. A bridge: the port behind it
 * was not found, it may be an SSID.
 */
static bool dc_flow_from_wifi(const struct flow_cls_offload *cls)
{
	struct flow_match_meta m;
	struct net_device *in;
	bool ret;

	if (!cls->rule ||
	    !flow_rule_match_key(cls->rule, FLOW_DISSECTOR_KEY_META))
		return false;
	flow_rule_match_meta(cls->rule, &m);
	rcu_read_lock();
	in = dev_get_by_index_rcu(&init_net, m.key->ingress_ifindex);
	ret = in && (in->ieee80211_ptr || netif_is_bridge_master(in));
	rcu_read_unlock();
	return ret;
}

/*
 * The conduit asks about every routed flow it is about to install, once for
 * each conduit's flow block. -ENODEV: not ours, carry on as without the hook.
 */
static int dc_flow_add(void *ctx, struct flow_cls_offload *cls,
		       struct net_device *odev, int dsa_port,
		       struct gswip_xrx500_rt_flow *flow)
{
	struct wav500_dc_flow *f = ctx;
	struct device *dev = &f->priv->pdev->dev;
	__be32 saddr, daddr, naddr;
	bool auth = false;
	u16 sid = 0;
	u16 test;
	int vap;

	f->calls++;
	if (flow->upstream)
		return -ENODEV;
	/* the conduit only offers TCP and UDP */
	if (!f->all && (flow->ipv6 || flow->saddr != ntohl(f->server) ||
			flow->sport != f->port))
		return -ENODEV;
	if (f->proto &&
	    flow->ext_id != (f->proto == IPPROTO_TCP ?
			     GSWIP_XRX500_RT_EXT_ID_TCP :
			     GSWIP_XRX500_RT_EXT_ID_UDP))
		return -ENODEV;
	f->offered++;

	vap = dsa_port < 0 ? wav500_netdev_vap(f->priv, odev) : -ENODEV;
	if (vap < 0) {
		f->wrong_dev++;
		strscpy(f->wrong_name, netdev_name(odev), sizeof(f->wrong_name));
		/* "all": a download to a cable port or the other radio */
		if (!f->all && dc_flow_may_log(f))
			dev_info(dev, "DC6: flow offered with output %s, not an interface of this radio: not taken\n",
				 netdev_name(odev));
		return -ENODEV;
	}
	/* what goes to the access point a client has joined stays with the CPU */
	if (wav500_vap_is_client(f->priv, vap)) {
		f->rejected++;
		return -EOPNOTSUPP;
	}
	/* not -ENODEV: a station that is gone gets no session by any path */
	if (wav500_sta_find_tx(f->priv, vap, flow->dmac, &sid, &auth) || !auth) {
		f->rejected++;
		if (dc_flow_may_log(f))
			dev_info(dev, "DC6: flow refused: its station is gone or not authorized (vap %d)\n",
				 vap);
		return -ENOENT;
	}
	if (!f->all && f->active) {
		f->busy++;
		return -ENODEV;
	}
	if (dc_flow_from_wifi(cls)) {
		f->from_wifi++;
		return -ENODEV;
	}
	/* VLANs, or another network on a cable port: by the processor */
	if (!wav500_dc_running(f->priv) ||
	    (f->all && (!wav500_dc_mix_running(f->priv) ||
			wav500_dc_net_why()))) {
		f->busy++;
		return -ENODEV;
	}

	flow->ports = BIT(f->swport);
	flow->subif = vap << 8 | (sid & 0xff);
	test = f->all ? 0 : READ_ONCE(dc_test_subif);
	if (test) {
		/* latched before the session can exist */
		WRITE_ONCE(f->test_subif_used, true);
		dev_info(dev, "DC6: TEST subif 0x%04x instead of 0x%04x; \"ann\" is refused until reboot\n",
			 test, flow->subif);
		flow->subif = test;
	}
	f->flow = *flow;
	f->cookie = cls->cookie;
	f->active = true;
	f->added++;
	f->live++;
	if (f->live > f->peak)
		f->peak = f->live;
	if (flow->ext_id == GSWIP_XRX500_RT_EXT_ID_TCP)
		f->added_tcp++;
	else
		f->added_udp++;
	f->sta_live[flow->subif & 0xff]++;
	f->sta_added[flow->subif & 0xff]++;
	saddr = cpu_to_be32(flow->saddr);
	daddr = cpu_to_be32(flow->daddr);
	naddr = cpu_to_be32(flow->nat_addr);
	/* many flows: the first lines only */
	if (flow->ipv6 && dc_flow_may_log(f))
		dev_info(dev, "DC6: flow taken: IPv6, port %u > %u, ports 0x%x subif 0x%04x\n",
			 flow->sport, flow->dport, flow->ports, flow->subif);
	else if (!flow->ipv6 && dc_flow_may_log(f))
		dev_info(dev, "DC6: flow taken: %pI4:%u > %pI4:%u, to %pI4:%u, ports 0x%x subif 0x%04x\n",
			 &saddr, flow->sport, &daddr, flow->dport, &naddr,
			 flow->nat_port, flow->ports, flow->subif);
	return 0;
}

/* The flow is gone from the conduit's list, for whatever reason. */
static void dc_flow_del(void *ctx, unsigned long cookie,
			const struct gswip_xrx500_rt_flow *flow)
{
	struct wav500_dc_flow *f = ctx;

	/*
	 * Called for every flow flow_add claimed, also when the session then
	 * could not be written.
	 */
	if (!f->all) {
		if (!f->active || cookie != f->cookie)
			return;
		f->active = false;
	}
	if (!f->live)
		return;
	f->live--;
	if (f->sta_live[flow->subif & 0xff])
		f->sta_live[flow->subif & 0xff]--;
	f->deleted++;
	if (dc_flow_may_log(f))
		dev_info(&f->priv->pdev->dev, "DC6: flow removed\n");
}

static const struct xrx500_wlan_ops dc_flow_ops = {
	.flow_add = dc_flow_add,
	.flow_del = dc_flow_del,
};

/* Only our flows lead to the slot's port. */
struct dc_flow_match {
	u32 ports;
	const u8 *mac;
};

static bool dc_flow_to(void *arg, const struct gswip_xrx500_rt_flow *flow,
		       int iifindex, int oifindex)
{
	const struct dc_flow_match *m = arg;

	return flow->ports == m->ports &&
	       ether_addr_equal_unaligned(flow->dmac, m->mac);
}

/*
 * A station left or is no longer authorized; its table entry says so already.
 * A flow_add that still saw it has finished before the flush takes the
 * conduit's mutex, so the flush finds its flow. Process context.
 */
void wav500_dc_flow_sta_gone(struct wav500_priv *priv, const u8 *mac)
{
	struct wav500_dc_flow *f = priv->dcf;
	struct dc_flow_match m = { .mac = mac };
	int n;

	if (!f)
		return;
	/* any station, with a flow or not: "ann" looks at this */
	WRITE_ONCE(f->sta_left, f->sta_left + 1);
	m.ports = BIT(f->swport);
	n = xrx500_wlan_flow_flush(dc_flow_to, &m);
	if (n) {
		f->flushed += n;
		dev_info(&priv->pdev->dev,
			 "DC6: %d flow(s) flushed, the station left\n", n);
	}
}

static bool dc_flow_any(void *arg, const struct gswip_xrx500_rt_flow *flow,
			int iifindex, int oifindex)
{
	const struct dc_flow_match *m = arg;

	return flow->ports == m->ports;
}

/*
 * probe77: every session of ours goes, because the packet engine's frames have
 * to stop; wav500_dc_mix_running() is false already. Process context.
 */
int wav500_dc_flow_flush_all(struct wav500_priv *priv)
{
	struct wav500_dc_flow *f = priv->dcf;
	struct dc_flow_match m = { };
	int n;

	if (!f)
		return 0;
	m.ports = BIT(f->swport);
	n = xrx500_wlan_flow_flush(dc_flow_any, &m);
	if (n > 0)
		f->flushed += n;
	return n;
}

u32 wav500_dc_flow_sta_left(struct wav500_priv *priv)
{
	struct wav500_dc_flow *f = priv->dcf;

	return f ? READ_ONCE(f->sta_left) : 0;
}

/*
 * A station is about to be taken from the firmware. Counted under tx_lock, so
 * that no frame of the packet engine is announced after this has returned.
 */
void wav500_dc_flow_sta_leaving(struct wav500_priv *priv)
{
	struct wav500_dc_flow *f = priv->dcf;
	unsigned long flags;

	if (!f)
		return;
	spin_lock_irqsave(&priv->tx_lock, flags);
	WRITE_ONCE(f->sta_left, f->sta_left + 1);
	spin_unlock_irqrestore(&priv->tx_lock, flags);
}

bool wav500_dc_flow_test_subif(struct wav500_priv *priv)
{
	struct wav500_dc_flow *f = priv->dcf;

	return f && READ_ONCE(f->test_subif_used);
}

/* Also removes the session: unregistering calls flow_del for it. */
static void dc_flow_off(struct wav500_dc_flow *f)
{
	lockdep_assert_held(&f->lock);
	if (!f->registered)
		return;
	xrx500_wlan_unregister(&dc_flow_ops, f);
	f->registered = false;
	dev_info(&f->priv->pdev->dev, "DC6: flow hook off\n");
}

/* f->lock held, the hook away: no session of ours is in */
static int dc_flow_on(struct wav500_dc_flow *f, bool all, __be32 server,
		      u16 port, u8 proto)
{
	int err;

	f->all = all;
	f->server = server;
	f->port = port;
	f->proto = proto;
	f->logged = 0;
	f->active = false;
	f->live = 0;
	f->peak = 0;
	memset(f->sta_live, 0, sizeof(f->sta_live));
	err = xrx500_wlan_register(&dc_flow_ops, f, 0);
	if (!err)
		f->registered = true;
	return err;
}

/* probe79, dc_auto: the same as "all" written to dc_flow */
int wav500_dc_flow_all(struct wav500_priv *priv)
{
	struct wav500_dc_flow *f = priv->dcf;
	int err = -EPERM;

	if (!f)
		return -ENODEV;
	mutex_lock(&f->lock);
	dc_flow_off(f);
	if (wav500_dc_running(priv) && wav500_dc_mix_running(priv))
		err = dc_flow_on(f, true, 0, 0, 0);
	if (!err)
		dev_info(&priv->pdev->dev,
			 "DC6: flow hook on for every TCP and UDP flow to a station of this radio\n");
	mutex_unlock(&f->lock);
	return err;
}

/* The radio stops; wav500_dc_running() is false already. */
void wav500_dc_flow_stop(struct wav500_priv *priv)
{
	struct wav500_dc_flow *f = priv->dcf;

	if (!f)
		return;
	mutex_lock(&f->lock);
	dc_flow_off(f);
	mutex_unlock(&f->lock);
}

int wav500_dc_flow_format(struct wav500_priv *priv, char *buf, size_t size)
{
	struct wav500_dc_flow *f = priv->dcf;
	__be32 saddr, daddr, naddr;
	int n, i, lines = 0;
	u32 live;

	if (!f)
		return 0;
	saddr = cpu_to_be32(f->flow.saddr);
	daddr = cpu_to_be32(f->flow.daddr);
	naddr = cpu_to_be32(f->flow.nat_addr);
	live = READ_ONCE(f->live);
	n = scnprintf(buf, size,
		"flow hook=%d sel=%s%s %pI4:%u active=%u peak=%u added=%u added_tcp=%u added_udp=%u deleted=%u rejected=%u flushed=%u offered=%u busy=%u wrong_dev=%u(%s) from_wifi=%u calls=%u\n"
		"flow last=%pI4:%u>%pI4:%u to=%pI4:%u ports=0x%x subif=0x%04x test_subif_used=%d sta_left=%u\n",
		f->registered, f->all ? "all-" : "",
		f->proto == IPPROTO_TCP ? "tcp" :
		f->proto == IPPROTO_UDP ? "udp" : f->all ? "tcp,udp" : "none",
		&f->server, f->port, live, f->peak, f->added, f->added_tcp,
		f->added_udp, f->deleted, f->rejected, f->flushed, f->offered,
		f->busy, f->wrong_dev, f->wrong_dev ? f->wrong_name : "",
		f->from_wifi,
		f->calls,
		&saddr, f->flow.sport, &daddr, f->flow.dport, &naddr,
		f->flow.nat_port, f->flow.ports, f->flow.subif,
		f->test_subif_used, f->sta_left);
	for (i = 0; i < DC_FLOW_SIDS && lines < DC_FLOW_STA_LINES; i++) {
		if (!f->sta_added[i])
			continue;
		n += scnprintf(buf + n, size - n,
			       "flow sta sid=%d active=%u added=%u\n", i,
			       f->sta_live[i], f->sta_added[i]);
		lines++;
	}
	return n;
}

static ssize_t dc_flow_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));

	return wav500_dc_flow_format(priv, buf, PAGE_SIZE);
}

/*
 * "udp <address> <port>" or "tcp <address> <port>": the server; "all", "all
 * tcp", "all udp": every flow to a station of this radio; "0": off
 */
static ssize_t dc_flow_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc_flow *f = priv->dcf;
	bool off = sysfs_streq(buf, "0");
	bool all_tcp = sysfs_streq(buf, "all tcp");
	bool all_udp = sysfs_streq(buf, "all udp");
	bool all = all_tcp || all_udp || sysfs_streq(buf, "all");
	char proto[4], ip[16];
	const char *end;
	unsigned int port = 0;
	__be32 addr = 0;
	ssize_t ret = count;
	u8 l4 = 0;
	int err;

	if (all) {
		l4 = all_tcp ? IPPROTO_TCP : all_udp ? IPPROTO_UDP : 0;
	} else if (!off) {
		if (sscanf(buf, "%3s %15s %u", proto, ip, &port) != 3 ||
		    !port || port > 0xffff)
			return -EINVAL;
		if (!strcmp(proto, "udp"))
			l4 = IPPROTO_UDP;
		else if (!strcmp(proto, "tcp"))
			l4 = IPPROTO_TCP;
		else
			return -EINVAL;
		if (!in4_pton(ip, -1, (u8 *)&addr, -1, &end) || *end)
			return -EINVAL;
	}

	if (mutex_lock_interruptible(&f->lock))
		return -ERESTARTSYS;
	/* the chosen server only changes with the hook away */
	dc_flow_off(f);
	if (off)
		goto out;
	if (!wav500_dc_running(priv)) {
		dev_info(dev, "DC6: flow hook not set: the radio is not running or DC transmit is stopped\n");
		ret = -EPERM;
		goto out;
	}
	if (all && !wav500_dc_mix_running(priv)) {
		dev_info(dev, "DC6: flow hook not set: \"all\" needs mixed mode running\n");
		ret = -EPERM;
		goto out;
	}
	err = dc_flow_on(f, all, addr, port, l4);
	if (err) {
		ret = err;
		goto out;
	}
	if (all)
		dev_info(dev, "DC6: flow hook on for every %s flow to a station of this radio\n",
			 all_tcp ? "TCP" : all_udp ? "UDP" : "TCP and UDP");
	else
		dev_info(dev, "DC6: flow hook on for %s from %pI4:%u\n",
			 proto, &addr, port);
out:
	mutex_unlock(&f->lock);
	return ret;
}
static DEVICE_ATTR_RW(dc_flow);

int wav500_dc_flow_create(struct wav500_priv *priv, u8 port)
{
	struct wav500_dc_flow *f;

	f = devm_kzalloc(&priv->pdev->dev, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->priv = priv;
	f->swport = port;
	mutex_init(&f->lock);
	priv->dcf = f;
	return 0;
}

void wav500_dc_flow_register_sysfs(struct wav500_priv *priv)
{
	if (priv->dcf && device_create_file(&priv->pdev->dev, &dev_attr_dc_flow))
		dev_warn(&priv->pdev->dev, "DC6: dc_flow file missing\n");
}

void wav500_dc_flow_unregister_sysfs(struct wav500_priv *priv)
{
	if (priv->dcf)
		device_remove_file(&priv->pdev->dev, &dev_attr_dc_flow);
}
