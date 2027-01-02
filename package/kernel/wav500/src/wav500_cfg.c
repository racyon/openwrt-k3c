// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Blue Cave OpenWrt Bringup Contributors
 *
 * Intel / Lantiq WAV500 (WAV514/WAV524, gen5b) cfg80211 layer.
 * Hardware register, CHI, and UMI protocol details derived from
 * Intel/Lantiq/ASUS GPL-2.0 vendor sources.
 *
 * Registers 2.4 GHz (phy0 / wlan0) and 5 GHz (phy1 / wlan1) FullMAC wiphys
 * and wires cfg80211_ops to the WAV500 UMI management IPC.
 */

#include <crypto/aes.h>
#include <crypto/utils.h>
#include <linux/etherdevice.h>
#include <linux/icmpv6.h>
#include <linux/ieee80211.h>
#include <linux/igmp.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netdevice.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <net/cfg80211.h>

#include "wav500.h"

/* Per-channel dwell for the FW SET_CHAN scan sweep.  Covers the active
 * probe-response wait; 5 GHz (25 chans) finishes in ~3 s.
 */
#define WAV500_SCAN_DWELL_MS	120

static void wav500_scan_finish(struct wav500_priv *priv, bool aborted);
static void wav500_cac_abort(struct wav500_priv *priv, bool notify);
static void wav500_csa_cancel(struct wav500_priv *priv);
static void wav500_csa_cancel_vif(struct wav500_vif *vif);
static void wav500_bcast_deauth_wait(struct wav500_vif *vif);

#define CHAN2G(_ch, _freq) { \
	.band = NL80211_BAND_2GHZ, \
	.center_freq = (_freq), \
	.hw_value = (_ch), \
	.max_power = WAV500_TXPOWER_MAX, \
}

#define CHAN5G(_ch, _freq) { \
	.band = NL80211_BAND_5GHZ, \
	.center_freq = (_freq), \
	.hw_value = (_ch), \
	.max_power = WAV500_TXPOWER_MAX, \
}

/* DFS/NO_IR flags and per-channel regulatory limits come from cfg80211 /
 * wireless-regdb (/lib/firmware/regulatory.db).
 */
static struct ieee80211_channel wav500_2ghz_channels[] = {
	CHAN2G(1, 2412),  CHAN2G(2, 2417),  CHAN2G(3, 2422),  CHAN2G(4, 2427),
	CHAN2G(5, 2432),  CHAN2G(6, 2437),  CHAN2G(7, 2442),  CHAN2G(8, 2447),
	CHAN2G(9, 2452),  CHAN2G(10, 2457), CHAN2G(11, 2462), CHAN2G(12, 2467),
	CHAN2G(13, 2472),
};

static struct ieee80211_channel wav500_5ghz_channels[] = {
	CHAN5G(36, 5180),  CHAN5G(40, 5200),  CHAN5G(44, 5220),  CHAN5G(48, 5240),
	CHAN5G(52, 5260),  CHAN5G(56, 5280),  CHAN5G(60, 5300),  CHAN5G(64, 5320),
	CHAN5G(100, 5500), CHAN5G(104, 5520), CHAN5G(108, 5540), CHAN5G(112, 5560),
	CHAN5G(116, 5580), CHAN5G(120, 5600), CHAN5G(124, 5620), CHAN5G(128, 5640),
	CHAN5G(132, 5660), CHAN5G(136, 5680), CHAN5G(140, 5700), CHAN5G(144, 5720),
	CHAN5G(149, 5745), CHAN5G(153, 5765), CHAN5G(157, 5785), CHAN5G(161, 5805),
	CHAN5G(165, 5825),
};

/*
 * Channels 52-144 need radar detection, which this driver has no tested support
 * for: they are not offered unless asked for.
 */
static bool dfs_channels;
module_param(dfs_channels, bool, 0444);
MODULE_PARM_DESC(dfs_channels, "offer the DFS channels 52-144 (radar handling untested: N)");

static bool client = true;
module_param(client, bool, 0444);
MODULE_PARM_DESC(client, "offer the client (station) role, to join another access point (Y)");

/*
 * A station that does not hear that the access point goes away stays
 * "connected" to it for good, also after the access point is back: the
 * firmware does not pass on frames of stations it does not know, so hostapd
 * cannot tell them to go. hostapd says goodbye with one broadcast frame, which
 * waits for the beacon that wakes sleeping stations (every second one, 205 ms),
 * and the firmware reports it sent before it is on the air.
 */
static unsigned int deauth_wait_ms = 300;
module_param(deauth_wait_ms, uint, 0644);
MODULE_PARM_DESC(deauth_wait_ms,
		 "time for a broadcast deauthentication to go out before the stations and the access point are removed, 0 = none (300)");

#define WAV500_DEAUTH_LEN \
	offsetofend(struct ieee80211_mgmt, u.deauth.reason_code)
#define WAV500_GONE_INTERVAL	msecs_to_jiffies(300)
static unsigned int gone_rounds = 10;
module_param(gone_rounds, uint, 0644);
MODULE_PARM_DESC(gone_rounds,
		 "after a start, how often to tell each station connected before the stop that it no longer is, 0 = never (10)");

static struct ieee80211_rate wav500_2ghz_rates[] = {
	{ .bitrate = 10,  .hw_value = 0 },
	{ .bitrate = 20,  .hw_value = 1, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 55,  .hw_value = 2, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 110, .hw_value = 3, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 60,  .hw_value = 4 },
	{ .bitrate = 90,  .hw_value = 5 },
	{ .bitrate = 120, .hw_value = 6 },
	{ .bitrate = 180, .hw_value = 7 },
	{ .bitrate = 240, .hw_value = 8 },
	{ .bitrate = 360, .hw_value = 9 },
	{ .bitrate = 480, .hw_value = 10 },
	{ .bitrate = 540, .hw_value = 11 },
};

static struct ieee80211_rate wav500_5ghz_rates[] = {
	{ .bitrate = 60,  .hw_value = 4 },
	{ .bitrate = 90,  .hw_value = 5 },
	{ .bitrate = 120, .hw_value = 6 },
	{ .bitrate = 180, .hw_value = 7 },
	{ .bitrate = 240, .hw_value = 8 },
	{ .bitrate = 360, .hw_value = 9 },
	{ .bitrate = 480, .hw_value = 10 },
	{ .bitrate = 540, .hw_value = 11 },
};

static struct ieee80211_supported_band wav500_band_2ghz = {
	.band = NL80211_BAND_2GHZ,
	.channels = wav500_2ghz_channels,
	.n_channels = ARRAY_SIZE(wav500_2ghz_channels),
	.bitrates = wav500_2ghz_rates,
	.n_bitrates = ARRAY_SIZE(wav500_2ghz_rates),
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_LDPC_CODING |
		       IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		       IEEE80211_HT_CAP_SM_PS |
		       IEEE80211_HT_CAP_SGI_20 |
		       IEEE80211_HT_CAP_SGI_40 |
		       IEEE80211_HT_CAP_TX_STBC |
		       (1 << IEEE80211_HT_CAP_RX_STBC_SHIFT),
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_4,
		.mcs = {
			.rx_mask = { 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0 },
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
};

static struct ieee80211_supported_band wav500_band_5ghz = {
	.band = NL80211_BAND_5GHZ,
	.channels = wav500_5ghz_channels,
	.n_channels = ARRAY_SIZE(wav500_5ghz_channels),
	.bitrates = wav500_5ghz_rates,
	.n_bitrates = ARRAY_SIZE(wav500_5ghz_rates),
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_LDPC_CODING |
		       IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		       IEEE80211_HT_CAP_SM_PS |
		       IEEE80211_HT_CAP_SGI_20 |
		       IEEE80211_HT_CAP_SGI_40 |
		       IEEE80211_HT_CAP_TX_STBC |
		       (1 << IEEE80211_HT_CAP_RX_STBC_SHIFT),
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_4,
		.mcs = {
			.rx_mask = { 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0 },
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
	.vht_cap = {
		.vht_supported = true,
		.cap = IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_3895 |
		       IEEE80211_VHT_CAP_RXLDPC |
		       IEEE80211_VHT_CAP_SHORT_GI_80 |
		       IEEE80211_VHT_CAP_TXSTBC |
		       IEEE80211_VHT_CAP_RXSTBC_1 |
		       /*
			* Single user beamforming, as stock offers it. Only in
			* the beacon if hostapd's vht_capab asks for it. The
			* sounding dimensions follow the antennas, see below.
			*/
		       IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE |
		       IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE |
		       (3 << IEEE80211_VHT_CAP_BEAMFORMEE_STS_SHIFT) |
		       IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK,
		.vht_mcs = {
			.rx_mcs_map = cpu_to_le16(0xffaa),
			.tx_mcs_map = cpu_to_le16(0xffaa),
		},
	},
};

static const u32 wav500_cipher_suites[] = {
	WLAN_CIPHER_SUITE_TKIP,
	WLAN_CIPHER_SUITE_CCMP,
	WLAN_CIPHER_SUITE_AES_CMAC,
};

static int wav500_ndo_open(struct net_device *ndev)
{
	struct wav500_vif *vif = netdev_priv(ndev);
	struct wav500_priv *priv = vif->priv;
	int ret;

	/* Boot on first use: hostapd scans before start_ap would boot it. */
	ret = wav500_boot_fw(priv);
	if (ret)
		return ret;

	if (priv->open_vifs == 0) {
		napi_enable(&priv->napi);
		if (priv->dp_irq_enabled)
			napi_schedule(&priv->napi);
	}
	priv->open_vifs++;
	if (wav500_vif_is_client(vif)) {
		wiphy_lock(priv->wiphy);
		ret = wav500_sta_open(vif);
		wiphy_unlock(priv->wiphy);
		if (ret) {
			if (--priv->open_vifs == 0)
				napi_disable(&priv->napi);
			return ret;
		}
	}
	netif_start_queue(ndev);
	return 0;
}

static int wav500_ndo_stop(struct net_device *ndev)
{
	struct wav500_vif *vif = netdev_priv(ndev);
	struct wav500_priv *priv = vif->priv;

	netif_stop_queue(ndev);

	/* cfg80211 frees the request of a scan on this interface right after
	 * this. stop_ap ends one only when no other AP is left, and is not
	 * called at all when the AP was not started yet.
	 */
	wiphy_lock(priv->wiphy);
	if (priv->scanning && priv->scan_req &&
	    priv->scan_req->wdev == &vif->wdev) {
		wiphy_delayed_work_cancel(priv->wiphy, &priv->scan_work);
		wav500_scan_finish(priv, true);
	}
	wav500_sta_stop(vif);
	wiphy_unlock(priv->wiphy);

	if (priv->open_vifs > 0 && --priv->open_vifs == 0)
		napi_disable(&priv->napi);
	return 0;
}

static bool wav500_is_group_query(const struct sk_buff *skb)
{
	const struct ethhdr *eh = (const void *)skb->data;
	const u8 *p;
	u8 b[8];

	if (skb_headlen(skb) < ETH_HLEN || !is_multicast_ether_addr(eh->h_dest))
		return false;
	if (eh->h_proto == htons(ETH_P_IP)) {
		const struct iphdr *iph;
		struct iphdr buf;

		iph = skb_header_pointer(skb, ETH_HLEN, sizeof(buf), &buf);
		if (!iph || iph->protocol != IPPROTO_IGMP || iph->ihl < 5)
			return false;
		p = skb_header_pointer(skb, ETH_HLEN + iph->ihl * 4, 1, b);
		return p && *p == IGMP_HOST_MEMBERSHIP_QUERY;
	}
	if (eh->h_proto == htons(ETH_P_IPV6)) {
		/* MLD: always one hop-by-hop header, of 8 bytes */
		p = skb_header_pointer(skb, ETH_HLEN +
				       offsetof(struct ipv6hdr, nexthdr), 1, b);
		if (!p || *p != IPPROTO_HOPOPTS)
			return false;
		p = skb_header_pointer(skb, ETH_HLEN + sizeof(struct ipv6hdr),
				       2, b);
		if (!p || p[0] != IPPROTO_ICMPV6 || p[1])
			return false;
		p = skb_header_pointer(skb, ETH_HLEN + sizeof(struct ipv6hdr) + 8,
				       1, b);
		return p && *p == ICMPV6_MGM_QUERY;
	}
	return false;
}

/* The question who still wants a group, to each station by itself as well. A
 * group frame is sent once and not acknowledged, and a station that saves power
 * misses many of them; no answer means the bridge cuts it off from the group.
 */
static void wav500_group_query_to_stas(struct wav500_vif *vif,
				       const struct sk_buff *skb)
{
	struct wav500_priv *priv = vif->priv;
	int i;

	for (i = 0; i < WAV500_MAX_STAS; i++) {
		const struct wav500_sta_entry *s = &priv->stas[i];
		struct sk_buff *copy;

		/* paired with wav500_sta_register(), as in wav500_sta_find_tx() */
		if (!smp_load_acquire(&s->used) ||
		    READ_ONCE(s->vap_id) != vif->vap_id ||
		    !READ_ONCE(s->authorized))
			continue;
		copy = skb_copy(skb, GFP_ATOMIC);
		if (!copy)
			return;
		ether_addr_copy(copy->data, s->mac);
		if (wav500_dma_tx_data(priv, vif->vap_id, copy, false))
			dev_kfree_skb_any(copy);
	}
}

static netdev_tx_t wav500_ndo_start_xmit(struct sk_buff *skb,
					 struct net_device *ndev)
{
	struct wav500_vif *vif = netdev_priv(ndev);
	struct wav500_priv *priv = vif->priv;
	bool xmit_more = netdev_xmit_more();
	u32 len = skb->len;
	int ret;

	if (!priv->dp_inited ||
	    !(vif->ap_started || wav500_sta_is_up(vif))) {
		wav500_dma_tx_flush_db(priv);
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	/* a client has one peer, which gets every group frame as it is */
	if (vif->ap_started && unlikely(wav500_is_group_query(skb)))
		wav500_group_query_to_stas(vif, skb);

	ret = wav500_dma_tx_data(priv, vif->vap_id, skb, xmit_more);
	if (ret == -EBUSY) {
		u32 wake_thresh;

		wav500_dma_tx_flush_db(priv);
		if (skb->protocol == htons(ETH_P_PAE)) {
			ndev->stats.tx_dropped++;
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
		/* DC does not use tx_ring: same stop and recheck, on its own
		 * count of unreturned frames.
		 */
		if (wav500_dc_of(priv)) {
			netif_stop_queue(ndev);
			smp_mb();
			if (wav500_dc_tx_room(priv))
				netif_wake_queue(ndev);
			return NETDEV_TX_BUSY;
		}
		wake_thresh = priv->tx_ring.count > WAV500_TX_WAKE_HEADROOM ?
			      priv->tx_ring.count - WAV500_TX_WAKE_HEADROOM :
			      priv->tx_ring.count - 1;

		/* Ring full: pause queue and return NETDEV_TX_BUSY so the qdisc
		 * requeues the skb instead of dropping TCP packets.  Barrier +
		 * recheck prevents a lost wakeup with concurrent NAPI drain.
		 */
		netif_stop_queue(ndev);
		smp_mb();
		if (READ_ONCE(priv->tx_ring.in_use_cnt) <= wake_thresh)
			netif_wake_queue(ndev);
		napi_schedule(&priv->napi);
		return NETDEV_TX_BUSY;
	}
	if (ret) {
		wav500_dma_tx_flush_db(priv);
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	ndev->stats.tx_packets++;
	ndev->stats.tx_bytes += len;

	if (wav500_dc_of(priv)) {
		if (wav500_dc_tx_full(priv)) {
			netif_stop_queue(ndev);
			smp_mb();
			if (wav500_dc_tx_room(priv))
				netif_wake_queue(ndev);
		}
		return NETDEV_TX_OK;
	}

	/* Proactively pause before the ring completely fills so backpressure
	 * engages smoothly without hitting the -EBUSY slow path.
	 */
	if (READ_ONCE(priv->tx_ring.in_use_cnt) + WAV500_TX_STOP_HEADROOM >=
	    priv->tx_ring.count) {
		u32 wake_thresh = priv->tx_ring.count > WAV500_TX_WAKE_HEADROOM ?
				  priv->tx_ring.count - WAV500_TX_WAKE_HEADROOM :
				  priv->tx_ring.count - 1;

		netif_stop_queue(ndev);
		smp_mb();
		if (READ_ONCE(priv->tx_ring.in_use_cnt) <= wake_thresh)
			netif_wake_queue(ndev);
		napi_schedule(&priv->napi);
	}
	return NETDEV_TX_OK;
}

/* Software flow-table (nft_flow_offload) forward path for the AP netdev.
 *
 * phy1-ap0 is a br-lan bridge port, so when the kernel flow table builds the
 * egress path for a LAN->Wi-Fi flow, br_fill_forward_path() records the bridge
 * hop, drops ctx->dev to this netdev and calls us with ctx->daddr set to the
 * client MAC. We confirm the destination is an associated station; if it is,
 * the Wi-Fi leg is this netdev itself, so we emit a DEV_PATH_IEEE80211 hop for
 * it and set ctx->dev to NULL to end the walk (dev_fill_forward_path() loops
 * while ctx->dev advances, and WARNs if a handler leaves it unchanged). The
 * flow table then caches the bridge hop and forwards straight to our TX queue
 * (ndo_start_xmit / PCI rings). An unassociated or unknown destination returns
 * -ENOENT so the flow is left to the normal path rather than being forwarded to
 * a station that is not present.
 *
 * We deliberately do NOT implement ndo_setup_tc(TC_SETUP_FT): a Wi-Fi flow
 * cannot be injected into the PCI radio by the PAE fabric without DCDP, and a
 * stub block callback returning success would make the flow table mark the flow
 * as hardware-offloaded and poll stats for a session that never runs. Software
 * flow offload works with only this ndo in place.
 */
static int wav500_ndo_fill_forward_path(struct net_device_path_ctx *ctx,
					struct net_device_path *path)
{
	struct wav500_vif *vif = netdev_priv(ctx->dev);
	bool authorized;
	u16 sid;

	if (wav500_vif_is_client(vif)) {
		/*
		 * Everything goes to the access point joined. Without
		 * dc_uplink_hw the flow table does not take such flows at all.
		 */
		if (!wav500_dc_uplink_hw() || !wav500_sta_is_up(vif) ||
		    wav500_sta_tx_sid(vif, &sid, &authorized) || !authorized)
			return -ENOENT;
	} else if (!vif->ap_started ||
		   /* not before the handshake: xmit would drop the frames */
		   wav500_sta_find_tx(vif->priv, vif->vap_id, ctx->daddr, &sid,
				      &authorized) || !authorized) {
		return -ENOENT;
	}

	path->type = DEV_PATH_IEEE80211;
	path->dev = ctx->dev;
	ctx->dev = NULL;
	return 0;
}

static const struct net_device_ops wav500_netdev_ops = {
	.ndo_open = wav500_ndo_open,
	.ndo_stop = wav500_ndo_stop,
	.ndo_start_xmit = wav500_ndo_start_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_fill_forward_path = wav500_ndo_fill_forward_path,
};

#ifdef WAV500_DC
int wav500_netdev_vap(struct wav500_priv *priv, const struct net_device *dev)
{
	const struct wav500_vif *vif;

	if (dev->netdev_ops != &wav500_netdev_ops)
		return -ENODEV;
	vif = netdev_priv(dev);
	return vif->priv == priv ? vif->vap_id : -ENODEV;
}

/* the interface of either radio that @dev is, or NULL */
struct wav500_vif *wav500_netdev_vif(const struct net_device *dev)
{
	return dev->netdev_ops == &wav500_netdev_ops ? netdev_priv(dev) : NULL;
}
#endif

static u8 wav500_nl_width_to_umi(enum nl80211_chan_width w)
{
	switch (w) {
	case NL80211_CHAN_WIDTH_20_NOHT:
	case NL80211_CHAN_WIDTH_20:
		return 0;
	case NL80211_CHAN_WIDTH_40:
		return 1;
	case NL80211_CHAN_WIDTH_80:
		return 2;
	default:
		return 0;
	}
}

static int wav500_cfg_change_virtual_intf(struct wiphy *wiphy,
					  struct net_device *dev,
					  enum nl80211_iftype type,
					  struct vif_params *params)
{
	struct wav500_vif *vif = netdev_priv(dev);

	if (type != NL80211_IFTYPE_AP && type != NL80211_IFTYPE_STATION)
		return -EOPNOTSUPP;

	/* the VAP in the firmware is of one kind */
	if (type != vif->wdev.iftype) {
		if (netif_running(dev))
			return -EBUSY;
		if (vif->vap_added || vif->vap_activated)
			wav500_umi_teardown_vap(vif->priv, vif->vap_id);
	}
	vif->wdev.iftype = type;
	return 0;
}

static void wav500_vif_free_beacon(struct wav500_vif *vif)
{
	if (vif->beacon_buf) {
		dma_free_coherent(&vif->priv->pdev->dev, vif->beacon_alloc_len,
				  vif->beacon_buf, vif->beacon_dma);
		vif->beacon_buf = NULL;
		vif->beacon_dma = 0;
		vif->beacon_alloc_len = 0;
	}
}

bool wav500_any_ap_started(struct wav500_priv *priv)
{
	int i;

	for (i = 0; i < WAV500_MAX_VAPS; i++) {
		if (priv->vifs[i] && priv->vifs[i]->ap_started)
			return true;
	}
	return false;
}

/* An AP is up, and no scan, channel switch or radar check is under way (these
 * go on between two holds of the wiphy mutex). Called with that mutex held.
 */
bool wav500_cfg_radio_settled(struct wav500_priv *priv)
{
	lockdep_assert_wiphy(priv->wiphy);
	return !priv->scanning && !priv->csa_active && !priv->cac_active &&
	       wav500_any_ap_started(priv);
}

/* The power limit of a channel: what the regulatory domain allows, lowered by
 * the user's txpower. The reduction for heat is a separate thing (an offset
 * below this limit, SET_TX_PWR_LIM in dB), so neither replaces the other.
 */
static int wav500_txpower_limit(struct wav500_priv *priv,
				const struct ieee80211_channel *chan)
{
	int dbm = (chan && chan->max_power > 0) ? chan->max_power : 20;
	int user = READ_ONCE(priv->user_txpower_dbm);

	return user && user < dbm ? user : dbm;
}

/*
 * A new limit on the channel in use. The card works with a limit only from its
 * next SET_CHAN on, so the channel is set again when the limit has changed. A
 * scan, a channel switch or a radar check sets it by itself. Wiphy mutex held.
 */
static void wav500_txpower_apply(struct wav500_priv *priv,
				 struct ieee80211_channel *chan)
{
	int dbm = wav500_txpower_limit(priv, chan);
	bool changed = clamp(dbm, 1, WAV500_TXPOWER_MAX) !=
		       priv->cur_txpower_dbm;

	wav500_umi_set_tpc_config(priv, dbm);
	if (!changed || priv->scanning || priv->csa_active || priv->cac_active)
		return;
	wav500_umi_set_tpc_gen5(priv,
			(u8)ieee80211_frequency_to_channel(priv->op_freq));
	if (wav500_umi_set_chan(priv, priv->op_freq, priv->op_width,
				priv->op_cf1))
		dev_warn(&priv->pdev->dev,
			 "txpower: the channel was not set again\n");
}

/*
 * The radio on and on this channel, for an access point as for a client.
 * @turned_on is set if it was off, for the caller's rollback.
 */
int wav500_radio_up(struct wav500_priv *priv, u32 freq, u8 width,
		    u32 center_freq, bool *turned_on)
{
	u8 ch = (u8)ieee80211_frequency_to_channel(freq);
	bool need_chan_set;
	int ret;

	need_chan_set = !priv->radio_on ||
			priv->op_freq != freq ||
			priv->op_width != width ||
			priv->op_cf1 != center_freq;

	if (!priv->radio_on) {
		ret = wav500_umi_set_radio_mode(priv, true);
		if (ret)
			return ret;
		*turned_on = true;
		msleep(200);

		if (!priv->calibrated) {
			ret = wav500_umi_calibrate(priv, ch, width);
			if (ret)
				return ret;

			WRITE_ONCE(priv->radio_on, true);
			priv->calibrated = true;
		} else {
			WRITE_ONCE(priv->radio_on, true);
		}
		wav500_umi_set_antennas(priv, priv->cur_tx_ant ?: priv->ant_mask,
					priv->cur_rx_ant ?: priv->ant_mask);
		if (READ_ONCE(priv->tx_power_offset))
			wav500_umi_set_tx_power_offset(priv,
				READ_ONCE(priv->tx_power_offset));
	}

	if (need_chan_set) {
		struct ieee80211_channel *ch_obj =
			ieee80211_get_channel(priv->wiphy, freq);

		wav500_umi_set_tpc_config(priv,
					  wav500_txpower_limit(priv, ch_obj));
		wav500_umi_set_tpc_gen5(priv, ch);

		ret = wav500_umi_set_chan(priv, freq, width, center_freq);
		if (ret)
			return ret;

		priv->op_freq = freq;
		priv->op_width = width;
		priv->op_cf1 = center_freq;

		if (ch_obj && (ch_obj->flags & IEEE80211_CHAN_RADAR)) {
			if (!priv->radar_enabled)
				wav500_umi_enable_radar(priv, true);
		} else if (priv->radar_enabled) {
			wav500_umi_enable_radar(priv, false);
		}
	} else {
		/*
		 * A scan before the access point started has put the radio back
		 * on its old channel, but not to a limit changed meanwhile.
		 */
		struct ieee80211_channel *ch_obj =
			ieee80211_get_channel(priv->wiphy, freq);

		if (clamp(wav500_txpower_limit(priv, ch_obj), 1,
			  WAV500_TXPOWER_MAX) != priv->cur_txpower_dbm)
			wav500_txpower_apply(priv, ch_obj);
	}
	return 0;
}

/* nothing is left on the radio */
void wav500_radio_off(struct wav500_priv *priv)
{
	if (wav500_dc_of(priv))
		wav500_dc_leave_idle(priv);
	WRITE_ONCE(priv->radio_on, false);
	if (priv->fw_ready) {
		if (priv->radar_enabled)
			wav500_umi_enable_radar(priv, false);
		wav500_umi_set_radio_mode(priv, false);
	}
}

/*
 * Back to all chains where the power saving has taken some. It runs only with
 * an access point, so nothing would give them back to a client alone.
 */
void wav500_cfg_full_antennas(struct wav500_priv *priv)
{
	if (!priv->coc_enabled || !priv->fw_ready || !priv->radio_on ||
	    (priv->cur_tx_ant == priv->ant_mask &&
	     priv->cur_rx_ant == priv->ant_mask))
		return;
	wav500_umi_set_antennas(priv, priv->ant_mask, priv->ant_mask);
}

static int wav500_cfg_set_tx_power(struct wiphy *wiphy,
				   struct wireless_dev *wdev, int radio_idx,
				   enum nl80211_tx_power_setting type, int mbm)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);
	struct ieee80211_channel *chan;

	/* "fixed" is taken as a limit too: the card is only ever held below */
	if (type != NL80211_TX_POWER_AUTOMATIC && mbm < 0)
		return -EINVAL;
	WRITE_ONCE(priv->user_txpower_dbm,
		   type == NL80211_TX_POWER_AUTOMATIC ? 0 : max(mbm / 100, 1));

	/* a radio that is off takes it with its next channel */
	if (!priv->fw_ready || !READ_ONCE(priv->radio_on) || !priv->op_freq)
		return 0;
	chan = ieee80211_get_channel(wiphy, priv->op_freq);
	if (!chan)
		return 0;
	wav500_txpower_apply(priv, chan);
	/* in case the new limits dropped the reduction for heat */
	if (READ_ONCE(priv->tx_power_offset))
		wav500_umi_set_tx_power_offset(priv,
					       READ_ONCE(priv->tx_power_offset));
	return 0;
}

static int wav500_cfg_start_ap(struct wiphy *wiphy, struct net_device *dev,
			       struct cfg80211_ap_settings *settings)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_priv *priv = vif->priv;
	u32 freq = priv->is_5ghz ? 5180 : 2437;
	u32 center_freq = freq;
	u8 width = 0;
	int ret;

	/* Serialize against an in-flight scan or CAC before touching SET_CHAN /
	 * activate, so they never race on the man-req ring.
	 */
	if (priv->scanning)
		return -EBUSY;
	wav500_cac_abort(priv, true);
	wav500_csa_cancel(priv);

	if (!priv->fw_ready) {
		ret = wav500_boot_fw(priv);
		if (ret)
			return ret;
	}

	if (settings->chandef.chan) {
		freq = settings->chandef.chan->center_freq;
		center_freq = settings->chandef.center_freq1 ?: freq;
		width = wav500_nl_width_to_umi(settings->chandef.width);
	}

	wav500_sta_ap_starting(priv, freq, width, center_freq);

	/* not started yet: a rule left for this number goes */
	wav500_dc_l2_vaps(priv);

	if (!priv->pre_activated) {
		ret = wav500_umi_pre_activate(priv);
		if (ret)
			return ret;
	}
	if (!priv->hdk_configured) {
		ret = wav500_umi_hdk_config(priv, 0, 0x000003ff, 0x000000ff);
		if (ret)
			return ret;
	}

	bool added_vap = false;
	bool activated_vap = false;
	bool turned_radio_on = false;

	if (!vif->vap_added) {
		ret = wav500_umi_vap_db_op(priv, vif->vap_id, true);
		if (ret)
			return ret;
		added_vap = true;
	}
	if (!vif->vap_activated) {
		ret = wav500_umi_activate_ap(priv, vif->vap_id, dev->dev_addr,
					     settings->ssid, settings->ssid_len,
					     settings->beacon_interval ?: 100);
		if (ret)
			goto err_rollback;
		activated_vap = true;
	}

	ret = wav500_radio_up(priv, freq, width, center_freq, &turned_radio_on);
	if (ret)
		goto err_rollback;

	priv->beacon_interval = settings->beacon_interval ?: 100;

	if (settings->beacon.head && settings->beacon.head_len) {
		ret = wav500_umi_set_beacon(priv, vif->vap_id,
					    settings->beacon.head,
					    settings->beacon.head_len,
					    settings->beacon.tail,
					    settings->beacon.tail_len);
		if (ret)
			goto err_rollback;
	}

	wav500_umi_set_wmm_default(priv, vif->vap_id);
	wav500_umi_set_max_mpdu(priv);
	vif->no_11b = wav500_drop_11b(priv);
	ret = wav500_umi_set_bss(priv, vif->vap_id);
	if (ret)
		goto err_rollback;

	if (settings->vht_cap &&
	    (le32_to_cpu(settings->vht_cap->vht_cap_info) &
	     IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE))
		wav500_umi_set_bf_auto(priv, vif->vap_id);

	wav500_dma_enable_irqs(priv);
	WRITE_ONCE(priv->test_ap_active, false);
	vif->ap_started = true;
	netif_carrier_on(dev);
	wav500_dc_l2_vaps(priv);
	wav500_coc_start(priv);
	vif->gone_rounds = min(READ_ONCE(gone_rounds), 100U);
	if (!vif->gone_rounds)
		vif->n_gone = 0;
	if (vif->n_gone)
		wiphy_delayed_work_queue(priv->wiphy, &priv->gone_work,
					 WAV500_GONE_INTERVAL);
	return 0;

err_rollback:
	if (activated_vap)
		wav500_umi_deactivate_vap(priv, vif->vap_id);
	if (added_vap) {
		if (priv->fw_ready)
			wav500_umi_vap_db_op(priv, vif->vap_id, false);
		vif->vap_added = false;
	}
	if (turned_radio_on) {
		WRITE_ONCE(priv->radio_on, false);
		if (priv->fw_ready)
			wav500_umi_set_radio_mode(priv, false);
	}
	return ret;
}

static int wav500_cfg_change_beacon(struct wiphy *wiphy, struct net_device *dev,
				    struct cfg80211_ap_update *info)
{
	struct wav500_vif *vif = netdev_priv(dev);

	if (info->beacon.head && info->beacon.head_len)
		return wav500_umi_set_beacon(vif->priv, vif->vap_id,
					     info->beacon.head,
					     info->beacon.head_len,
					     info->beacon.tail,
					     info->beacon.tail_len);
	return 0;
}

void wav500_vif_clear_igtk(struct wav500_vif *vif)
{
	unsigned long flags;

	spin_lock_irqsave(&vif->igtk_lock, flags);
	memzero_explicit(vif->igtk, sizeof(vif->igtk));
	memset(vif->igtk_ipn, 0, sizeof(vif->igtk_ipn));
	memset(vif->igtk_valid, 0, sizeof(vif->igtk_valid));
	vif->igtk_active = 0;
	spin_unlock_irqrestore(&vif->igtk_lock, flags);
}

static int wav500_cfg_stop_ap(struct wiphy *wiphy, struct net_device *dev,
			      unsigned int link_id)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_priv *priv = vif->priv;
	u8 macs[WAV500_MAX_STAS][ETH_ALEN];
	u16 sids[WAV500_MAX_STAS];
	int i, n;

	wav500_bcast_deauth_wait(vif);
	vif->ap_started = false;
	WRITE_ONCE(priv->test_ap_active, false);
	wav500_vif_clear_igtk(vif);
	netif_carrier_off(dev);

	if (priv->cac_active && priv->cac_ndev == dev)
		wav500_cac_abort(priv, true);
	wav500_csa_cancel_vif(vif);

	if (!wav500_any_ap_started(priv)) {
		wiphy_delayed_work_cancel(priv->wiphy, &priv->gone_work);
		wav500_coc_stop(priv);
		wiphy_delayed_work_cancel(priv->wiphy, &priv->scan_work);
		wav500_scan_finish(priv, true);
		wav500_cac_abort(priv, true);
		wav500_csa_cancel(priv);
	}

	n = wav500_sta_snapshot_vap(priv, vif->vap_id, macs, sids,
				    WAV500_MAX_STAS);
	for (i = 0; i < n; i++)
		wav500_del_one_sta(priv, vif->vap_id, macs[i], sids[i]);
	wav500_dc_l2_vaps(priv);

	wav500_umi_teardown_vap(priv, vif->vap_id);

	if (!wav500_any_ap_started(priv)) {
		/* a client stays on the radio */
		if (wav500_any_vif_active(priv))
			wav500_cfg_full_antennas(priv);
		else
			wav500_radio_off(priv);
	}
	return 0;
}

static struct wireless_dev *
wav500_cfg_add_virtual_intf(struct wiphy *wiphy, const char *name,
			    unsigned char name_assign_type,
			    enum nl80211_iftype type,
			    struct vif_params *params)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);
	struct net_device *ndev;
	struct wav500_vif *vif;
	u8 mac[ETH_ALEN];
	int vap_id, ret;

	if (type != NL80211_IFTYPE_AP && type != NL80211_IFTYPE_STATION)
		return ERR_PTR(-EOPNOTSUPP);

	for (vap_id = 0; vap_id < WAV500_MAX_VAPS; vap_id++) {
		if (!priv->vifs[vap_id])
			break;
	}
	if (vap_id >= WAV500_MAX_VAPS)
		return ERR_PTR(-ENOSPC);

	ndev = alloc_netdev(sizeof(*vif), name, name_assign_type, ether_setup);
	if (!ndev)
		return ERR_PTR(-ENOMEM);

	dev_net_set(ndev, wiphy_net(wiphy));

	vif = netdev_priv(ndev);
	vif->ndev = ndev;
	vif->priv = priv;
	vif->vap_id = (u8)vap_id;
	spin_lock_init(&vif->igtk_lock);
	vif->wdev.wiphy = wiphy;
	vif->wdev.netdev = ndev;
	vif->wdev.iftype = type;

	ndev->netdev_ops = &wav500_netdev_ops;
	ndev->ieee80211_ptr = &vif->wdev;
	ndev->needs_free_netdev = true;
	SET_NETDEV_DEV(ndev, &priv->pdev->dev);

	if (params && is_valid_ether_addr(params->macaddr)) {
		memcpy(mac, params->macaddr, ETH_ALEN);
	} else {
		memcpy(mac, priv->mac_addr, ETH_ALEN);
		if (vap_id > 0) {
			mac[0] = (mac[0] & 0xfc) | 0x02;
			mac[5] = (mac[5] + vap_id) & 0xff;
		}
	}
	eth_hw_addr_set(ndev, mac);
	netif_carrier_off(ndev);

	ret = cfg80211_register_netdevice(ndev);
	if (ret) {
		free_netdev(ndev);
		return ERR_PTR(ret);
	}

	WRITE_ONCE(priv->vifs[vap_id], vif);
	if (!READ_ONCE(priv->primary_vif))
		WRITE_ONCE(priv->primary_vif, vif);

	dev_info(&priv->pdev->dev, "added vif %s (vap=%u MAC=%pM)\n",
		 ndev->name, vap_id, mac);
	return &vif->wdev;
}

static int wav500_cfg_del_virtual_intf(struct wiphy *wiphy,
				       struct wireless_dev *wdev)
{
	struct wav500_vif *vif = container_of(wdev, struct wav500_vif, wdev);
	struct wav500_priv *priv = vif->priv;
	struct net_device *ndev = vif->ndev;
	u8 vap_id = vif->vap_id;
	int i;

	bool cancel_scan = false;

	spin_lock_bh(&priv->dp_lock);
	if (priv->scanning && priv->scan_req && priv->scan_req->wdev == wdev) {
		priv->scan_aborted = true;
		cancel_scan = true;
	}
	spin_unlock_bh(&priv->dp_lock);
	if (cancel_scan) {
		wiphy_delayed_work_cancel(priv->wiphy, &priv->scan_work);
		wav500_scan_finish(priv, true);
	}
	if (priv->cac_active && priv->cac_ndev == ndev)
		wav500_cac_abort(priv, true);
	wav500_csa_cancel_vif(vif);
	wav500_sta_stop(vif);	/* ndo_stop has done it */

	if (vif->ap_started)
		wav500_cfg_stop_ap(wiphy, ndev, 0);
	else if (vif->vap_activated || vif->vap_added)
		wav500_umi_teardown_vap(priv, vap_id);

	if (!wav500_any_vif_active(priv) && priv->radio_on) {
		WRITE_ONCE(priv->radio_on, false);
		wav500_coc_stop(priv);
		if (priv->fw_ready) {
			if (priv->radar_enabled)
				wav500_umi_enable_radar(priv, false);
			wav500_umi_set_radio_mode(priv, false);
		}
	}

	if (vap_id < WAV500_MAX_VAPS && priv->vifs[vap_id] == vif)
		WRITE_ONCE(priv->vifs[vap_id], NULL);

	if (priv->primary_vif == vif) {
		struct wav500_vif *next = NULL;

		for (i = 0; i < WAV500_MAX_VAPS; i++) {
			if (priv->vifs[i]) {
				next = priv->vifs[i];
				break;
			}
		}
		WRITE_ONCE(priv->primary_vif, next);
	}

	wav500_vif_clear_igtk(vif);
	wav500_vif_free_beacon(vif);
	dev_info(&priv->pdev->dev, "removed vif %s (vap=%u)\n",
		 ndev->name, vap_id);
	cfg80211_unregister_netdevice(ndev);
	return 0;
}

static int wav500_cfg_add_key(struct wiphy *wiphy, struct wireless_dev *wdev,
			      int link_id, u8 key_index, enum nl80211_key_type type,
			      const u8 *mac_addr, struct key_params *params)
{
	struct net_device *netdev = wdev->netdev;
	bool pairwise = type == NL80211_KEYTYPE_PAIRWISE;
	struct wav500_vif *vif = netdev_priv(netdev);
	struct wav500_priv *priv = vif->priv;
	u16 sid = 0x3ffa;
	int ret;

	if (!priv->fw_ready || !vif->vap_added)
		return -ENODEV;

	/* message 4 of 4 has to be out before its key would encrypt it */
	if (wav500_vif_is_client(vif))
		wav500_sta_wait_tx(vif);

	/* IEEE 802.11w broadcast management key (IGTK, key_idx 4..5) is handled
	 * in software via BIP-CMAC-128; FW UMI_SET_KEY crashes on idx > 3.
	 */
	if (!pairwise && params &&
	    params->cipher == WLAN_CIPHER_SUITE_AES_CMAC) {
		unsigned long flags;
		u64 ipn = 0;
		u8 slot;

		if ((key_index != 4 && key_index != 5) ||
		    !params->key || params->key_len != 16)
			return -EINVAL;
		slot = key_index - 4;
		if (params->seq && params->seq_len >= 6) {
			int i;

			for (i = 0; i < 6; i++)
				ipn |= (u64)params->seq[i] << (8 * i);
		}
		spin_lock_irqsave(&vif->igtk_lock, flags);
		memcpy(vif->igtk[slot], params->key, 16);
		vif->igtk_ipn[slot] = ipn;
		vif->igtk_valid[slot] = true;
		spin_unlock_irqrestore(&vif->igtk_lock, flags);
		return 0;
	}
	if (key_index > 3)
		return -EINVAL;

	if (pairwise) {
		if (!mac_addr || wav500_sta_find_sid(priv, vif->vap_id, mac_addr, &sid))
			return -ENOENT;
	}
	ret = wav500_umi_set_key(priv, vif->vap_id, sid, key_index,
				 pairwise, params);
	if (!ret && pairwise && wav500_vif_is_client(vif))
		wav500_sta_key_installed(vif);
	return ret;
}

static int wav500_cfg_del_key(struct wiphy *wiphy, struct wireless_dev *wdev,
			      int link_id, u8 key_index, enum nl80211_key_type type,
			      const u8 *mac_addr)
{
	struct net_device *netdev = wdev->netdev;
	bool pairwise = type == NL80211_KEYTYPE_PAIRWISE;
	struct wav500_vif *vif = netdev_priv(netdev);

	if (!pairwise && (key_index == 4 || key_index == 5)) {
		unsigned long flags;
		u8 slot = key_index - 4;

		spin_lock_irqsave(&vif->igtk_lock, flags);
		memzero_explicit(vif->igtk[slot], sizeof(vif->igtk[slot]));
		vif->igtk_ipn[slot] = 0;
		vif->igtk_valid[slot] = false;
		if (vif->igtk_active == key_index)
			vif->igtk_active = 0;
		spin_unlock_irqrestore(&vif->igtk_lock, flags);
		return 0;
	}

	/* Confirmed against vendor mtlk.ko (_del_key): WAV500 FW has no
	 * UMI_CLEAR_KEY command (cipher=0 in UMI_SET_KEY is TKIP, not NONE).
	 * FW clears pairwise keys on STA_REMOVE and overwrites on SET_KEY.
	 */
	return 0;
}

static int wav500_cfg_set_default_key(struct wiphy *wiphy,
				      struct net_device *netdev, int link_id,
				      u8 key_index, bool unicast,
				      bool multicast)
{
	struct wav500_vif *vif = netdev_priv(netdev);
	struct wav500_priv *priv = vif->priv;

	if (!priv->fw_ready || !vif->vap_added)
		return -ENODEV;
	return wav500_umi_set_default_key(priv, vif->vap_id, 0x3ffa,
					  multicast || !unicast, key_index);
}

static int wav500_cfg_set_default_mgmt_key(struct wiphy *wiphy,
					   struct wireless_dev *wdev,
					   int link_id, u8 key_index)
{
	struct net_device *netdev = wdev->netdev;
	struct wav500_vif *vif = netdev_priv(netdev);
	unsigned long flags;

	if (key_index != 4 && key_index != 5)
		return -EINVAL;

	spin_lock_irqsave(&vif->igtk_lock, flags);
	vif->igtk_active = key_index;
	spin_unlock_irqrestore(&vif->igtk_lock, flags);
	return 0;
}

static int wav500_cfg_add_station(struct wiphy *wiphy, struct wireless_dev *wdev,
				  const u8 *mac,
				  struct station_parameters *params)
{
	struct net_device *dev = wdev->netdev;
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_priv *priv = vif->priv;
	u8 rates[32];
	u16 sid = 0;
	int ret;

	bool authorized;

	if (!priv->fw_ready)
		return -ENODEV;
	if (!wav500_sta_rates(priv, vif->vap_id, params, rates)) {
		if (net_ratelimit())
			netdev_warn(dev, "%pM knows 802.11b rates only: refused, see the parameter rates_11b\n",
				    mac);
		return -EOPNOTSUPP;
	}

	authorized = params &&
		     (params->sta_flags_set & BIT(NL80211_STA_FLAG_AUTHORIZED));

	/* Re-adding an already-registered station (same or other VAP on this
	 * radio) replaces its FW entry so the radio-wide SID table never collides.
	 */
	{
		int v;

		for (v = 0; v < WAV500_MAX_VAPS; v++) {
			if (wav500_sta_find_sid(priv, (u8)v, mac, &sid))
				continue;
			/* the access point the client has joined stays */
			if (wav500_vap_is_client(priv, (u8)v))
				return -EBUSY;
			wav500_del_one_sta(priv, (u8)v, mac, sid);
		}
	}

	ret = wav500_umi_request_sid(priv, vif->vap_id, mac, &sid);
	if (ret)
		return ret;
	/* without a sta_by_sid entry nothing it sends would be accepted */
	if (sid >= WAV500_MAX_SID) {
		wav500_umi_remove_sid(priv, vif->vap_id, sid);
		return -ENOSPC;
	}
	ret = wav500_sta_register(priv, mac, sid, vif->vap_id, authorized);
	if (ret) {
		wav500_umi_remove_sid(priv, vif->vap_id, sid);
		return ret;
	}

	ret = wav500_umi_add_sta(priv, vif->vap_id, sid, mac, params);
	if (ret) {
		wav500_sta_unregister(priv, vif->vap_id, mac);
		wav500_umi_remove_sid(priv, vif->vap_id, sid);
		return ret;
	}
	if (authorized)
		wav500_dc_l2_sta_add(priv, mac);
	return 0;
}

static int wav500_cfg_change_station(struct wiphy *wiphy, struct wireless_dev *wdev,
				     const u8 *mac,
				     struct station_parameters *params)
{
	struct net_device *dev = wdev->netdev;
	struct wav500_vif *vif = netdev_priv(dev);

	if (params &&
	    (params->sta_flags_mask & BIT(NL80211_STA_FLAG_AUTHORIZED))) {
		bool auth = !!(params->sta_flags_set &
			       BIT(NL80211_STA_FLAG_AUTHORIZED));

		/*
		 * hostapd also says this of the SSID a station has left, some
		 * seconds after it came to another: what follows goes by the
		 * address and would hit the station there.
		 */
		if (wav500_sta_set_authorized(vif->priv, vif->vap_id, mac,
					      auth))
			return 0;
		/* the client's peer has no entry in the L2 table */
		if (wav500_vif_is_client(vif)) {
			if (auth)
				wav500_ba_release(vif->priv);
			else
				wav500_dc_flow_uplink_gone(vif->priv,
							   vif->vap_id);
			return 0;
		}
		if (!auth) {
			wav500_dc_l2_sta_del(vif->priv, mac);
			wav500_dc_flow_sta_gone(vif->priv, mac);
			wav500_dc_leave_end(vif->priv);
		} else {
			wav500_dc_l2_sta_add(vif->priv, mac);
		}
	}
	return 0;
}

/* Called with the wiphy mutex, before anything the frame needs is removed. */
static void wav500_bcast_deauth_wait(struct wav500_vif *vif)
{
	unsigned long wait = msecs_to_jiffies(min(READ_ONCE(deauth_wait_ms), 1000U));
	unsigned long gone;

	if (!vif->bcast_deauth)
		return;
	vif->bcast_deauth = false;
	gone = jiffies - vif->bcast_deauth_at;
	if (gone < wait)
		msleep(jiffies_to_msecs(wait - gone));
}

/* Notes what hostapd sends: a goodbye to all, an answer to one coming back. */
static void wav500_gone_mgmt_tx(struct wav500_vif *vif, const u8 *buf, size_t len)
{
	const struct ieee80211_mgmt *mgmt = (const void *)buf;
	u16 sids[WAV500_MAX_STAS];
	int i;

	if (len < WAV500_DEAUTH_LEN)
		return;
	if (ieee80211_is_deauth(mgmt->frame_control) &&
	    is_broadcast_ether_addr(mgmt->da)) {
		vif->bcast_deauth = true;
		vif->bcast_deauth_at = jiffies;
		/* the one at the start finds nobody and keeps the list */
		i = wav500_sta_snapshot_vap(vif->priv, vif->vap_id, vif->gone,
					    sids, WAV500_MAX_STAS);
		if (i > 0)
			vif->n_gone = i;
	} else if (ieee80211_is_auth(mgmt->frame_control)) {
		for (i = 0; i < vif->n_gone; i++) {
			if (!ether_addr_equal(vif->gone[i], mgmt->da))
				continue;
			vif->n_gone--;
			ether_addr_copy(vif->gone[i], vif->gone[vif->n_gone]);
			break;
		}
	}
}

/*
 * Tells the stations of before the stop that did not come back, one by one: a
 * single broadcast at the start is easily slept through.
 */
static void wav500_gone_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wiphy_delayed_work *dwork =
		container_of(work, struct wiphy_delayed_work, work);
	struct wav500_priv *priv =
		container_of(dwork, struct wav500_priv, gone_work);
	bool again = false;
	int v, i;

	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		struct wav500_vif *vif = priv->vifs[v];
		struct ieee80211_mgmt mgmt = {
			.frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
						     IEEE80211_STYPE_DEAUTH),
			.u.deauth.reason_code =
				cpu_to_le16(WLAN_REASON_PREV_AUTH_NOT_VALID),
		};

		if (!vif || !vif->ap_started || !vif->n_gone || !vif->gone_rounds)
			continue;
		ether_addr_copy(mgmt.sa, vif->ndev->dev_addr);
		ether_addr_copy(mgmt.bssid, vif->ndev->dev_addr);
		for (i = 0; i < vif->n_gone; i++) {
			ether_addr_copy(mgmt.da, vif->gone[i]);
			wav500_dma_tx_mgmt(priv, vif->vap_id, (const u8 *)&mgmt,
					   WAV500_DEAUTH_LEN, 0);
		}
		if (--vif->gone_rounds)
			again = true;
		else
			vif->n_gone = 0;
	}
	if (again)
		wiphy_delayed_work_queue(wiphy, &priv->gone_work,
					 WAV500_GONE_INTERVAL);
}

void wav500_del_one_sta(struct wav500_priv *priv, u8 vap_id,
			const u8 *mac, u16 sid)
{
	/* probe77: dc_leave keeps mixed mode for the others; dc_l2 has entries */
	bool keep = wav500_dc_of(priv) && wav500_dc_leave_begin(priv);
	bool l2 = wav500_dc_l2_on(priv);
	int stopped = 0, removed = 0, freed = 0;

	if (keep || l2) {
		/* no new frames for it: not from the CPU, not by an entry */
		wav500_sta_set_authorized(priv, vap_id, mac, false);
		synchronize_net();
		wav500_dc_l2_sta_del(priv, mac);
	}
	/* sessions by way of the client interface name no station's address */
	if (wav500_vap_is_client(priv, vap_id))
		wav500_dc_flow_uplink_gone(priv, vap_id);
	if (keep) {
		/* not by a session either; what is queued goes out first */
		wav500_dc_flow_sta_gone(priv, mac);
		wav500_dc_leave_drain(priv);
	}
	/* 6-4: nothing queued for it is announced once the firmware is told */
	wav500_dc_flow_sta_leaving(priv);
	if (priv->fw_ready) {
		stopped = wav500_umi_stop_sid(priv, vap_id, sid);
		if (keep)
			wav500_dc_leave_drain(priv);
		removed = wav500_umi_remove_sta(priv, vap_id, sid);
		freed = wav500_umi_remove_sid(priv, vap_id, sid);
	}
	wav500_sta_unregister(priv, vap_id, mac);
	if (keep) {
		wav500_dc_leave_end(priv);
		pr_info("wav500 DC6: leave sid=%u: stop_traffic=%d sta_remove=%d remove_sid=%d\n",
			sid, stopped, removed, freed);
	}
	pr_info("wav500 del_station %pM vap=%u sid=%u: sent=%u done=%u in_use=%d\n",
		mac, vap_id, sid, priv->tx_data_count, priv->tx_done_count,
		bitmap_weight(priv->tx_ring.in_use, priv->tx_ring.count));
}

static int wav500_cfg_del_station(struct wiphy *wiphy, struct wireless_dev *wdev,
				  struct station_del_parameters *params)
{
	struct net_device *dev = wdev->netdev;
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_priv *priv = vif->priv;
	u16 sid = 0;

	wav500_bcast_deauth_wait(vif);
	if (!params->mac) {
		u8 macs[WAV500_MAX_STAS][ETH_ALEN];
		u16 sids[WAV500_MAX_STAS];
		int i, n;

		n = wav500_sta_snapshot_vap(priv, vif->vap_id, macs, sids,
					    WAV500_MAX_STAS);
		for (i = 0; i < n; i++)
			wav500_del_one_sta(priv, vif->vap_id, macs[i], sids[i]);
		return 0;
	}
	if (!wav500_sta_find_sid(priv, vif->vap_id, params->mac, &sid))
		wav500_del_one_sta(priv, vif->vap_id, params->mac, sid);
	return 0;
}

static void wav500_cmac_gf_mul_x(u8 *out, const u8 *in)
{
	u8 carry = 0;
	int i;

	for (i = 15; i >= 0; i--) {
		out[i] = (in[i] << 1) | carry;
		carry = (in[i] >> 7) & 1;
	}
	if (in[0] & 0x80)
		out[15] ^= 0x87;
}

struct wav500_cmac_stream {
	struct crypto_aes_ctx ctx;
	u8 x[AES_BLOCK_SIZE];
	u8 buf[AES_BLOCK_SIZE];
	size_t buf_len;
};

static void wav500_cmac_xor_block(u8 *dst, const u8 *src)
{
	int i;

	for (i = 0; i < AES_BLOCK_SIZE; i++)
		dst[i] ^= src[i];
}

static void wav500_cmac_update(struct wav500_cmac_stream *s,
			       const u8 *data, size_t len)
{
	while (len > 0) {
		size_t take;

		if (s->buf_len == AES_BLOCK_SIZE) {
			wav500_cmac_xor_block(s->x, s->buf);
			aes_encrypt(&s->ctx, s->x, s->x);
			s->buf_len = 0;
		}
		take = min_t(size_t, len, AES_BLOCK_SIZE - s->buf_len);
		memcpy(s->buf + s->buf_len, data, take);
		s->buf_len += take;
		data += take;
		len -= take;
	}
}

static int wav500_aes128_cmac_bip(const u8 key[16],
				  const u8 aad[20],
				  const u8 *body, size_t body_len,
				  const u8 mmie[18], u8 mic_out[8])
{
	struct wav500_cmac_stream s;
	u8 k1[AES_BLOCK_SIZE], k2[AES_BLOCK_SIZE], l[AES_BLOCK_SIZE] = { };
	int ret;

	memset(&s, 0, sizeof(s));
	ret = aes_expandkey(&s.ctx, key, AES_KEYSIZE_128);
	if (ret)
		return ret;

	aes_encrypt(&s.ctx, l, l);
	wav500_cmac_gf_mul_x(k1, l);
	wav500_cmac_gf_mul_x(k2, k1);

	wav500_cmac_update(&s, aad, 20);
	if (body && body_len)
		wav500_cmac_update(&s, body, body_len);
	wav500_cmac_update(&s, mmie, 18);

	if (s.buf_len == AES_BLOCK_SIZE) {
		wav500_cmac_xor_block(s.buf, k1);
	} else {
		s.buf[s.buf_len++] = 0x80;
		while (s.buf_len < AES_BLOCK_SIZE)
			s.buf[s.buf_len++] = 0x00;
		wav500_cmac_xor_block(s.buf, k2);
	}
	wav500_cmac_xor_block(s.x, s.buf);
	aes_encrypt(&s.ctx, s.x, s.x);
	memcpy(mic_out, s.x, 8);

	memzero_explicit(&s, sizeof(s));
	memzero_explicit(k1, sizeof(k1));
	memzero_explicit(k2, sizeof(k2));
	memzero_explicit(l, sizeof(l));
	return 0;
}

/*
 * 802.11w: is this group addressed frame of the access point the client has
 * joined signed with its IGTK, and newer than the last one?
 */
bool wav500_bip_ok(struct wav500_vif *vif, const u8 *f, size_t len)
{
	u8 aad[20], mmie[18], mic[8], key[16];
	unsigned long flags;
	u64 ipn = 0, last;
	const u8 *tail;
	__le16 aad_fc;
	bool valid;
	u16 key_idx;
	int i, ret;

	if (len < 24 + sizeof(mmie))
		return false;
	tail = f + len - sizeof(mmie);
	if (tail[0] != WLAN_EID_MMIE || tail[1] != 16)
		return false;
	key_idx = get_unaligned_le16(tail + 2);
	if (key_idx != 4 && key_idx != 5)
		return false;
	for (i = 0; i < 6; i++)
		ipn |= (u64)tail[4 + i] << (8 * i);

	spin_lock_irqsave(&vif->igtk_lock, flags);
	valid = vif->igtk_valid[key_idx - 4];
	last = vif->igtk_ipn[key_idx - 4];
	memcpy(key, vif->igtk[key_idx - 4], sizeof(key));
	spin_unlock_irqrestore(&vif->igtk_lock, flags);
	if (!valid || ipn <= last) {
		memzero_explicit(key, sizeof(key));
		return false;
	}

	aad_fc = get_unaligned((const __le16 *)f) &
		 ~cpu_to_le16(IEEE80211_FCTL_RETRY | IEEE80211_FCTL_PM |
			      IEEE80211_FCTL_MOREDATA);
	memcpy(aad, &aad_fc, 2);
	memcpy(aad + 2, f + 4, 3 * ETH_ALEN);
	memcpy(mmie, tail, 10);
	memset(mmie + 10, 0, 8);
	ret = wav500_aes128_cmac_bip(key, aad, f + 24,
				     len - 24 - sizeof(mmie), mmie, mic);
	memzero_explicit(key, sizeof(key));
	if (ret || crypto_memneq(mic, tail + 10, sizeof(mic)))
		return false;

	spin_lock_irqsave(&vif->igtk_lock, flags);
	vif->igtk_ipn[key_idx - 4] = ipn;
	spin_unlock_irqrestore(&vif->igtk_lock, flags);
	return true;
}

static bool wav500_is_robust_mgmt_bcast(const u8 *buf, size_t len)
{
	__le16 fc;

	if (len < 24)
		return false;
	/* addr1 sits at byte offset 4 */
	if (!(buf[4] & 0x01))
		return false;
	fc = get_unaligned((const __le16 *)buf);
	if (ieee80211_is_deauth(fc) || ieee80211_is_disassoc(fc))
		return true;
	if (ieee80211_is_action(fc) && len >= IEEE80211_MIN_ACTION_SIZE(category)) {
		u8 cat;

		if (ieee80211_has_protected(fc))
			return true;
		cat = buf[24];
		return cat != WLAN_CATEGORY_PUBLIC &&
		       cat != WLAN_CATEGORY_HT &&
		       cat != WLAN_CATEGORY_WNM_UNPROTECTED &&
		       cat != WLAN_CATEGORY_SELF_PROTECTED &&
		       cat != WLAN_CATEGORY_UNPROT_DMG &&
		       cat != WLAN_CATEGORY_VHT &&
		       cat != WLAN_CATEGORY_S1G &&
		       cat != WLAN_CATEGORY_VENDOR_SPECIFIC;
	}
	return false;
}

static int wav500_cfg_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
			      struct cfg80211_mgmt_tx_params *params,
			      u64 *cookie)
{
	struct wav500_vif *vif = container_of(wdev, struct wav500_vif, wdev);
	struct wav500_priv *priv = vif->priv;
	bool is_client = wav500_vif_is_client(vif);
	u64 c;

	if (!priv->dp_inited || !params->buf || !params->len)
		return -ENODEV;

	/* a client has no radio to send on before it has an access point */
	if (is_client && !wav500_sta_has_peer(priv))
		return -ENOTCONN;
	if (!is_client)
		wav500_gone_mgmt_tx(vif, params->buf, params->len);
	if (!is_client &&
	    wav500_is_robust_mgmt_bcast(params->buf, params->len)) {
		unsigned long flags;
		u8 key[16];
		u64 ipn = 0;
		u8 key_idx = 0;
		bool have_igtk = false;

		spin_lock_irqsave(&vif->igtk_lock, flags);
		if (vif->igtk_active == 4 || vif->igtk_active == 5) {
			u8 slot = vif->igtk_active - 4;

			if (vif->igtk_valid[slot]) {
				memcpy(key, vif->igtk[slot], sizeof(key));
				ipn = ++vif->igtk_ipn[slot] & 0xffffffffffffULL;
				key_idx = vif->igtk_active;
				have_igtk = true;
			}
		}
		spin_unlock_irqrestore(&vif->igtk_lock, flags);

		if (have_igtk) {
			__le16 aad_fc = get_unaligned((const __le16 *)params->buf) &
				~cpu_to_le16(IEEE80211_FCTL_RETRY |
					     IEEE80211_FCTL_PM |
					     IEEE80211_FCTL_MOREDATA);
			u8 aad[20];
			u8 mmie[18] = { };
			u8 *signed_buf;
			int i, ret;

			if (params->len + sizeof(mmie) > WAV500_BSS_BUF_SIZE) {
				memzero_explicit(key, sizeof(key));
				return -EMSGSIZE;
			}

			memcpy(aad, &aad_fc, 2);
			memcpy(aad + 2, params->buf + 4, 3 * ETH_ALEN);

			mmie[0] = WLAN_EID_MMIE;
			mmie[1] = 16;
			put_unaligned_le16(key_idx, &mmie[2]);
			for (i = 0; i < 6; i++)
				mmie[4 + i] = (u8)((ipn >> (8 * i)) & 0xff);

			ret = wav500_aes128_cmac_bip(key, aad,
						     params->buf + 24,
						     params->len - 24,
						     mmie, &mmie[10]);
			memzero_explicit(key, sizeof(key));
			if (ret)
				return ret;

			signed_buf = kmalloc(params->len + sizeof(mmie), GFP_KERNEL);
			if (!signed_buf)
				return -ENOMEM;
			memcpy(signed_buf, params->buf, params->len);
			memcpy(signed_buf + params->len, mmie, sizeof(mmie));

			c = ++priv->mgmt_cookie;
			if (!c)
				c = ++priv->mgmt_cookie;
			*cookie = c;

			ret = wav500_dma_tx_mgmt(priv, vif->vap_id, signed_buf,
						 params->len + sizeof(mmie), c);
			kfree(signed_buf);
			return ret;
		}
	}

	c = ++priv->mgmt_cookie;
	if (!c)
		c = ++priv->mgmt_cookie;
	*cookie = c;

	return wav500_dma_tx_mgmt(priv, vif->vap_id, params->buf, params->len, c);
}

static int wav500_cfg_connect(struct wiphy *wiphy, struct net_device *dev,
			      struct cfg80211_connect_params *sme)
{
	return -EOPNOTSUPP;
}

static int wav500_cfg_disconnect(struct wiphy *wiphy, struct net_device *dev,
				 u16 reason_code)
{
	return -EOPNOTSUPP;
}

static int wav500_cfg_get_station(struct wiphy *wiphy, struct wireless_dev *wdev,
				  const u8 *mac, struct station_info *sinfo)
{
	struct net_device *dev = wdev->netdev;
	struct wav500_vif *vif = netdev_priv(dev);

	wav500_sta_link_update(vif->priv);
	wav500_sta_idle_ask(vif->priv, vif->vap_id, mac);

	return wav500_sta_fill_sinfo(vif->priv, vif->vap_id, mac, sinfo);
}

static int wav500_cfg_dump_station(struct wiphy *wiphy, struct wireless_dev *wdev,
				   int idx, u8 *mac,
				   struct station_info *sinfo)
{
	struct net_device *dev = wdev->netdev;
	struct wav500_vif *vif = netdev_priv(dev);

	if (!idx) {
		wav500_sta_link_update(vif->priv);
		wav500_sta_idle_ask(vif->priv, vif->vap_id, NULL);
	}

	return wav500_sta_dump_idx(vif->priv, vif->vap_id, idx, mac, sinfo);
}

static int wav500_cfg_set_wiphy_params(struct wiphy *wiphy, int radio_idx,
				       u32 changed)
{
	return 0;
}

static void wav500_cfg_update_mgmt_frame_reg(struct wiphy *wiphy,
					     struct wireless_dev *wdev,
					     struct mgmt_frame_regs *upd)
{
}

/* FullMAC scan: there is no mac80211 software scan for this driver.  We
 * sweep the requested channels with UMI SET_CHAN and let the firmware
 * deliver Beacon/Probe-Response frames on the BSS-RX ring; wav500_dma.c
 * routes those to cfg80211_inform_bss_frame() while priv->scanning is set,
 * then we restore the operating channel and report cfg80211_scan_done().
 */
static int wav500_survey_slot(struct wav500_priv *priv, u32 freq)
{
	enum nl80211_band band_id = priv->is_5ghz ? NL80211_BAND_5GHZ :
						    NL80211_BAND_2GHZ;
	struct ieee80211_supported_band *sband = priv->wiphy->bands[band_id];
	int i;

	if (!sband)
		return -1;
	for (i = 0; i < sband->n_channels && i < WAV500_MAX_SURVEY_CHANS; i++) {
		if (sband->channels[i].center_freq == freq)
			return i;
	}
	return -1;
}

static void wav500_survey_visit_chan(struct wav500_priv *priv, u32 freq)
{
	int slot = wav500_survey_slot(priv, freq);

	if (slot < 0)
		return;
	spin_lock_bh(&priv->dp_lock);
	priv->survey[slot].freq = freq;
	priv->survey[slot].time_ms = WAV500_SCAN_DWELL_MS;
	priv->survey[slot].busy_ms = 1;
	priv->survey[slot].noise_dbm = -95;
	priv->survey[slot].valid = true;
	spin_unlock_bh(&priv->dp_lock);
}

/* Called from wav500_drain_bss_rx() with priv->dp_lock already held. */
void wav500_survey_record_rx(struct wav500_priv *priv, u32 freq, int rssi_dbm)
{
	int slot = wav500_survey_slot(priv, freq);
	struct wav500_chan_survey *s;
	u64 add_busy, max_busy;

	if (slot < 0)
		return;

	s = &priv->survey[slot];
	if (!s->valid) {
		s->freq = freq;
		s->time_ms = WAV500_SCAN_DWELL_MS;
		s->busy_ms = 1;
		s->noise_dbm = -95;
		s->valid = true;
	}

	if (rssi_dbm >= -55)
		add_busy = 15;
	else if (rssi_dbm >= -65)
		add_busy = 9;
	else if (rssi_dbm >= -75)
		add_busy = 5;
	else if (rssi_dbm >= -85)
		add_busy = 2;
	else
		add_busy = 1;

	max_busy = (s->time_ms * 95) / 100;
	if (s->busy_ms + add_busy > max_busy)
		s->busy_ms = max_busy;
	else
		s->busy_ms += add_busy;

	if (rssi_dbm >= -65 && s->noise_dbm < -82)
		s->noise_dbm += 2;
	else if (s->noise_dbm < -88)
		s->noise_dbm += 1;
}

static int wav500_cfg_dump_survey(struct wiphy *wiphy, struct net_device *dev,
				  int idx, struct survey_info *info)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);
	enum nl80211_band band_id = priv->is_5ghz ? NL80211_BAND_5GHZ :
						    NL80211_BAND_2GHZ;
	struct ieee80211_supported_band *sband = wiphy->bands[band_id];

	if (!sband || idx < 0 || idx >= sband->n_channels ||
	    idx >= WAV500_MAX_SURVEY_CHANS)
		return -ENOENT;

	memset(info, 0, sizeof(*info));
	info->channel = &sband->channels[idx];

	spin_lock_bh(&priv->dp_lock);
	if (priv->survey[idx].valid) {
		info->filled = SURVEY_INFO_NOISE_DBM | SURVEY_INFO_TIME |
			       SURVEY_INFO_TIME_BUSY;
		info->noise = priv->survey[idx].noise_dbm;
		info->time = priv->survey[idx].time_ms;
		info->time_busy = priv->survey[idx].busy_ms;
	}
	spin_unlock_bh(&priv->dp_lock);

	if (priv->op_freq && priv->op_freq == info->channel->center_freq)
		info->filled |= SURVEY_INFO_IN_USE;

	return 0;
}

static void wav500_scan_finish(struct wav500_priv *priv, bool aborted)
{
	struct cfg80211_scan_request *req;
	struct cfg80211_scan_info info = { .aborted = aborted };
	u32 informs;

	/* Synchronize with wav500_drain_bss_rx() under dp_lock so no softirq
	 * can dereference scan_req after we hand it back to cfg80211_scan_done.
	 */
	spin_lock_bh(&priv->dp_lock);
	if (!priv->scanning) {
		spin_unlock_bh(&priv->dp_lock);
		return;
	}
	req = priv->scan_req;
	informs = priv->scan_inform_count;
	priv->scanning = false;
	priv->scan_aborted = false;
	priv->scan_req = NULL;
	spin_unlock_bh(&priv->dp_lock);

	dev_info(&priv->pdev->dev,
		 "scan: done aborted=%d informs=%u last=%uMHz op_freq=%u\n",
		 info.aborted, informs, priv->cur_freq, priv->op_freq);

	if (priv->op_freq && priv->radio_on && priv->fw_ready)
		wav500_umi_set_chan(priv, priv->op_freq, priv->op_width,
				    priv->op_cf1);
	else if (!wav500_any_vif_active(priv) && !priv->cac_active &&
		 READ_ONCE(priv->radio_on)) {
		WRITE_ONCE(priv->radio_on, false);
		if (priv->fw_ready)
			wav500_umi_set_radio_mode(priv, false);
	}

	if (req)
		cfg80211_scan_done(req, &info);
}

static void wav500_scan_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wiphy_delayed_work *dwork =
		container_of(work, struct wiphy_delayed_work, work);
	struct wav500_priv *priv = container_of(dwork, struct wav500_priv,
						scan_work);
	struct cfg80211_scan_request *req;
	const struct ieee80211_channel *ch;
	u32 next_idx;
	bool aborted;
	int ret;

	spin_lock_bh(&priv->dp_lock);
	if (!priv->scanning || !priv->scan_req) {
		spin_unlock_bh(&priv->dp_lock);
		return;
	}
	aborted = priv->scan_aborted;
	req = priv->scan_req;
	next_idx = priv->scan_chan_idx + 1;
	ch = (!aborted && next_idx < req->n_channels) ?
	     req->channels[next_idx] : NULL;
	spin_unlock_bh(&priv->dp_lock);

	if (aborted) {
		wav500_scan_finish(priv, true);
		return;
	}
	if (!ch) {
		wav500_scan_finish(priv, false);
		return;
	}

	dev_info(&priv->pdev->dev,
		 "scan: adv idx=%u freq=%uMHz flags=0x%x\n",
		 next_idx, ch->center_freq, ch->flags);
	ret = wav500_umi_set_chan(priv, ch->center_freq, 0, ch->center_freq);
	if (ret) {
		wav500_scan_finish(priv, true);
		return;
	}
	spin_lock_bh(&priv->dp_lock);
	priv->scan_chan_idx = next_idx;
	spin_unlock_bh(&priv->dp_lock);
	priv->cur_freq = ch->center_freq;
	wav500_survey_visit_chan(priv, ch->center_freq);
	wiphy_delayed_work_queue(priv->wiphy, &priv->scan_work,
				 msecs_to_jiffies(WAV500_SCAN_DWELL_MS));
}

static int wav500_cfg_scan(struct wiphy *wiphy,
			   struct cfg80211_scan_request *request)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);
	struct wav500_vif *svif = NULL;
	u8 svap = 0;
	bool added_vap = false;
	bool activated_vap = false;
	bool turned_radio_on = false;
	const struct ieee80211_channel *ch;
	int ret;

	dev_info(&priv->pdev->dev,
		 "scan op: enter fw_ready=%d scanning=%d cac=%d n_ch=%u\n",
		 priv->fw_ready, priv->scanning, priv->cac_active,
		 request ? request->n_channels : 0);
	if (!priv->fw_ready)
		return -EBUSY;
	if (priv->scanning || priv->cac_active || wav500_sta_waiting(priv))
		return -EBUSY;
	if (!request || !request->n_channels)
		return -EINVAL;

	/* Pre-AP scan (e.g. hostapd ACS with channel='auto' or OBSS scan
	 * before start_ap): bring up the radio/VAP once so the firmware can
	 * service UMI SET_CHAN and deliver neighbor beacons on BSS_RX.
	 */
	if (!priv->radio_on) {
		const u8 *mac;
		u8 ch0 = (u8)ieee80211_frequency_to_channel(
					request->channels[0]->center_freq);

		svif = (request->wdev && request->wdev->netdev) ?
		       netdev_priv(request->wdev->netdev) :
		       priv->primary_vif;
		svap = svif ? svif->vap_id : 0;
		mac = (svif && svif->ndev) ? svif->ndev->dev_addr : priv->mac_addr;

		if (!priv->pre_activated) {
			ret = wav500_umi_pre_activate(priv);
			if (ret)
				return ret;
		}
		if (!priv->hdk_configured) {
			ret = wav500_umi_hdk_config(priv, 0, 0x000003ff, 0x000000ff);
			if (ret)
				return ret;
		}

		if (!svif || !svif->vap_added) {
			ret = wav500_umi_vap_db_op(priv, svap, true);
			if (ret)
				return ret;
			added_vap = true;
		}
		if (!svif || !svif->vap_activated) {
			if (svif && wav500_vif_is_client(svif))
				ret = wav500_umi_activate_sta(priv, svap, mac);
			else
				ret = wav500_umi_activate_ap(priv, svap, mac,
							     "", 0, 100);
			if (ret)
				goto err_scan_rollback;
			activated_vap = true;
		}
		ret = wav500_umi_set_radio_mode(priv, true);
		if (ret)
			goto err_scan_rollback;
		turned_radio_on = true;
		msleep(200);
		if (!priv->calibrated) {
			ret = wav500_umi_calibrate(priv, ch0, 0);
			if (ret)
				goto err_scan_rollback;
			WRITE_ONCE(priv->radio_on, true);
			priv->calibrated = true;
		} else {
			WRITE_ONCE(priv->radio_on, true);
		}
		wav500_umi_set_antennas(priv, priv->cur_tx_ant ?: priv->ant_mask,
					priv->cur_rx_ant ?: priv->ant_mask);
		if (READ_ONCE(priv->tx_power_offset))
			wav500_umi_set_tx_power_offset(priv,
				READ_ONCE(priv->tx_power_offset));
		wav500_dma_enable_irqs(priv);
	}

	spin_lock_bh(&priv->dp_lock);
	priv->scan_req = request;
	priv->scan_chan_idx = 0;
	priv->scan_aborted = false;
	priv->scan_inform_count = 0;
	priv->scanning = true;
	spin_unlock_bh(&priv->dp_lock);

	ch = request->channels[0];
	dev_info(&priv->pdev->dev,
		 "scan: start n_ch=%u ch0=%uMHz\n",
		 request->n_channels, ch->center_freq);
	ret = wav500_umi_set_chan(priv, ch->center_freq, 0, ch->center_freq);
	if (ret) {
		spin_lock_bh(&priv->dp_lock);
		priv->scanning = false;
		priv->scan_req = NULL;
		spin_unlock_bh(&priv->dp_lock);
		goto err_scan_rollback;
	}
	priv->cur_freq = ch->center_freq;
	wav500_survey_visit_chan(priv, ch->center_freq);
	wiphy_delayed_work_queue(priv->wiphy, &priv->scan_work,
				 msecs_to_jiffies(WAV500_SCAN_DWELL_MS));
	return 0;

err_scan_rollback:
	if (activated_vap)
		wav500_umi_deactivate_vap(priv, svap);
	if (added_vap) {
		if (priv->fw_ready)
			wav500_umi_vap_db_op(priv, svap, false);
		if (svif)
			svif->vap_added = false;
	}
	if (turned_radio_on) {
		WRITE_ONCE(priv->radio_on, false);
		if (priv->fw_ready)
			wav500_umi_set_radio_mode(priv, false);
	}
	return ret;
}

static void wav500_cfg_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);

	spin_lock_bh(&priv->dp_lock);
	if (!priv->scanning) {
		spin_unlock_bh(&priv->dp_lock);
		return;
	}
	priv->scan_aborted = true;
	spin_unlock_bh(&priv->dp_lock);

	wiphy_delayed_work_cancel(priv->wiphy, &priv->scan_work);
	wav500_scan_finish(priv, true);
}

static void wav500_csa_free_vif_beacon(struct wav500_vif *vif)
{
	kfree(vif->csa_after_head);
	vif->csa_after_head = NULL;
	vif->csa_after_head_len = 0;
	kfree(vif->csa_after_tail);
	vif->csa_after_tail = NULL;
	vif->csa_after_tail_len = 0;
	vif->csa_pending = false;
}

static void wav500_csa_free_beacon(struct wav500_priv *priv)
{
	int v;

	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		if (priv->vifs[v])
			wav500_csa_free_vif_beacon(priv->vifs[v]);
	}
	kfree(priv->csa_after_head);
	priv->csa_after_head = NULL;
	priv->csa_after_head_len = 0;
	kfree(priv->csa_after_tail);
	priv->csa_after_tail = NULL;
	priv->csa_after_tail_len = 0;
}

static void wav500_csa_cancel(struct wav500_priv *priv)
{
	wiphy_delayed_work_cancel(priv->wiphy, &priv->csa_work);
	priv->csa_active = false;
	priv->csa_ndev = NULL;
	wav500_csa_free_beacon(priv);
}

static void wav500_csa_cancel_vif(struct wav500_vif *vif)
{
	struct wav500_priv *priv = vif->priv;
	bool any_left = false;
	int v;

	wav500_csa_free_vif_beacon(vif);
	if (!priv->csa_active)
		return;
	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		if (priv->vifs[v] && priv->vifs[v]->csa_pending) {
			any_left = true;
			break;
		}
	}
	if (!any_left)
		wav500_csa_cancel(priv);
}

/*
 * The running radio to another channel: for the access points' announced switch
 * and for a client that follows its own access point. Wiphy mutex held.
 */
int wav500_cfg_move_radio(struct wav500_priv *priv,
			  struct ieee80211_channel *chan, u8 width, u32 cf1)
{
	u32 freq = chan->center_freq;
	int ret;

	wav500_umi_set_tpc_config(priv, wav500_txpower_limit(priv, chan));
	wav500_umi_set_tpc_gen5(priv, (u8)ieee80211_frequency_to_channel(freq));

	ret = wav500_umi_set_chan(priv, freq, width, cf1);
	if (ret) {
		dev_err(&priv->pdev->dev,
			"csa: SET_CHAN(%uMHz w=%u cf1=%uMHz) failed: %d\n",
			freq, width, cf1, ret);
		return ret;
	}

	priv->op_freq = freq;
	priv->op_width = width;
	priv->op_cf1 = cf1;

	if (chan->flags & IEEE80211_CHAN_RADAR) {
		if (!priv->radar_enabled)
			wav500_umi_enable_radar(priv, true);
	} else if (priv->radar_enabled) {
		wav500_umi_enable_radar(priv, false);
	}
	return 0;
}

static void wav500_csa_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wiphy_delayed_work *dwork =
		container_of(work, struct wiphy_delayed_work, work);
	struct wav500_priv *priv =
		container_of(dwork, struct wav500_priv, csa_work);
	struct cfg80211_chan_def chandef = priv->csa_chandef;
	u32 freq, cf1;
	u8 width;
	int pwr_dbm, ret, v;

	if (!priv->csa_active || !priv->fw_ready || !priv->radio_on ||
	    !chandef.chan) {
		priv->csa_active = false;
		priv->csa_ndev = NULL;
		wav500_csa_free_beacon(priv);
		return;
	}

	freq = chandef.chan->center_freq;
	cf1 = chandef.center_freq1 ?: freq;
	width = wav500_nl_width_to_umi(chandef.width);

	pwr_dbm = wav500_txpower_limit(priv, chandef.chan);
	ret = wav500_cfg_move_radio(priv, chandef.chan, width, cf1);
	if (ret) {
		priv->csa_active = false;
		priv->csa_ndev = NULL;
		wav500_csa_free_beacon(priv);
		return;
	}

	priv->csa_active = false;
	priv->csa_ndev = NULL;

	dev_info(&priv->pdev->dev,
		 "csa: switched to %uMHz (w=%u cf1=%uMHz pwr=%ddBm)\n",
		 freq, width, cf1, pwr_dbm);

	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		struct wav500_vif *vif = priv->vifs[v];

		if (!vif || !vif->csa_pending || !vif->ap_started || !vif->ndev) {
			if (vif)
				wav500_csa_free_vif_beacon(vif);
			continue;
		}
		if (vif->csa_after_head && vif->csa_after_head_len) {
			ret = wav500_umi_set_beacon(priv, vif->vap_id,
						    vif->csa_after_head,
						    vif->csa_after_head_len,
						    vif->csa_after_tail,
						    vif->csa_after_tail_len);
			if (ret)
				dev_err(&priv->pdev->dev,
					"csa: vap=%u post-switch SET_BEACON failed: %d\n",
					vif->vap_id, ret);
		}
		{
			struct net_device *ndev = vif->ndev;
			unsigned int link_id = vif->csa_link_id;

			wav500_csa_free_vif_beacon(vif);
			cfg80211_ch_switch_notify(ndev, &chandef, link_id);
		}
	}
}

static int wav500_cfg_channel_switch(struct wiphy *wiphy,
				     struct net_device *dev,
				     struct cfg80211_csa_settings *params)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_priv *priv = vif->priv;
	unsigned int delay_ms;
	bool join_existing = false;
	int ret;

	if (!priv->fw_ready || !priv->radio_on || !vif->ap_started)
		return -ENODEV;
	if (!params || !params->chandef.chan)
		return -EINVAL;
	if (vif->csa_pending)
		return -EBUSY;
	if (priv->csa_active) {
		if (!cfg80211_chandef_identical(&priv->csa_chandef,
						&params->chandef))
			return -EBUSY;
		join_existing = true;
	}

	if (!join_existing) {
		if (priv->scanning) {
			wiphy_delayed_work_cancel(priv->wiphy, &priv->scan_work);
			wav500_scan_finish(priv, true);
		}
		wav500_cac_abort(priv, true);
		/* a client comes along only where its access point goes too */
		wav500_sta_ap_starting(priv,
				       params->chandef.chan->center_freq,
				       wav500_nl_width_to_umi(params->chandef.width),
				       params->chandef.center_freq1 ?:
				       params->chandef.chan->center_freq);
	}

	wav500_csa_free_vif_beacon(vif);
	if (params->beacon_after.head && params->beacon_after.head_len) {
		vif->csa_after_head = kmemdup(params->beacon_after.head,
					      params->beacon_after.head_len,
					      GFP_KERNEL);
		if (!vif->csa_after_head)
			return -ENOMEM;
		vif->csa_after_head_len = params->beacon_after.head_len;
	}
	if (params->beacon_after.tail && params->beacon_after.tail_len) {
		vif->csa_after_tail = kmemdup(params->beacon_after.tail,
					      params->beacon_after.tail_len,
					      GFP_KERNEL);
		if (!vif->csa_after_tail) {
			wav500_csa_free_vif_beacon(vif);
			return -ENOMEM;
		}
		vif->csa_after_tail_len = params->beacon_after.tail_len;
	}

	if (params->beacon_csa.head && params->beacon_csa.head_len) {
		ret = wav500_umi_set_beacon(priv, vif->vap_id,
					    params->beacon_csa.head,
					    params->beacon_csa.head_len,
					    params->beacon_csa.tail,
					    params->beacon_csa.tail_len);
		if (ret) {
			wav500_csa_free_vif_beacon(vif);
			return ret;
		}
	}

	vif->csa_link_id = params->link_id;
	vif->csa_pending = true;

	cfg80211_ch_switch_started_notify(dev, &params->chandef,
					  params->link_id, params->count,
					  params->block_tx);

	if (!join_existing) {
		priv->csa_chandef = params->chandef;
		priv->csa_ndev = dev;
		priv->csa_link_id = params->link_id;
		priv->csa_vap_id = vif->vap_id;
		priv->csa_active = true;

		delay_ms = max_t(unsigned int, params->count, 1) *
			   (priv->beacon_interval ?: 100);
		dev_info(&priv->pdev->dev,
			 "csa: start target=%uMHz cf1=%uMHz count=%u delay=%ums\n",
			 params->chandef.chan->center_freq,
			 params->chandef.center_freq1 ?: params->chandef.chan->center_freq,
			 params->count, delay_ms);
		wiphy_delayed_work_queue(wiphy, &priv->csa_work,
					 msecs_to_jiffies(delay_ms));
	}
	return 0;
}

static void wav500_cac_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct wav500_priv *priv = container_of(dwork, struct wav500_priv,
						cac_work);
	struct net_device *ndev;
	struct cfg80211_chan_def chandef;
	unsigned long flags;
	unsigned int link_id;

	spin_lock_irqsave(&priv->ind_lock, flags);
	if (!priv->cac_active) {
		spin_unlock_irqrestore(&priv->ind_lock, flags);
		return;
	}
	priv->cac_active = false;
	ndev = priv->cac_ndev;
	chandef = priv->cac_chandef;
	link_id = priv->cac_link_id;
	priv->cac_ndev = NULL;
	spin_unlock_irqrestore(&priv->ind_lock, flags);

	if (!ndev || !chandef.chan)
		return;

	dev_info(&priv->pdev->dev,
		 "DFS CAC finished: freq=%uMHz width=%d cf1=%uMHz\n",
		 chandef.chan->center_freq, chandef.width,
		 chandef.center_freq1);
	cfg80211_cac_event(ndev, &chandef, NL80211_RADAR_CAC_FINISHED,
			   GFP_KERNEL, link_id);
}

static void wav500_cac_abort(struct wav500_priv *priv, bool notify)
{
	struct net_device *ndev;
	struct cfg80211_chan_def chandef;
	unsigned long flags;
	unsigned int link_id;
	bool was_active;

	cancel_delayed_work_sync(&priv->cac_work);
	spin_lock_irqsave(&priv->ind_lock, flags);
	was_active = priv->cac_active;
	priv->cac_active = false;
	ndev = priv->cac_ndev;
	chandef = priv->cac_chandef;
	link_id = priv->cac_link_id;
	priv->cac_ndev = NULL;
	spin_unlock_irqrestore(&priv->ind_lock, flags);

	if (was_active && notify && ndev && chandef.chan) {
		dev_info(&priv->pdev->dev,
			 "DFS CAC aborted: freq=%uMHz\n",
			 chandef.chan->center_freq);
		cfg80211_cac_event(ndev, &chandef, NL80211_RADAR_CAC_ABORTED,
				   GFP_KERNEL, link_id);
	}
}

static int wav500_cfg_start_radar_detection(struct wiphy *wiphy,
					    struct net_device *dev,
					    struct cfg80211_chan_def *chandef,
					    u32 cac_time_ms, int link_id)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_priv *priv = vif->priv;
	u32 freq, center_freq;
	u8 width, ch;
	int ret;

	if (!chandef || !chandef->chan)
		return -EINVAL;

	if (priv->scanning)
		return -EBUSY;
	wav500_cac_abort(priv, true);
	wav500_csa_cancel(priv);

	if (!priv->fw_ready) {
		ret = wav500_boot_fw(priv);
		if (ret)
			return ret;
	}

	freq = chandef->chan->center_freq;
	center_freq = chandef->center_freq1 ?: freq;
	width = wav500_nl_width_to_umi(chandef->width);
	ch = (u8)ieee80211_frequency_to_channel(freq);
	wav500_sta_ap_starting(priv, freq, width, center_freq);

	/* Bring the radio up in listen-only mode (no beacon template set) so
	 * the firmware can tune the DFS channel and emit radar indications
	 * without transmitting during CAC.
	 */
	bool added_vap = false;
	bool activated_vap = false;
	bool turned_radio_on = false;

	if (!priv->radio_on) {
		if (!priv->pre_activated) {
			ret = wav500_umi_pre_activate(priv);
			if (ret)
				return ret;
		}
		if (!priv->hdk_configured) {
			ret = wav500_umi_hdk_config(priv, 0,
						    0x000003ff, 0x000000ff);
			if (ret)
				return ret;
		}

		if (!vif->vap_added) {
			ret = wav500_umi_vap_db_op(priv, vif->vap_id, true);
			if (ret)
				return ret;
			added_vap = true;
		}
		if (!vif->vap_activated) {
			ret = wav500_umi_activate_ap(priv, vif->vap_id,
						     dev->dev_addr, "", 0, 100);
			if (ret)
				goto err_cac_rollback;
			activated_vap = true;
		}
		ret = wav500_umi_set_radio_mode(priv, true);
		if (ret)
			goto err_cac_rollback;
		turned_radio_on = true;
		msleep(200);
		if (!priv->calibrated) {
			ret = wav500_umi_calibrate(priv, ch, width);
			if (ret)
				goto err_cac_rollback;
			WRITE_ONCE(priv->radio_on, true);
			priv->calibrated = true;
		} else {
			WRITE_ONCE(priv->radio_on, true);
		}
		wav500_umi_set_antennas(priv, priv->cur_tx_ant ?: priv->ant_mask,
					priv->cur_rx_ant ?: priv->ant_mask);
		if (READ_ONCE(priv->tx_power_offset))
			wav500_umi_set_tx_power_offset(priv,
				READ_ONCE(priv->tx_power_offset));
	}

	wav500_umi_set_tpc_config(priv,
				  wav500_txpower_limit(priv, chandef->chan));
	wav500_umi_set_tpc_gen5(priv, ch);

	ret = wav500_umi_set_chan(priv, freq, width, center_freq);
	if (ret)
		goto err_cac_rollback;

	priv->op_freq = freq;
	priv->op_width = width;
	priv->op_cf1 = center_freq;

	ret = wav500_umi_enable_radar(priv, true);
	if (ret)
		goto err_cac_rollback;

	{
		unsigned long flags;

		spin_lock_irqsave(&priv->ind_lock, flags);
		priv->cac_chandef = *chandef;
		priv->cac_ndev = dev;
		priv->cac_link_id = link_id;
		priv->cac_active = true;
		spin_unlock_irqrestore(&priv->ind_lock, flags);
	}

	dev_info(&priv->pdev->dev,
		 "DFS CAC started: freq=%uMHz width=%d cf1=%uMHz time=%ums\n",
		 freq, chandef->width, center_freq, cac_time_ms);

	/* Add a small margin so cfg80211_cac_event()'s jiffies >= timeout
	 * check is guaranteed to pass when the work runs.
	 */
	schedule_delayed_work(&priv->cac_work,
			      msecs_to_jiffies(cac_time_ms + 100));
	return 0;

err_cac_rollback:
	if (activated_vap)
		wav500_umi_deactivate_vap(priv, vif->vap_id);
	if (added_vap) {
		if (priv->fw_ready)
			wav500_umi_vap_db_op(priv, vif->vap_id, false);
		vif->vap_added = false;
	}
	if (turned_radio_on) {
		WRITE_ONCE(priv->radio_on, false);
		if (priv->fw_ready)
			wav500_umi_set_radio_mode(priv, false);
	}
	return ret;
}

static void wav500_cfg_end_cac(struct wiphy *wiphy, struct net_device *dev,
			       unsigned int link_id)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_priv *priv = vif->priv;

	/* cfg80211_stop_radar_detection() already notifies NL80211_RADAR_CAC_ABORTED */
	wav500_cac_abort(priv, false);
	if (dev->ieee80211_ptr &&
	    link_id < ARRAY_SIZE(dev->ieee80211_ptr->links))
		dev->ieee80211_ptr->links[link_id].cac_started = false;
	if (!wav500_any_vif_active(priv) && READ_ONCE(priv->radio_on)) {
		WRITE_ONCE(priv->radio_on, false);
		if (priv->fw_ready) {
			if (priv->radar_enabled)
				wav500_umi_enable_radar(priv, false);
			wav500_umi_set_radio_mode(priv, false);
		}
	}
}

static int wav500_cfg_get_tx_power(struct wiphy *wiphy,
				   struct wireless_dev *wdev,
				   int radio_idx, unsigned int link_id,
				   int *dbm)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);

	if (!priv->cur_txpower_dbm)
		return -ENODATA;
	*dbm = priv->cur_txpower_dbm;
	return 0;
}

static int wav500_cfg_get_channel(struct wiphy *wiphy,
				  struct wireless_dev *wdev,
				  unsigned int link_id,
				  struct cfg80211_chan_def *chandef)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);
	struct ieee80211_channel *ch;

	if (!priv->radio_on || !priv->op_freq)
		return -ENODATA;

	ch = ieee80211_get_channel(wiphy, priv->op_freq);
	if (!ch)
		return -ENODATA;

	chandef->chan = ch;
	chandef->width = priv->op_width == 2 ? NL80211_CHAN_WIDTH_80 :
			 priv->op_width == 1 ? NL80211_CHAN_WIDTH_40 :
					       NL80211_CHAN_WIDTH_20;
	chandef->center_freq1 = priv->op_cf1 ?: priv->op_freq;
	chandef->center_freq2 = 0;
	return 0;
}

static const struct ieee80211_txrx_stypes
wav500_mgmt_stypes[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_AP] = {
		.tx = 0xffff,
		.rx = 0xffff,
	},
};

/* with the client role; rx: what mac80211 offers for a station */
static const struct ieee80211_txrx_stypes
wav500_mgmt_stypes_client[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_AP] = {
		.tx = 0xffff,
		.rx = 0xffff,
	},
	[NL80211_IFTYPE_STATION] = {
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_AUTH >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
};

#define WAV500_COC_POLL_INTERVAL	HZ
#define WAV500_COC_IDLE_PPS_THRESH	20
#define WAV500_COC_MID_WAKE_PPS		50
#define WAV500_COC_HIGH_DROP_PPS	400
#define WAV500_COC_HIGH_WAKE_PPS	800
#define WAV500_COC_IDLE_TICKS		10

static void wav500_coc_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wiphy_delayed_work *dwork =
		container_of(work, struct wiphy_delayed_work, work);
	struct wav500_priv *priv =
		container_of(dwork, struct wav500_priv, coc_work);
	struct device *dev = &priv->pdev->dev;
	u32 pkts, pps;

	if (!READ_ONCE(priv->fw_ready) || !READ_ONCE(priv->radio_on) ||
	    !READ_ONCE(priv->coc_enabled))
		return;

	pkts = priv->tx_data_count + priv->rx_data_count;
	pps = pkts - priv->coc_last_pkts;
	priv->coc_last_pkts = pkts;
	priv->coc_last_pps = pps;

	/* Hold full 4x4 during scan, CSA, DFS CAC, or when 5GHz has active STAs.
	 * Dropping 5GHz to 1x1 (0x01/0x01) while clients are associated breaks
	 * MIMO RX recovery on subsequent 4x4 wakeups (~630 -> 113 Mbps).
	 */
	if (priv->scanning || priv->csa_active || priv->cac_active) {
		priv->coc_idle_ticks = 0;
		if (priv->cur_tx_ant != 0x0f || priv->cur_rx_ant != 0x0f)
			wav500_umi_set_antennas(priv, 0x0f, 0x0f);
		wiphy_delayed_work_queue(priv->wiphy, &priv->coc_work,
					 WAV500_COC_POLL_INTERVAL);
		return;
	}

	if (priv->is_5ghz) {
		bool has_sta = false;
		int i;

		for (i = 0; i < WAV500_MAX_STAS; i++) {
			if (READ_ONCE(priv->stas[i].used)) {
				has_sta = true;
				break;
			}
		}
		if (has_sta) {
			priv->coc_idle_ticks = 0;
			if (priv->cur_tx_ant != 0x0f || priv->cur_rx_ant != 0x0f) {
				if (wav500_umi_set_antennas(priv, 0x0f, 0x0f) == 0)
					dev_info(dev, "CoC: 5GHz STA active -> 4x4 full-power (0x0f/0x0f)\n");
			}
			wiphy_delayed_work_queue(priv->wiphy, &priv->coc_work,
						 WAV500_COC_POLL_INTERVAL);
			return;
		}
		/* No 5GHz STAs: step down to 2x2 only (never 1x1 on 5GHz). */
		if (priv->cur_tx_ant == 0x0f && priv->cur_rx_ant == 0x0f) {
			if (++priv->coc_idle_ticks >= WAV500_COC_IDLE_TICKS) {
				priv->coc_idle_ticks = 0;
				if (wav500_umi_set_antennas(priv, 0x03, 0x03) == 0)
					dev_info(dev, "CoC: 5GHz idle (0 STA) -> 2x2 mid-power (0x03/0x03)\n");
			}
		}
		wiphy_delayed_work_queue(priv->wiphy, &priv->coc_work,
					 WAV500_COC_POLL_INTERVAL);
		return;
	}

	/* 3-tier CoC: 1x1 (0x01) <-> 2x2 (0x03) <-> 4x4 (0x0f) */
	if (priv->cur_tx_ant == 0x0f && priv->cur_rx_ant == 0x0f) {
		if (pps < WAV500_COC_HIGH_DROP_PPS) {
			if (++priv->coc_idle_ticks >= WAV500_COC_IDLE_TICKS) {
				u8 target = (pps < WAV500_COC_IDLE_PPS_THRESH) ?
					    0x01 : 0x03;

				priv->coc_idle_ticks = 0;
				if (wav500_umi_set_antennas(priv, target, target) == 0)
					dev_info(dev, "CoC: %s (%u pps) -> %s (0x%02x/0x%02x)\n",
						 target == 0x01 ? "idle" : "light",
						 pps,
						 target == 0x01 ? "1x1 power-save" : "2x2 mid-power",
						 target, target);
			}
		} else {
			priv->coc_idle_ticks = 0;
		}
	} else if (priv->cur_tx_ant == 0x03 && priv->cur_rx_ant == 0x03) {
		if (pps >= WAV500_COC_HIGH_WAKE_PPS) {
			priv->coc_idle_ticks = 0;
			if (wav500_umi_set_antennas(priv, 0x0f, 0x0f) == 0)
				dev_info(dev, "CoC: heavy (%u pps) -> 4x4 full-power (0x0f/0x0f)\n",
					 pps);
		} else if (pps < WAV500_COC_IDLE_PPS_THRESH) {
			if (++priv->coc_idle_ticks >= WAV500_COC_IDLE_TICKS) {
				priv->coc_idle_ticks = 0;
				if (wav500_umi_set_antennas(priv, 0x01, 0x01) == 0)
					dev_info(dev, "CoC: idle (%u pps) -> 1x1 power-save (0x01/0x01)\n",
						 pps);
			}
		} else {
			priv->coc_idle_ticks = 0;
		}
	} else if (priv->cur_tx_ant == 0x01 && priv->cur_rx_ant == 0x01) {
		if (pps >= WAV500_COC_HIGH_WAKE_PPS) {
			priv->coc_idle_ticks = 0;
			if (wav500_umi_set_antennas(priv, 0x0f, 0x0f) == 0)
				dev_info(dev, "CoC: heavy (%u pps) -> 4x4 full-power (0x0f/0x0f)\n",
					 pps);
		} else if (pps >= WAV500_COC_MID_WAKE_PPS) {
			priv->coc_idle_ticks = 0;
			if (wav500_umi_set_antennas(priv, 0x03, 0x03) == 0)
				dev_info(dev, "CoC: active (%u pps) -> 2x2 mid-power (0x03/0x03)\n",
					 pps);
		}
	}

	if (READ_ONCE(priv->fw_ready) && READ_ONCE(priv->radio_on) &&
	    READ_ONCE(priv->coc_enabled))
		wiphy_delayed_work_queue(priv->wiphy, &priv->coc_work,
					 WAV500_COC_POLL_INTERVAL);
}

void wav500_coc_start(struct wav500_priv *priv)
{
	priv->coc_last_pkts = priv->tx_data_count + priv->rx_data_count;
	priv->coc_last_pps = 0;
	priv->coc_idle_ticks = 0;
	if (READ_ONCE(priv->coc_enabled) && READ_ONCE(priv->fw_ready) &&
	    READ_ONCE(priv->radio_on))
		wiphy_delayed_work_queue(priv->wiphy, &priv->coc_work,
					 WAV500_COC_POLL_INTERVAL);
}

void wav500_coc_stop(struct wav500_priv *priv)
{
	wiphy_delayed_work_cancel(priv->wiphy, &priv->coc_work);
	priv->coc_idle_ticks = 0;
	priv->coc_last_pps = 0;
}

int wav500_coc_set_enabled(struct wav500_priv *priv, bool enable)
{
	int ret = 0;

	wiphy_lock(priv->wiphy);
	WRITE_ONCE(priv->coc_enabled, enable);
	if (!enable) {
		wav500_coc_stop(priv);
		if (READ_ONCE(priv->fw_ready) && READ_ONCE(priv->radio_on) &&
		    (priv->cur_tx_ant != priv->ant_mask ||
		     priv->cur_rx_ant != priv->ant_mask)) {
			ret = wav500_umi_set_antennas(priv, priv->ant_mask,
						      priv->ant_mask);
			if (!ret)
				dev_info(&priv->pdev->dev,
					 "CoC: disabled -> 4x4 full-power (0x0f/0x0f)\n");
		}
	} else {
		wav500_coc_start(priv);
	}
	wiphy_unlock(priv->wiphy);
	return ret;
}

static int wav500_cfg_set_antenna(struct wiphy *wiphy, int radio_idx,
				  u32 tx_ant, u32 rx_ant)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);

	if (!tx_ant || !rx_ant || (tx_ant & ~priv->ant_mask) || (rx_ant & ~priv->ant_mask))
		return -EINVAL;
	if (!priv->fw_ready || !priv->radio_on)
		return -ENETDOWN;
	/* K3C: with stations there the firmware stops sending for good */
	if (wav500_any_ap_started(priv) || wav500_sta_has_peer(priv))
		return -EBUSY;
	return wav500_umi_set_antennas(priv, (u8)tx_ant, (u8)rx_ant);
}

static int wav500_cfg_get_antenna(struct wiphy *wiphy, int radio_idx,
				  u32 *tx_ant, u32 *rx_ant)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);

	*tx_ant = priv->cur_tx_ant ?: priv->ant_mask;
	*rx_ant = priv->cur_rx_ant ?: priv->ant_mask;
	return 0;
}

#define WAV500_COMMON_OPS \
	.add_virtual_intf = wav500_cfg_add_virtual_intf, \
	.del_virtual_intf = wav500_cfg_del_virtual_intf, \
	.change_virtual_intf = wav500_cfg_change_virtual_intf, \
	.scan = wav500_cfg_scan, \
	.abort_scan = wav500_cfg_abort_scan, \
	.start_radar_detection = wav500_cfg_start_radar_detection, \
	.end_cac = wav500_cfg_end_cac, \
	.start_ap = wav500_cfg_start_ap, \
	.change_beacon = wav500_cfg_change_beacon, \
	.stop_ap = wav500_cfg_stop_ap, \
	.add_station = wav500_cfg_add_station, \
	.change_station = wav500_cfg_change_station, \
	.del_station = wav500_cfg_del_station, \
	.get_station = wav500_cfg_get_station, \
	.dump_station = wav500_cfg_dump_station, \
	.add_key = wav500_cfg_add_key, \
	.del_key = wav500_cfg_del_key, \
	.set_default_key = wav500_cfg_set_default_key, \
	.set_default_mgmt_key = wav500_cfg_set_default_mgmt_key, \
	.set_wiphy_params = wav500_cfg_set_wiphy_params, \
	.set_tx_power = wav500_cfg_set_tx_power, \
	.get_tx_power = wav500_cfg_get_tx_power, \
	.get_channel = wav500_cfg_get_channel, \
	.dump_survey = wav500_cfg_dump_survey, \
	.channel_switch = wav500_cfg_channel_switch, \
	.set_antenna = wav500_cfg_set_antenna, \
	.get_antenna = wav500_cfg_get_antenna, \
	.mgmt_tx = wav500_cfg_mgmt_tx, \
	.update_mgmt_frame_registrations = wav500_cfg_update_mgmt_frame_reg

static const struct cfg80211_ops wav500_cfg80211_ops = {
	WAV500_COMMON_OPS,
	.connect = wav500_cfg_connect,
	.disconnect = wav500_cfg_disconnect,
};

/*
 * With the client role: userspace does the MLME. No .connect and .disconnect,
 * or cfg80211 would not call .deauth when the interface goes down.
 */
static const struct cfg80211_ops wav500_cfg80211_client_ops = {
	WAV500_COMMON_OPS,
	.auth = wav500_sta_auth,
	.assoc = wav500_sta_assoc,
	.deauth = wav500_sta_deauth,
	.disassoc = wav500_sta_disassoc,
};

const struct cfg80211_ops *wav500_cfg_ops(void)
{
	return client ? &wav500_cfg80211_client_ops : &wav500_cfg80211_ops;
}

bool wav500_cfg_client(void)
{
	return client;
}

static void wav500_reg_notifier(struct wiphy *wiphy,
				struct regulatory_request *request)
{
	struct wav500_priv *priv = wiphy_priv(wiphy);

	priv->reg_alpha2[0] = request->alpha2[0];
	priv->reg_alpha2[1] = request->alpha2[1];
	priv->dfs_region = request->dfs_region;

	dev_info(&priv->pdev->dev, "regdom updated: %.2s dfs_region=%u\n",
		 request->alpha2, request->dfs_region);

	if (priv->fw_ready && READ_ONCE(priv->radio_on) && priv->op_freq) {
		struct ieee80211_channel *ch =
			ieee80211_get_channel(wiphy, priv->op_freq);

		if (ch && ch->max_power > 0)
			wav500_umi_set_tpc_config(priv,
						  wav500_txpower_limit(priv, ch));
	}
}

/* AP-only interface combination. radar_detect_widths tells cfg80211 that
 * this wiphy can run CAC on DFS channels; without it hostapd refuses to
 * bring up an AP on a channel carrying IEEE80211_CHAN_RADAR.
 */
static const struct ieee80211_iface_limit wav500_if_limits[] = {
	{ .max = WAV500_MAX_VAPS, .types = BIT(NL80211_IFTYPE_AP) },
};

static const struct ieee80211_iface_combination wav500_if_comb[] = {
	{
		.limits = wav500_if_limits,
		.n_limits = ARRAY_SIZE(wav500_if_limits),
		.max_interfaces = WAV500_MAX_VAPS,
		.num_different_channels = 1,
		.radar_detect_widths = BIT(NL80211_CHAN_WIDTH_20_NOHT) |
				       BIT(NL80211_CHAN_WIDTH_20) |
				       BIT(NL80211_CHAN_WIDTH_40) |
				       BIT(NL80211_CHAN_WIDTH_80),
	},
};

/* with the client role: one station beside the access points, one channel */
static const struct ieee80211_iface_limit wav500_if_limits_client[] = {
	{ .max = WAV500_MAX_VAPS, .types = BIT(NL80211_IFTYPE_AP) },
	{ .max = 1, .types = BIT(NL80211_IFTYPE_STATION) },
};

static const struct ieee80211_iface_combination wav500_if_comb_client[] = {
	{
		.limits = wav500_if_limits_client,
		.n_limits = ARRAY_SIZE(wav500_if_limits_client),
		.max_interfaces = WAV500_MAX_VAPS,
		.num_different_channels = 1,
		.radar_detect_widths = BIT(NL80211_CHAN_WIDTH_20_NOHT) |
				       BIT(NL80211_CHAN_WIDTH_20) |
				       BIT(NL80211_CHAN_WIDTH_40) |
				       BIT(NL80211_CHAN_WIDTH_80),
	},
};

int wav500_cfg_init_wiphy(struct wav500_priv *priv)
{
	struct wiphy *wiphy = priv->wiphy;

	wiphy->interface_modes = BIT(NL80211_IFTYPE_AP);
	wiphy->iface_combinations = wav500_if_comb;
	wiphy->n_iface_combinations = ARRAY_SIZE(wav500_if_comb);
	wiphy->flags |= WIPHY_FLAG_REPORTS_OBSS | WIPHY_FLAG_HAS_CHANNEL_SWITCH;
	wiphy->max_num_csa_counters = 2;
	wiphy->reg_notifier = wav500_reg_notifier;
	wiphy->available_antennas_tx = priv->ant_mask;
	wiphy->available_antennas_rx = priv->ant_mask;
	wiphy->mgmt_stypes = wav500_mgmt_stypes;
	wiphy->cipher_suites = wav500_cipher_suites;
	wiphy->n_cipher_suites = ARRAY_SIZE(wav500_cipher_suites);
	if (client) {
		wiphy->interface_modes |= BIT(NL80211_IFTYPE_STATION);
		wiphy->iface_combinations = wav500_if_comb_client;
		wiphy->n_iface_combinations = ARRAY_SIZE(wav500_if_comb_client);
		wiphy->mgmt_stypes = wav500_mgmt_stypes_client;
		/* wpa_supplicant does SAE, over .auth */
		wiphy->features |= NL80211_FEATURE_SAE;
	}
	wiphy->max_scan_ssids = 4;
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	wiphy_delayed_work_init(&priv->scan_work, wav500_scan_work);
	INIT_DELAYED_WORK(&priv->cac_work, wav500_cac_work);
	wiphy_delayed_work_init(&priv->coc_work, wav500_coc_work);
	wiphy_delayed_work_init(&priv->gone_work, wav500_gone_work);
	priv->coc_enabled = priv->ant_mask == 0x0f;
	priv->cur_tx_ant = priv->ant_mask;
	priv->cur_rx_ant = priv->ant_mask;
	wiphy_delayed_work_init(&priv->csa_work, wav500_csa_work);

	if (priv->is_5ghz) {
		struct ieee80211_supported_band *sband;

		sband = devm_kmemdup(&priv->pdev->dev, &wav500_band_5ghz,
				     sizeof(wav500_band_5ghz), GFP_KERNEL);
		if (!sband)
			return -ENOMEM;
		sband->channels = devm_kmemdup(&priv->pdev->dev,
					       wav500_5ghz_channels,
					       sizeof(wav500_5ghz_channels),
					       GFP_KERNEL);
		if (!sband->channels)
			return -ENOMEM;
		/* kept by cfg80211: flags set here end up in orig_flags */
		if (!dfs_channels) {
			int i;

			for (i = 0; i < sband->n_channels; i++)
				if (sband->channels[i].center_freq >= 5260 &&
				    sband->channels[i].center_freq <= 5720)
					sband->channels[i].flags |=
						IEEE80211_CHAN_DISABLED;
		}
		if (hweight8(priv->ant_mask) < 4) {
			sband->ht_cap.mcs.rx_mask[3] = 0;
			sband->vht_cap.vht_mcs.rx_mcs_map = cpu_to_le16(0xffea);
			sband->vht_cap.vht_mcs.tx_mcs_map = cpu_to_le16(0xffea);
		}
		/* one sounding dimension per transmit chain */
		sband->vht_cap.cap |= (hweight8(priv->ant_mask) - 1) <<
				      IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_SHIFT;
		wiphy->bands[NL80211_BAND_5GHZ] = sband;
	} else {
		struct ieee80211_supported_band *sband;

		sband = devm_kmemdup(&priv->pdev->dev, &wav500_band_2ghz,
				     sizeof(wav500_band_2ghz), GFP_KERNEL);
		if (!sband)
			return -ENOMEM;
		sband->channels = devm_kmemdup(&priv->pdev->dev,
					       wav500_2ghz_channels,
					       sizeof(wav500_2ghz_channels),
					       GFP_KERNEL);
		if (!sband->channels)
			return -ENOMEM;
		if (hweight8(priv->ant_mask) < 4)
			sband->ht_cap.mcs.rx_mask[3] = 0;
#ifdef WAV500_DC
		/*
		 * 256-QAM: hostapd advertises VHT on 2.4 GHz only with
		 * vendor_vht, and the firmware gets the rates only with vht_2g.
		 */
		sband->vht_cap.vht_supported = true;
		sband->vht_cap.cap = IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_3895 |
				     IEEE80211_VHT_CAP_RXLDPC |
				     IEEE80211_VHT_CAP_TXSTBC |
				     IEEE80211_VHT_CAP_RXSTBC_1 |
				     IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK;
		sband->vht_cap.vht_mcs.rx_mcs_map =
			cpu_to_le16(hweight8(priv->ant_mask) < 4 ? 0xffea : 0xffaa);
		sband->vht_cap.vht_mcs.tx_mcs_map =
			sband->vht_cap.vht_mcs.rx_mcs_map;
#endif
		wiphy->bands[NL80211_BAND_2GHZ] = sband;
	}

	eth_random_addr(priv->mac_addr);
	memcpy(wiphy->perm_addr, priv->mac_addr, ETH_ALEN);
	return 0;
}

int wav500_cfg_register_primary_vif(struct wav500_priv *priv)
{
	struct net_device *ndev;
	struct wav500_vif *vif;
	char name[IFNAMSIZ];
	int ret;

	priv->napi_dev = alloc_netdev_dummy(0);
	if (!priv->napi_dev)
		return -ENOMEM;
	netif_napi_add(priv->napi_dev, &priv->napi, wav500_napi_poll);

	snprintf(name, sizeof(name), "wlan%u", priv->radio_idx);
	ndev = alloc_netdev(sizeof(*vif), name, NET_NAME_ENUM, ether_setup);
	if (!ndev) {
		netif_napi_del(&priv->napi);
		free_netdev(priv->napi_dev);
		priv->napi_dev = NULL;
		return -ENOMEM;
	}

	vif = netdev_priv(ndev);
	vif->ndev = ndev;
	vif->priv = priv;
	vif->vap_id = 0;
	spin_lock_init(&vif->igtk_lock);
	vif->wdev.wiphy = priv->wiphy;
	vif->wdev.netdev = ndev;
	vif->wdev.iftype = NL80211_IFTYPE_AP;

	ndev->netdev_ops = &wav500_netdev_ops;
	ndev->ieee80211_ptr = &vif->wdev;
	ndev->needs_free_netdev = true;
	SET_NETDEV_DEV(ndev, &priv->pdev->dev);
	eth_hw_addr_set(ndev, priv->mac_addr);
	netif_carrier_off(ndev);

	WRITE_ONCE(priv->vifs[0], vif);
	WRITE_ONCE(priv->primary_vif, vif);

	ret = register_netdev(ndev);
	if (ret) {
		WRITE_ONCE(priv->primary_vif, NULL);
		WRITE_ONCE(priv->vifs[0], NULL);
		free_netdev(ndev);
		netif_napi_del(&priv->napi);
		free_netdev(priv->napi_dev);
		priv->napi_dev = NULL;
		return ret;
	}

	dev_info(&priv->pdev->dev, "registered %s (%s, MAC=%pM, max_vaps=%u)\n",
		 ndev->name, priv->is_5ghz ? "5GHz" : "2.4GHz",
		 priv->mac_addr, WAV500_MAX_VAPS);
	return 0;
}

void wav500_cfg_unregister_primary_vif(struct wav500_priv *priv)
{
	int i;

	wiphy_lock(priv->wiphy);
	wiphy_delayed_work_cancel(priv->wiphy, &priv->scan_work);
	wiphy_delayed_work_cancel(priv->wiphy, &priv->gone_work);
	wav500_scan_finish(priv, true);
	wav500_csa_cancel(priv);
	wiphy_unlock(priv->wiphy);
	wav500_cac_abort(priv, false);

	WRITE_ONCE(priv->primary_vif, NULL);
	for (i = 0; i < WAV500_MAX_VAPS; i++) {
		struct wav500_vif *vif = priv->vifs[i];

		if (vif && vif->ndev) {
			struct net_device *ndev = vif->ndev;

			WRITE_ONCE(priv->vifs[i], NULL);
			wav500_vif_free_beacon(vif);
			unregister_netdev(ndev);
		}
	}

	if (priv->napi_dev) {
		netif_napi_del(&priv->napi);
		free_netdev(priv->napi_dev);
		priv->napi_dev = NULL;
	}
}
