// SPDX-License-Identifier: GPL-2.0-only
/*
 * The client (station) role: one interface of a radio joins another access
 * point while the radio's own ones keep running, all on one channel.
 *
 * wpa_supplicant does the handshakes and installs the keys. The card leaves the
 * management frames to the host and there is no mac80211 here, so the
 * authentication and association requests are built here and their answers read
 * here. The access point joined, the "peer", is to the firmware and in the
 * station table a station of the client VAP, and the data path goes by that.
 *
 * State changes hold the wiphy mutex. The receive and transmit paths read
 * vif->link under dp_lock (management) or RCU (data); it is freed only after
 * both.
 */

#include <linux/etherdevice.h>
#include <linux/ieee80211.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <net/cfg80211.h>

#include "wav500.h"
#include "wav500_sta_ie.h"
#include "wav500_sta_watch.h"

/* for the answer to a request, three times: what mac80211 waits */
#define WAV500_STA_TRIES	3
#define WAV500_STA_WAIT		msecs_to_jiffies(200)
#define WAV500_STA_WAIT_SAE	msecs_to_jiffies(2000)
/* for the firmware to be done with a frame */
#define WAV500_STA_TX_WAIT	msecs_to_jiffies(100)
#define WAV500_STA_RXQ_MAX	32
#define WAV500_STA_LISTEN_INTERVAL 5
#define WAV500_STA_GOODBYE_LEN	26	/* deauthentication, disassociation */
/* an association request without the elements of wpa_supplicant */
#define WAV500_STA_ASSOC_ROOM	200
/* a probe request: header, SSID, the two elements of rates */
#define WAV500_STA_PROBE_MAX	(24 + 2 + IEEE80211_MAX_SSID_LEN + 2 * (2 + 8))
/* for an announced switch that does not come about */
#define WAV500_STA_CSA_LATE	(10 * HZ)

/* For tests: the access point joined is not ours to switch off or to move. */
static unsigned int sta_test_silence;
module_param(sta_test_silence, uint, 0644);
MODULE_PARM_DESC(sta_test_silence,
		 "Test: do not take as a sign of life of the access point joined, 1: its beacons and data, 2: its answers to questions too (default 0)");

static unsigned int sta_test_csa;
module_param(sta_test_csa, uint, 0644);
MODULE_PARM_DESC(sta_test_csa,
		 "Test: act once as if the access point joined had announced a switch to this channel (default 0)");

struct wav500_link {
	struct wav500_vif *vif;
	enum wav500_link_state state;
	bool have_peer;		/* REQUEST_SID sent, in the station table */
	bool added;		/* STA_ADD sent */
	bool waiting;		/* for the answer to frame[] */
	bool mfp;		/* protected management frames (802.11w) */
	bool ptk;		/* the pairwise key is installed */
	bool ht, vht;		/* offered in the association request */
	u8 bssid[ETH_ALEN] __aligned(2);
	u16 sid;
	u32 freq;		/* primary channel of the peer */
	u8 width, cf1;		/* of it, what we use: 0, 1, 2 and a channel */
	u16 auth_alg, auth_seq;	/* the answer that is expected */
	/* the request waited for, to send it again */
	u8 *frame;
	size_t frame_len, req_ies_off;
	unsigned long wait;
	u8 tries;
	struct cfg80211_bss *assoc_bss;	/* goes back with the answer */
	struct wiphy_delayed_work timeout;
	struct wiphy_work rx_work, reset_work;
	struct sk_buff_head rxq;
	int tx_slot;		/* BSS TX slot waited for, or -1; dp_lock */
	/* is the access point still there? looked at while LINK_UP */
	struct wiphy_delayed_work watch;
	unsigned long last_heard;	/* NAPI writes it */
	u8 asked;
	/* its announced switch to another channel */
	struct wiphy_work csa_rx_work;
	struct wiphy_delayed_work csa_due;
	struct wav500_csa_info csa_rx;	/* the last one heard; dp_lock */
	u16 csa_rx_bi;			/* its beacon interval */
	bool csa_pending;
	u8 csa_cf1;
	u32 csa_freq;
	unsigned long csa_at;
	/* for the status file */
	u32 asks, losses;
	u32 beacons, rx_lost, rx_nosid;
	u8 last_nosid;
	unsigned long last_beacon;
};

/* what a BSS says about itself, copied out of what cfg80211 keeps */
struct wav500_bss_info {
	u16 capability;
	bool ht, vht, wmm;
	struct wav500_op_info op;
	u8 rates[16], n_rates;
};

/* ---- who asks ---- */

/* the client interface of the radio that is up, one at most */
static struct wav500_vif *wav500_sta_vif(struct wav500_priv *priv)
{
	int i;

	for (i = 0; i < WAV500_MAX_VAPS; i++) {
		struct wav500_vif *vif = READ_ONCE(priv->vifs[i]);

		if (vif && READ_ONCE(vif->link))
			return vif;
	}
	return NULL;
}

bool wav500_any_vif_active(struct wav500_priv *priv)
{
	return wav500_any_ap_started(priv) || wav500_sta_vif(priv);
}

bool wav500_sta_is_up(const struct wav500_vif *vif)
{
	const struct wav500_link *link;
	bool up;

	rcu_read_lock();
	link = READ_ONCE(vif->link);
	up = link && READ_ONCE(link->state) == WAV500_LINK_UP;
	rcu_read_unlock();
	return up;
}

/* The three below are for callers that hold the wiphy mutex. */

bool wav500_sta_has_peer(struct wav500_priv *priv)
{
	struct wav500_vif *vif = wav500_sta_vif(priv);

	return vif && vif->link->have_peer;
}

/* an answer is awaited: a scan would take the radio away from it */
bool wav500_sta_waiting(struct wav500_priv *priv)
{
	struct wav500_vif *vif = wav500_sta_vif(priv);

	return vif && vif->link->waiting;
}

/* as wav500_cfg_radio_settled(), for a radio that has only its client up */
bool wav500_sta_radio_settled(struct wav500_priv *priv)
{
	struct wav500_vif *vif = wav500_sta_vif(priv);

	return vif && vif->link->state == WAV500_LINK_UP && !priv->scanning &&
	       !priv->csa_active && !priv->cac_active;
}

/* ---- the data path's side ---- */

/* the peer's station number: everything goes to it, group frames too */
int wav500_sta_tx_sid(const struct wav500_vif *vif, u16 *sid, bool *authorized)
{
	const struct wav500_link *link;
	int ret = -ENOENT;

	rcu_read_lock();
	link = READ_ONCE(vif->link);
	/* pairs with wav500_sta_prepare(): bssid is there with the flag */
	if (link && smp_load_acquire(&link->have_peer))
		ret = wav500_sta_find_tx(vif->priv, vif->vap_id, link->bssid,
					 sid, authorized);
	rcu_read_unlock();
	return ret;
}

/*
 * The number for a management or EAPOL frame to @da (NULL: the peer). The
 * firmware knows the peer from STA_ADD on; before that the frame goes as to a
 * station it does not know.
 */
int wav500_sta_peer_sid(const struct wav500_vif *vif, const u8 *da, u16 *sid)
{
	const struct wav500_link *link;
	int ret = -ENOENT;

	rcu_read_lock();
	link = READ_ONCE(vif->link);
	if (link && READ_ONCE(link->added) &&
	    (!da || ether_addr_equal_unaligned(da, link->bssid))) {
		*sid = link->sid;
		ret = 0;
	}
	rcu_read_unlock();
	return ret;
}

/*
 * The access point sends our own group frames back to us. Everything else on
 * the client VAP is taken: the sender may be any host behind the access point.
 */
bool wav500_sta_rx_ok(const struct wav500_vif *vif, const u8 *eth)
{
	return !wav500_vif_is_client(vif) ||
	       !ether_addr_equal_unaligned(eth + ETH_ALEN, vif->ndev->dev_addr);
}

/* a frame on the client VAP with another station number than the peer's */
void wav500_sta_rx_nosid(struct wav500_priv *priv, u8 vap_id, u8 sid)
{
	struct wav500_vif *vif;
	struct wav500_link *link;

	if (!wav500_vap_is_client(priv, vap_id))
		return;
	rcu_read_lock();
	vif = READ_ONCE(priv->vifs[vap_id]);
	link = vif ? READ_ONCE(vif->link) : NULL;
	if (link) {
		link->rx_nosid++;
		link->last_nosid = sid;
	}
	rcu_read_unlock();
}

/*
 * dp_lock is held. EAPOL and goodbye frames are waited for: the key that is
 * installed next, or the removal of the peer, must not overtake them.
 */
void wav500_sta_tx_queued(struct wav500_vif *vif, u32 slot, const u8 *buf,
			  bool eapol)
{
	struct wav500_link *link = vif->link;

	if (link && (eapol || buf[0] == IEEE80211_STYPE_DEAUTH ||
		     buf[0] == IEEE80211_STYPE_DISASSOC))
		WRITE_ONCE(link->tx_slot, slot);
}

/* dp_lock is held */
void wav500_sta_tx_done(struct wav500_vif *vif, u32 slot)
{
	struct wav500_link *link = vif->link;

	if (link && link->tx_slot == slot)
		WRITE_ONCE(link->tx_slot, -1);
}

/* wiphy mutex; the receive ring that reports it needs no lock held here */
void wav500_sta_wait_tx(struct wav500_vif *vif)
{
	struct wav500_link *link = vif->link;
	unsigned long end = jiffies + WAV500_STA_TX_WAIT;

	while (link && READ_ONCE(link->tx_slot) >= 0 &&
	       time_before(jiffies, end)) {
		local_bh_disable();
		napi_schedule(&vif->priv->napi);
		local_bh_enable();
		usleep_range(1000, 2000);
	}
}

void wav500_sta_key_installed(struct wav500_vif *vif)
{
	if (vif->link)
		vif->link->ptk = true;
}

/* ---- the peer comes and goes ---- */

static void wav500_sta_hdr(u8 *f, u16 stype, const u8 *bssid, const u8 *own)
{
	memset(f, 0, 24);
	put_unaligned_le16(IEEE80211_FTYPE_MGMT | stype, f);
	memcpy(f + 4, bssid, ETH_ALEN);
	memcpy(f + 10, own, ETH_ALEN);
	memcpy(f + 16, bssid, ETH_ALEN);
}

/* our own deauthentication or disassociation */
static void wav500_sta_goodbye(u8 *f, u16 stype, const u8 *bssid,
			       const u8 *own, u16 reason)
{
	wav500_sta_hdr(f, stype, bssid, own);
	put_unaligned_le16(reason, f + 24);
}

static void wav500_sta_xmit(struct wav500_link *link, const u8 *f, size_t len)
{
	struct wav500_vif *vif = link->vif;
	int ret;

	ret = wav500_dma_tx_mgmt(vif->priv, vif->vap_id, f, len, 0);
	if (ret)
		netdev_warn(vif->ndev, "frame 0x%02x not sent: %d\n", f[0], ret);
}

static void wav500_sta_answered(struct wav500_link *link)
{
	link->waiting = false;
	wiphy_delayed_work_cancel(link->vif->priv->wiphy, &link->timeout);
}

/* sends @frame, which is the link's from here on, and waits for the answer */
static void wav500_sta_ask(struct wav500_link *link, u8 *frame, size_t len,
			   unsigned long wait)
{
	kfree(link->frame);
	link->frame = frame;
	link->frame_len = len;
	link->wait = wait;
	link->tries = 1;
	link->waiting = true;
	wav500_sta_xmit(link, frame, len);
	wiphy_delayed_work_queue(link->vif->priv->wiphy, &link->timeout, wait);
}

/* the pending association is given back to cfg80211 */
static void wav500_sta_assoc_abort(struct wav500_link *link, bool timeout)
{
	struct cfg80211_assoc_failure data = {
		.bss[0] = link->assoc_bss,
		.timeout = timeout,
	};

	if (!link->assoc_bss)
		return;
	link->assoc_bss = NULL;
	cfg80211_assoc_failure(link->vif->ndev, &data);
}

/* takes the peer away, in the firmware too; cfg80211 is told by the caller */
static void wav500_sta_drop_peer(struct wav500_link *link)
{
	struct wav500_vif *vif = link->vif;
	struct wav500_priv *priv = vif->priv;

	wav500_sta_answered(link);
	WRITE_ONCE(link->state, WAV500_LINK_IDLE);
	netif_carrier_off(vif->ndev);
	wiphy_delayed_work_cancel(priv->wiphy, &link->watch);
	wiphy_delayed_work_cancel(priv->wiphy, &link->csa_due);
	wiphy_work_cancel(priv->wiphy, &link->csa_rx_work);
	link->csa_pending = false;
	if (link->have_peer) {
		if (link->added) {
			WRITE_ONCE(link->added, false);
			wav500_del_one_sta(priv, vif->vap_id, link->bssid,
					   link->sid);
		} else {
			if (priv->fw_ready)
				wav500_umi_remove_sid(priv, vif->vap_id,
						      link->sid);
			wav500_sta_unregister(priv, vif->vap_id, link->bssid);
		}
		WRITE_ONCE(link->have_peer, false);
	}
	wav500_ba_release(priv);
	link->mfp = false;
	link->ptk = false;
	link->ht = false;
	link->vht = false;
	wav500_vif_clear_igtk(vif);
	skb_queue_purge(&link->rxq);
	kfree(link->frame);
	link->frame = NULL;
}

/* ends the connection or the attempt; @f goes out first if @send */
static void wav500_sta_end(struct wav500_link *link, const u8 *f, bool send)
{
	wav500_sta_assoc_abort(link, false);
	if (send && link->have_peer && link->vif->priv->fw_ready) {
		wav500_sta_xmit(link, f, WAV500_STA_GOODBYE_LEN);
		wav500_sta_wait_tx(link->vif);
	}
	wav500_sta_drop_peer(link);
}

/* the driver's own decision to leave: cfg80211 hears it as a deauthentication */
static void wav500_sta_leave(struct wav500_link *link, u16 reason)
{
	struct wav500_vif *vif = link->vif;
	bool connected = vif->wdev.connected;
	bool in_auth = link->state == WAV500_LINK_AUTH && link->waiting;
	u8 f[WAV500_STA_GOODBYE_LEN], bssid[ETH_ALEN] __aligned(2);

	ether_addr_copy(bssid, link->bssid);
	wav500_sta_goodbye(f, IEEE80211_STYPE_DEAUTH,
			   connected ? vif->wdev.u.client.connected_addr :
				       bssid,
			   vif->ndev->dev_addr, reason);
	/* a request that is still open gets its answer: none */
	wav500_sta_assoc_abort(link, true);
	wav500_sta_end(link, f, link->added);
	if (in_auth)
		cfg80211_auth_timeout(vif->ndev, bssid);
	if (connected)
		cfg80211_tx_mlme_mgmt(vif->ndev, f, sizeof(f), false);
}

/* nobody left on the radio: off, as after the last access point */
static void wav500_sta_radio_idle(struct wav500_priv *priv)
{
	if (!wav500_any_vif_active(priv) && !priv->scanning &&
	    !priv->cac_active && priv->radio_on)
		wav500_radio_off(priv);
}

/* the client VAP in the firmware's table, activated as a station */
static int wav500_sta_vap_up(struct wav500_vif *vif)
{
	struct wav500_priv *priv = vif->priv;
	int ret;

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
	if (!vif->vap_added) {
		ret = wav500_umi_vap_db_op(priv, vif->vap_id, true);
		if (ret)
			return ret;
	}
	if (!vif->vap_activated) {
		ret = wav500_umi_activate_sta(priv, vif->vap_id,
					      vif->ndev->dev_addr);
		if (ret) {
			wav500_umi_teardown_vap(priv, vif->vap_id);
			return ret;
		}
	}
	return 0;
}

/* channels 1-13, 36-48 and 149-165: nothing that needs radar detection */
static bool wav500_sta_channel_ok(const struct ieee80211_channel *ch)
{
	u32 f = ch->center_freq;

	if (ch->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_RADAR))
		return false;
	if (ch->band == NL80211_BAND_2GHZ)
		return f >= 2412 && f <= 2472;
	return (f >= 5180 && f <= 5240) || (f >= 5745 && f <= 5825);
}

static void wav500_sta_read_bss(struct cfg80211_bss *bss, u8 primary,
				struct wav500_bss_info *b)
{
	const struct cfg80211_bss_ies *ies;
	struct wav500_assoc_info info;

	memset(b, 0, sizeof(*b));
	b->capability = bss->capability;
	b->op.cf1 = primary;
	rcu_read_lock();
	ies = rcu_dereference(bss->ies);
	if (ies) {
		/* what was read before a bad element counts */
		wav500_ies_parse(ies->data, ies->len, &info);
		b->ht = info.ht;
		b->vht = info.vht;
		b->wmm = info.wmm;
		b->n_rates = info.n_rates;
		memcpy(b->rates, info.rates, info.n_rates);
		wav500_op_parse(ies->data, ies->len, primary, &b->op);
	}
	rcu_read_unlock();
}

/* what the access point claims, narrowed to what the rules here allow */
static void wav500_sta_check_width(struct wav500_priv *priv,
				   struct ieee80211_channel *ch, u8 primary,
				   u8 *width, u8 *cf1)
{
	if (ch->band == NL80211_BAND_2GHZ && *width == 2) {
		*cf1 = wav500_cf40(primary, *width, *cf1);
		*width = 1;
	}
	while (*width) {
		struct cfg80211_chan_def def;

		cfg80211_chandef_create(&def, ch, NL80211_CHAN_HT20);
		def.width = *width == 2 ? NL80211_CHAN_WIDTH_80 :
					  NL80211_CHAN_WIDTH_40;
		def.center_freq1 = ieee80211_channel_to_frequency(*cf1,
								  ch->band);
		/* what a beacon says may be nonsense, and _usable() warns */
		if (cfg80211_chandef_valid(&def) &&
		    cfg80211_chandef_usable(priv->wiphy, &def,
					    IEEE80211_CHAN_DISABLED))
			return;
		if (*width == 2)
			*cf1 = wav500_cf40(primary, *width, *cf1);
		(*width)--;
	}
	*cf1 = primary;
}

/* may the client go to this channel now? asked before anything is torn down */
static int wav500_sta_usable(struct wav500_priv *priv,
			     const struct ieee80211_channel *ch)
{
	if (!priv->fw_ready)
		return -ENODEV;
	if (priv->scanning || priv->csa_active || priv->cac_active)
		return -EBUSY;
	if (!wav500_sta_channel_ok(ch))
		return -EOPNOTSUPP;
	/* one radio, one channel: the access points running have set it */
	if (wav500_any_ap_started(priv) && ch->center_freq != priv->op_freq)
		return -EBUSY;
	return 0;
}

/*
 * Before the first frame to the access point of @bss: the radio on its channel,
 * and the access point in the firmware's and our station table, not yet
 * authorized.
 */
static int wav500_sta_prepare(struct wav500_link *link,
			      struct cfg80211_bss *bss)
{
	struct wav500_vif *vif = link->vif;
	struct wav500_priv *priv = vif->priv;
	struct ieee80211_channel *ch = bss->channel;
	struct wav500_bss_info info;
	bool turned_on = false;
	u8 primary, width, cf1, i;
	u16 sid = 0;
	int ret;

	if (link->have_peer)
		return 0;

	ret = wav500_sta_vap_up(vif);
	if (ret)
		return ret;

	primary = ieee80211_frequency_to_channel(ch->center_freq);
	wav500_sta_read_bss(bss, primary, &info);
	width = info.ht ? info.op.width : 0;
	cf1 = width ? info.op.cf1 : primary;
	wav500_sta_check_width(priv, ch, primary, &width, &cf1);

	if (wav500_any_ap_started(priv)) {
		u8 radio_cf1 = ieee80211_frequency_to_channel(priv->op_cf1);
		u8 w = wav500_common_width(primary, width, cf1,
					   priv->op_width, radio_cf1);

		if (w != width)
			cf1 = w ? wav500_cf40(primary, width, cf1) : primary;
		width = w;
	} else {
		ret = wav500_radio_up(priv, ch->center_freq, width,
				      ieee80211_channel_to_frequency(cf1,
								     ch->band),
				      &turned_on);
		if (ret) {
			if (turned_on)
				wav500_radio_off(priv);
			return ret;
		}
		wav500_cfg_full_antennas(priv);
		wav500_dma_enable_irqs(priv);
	}

	/* what an access point sends for its VAP after the channel */
	vif->no_11b = wav500_drop_11b(priv);
	wav500_umi_set_wmm_default(priv, vif->vap_id);
	wav500_umi_set_max_mpdu(priv);
	ret = wav500_umi_set_bss(priv, vif->vap_id);
	if (ret)
		return ret;

	/*
	 * A station of our own access points with this address, by accident or
	 * not, goes first: a second entry for an address is an assert in the
	 * firmware, which stops both radios. See wav500_cfg_add_station().
	 */
	for (i = 0; i < WAV500_MAX_VAPS; i++) {
		if (wav500_sta_find_sid(priv, i, bss->bssid, &sid))
			continue;
		if (wav500_vap_is_client(priv, i))
			return -EBUSY;
		netdev_warn(vif->ndev, "%pM was a station here: removed\n",
			    bss->bssid);
		wav500_del_one_sta(priv, i, bss->bssid, sid);
	}
	ret = wav500_umi_request_sid(priv, vif->vap_id, bss->bssid, &sid);
	if (ret)
		return ret;
	/* without a sta_by_sid entry nothing it sends would be accepted */
	if (sid >= WAV500_MAX_SID) {
		wav500_umi_remove_sid(priv, vif->vap_id, sid);
		return -ENOSPC;
	}
	ret = wav500_sta_register(priv, bss->bssid, sid, vif->vap_id, false);
	if (ret) {
		wav500_umi_remove_sid(priv, vif->vap_id, sid);
		return ret;
	}

	ether_addr_copy(link->bssid, bss->bssid);
	link->sid = sid;
	link->freq = ch->center_freq;
	link->width = width;
	link->cf1 = cf1;
	link->beacons = 0;
	link->rx_lost = 0;
	link->rx_nosid = 0;
	/* bssid and the rest before the readers without the wiphy mutex */
	smp_store_release(&link->have_peer, true);
	netdev_info(vif->ndev, "joining %pM on %u MHz, width %u, sid %u\n",
		    link->bssid, link->freq, width, sid);
	return 0;
}

/* before a request to the access point of @bss: what is left of before goes */
static void wav500_sta_new_request(struct wav500_link *link,
				   struct cfg80211_bss *bss)
{
	wav500_sta_assoc_abort(link, false);
	wav500_sta_answered(link);
	if (link->have_peer &&
	    (link->added || link->freq != bss->channel->center_freq ||
	     !ether_addr_equal(link->bssid, bss->bssid)))
		wav500_sta_leave(link, WLAN_REASON_UNSPECIFIED);
}

/* ---- requests from cfg80211 ---- */

int wav500_sta_auth(struct wiphy *wiphy, struct net_device *dev,
		    struct cfg80211_auth_request *req)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_link *link = vif->link;
	u16 alg, seq = 1, status = 0;
	const u8 *data = NULL;
	size_t data_len = 0, len;
	u8 *f;
	int ret;

	if (!link)
		return -ENETDOWN;
	switch (req->auth_type) {
	case NL80211_AUTHTYPE_OPEN_SYSTEM:
		alg = WLAN_AUTH_OPEN;
		break;
	case NL80211_AUTHTYPE_SAE:
		/* from wpa_supplicant: transaction, status, fields */
		if (req->auth_data_len < 4)
			return -EINVAL;
		alg = WLAN_AUTH_SAE;
		seq = get_unaligned_le16(req->auth_data);
		status = get_unaligned_le16(req->auth_data + 2);
		data = req->auth_data + 4;
		data_len = req->auth_data_len - 4;
		break;
	default:
		return -EOPNOTSUPP;
	}
	len = 30 + data_len + req->ie_len;
	if (len > WAV500_BSS_BUF_SIZE)
		return -EINVAL;

	ret = wav500_sta_usable(vif->priv, req->bss->channel);
	if (ret)
		return ret;
	wav500_sta_new_request(link, req->bss);
	ret = wav500_sta_prepare(link, req->bss);
	if (ret)
		return ret;

	f = kzalloc(len, GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	wav500_sta_hdr(f, IEEE80211_STYPE_AUTH, link->bssid, dev->dev_addr);
	put_unaligned_le16(alg, f + 24);
	put_unaligned_le16(seq, f + 26);
	put_unaligned_le16(status, f + 28);
	if (data_len)
		memcpy(f + 30, data, data_len);
	if (req->ie_len)
		memcpy(f + 30 + data_len, req->ie, req->ie_len);

	link->auth_alg = alg;
	/* SAE is answered with the same transaction number */
	link->auth_seq = alg == WLAN_AUTH_SAE ? seq : 2;
	WRITE_ONCE(link->state, WAV500_LINK_AUTH);
	wav500_sta_ask(link, f, len, alg == WLAN_AUTH_SAE ?
		       WAV500_STA_WAIT_SAE : WAV500_STA_WAIT);
	return 0;
}

static bool wav500_sta_band_rate(const struct ieee80211_supported_band *sband,
				 u8 rate)
{
	int i;

	for (i = 0; i < sband->n_bitrates; i++)
		if (sband->bitrates[i].bitrate / 5 == (rate & 0x7f))
			return true;
	return false;
}

/* our rates that the access point has too, with its basic bit; else all */
static u8 wav500_sta_own_rates(const struct ieee80211_supported_band *sband,
			       const struct wav500_bss_info *b, u8 *out)
{
	int i, k;
	u8 n = 0;

	for (i = 0; i < sband->n_bitrates && n < 16; i++) {
		u8 r = sband->bitrates[i].bitrate / 5;

		for (k = 0; k < b->n_rates; k++) {
			if ((b->rates[k] & 0x7f) == r) {
				out[n++] = b->rates[k];
				break;
			}
		}
	}
	if (!n)
		for (i = 0; i < sband->n_bitrates && n < 16; i++)
			out[n++] = sband->bitrates[i].bitrate / 5;
	return n;
}

static u8 *wav500_sta_put_ie(u8 *p, u8 id, const void *data, u8 len)
{
	*p++ = id;
	*p++ = len;
	memcpy(p, data, len);
	return p + len;
}

/*
 * Where an element of wpa_supplicant goes in the request: 0 before the HT
 * capabilities, 1 before the VHT ones, 2 after them, 3 at the end. The two
 * capability elements are ours.
 */
static int wav500_sta_ie_place(u8 id)
{
	switch (id) {
	case WLAN_EID_PWR_CAPABILITY:
	case WLAN_EID_SUPPORTED_CHANNELS:
	case WLAN_EID_RSN:
	case WLAN_EID_QOS_CAPA:
	case WLAN_EID_RRM_ENABLED_CAPABILITIES:
	case WLAN_EID_MOBILITY_DOMAIN:
	case WLAN_EID_FAST_BSS_TRANSITION:
		return 0;
	case WLAN_EID_BSS_COEX_2040:
	case WLAN_EID_EXT_CAPABILITY:
	case WLAN_EID_SUPPORTED_REGULATORY_CLASSES:
		return 1;
	case WLAN_EID_HT_CAPABILITY:
	case WLAN_EID_VHT_CAPABILITY:
		return -1;
	case WLAN_EID_VENDOR_SPECIFIC:
		return 3;
	}
	return 2;
}

static u8 *wav500_sta_put_user_ies(u8 *p, const u8 *ies, size_t len, int place)
{
	const u8 *d;
	size_t pos = 0;
	u8 id, n;

	while (wav500_ie_next(ies, len, &pos, &id, &n, &d) > 0)
		if (wav500_sta_ie_place(id) == place)
			p = wav500_sta_put_ie(p, id, d, n);
	return p;
}

/* 802.11n does not go with these */
static bool wav500_sta_old_cipher(const struct cfg80211_crypto_settings *c)
{
	int i;

	for (i = 0; i < c->n_ciphers_pairwise; i++)
		if (c->ciphers_pairwise[i] == WLAN_CIPHER_SUITE_TKIP ||
		    c->ciphers_pairwise[i] == WLAN_CIPHER_SUITE_WEP40 ||
		    c->ciphers_pairwise[i] == WLAN_CIPHER_SUITE_WEP104)
			return true;
	return false;
}

/* the (re)association request, allocated; @len gets its length */
static u8 *wav500_sta_assoc_frame(struct wav500_link *link,
				  struct cfg80211_assoc_request *req,
				  size_t *len)
{
	static const u8 wmm[] = { 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00 };
	struct wav500_priv *priv = link->vif->priv;
	struct cfg80211_bss *bss = req->bss;
	struct ieee80211_supported_band *sband =
		priv->wiphy->bands[bss->channel->band];
	const struct element *ssid;
	struct wav500_bss_info info;
	u8 rates[16], n_rates;
	u8 *f, *p;
	u16 capab;

	f = kzalloc(WAV500_STA_ASSOC_ROOM + req->ie_len, GFP_KERNEL);
	if (!f)
		return ERR_PTR(-ENOMEM);
	wav500_sta_read_bss(bss, ieee80211_frequency_to_channel(link->freq),
			    &info);

	wav500_sta_hdr(f, req->prev_bssid ? IEEE80211_STYPE_REASSOC_REQ :
		       IEEE80211_STYPE_ASSOC_REQ, link->bssid,
		       link->vif->ndev->dev_addr);
	p = f + 24;
	capab = WLAN_CAPABILITY_ESS |
		(info.capability & WLAN_CAPABILITY_PRIVACY);
	if (bss->channel->band == NL80211_BAND_2GHZ)
		capab |= info.capability & (WLAN_CAPABILITY_SHORT_PREAMBLE |
					    WLAN_CAPABILITY_SHORT_SLOT_TIME);
	put_unaligned_le16(capab, p);
	put_unaligned_le16(WAV500_STA_LISTEN_INTERVAL, p + 2);
	p += 4;
	if (req->prev_bssid) {
		memcpy(p, req->prev_bssid, ETH_ALEN);
		p += ETH_ALEN;
	}
	link->req_ies_off = p - f;

	rcu_read_lock();
	ssid = ieee80211_bss_get_elem(bss, WLAN_EID_SSID);
	if (!ssid || !ssid->datalen || ssid->datalen > IEEE80211_MAX_SSID_LEN) {
		rcu_read_unlock();
		kfree(f);
		return ERR_PTR(-EINVAL);
	}
	p = wav500_sta_put_ie(p, WLAN_EID_SSID, ssid->data, ssid->datalen);
	rcu_read_unlock();

	n_rates = wav500_sta_own_rates(sband, &info, rates);
	p = wav500_sta_put_ie(p, WLAN_EID_SUPP_RATES, rates,
			      min_t(u8, n_rates, 8));
	if (n_rates > 8)
		p = wav500_sta_put_ie(p, WLAN_EID_EXT_SUPP_RATES, rates + 8,
				      n_rates - 8);

	/*
	 * HT needs WMM. VHT only if we hear all of the access point's width,
	 * and the radio is no wider, or the firmware could send to it so.
	 */
	link->ht = info.ht && info.wmm && sband->ht_cap.ht_supported &&
		   !(req->flags & ASSOC_REQ_DISABLE_HT) &&
		   !wav500_sta_old_cipher(&req->crypto);
	link->vht = link->ht && info.vht && sband->vht_cap.vht_supported &&
		    bss->channel->band == NL80211_BAND_5GHZ &&
		    !(req->flags & ASSOC_REQ_DISABLE_VHT) &&
		    link->width == info.op.width &&
		    priv->op_width <= link->width;

	p = wav500_sta_put_user_ies(p, req->ie, req->ie_len, 0);
	if (link->ht) {
		struct ieee80211_ht_cap ht = { };
		u16 cap = sband->ht_cap.cap;

		if (!link->width)
			cap &= ~(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
				 IEEE80211_HT_CAP_SGI_40);
		ht.cap_info = cpu_to_le16(cap);
		ht.ampdu_params_info = sband->ht_cap.ampdu_factor |
				       sband->ht_cap.ampdu_density << 2;
		memcpy(&ht.mcs, &sband->ht_cap.mcs, sizeof(ht.mcs));
		p = wav500_sta_put_ie(p, WLAN_EID_HT_CAPABILITY, &ht,
				      sizeof(ht));
	}
	p = wav500_sta_put_user_ies(p, req->ie, req->ie_len, 1);
	if (link->vht) {
		struct ieee80211_vht_cap vht = { };
		u32 cap = sband->vht_cap.cap;

		/* no beamforming with the access point joined */
		cap &= ~(IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE |
			 IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE |
			 IEEE80211_VHT_CAP_BEAMFORMEE_STS_MASK |
			 IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_MASK);
		if (link->width < 2)
			cap &= ~IEEE80211_VHT_CAP_SHORT_GI_80;
		vht.vht_cap_info = cpu_to_le32(cap);
		vht.supp_mcs = sband->vht_cap.vht_mcs;
		p = wav500_sta_put_ie(p, WLAN_EID_VHT_CAPABILITY, &vht,
				      sizeof(vht));
	}
	p = wav500_sta_put_user_ies(p, req->ie, req->ie_len, 2);
	p = wav500_sta_put_user_ies(p, req->ie, req->ie_len, 3);
	if (info.wmm)
		p = wav500_sta_put_ie(p, WLAN_EID_VENDOR_SPECIFIC, wmm,
				      sizeof(wmm));
	*len = p - f;
	return f;
}

int wav500_sta_assoc(struct wiphy *wiphy, struct net_device *dev,
		     struct cfg80211_assoc_request *req)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_link *link = vif->link;
	size_t len = 0;
	u8 *f;
	int ret;

	if (!link)
		return -ENETDOWN;
	if (req->ie_len > WAV500_BSS_BUF_SIZE - WAV500_STA_ASSOC_ROOM)
		return -EINVAL;

	ret = wav500_sta_usable(vif->priv, req->bss->channel);
	if (ret)
		return ret;
	wav500_sta_new_request(link, req->bss);
	ret = wav500_sta_prepare(link, req->bss);
	if (ret)
		return ret;
	f = wav500_sta_assoc_frame(link, req, &len);
	if (IS_ERR(f)) {
		wav500_sta_drop_peer(link);
		return PTR_ERR(f);
	}

	link->mfp = req->use_mfp;
	link->ptk = false;
	/* cfg80211 holds it once we return 0; the answer comes after that */
	link->assoc_bss = req->bss;
	WRITE_ONCE(link->state, WAV500_LINK_ASSOC);
	wav500_sta_ask(link, f, len, WAV500_STA_WAIT);
	return 0;
}

int wav500_sta_deauth(struct wiphy *wiphy, struct net_device *dev,
		      struct cfg80211_deauth_request *req)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_link *link = vif->link;
	bool peer = link && link->have_peer &&
		    ether_addr_equal(link->bssid, req->bssid);
	u8 f[WAV500_STA_GOODBYE_LEN];

	if (!peer && !(vif->wdev.connected &&
		       ether_addr_equal(vif->wdev.u.client.connected_addr,
					req->bssid)))
		return -ENOTCONN;
	wav500_sta_goodbye(f, IEEE80211_STYPE_DEAUTH, req->bssid,
			   dev->dev_addr, req->reason_code);
	if (peer)
		wav500_sta_end(link, f, !req->local_state_change);
	cfg80211_tx_mlme_mgmt(dev, f, sizeof(f), false);
	return 0;
}

int wav500_sta_disassoc(struct wiphy *wiphy, struct net_device *dev,
			struct cfg80211_disassoc_request *req)
{
	struct wav500_vif *vif = netdev_priv(dev);
	struct wav500_link *link = vif->link;
	u8 f[WAV500_STA_GOODBYE_LEN];

	wav500_sta_goodbye(f, IEEE80211_STYPE_DISASSOC, req->ap_addr,
			   dev->dev_addr, req->reason_code);
	if (link && link->have_peer &&
	    ether_addr_equal(link->bssid, req->ap_addr))
		wav500_sta_end(link, f, !req->local_state_change);
	/* cfg80211 expects to hear of it in any case */
	cfg80211_tx_mlme_mgmt(dev, f, sizeof(f), false);
	return 0;
}

static void wav500_sta_timeout(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wiphy_delayed_work *dwork =
		container_of(work, struct wiphy_delayed_work, work);
	struct wav500_link *link =
		container_of(dwork, struct wav500_link, timeout);
	struct net_device *dev = link->vif->ndev;
	u8 bssid[ETH_ALEN] __aligned(2);

	if (!link->waiting)
		return;
	if (link->tries < WAV500_STA_TRIES && link->vif->priv->fw_ready) {
		link->tries++;
		wav500_sta_xmit(link, link->frame, link->frame_len);
		wiphy_delayed_work_queue(wiphy, &link->timeout, link->wait);
		return;
	}

	netdev_info(dev, "no answer from %pM\n", link->bssid);
	ether_addr_copy(bssid, link->bssid);
	if (link->state == WAV500_LINK_AUTH) {
		wav500_sta_drop_peer(link);
		cfg80211_auth_timeout(dev, bssid);
	} else {
		wav500_sta_assoc_abort(link, true);
		wav500_sta_drop_peer(link);
	}
}

/* ---- is it still there, and on which channel? ---- */

/* NAPI: a sign of life of the access point joined */
static void wav500_sta_heard(struct wav500_link *link, bool answer)
{
	unsigned int deaf = READ_ONCE(sta_test_silence);

	if (!deaf || (deaf == 1 && answer))
		WRITE_ONCE(link->last_heard, jiffies);
}

/*
 * Asks the access point whether it is still there: a probe request with the
 * SSID and the rates of the association request, sent like every other
 * management frame of the client. The answer is heard like a beacon.
 * (POLL_CLIENT says whether the firmware has heard something since the question
 * before, and is not known to work for the access point a client has joined.)
 */
static void wav500_sta_probe(struct wav500_link *link)
{
	u8 f[WAV500_STA_PROBE_MAX], *p = f + 24;
	const u8 *ies, *d;
	size_t pos = 0, len;
	u8 id, n;

	if (!link->frame)
		return;
	wav500_sta_hdr(f, IEEE80211_STYPE_PROBE_REQ, link->bssid,
		       link->vif->ndev->dev_addr);
	ies = link->frame + link->req_ies_off;
	len = link->frame_len - link->req_ies_off;
	while (wav500_ie_next(ies, len, &pos, &id, &n, &d) > 0) {
		if ((id != WLAN_EID_SSID && id != WLAN_EID_SUPP_RATES &&
		     id != WLAN_EID_EXT_SUPP_RATES) ||
		    p + 2 + n > f + sizeof(f))
			break;
		p = wav500_sta_put_ie(p, id, d, n);
	}
	link->asks++;
	wav500_sta_xmit(link, f, p - f);
}

/* the radio has left for the announced channel, or is about to */
static bool wav500_sta_csa_moving(const struct wav500_link *link)
{
	return link->csa_pending &&
	       (link->vif->priv->op_freq != link->freq ||
		time_after(jiffies + HZ, link->csa_at));
}

/* every WAV500_WATCH_TICK_MS while connected */
static void wav500_sta_watch(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wiphy_delayed_work *dwork =
		container_of(work, struct wiphy_delayed_work, work);
	struct wav500_link *link =
		container_of(dwork, struct wav500_link, watch);
	struct wav500_vif *vif = link->vif;
	struct wav500_priv *priv = vif->priv;
	unsigned long heard, data, now = jiffies;
	u32 quiet = 0;

	if (link->state != WAV500_LINK_UP)
		return;
	heard = READ_ONCE(link->last_heard);
	/* what it sends to us counts as much as its beacons */
	if (!READ_ONCE(sta_test_silence) &&
	    !wav500_sta_last_rx(priv, vif->vap_id, link->bssid, &data) &&
	    time_after(data, heard))
		heard = data;
	if (priv->scanning || priv->csa_active || priv->cac_active ||
	    wav500_sta_csa_moving(link))
		/* the radio is elsewhere: silence says nothing */
		WRITE_ONCE(link->last_heard, now);
	else if (time_after(now, heard))
		quiet = jiffies_to_msecs(now - heard);

	switch (wav500_watch_step(quiet, &link->asked)) {
	case WAV500_WATCH_ASK:
		wav500_sta_probe(link);
		break;
	case WAV500_WATCH_LOST:
		netdev_info(vif->ndev, "%pM is gone: not heard for %u ms\n",
			    link->bssid, quiet);
		link->losses++;
		wav500_sta_leave(link, WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY);
		return;
	case WAV500_WATCH_WAIT:
		break;
	}
	wiphy_delayed_work_queue(wiphy, &link->watch,
				 msecs_to_jiffies(WAV500_WATCH_TICK_MS));
}

/*
 * NAPI, dp_lock held: a beacon or probe answer of the access point. An
 * announced switch is put aside for the wiphy work.
 */
static void wav500_sta_rx_csa(struct wav500_link *link, const u8 *f,
			      size_t len)
{
	const size_t ies = offsetof(struct ieee80211_mgmt, u.beacon.variable);
	struct wav500_csa_info info;
	unsigned int test;

	if (len < ies || READ_ONCE(link->state) != WAV500_LINK_UP)
		return;
	if (wav500_csa_parse(f + ies, len - ies, &info) != 1) {
		test = READ_ONCE(sta_test_csa);
		if (!test)
			return;
		WRITE_ONCE(sta_test_csa, 0);
		memset(&info, 0, sizeof(info));
		info.chan = test;
		info.count = 10;
		info.width = link->width;
		info.cf1 = wav500_block_center(info.chan, info.width);
	}
	link->csa_rx = info;
	link->csa_rx_bi = get_unaligned_le16(f + 32);
	wiphy_work_queue(link->vif->priv->wiphy, &link->csa_rx_work);
}

/* what cfg80211 is told of the channel the client goes to */
static void wav500_sta_chandef(struct cfg80211_chan_def *def,
			       struct ieee80211_channel *ch,
			       const struct wav500_link *link, u8 cf1)
{
	cfg80211_chandef_create(def, ch, link->ht || link->width ?
				NL80211_CHAN_HT20 : NL80211_CHAN_NO_HT);
	if (link->width) {
		def->width = link->width == 2 ? NL80211_CHAN_WIDTH_80 :
						NL80211_CHAN_WIDTH_40;
		def->center_freq1 = ieee80211_channel_to_frequency(cf1,
								   ch->band);
	}
}

static void wav500_sta_csa_rx(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wav500_link *link =
		container_of(work, struct wav500_link, csa_rx_work);
	struct wav500_vif *vif = link->vif;
	struct wav500_priv *priv = vif->priv;
	struct cfg80211_chan_def def;
	struct wav500_csa_info info;
	struct ieee80211_channel *ch;
	unsigned long delay;
	u8 width, cf1, new_cf1;
	u32 freq;
	u16 bi;

	spin_lock_bh(&priv->dp_lock);
	info = link->csa_rx;
	bi = link->csa_rx_bi;
	spin_unlock_bh(&priv->dp_lock);
	if (link->state != WAV500_LINK_UP || !vif->wdev.connected)
		return;

	freq = ieee80211_channel_to_frequency(info.chan, priv->is_5ghz ?
					      NL80211_BAND_5GHZ :
					      NL80211_BAND_2GHZ);
	ch = ieee80211_get_channel(wiphy, freq);
	/* 52-144 among them: no radar detection here */
	if (!ch || !wav500_sta_channel_ok(ch)) {
		netdev_info(vif->ndev,
			    "%pM goes to channel %u, where we cannot follow\n",
			    link->bssid, info.chan);
		goto leave;
	}
	width = info.width;
	cf1 = width ? info.cf1 : info.chan;
	wav500_sta_check_width(priv, ch, info.chan, &width, &cf1);
	if (!wav500_csa_follow(info.chan, link->width, link->vht, width, cf1,
			       &new_cf1)) {
		netdev_info(vif->ndev, "%pM changes its width: joining anew\n",
			    link->bssid);
		goto leave;
	}
	/* nothing changes for us, or no longer */
	if (freq == link->freq && new_cf1 == link->cf1) {
		wiphy_delayed_work_cancel(wiphy, &link->csa_due);
		link->csa_pending = false;
		return;
	}

	delay = msecs_to_jiffies(wav500_csa_delay_ms(info.count, bi));
	link->csa_at = jiffies + delay;
	if (!link->csa_pending || link->csa_freq != freq ||
	    link->csa_cf1 != new_cf1) {
		link->csa_pending = true;
		link->csa_freq = freq;
		link->csa_cf1 = new_cf1;
		netdev_info(vif->ndev, "%pM goes to %u MHz in %u ms\n",
			    link->bssid, freq, jiffies_to_msecs(delay));
		/*
		 * wpa_supplicant passes this on to hostapd, which takes our
		 * own access points of the radio along.
		 */
		wav500_sta_chandef(&def, ch, link, new_cf1);
		cfg80211_ch_switch_started_notify(vif->ndev, &def, 0,
						  info.count, info.mode == 1);
	}
	wiphy_delayed_work_queue(wiphy, &link->csa_due, delay);
	return;
leave:
	wav500_sta_leave(link, WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY);
}

/* the announced time: move, or see that our access points have moved */
static void wav500_sta_csa_due(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wiphy_delayed_work *dwork =
		container_of(work, struct wiphy_delayed_work, work);
	struct wav500_link *link =
		container_of(dwork, struct wav500_link, csa_due);
	struct wav500_vif *vif = link->vif;
	struct wav500_priv *priv = vif->priv;
	struct cfg80211_chan_def def;
	struct ieee80211_channel *ch;
	bool there;

	if (!link->csa_pending || link->state != WAV500_LINK_UP)
		return;
	ch = ieee80211_get_channel(wiphy, link->csa_freq);
	if (!ch)
		goto leave;

	there = priv->radio_on && !priv->csa_active &&
		wav500_sta_fits(ieee80211_frequency_to_channel(link->csa_freq),
				link->width, link->csa_cf1, link->vht,
				ieee80211_frequency_to_channel(priv->op_freq),
				priv->op_width,
				ieee80211_frequency_to_channel(priv->op_cf1 ?:
							       priv->op_freq));
	/* no access point of ours on the radio: it is for us to move it */
	if (!there && priv->radio_on && !wav500_any_ap_started(priv) &&
	    !priv->scanning && !priv->csa_active && !priv->cac_active) {
		u32 cf1 = ieee80211_channel_to_frequency(link->csa_cf1,
							 ch->band);

		if (wav500_cfg_move_radio(priv, ch, link->width, cf1))
			goto leave;
		there = true;
	}
	if (!there) {
		if (time_after(jiffies, link->csa_at + WAV500_STA_CSA_LATE)) {
			netdev_info(vif->ndev,
				    "the radio did not follow %pM to %u MHz\n",
				    link->bssid, link->csa_freq);
			goto leave;
		}
		wiphy_delayed_work_queue(wiphy, &link->csa_due,
					 msecs_to_jiffies(100));
		return;
	}

	link->csa_pending = false;
	WRITE_ONCE(link->freq, link->csa_freq);
	link->cf1 = link->csa_cf1;
	link->asked = 0;
	WRITE_ONCE(link->last_heard, jiffies);
	if (vif->wdev.connected) {
		wav500_sta_chandef(&def, ch, link, link->cf1);
		cfg80211_ch_switch_notify(vif->ndev, &def, 0);
	}
	return;
leave:
	wav500_sta_leave(link, WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY);
}

/* ---- frames from the access point ---- */

/*
 * 802.11w: may this frame of the access point be acted upon? Takes the CCMP
 * header out of a protected one. Before the keys are there, all are.
 */
static bool wav500_sta_believe(struct wav500_link *link, u8 *f, size_t *len)
{
	const u8 protected = IEEE80211_FCTL_PROTECTED >> 8;
	bool keyed = link->mfp && link->ptk;
	size_t n;

	if (is_multicast_ether_addr(f + 4))
		return !keyed || wav500_bip_ok(link->vif, f, *len);
	if (!(f[1] & protected))
		return !keyed;
	if (!keyed)
		return false;
	n = wav500_strip_ccmp(f, *len);
	if (!n)
		return false;
	f[1] &= ~protected;
	*len = n;
	return true;
}

static void wav500_sta_rx_auth(struct wav500_link *link, const u8 *f,
			       size_t len)
{
	u16 alg, seq, status;

	if (!link->waiting || link->state != WAV500_LINK_AUTH || len < 30)
		return;
	alg = get_unaligned_le16(f + 24);
	seq = get_unaligned_le16(f + 26);
	status = get_unaligned_le16(f + 28);
	if (alg != link->auth_alg || seq != link->auth_seq)
		return;

	wav500_sta_answered(link);
	cfg80211_rx_mlme_mgmt(link->vif->ndev, f, len);
	/* SAE may ask for a second try, with a token or in another way */
	if (status != WLAN_STATUS_SUCCESS &&
	    !(alg == WLAN_AUTH_SAE &&
	      (status == WLAN_STATUS_ANTI_CLOG_REQUIRED ||
	       (seq == 1 && (status == WLAN_STATUS_SAE_HASH_TO_ELEMENT ||
			     status == WLAN_STATUS_SAE_PK)))))
		wav500_sta_drop_peer(link);
}

/* the peer's abilities, cut to ours and to the width in use */
static void wav500_sta_limit_ht(struct ieee80211_ht_cap *ht,
				const struct ieee80211_sta_ht_cap *own,
				u8 width)
{
	const u16 both = IEEE80211_HT_CAP_LDPC_CODING |
			 IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
			 IEEE80211_HT_CAP_GRN_FLD | IEEE80211_HT_CAP_SGI_20 |
			 IEEE80211_HT_CAP_SGI_40 | IEEE80211_HT_CAP_DSSSCCK40;
	u16 cap = le16_to_cpu(ht->cap_info) & (own->cap | ~both);
	int i;

	if (!(own->cap & IEEE80211_HT_CAP_TX_STBC))
		cap &= ~IEEE80211_HT_CAP_RX_STBC;
	if (!(own->cap & IEEE80211_HT_CAP_RX_STBC))
		cap &= ~IEEE80211_HT_CAP_TX_STBC;
	if (!width)
		cap &= ~(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
			 IEEE80211_HT_CAP_SGI_40 |
			 IEEE80211_HT_CAP_DSSSCCK40);
	ht->cap_info = cpu_to_le16(cap);
	for (i = 0; i < IEEE80211_HT_MCS_MASK_LEN; i++)
		ht->mcs.rx_mask[i] &= own->mcs.rx_mask[i];
}

/* 2 bits per stream, 3: not at all */
static __le16 wav500_sta_mcs_map(__le16 a, __le16 b)
{
	u16 x = le16_to_cpu(a), y = le16_to_cpu(b), out = 0;
	int i;

	for (i = 0; i < 16; i += 2) {
		u16 m = (x >> i) & 3, n = (y >> i) & 3;

		out |= (m == 3 || n == 3 ? 3 : min(m, n)) << i;
	}
	return cpu_to_le16(out);
}

static void wav500_sta_limit_vht(struct ieee80211_vht_cap *vht,
				 const struct ieee80211_sta_vht_cap *own,
				 u8 width)
{
	u32 cap = le32_to_cpu(vht->vht_cap_info);

	cap &= ~(IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE |
		 IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE |
		 IEEE80211_VHT_CAP_MU_BEAMFORMER_CAPABLE |
		 IEEE80211_VHT_CAP_MU_BEAMFORMEE_CAPABLE |
		 IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK |
		 IEEE80211_VHT_CAP_SHORT_GI_160);
	if (!(own->cap & IEEE80211_VHT_CAP_RXLDPC))
		cap &= ~IEEE80211_VHT_CAP_RXLDPC;
	if (!(own->cap & IEEE80211_VHT_CAP_TXSTBC))
		cap &= ~IEEE80211_VHT_CAP_RXSTBC_MASK;
	if (!(own->cap & IEEE80211_VHT_CAP_RXSTBC_MASK))
		cap &= ~IEEE80211_VHT_CAP_TXSTBC;
	if (width < 2)
		cap &= ~IEEE80211_VHT_CAP_SHORT_GI_80;
	vht->vht_cap_info = cpu_to_le32(cap);
	vht->supp_mcs.rx_mcs_map = wav500_sta_mcs_map(vht->supp_mcs.rx_mcs_map,
						      own->vht_mcs.tx_mcs_map);
	vht->supp_mcs.tx_mcs_map = wav500_sta_mcs_map(vht->supp_mcs.tx_mcs_map,
						      own->vht_mcs.rx_mcs_map);
}

/* STA_ADD for the access point, once it has accepted us */
static int wav500_sta_add_peer(struct wav500_link *link,
			       const struct wav500_assoc_info *info)
{
	struct wav500_vif *vif = link->vif;
	struct wav500_priv *priv = vif->priv;
	struct ieee80211_supported_band *sband =
		priv->wiphy->bands[priv->is_5ghz ? NL80211_BAND_5GHZ :
						   NL80211_BAND_2GHZ];
	struct station_parameters params = { };
	struct ieee80211_vht_cap vht;
	struct ieee80211_ht_cap ht;
	u8 rates[16], tmp[32], n = 0;
	int i, ret;

	/* the selectors among the rates ("SAE only by H2E") are not rates */
	for (i = 0; i < info->n_rates; i++)
		if (wav500_sta_band_rate(sband, info->rates[i]))
			rates[n++] = info->rates[i];
	params.link_sta_params.supported_rates = rates;
	params.link_sta_params.supported_rates_len = n;
	if (link->ht && info->ht) {
		memcpy(&ht, info->ht, sizeof(ht));
		wav500_sta_limit_ht(&ht, &sband->ht_cap, link->width);
		params.link_sta_params.ht_capa = &ht;
		if (link->vht && info->vht) {
			memcpy(&vht, info->vht, sizeof(vht));
			wav500_sta_limit_vht(&vht, &sband->vht_cap,
					     link->width);
			params.link_sta_params.vht_capa = &vht;
		}
	}
	if (link->mfp)
		params.sta_flags_set |= BIT(NL80211_STA_FLAG_MFP);
	/* QoS frames only to who knows them, wav500_umi_add_sta() */
	if (info->wmm || info->ht || info->vht)
		params.sta_flags_set |= BIT(NL80211_STA_FLAG_WME);
	/* a card given no rate at all has crashed before, see rates_11b */
	if (!wav500_sta_rates(priv, vif->vap_id, &params, tmp))
		return -EOPNOTSUPP;

	if (link->mfp) {
		ret = wav500_ba_hold(priv, vif->vap_id);
		if (ret)
			return ret;
	}
	ret = wav500_umi_add_sta(priv, vif->vap_id, link->sid, link->bssid,
				 &params);
	if (ret)
		return ret;	/* wav500_sta_drop_peer() follows */
	WRITE_ONCE(link->added, true);
	return 0;
}

static void wav500_sta_rx_assoc(struct wav500_link *link, const u8 *f,
				size_t len)
{
	struct wav500_vif *vif = link->vif;
	struct cfg80211_rx_assoc_resp_data resp = { };
	struct wav500_assoc_info info;

	if (!link->waiting || link->state != WAV500_LINK_ASSOC ||
	    !link->assoc_bss || wav500_assoc_resp_parse(f, len, &info))
		return;		/* the timer asks again */
	wav500_sta_answered(link);

	if (!info.status && wav500_sta_add_peer(link, &info)) {
		wav500_sta_assoc_abort(link, true);
		wav500_sta_drop_peer(link);
		return;
	}
	netdev_info(vif->ndev, "association with %pM: status %u, aid %u\n",
		    link->bssid, info.status, info.aid);

	resp.buf = f;
	resp.len = len;
	resp.req_ies = link->frame + link->req_ies_off;
	resp.req_ies_len = link->frame_len - link->req_ies_off;
	resp.uapsd_queues = -1;
	resp.links[0].bss = link->assoc_bss;
	link->assoc_bss = NULL;
	if (!info.status) {
		WRITE_ONCE(link->state, WAV500_LINK_UP);
		netif_carrier_on(vif->ndev);
		netif_wake_queue(vif->ndev);
		link->asked = 0;
		WRITE_ONCE(link->last_heard, jiffies);
		wiphy_delayed_work_queue(vif->priv->wiphy, &link->watch,
					 msecs_to_jiffies(WAV500_WATCH_TICK_MS));
	}
	cfg80211_rx_assoc_resp(vif->ndev, &resp);
	if (info.status)
		wav500_sta_drop_peer(link);
}

/* a deauthentication or disassociation from the access point */
static void wav500_sta_rx_gone(struct wav500_link *link, u8 *f, size_t len)
{
	struct wav500_vif *vif = link->vif;
	bool deauth = f[0] == IEEE80211_STYPE_DEAUTH;

	if (len < WAV500_STA_GOODBYE_LEN)
		return;
	if (!wav500_sta_believe(link, f, &len)) {
		cfg80211_rx_unprot_mlme_mgmt(vif->ndev, f, len);
		return;
	}
	/* shorter now if it was protected */
	if (len < WAV500_STA_GOODBYE_LEN)
		return;
	/* cfg80211 takes a disassociation only while it is connected */
	if (!deauth && !(vif->wdev.connected &&
			 ether_addr_equal(vif->wdev.u.client.connected_addr,
					  link->bssid)))
		return;
	netdev_info(vif->ndev, "%pM: %s, reason %u\n", link->bssid,
		    deauth ? "deauthentication" : "disassociation",
		    get_unaligned_le16(f + 24));
	wav500_sta_assoc_abort(link, false);
	wav500_sta_drop_peer(link);
	cfg80211_rx_mlme_mgmt(vif->ndev, f, len);
}

/* for wpa_supplicant, which answers SA queries for one */
static void wav500_sta_rx_action(struct wav500_link *link, u8 *f, size_t len,
				 int rssi_dbm)
{
	if (len < 25 || is_multicast_ether_addr(f + 4))
		return;
	if (_ieee80211_is_robust_mgmt_frame((struct ieee80211_hdr *)f) &&
	    (!wav500_sta_believe(link, f, &len) || len < 25))
		return;
	cfg80211_rx_mgmt(&link->vif->wdev, link->freq, rssi_dbm, f, len, 0);
}

static void wav500_sta_rx_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wav500_link *link =
		container_of(work, struct wav500_link, rx_work);
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&link->rxq))) {
		u8 *f = skb->data;
		__le16 fc = cpu_to_le16(get_unaligned_le16(f));

		if (!link->have_peer ||
		    !ether_addr_equal_unaligned(f + 10, link->bssid))
			;	/* of a peer that is gone */
		else if (ieee80211_is_action(fc))
			wav500_sta_rx_action(link, f, skb->len,
					     *(int *)skb->cb);
		else if (ieee80211_is_deauth(fc) || ieee80211_is_disassoc(fc))
			wav500_sta_rx_gone(link, f, skb->len);
		else if (ieee80211_has_protected(fc))
			;	/* answers to requests are never protected */
		else if (ieee80211_is_auth(fc))
			wav500_sta_rx_auth(link, f, skb->len);
		else
			wav500_sta_rx_assoc(link, f, skb->len);
		kfree_skb(skb);
	}
}

/* a beacon or probe answer of the peer while no scan passes them on */
static void wav500_sta_inform(struct wav500_link *link, const u8 *f,
			      size_t len, int rssi_dbm)
{
	struct wiphy *wiphy = link->vif->priv->wiphy;
	struct ieee80211_channel *ch = ieee80211_get_channel(wiphy, link->freq);
	struct ieee80211_mgmt *mgmt;

	if (!ch || len < offsetof(struct ieee80211_mgmt, u.beacon.variable))
		return;
	/* the frame may sit at an odd address */
	mgmt = kmemdup(f, len, GFP_ATOMIC);
	if (!mgmt)
		return;
	cfg80211_put_bss(wiphy,
			 cfg80211_inform_bss_frame(wiphy, ch, mgmt, len,
						   rssi_dbm * 100, GFP_ATOMIC));
	kfree(mgmt);
}

/*
 * NAPI, dp_lock held: a management frame from the BSS ring. True if it was for
 * the client and goes no further; what needs cfg80211 is put aside for the
 * wiphy work. False: the access points' as before, or a scan's.
 */
bool wav500_sta_rx_mgmt(struct wav500_priv *priv, const u8 *f, size_t len,
			int rssi_dbm)
{
	struct wav500_vif *vif = wav500_sta_vif(priv);
	struct wav500_link *link = vif ? vif->link : NULL;
	bool to_us, from_peer, gone;
	struct sk_buff *skb;
	__le16 fc;

	if (!link || len < 24 || len > WAV500_BSS_BUF_SIZE)
		return false;
	fc = cpu_to_le16(get_unaligned_le16(f));
	if (!ieee80211_is_mgmt(fc))
		return false;
	to_us = ether_addr_equal_unaligned(f + 4, vif->ndev->dev_addr);
	/* pairs with wav500_sta_prepare() */
	from_peer = smp_load_acquire(&link->have_peer) &&
		    ether_addr_equal_unaligned(f + 10, link->bssid);
	if (from_peer)
		wav500_sta_heard(link, ieee80211_is_probe_resp(fc));

	if (ieee80211_is_beacon(fc) || ieee80211_is_probe_resp(fc)) {
		if (from_peer) {
			if (ieee80211_is_beacon(fc)) {
				link->beacons++;
				link->last_beacon = jiffies;
			}
			if (!priv->scanning)
				wav500_sta_inform(link, f, len, rssi_dbm);
			wav500_sta_rx_csa(link, f, len);
		}
		return to_us && !priv->scanning;
	}

	gone = ieee80211_is_deauth(fc) || ieee80211_is_disassoc(fc);
	/* to us, or the access point's goodbye to all */
	if (!to_us && !(from_peer && gone && (f[4] & 1)))
		return false;
	if (from_peer &&
	    (gone || ieee80211_is_auth(fc) || ieee80211_is_assoc_resp(fc) ||
	     ieee80211_is_reassoc_resp(fc) || ieee80211_is_action(fc))) {
		skb = NULL;
		if (skb_queue_len(&link->rxq) < WAV500_STA_RXQ_MAX)
			skb = alloc_skb(len, GFP_ATOMIC);
		if (!skb) {
			link->rx_lost++;
			return true;
		}
		skb_put_data(skb, f, len);
		*(int *)skb->cb = rssi_dbm;
		skb_queue_tail(&link->rxq, skb);
		wiphy_work_queue(priv->wiphy, &link->rx_work);
	}
	return true;
}

/* ---- the radio changes under it ---- */

static void wav500_sta_reset_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct wav500_link *link =
		container_of(work, struct wav500_link, reset_work);

	wav500_sta_leave(link, WLAN_REASON_UNSPECIFIED);
}

/* any context: the firmware has died, cfg80211 is told in process context */
void wav500_sta_fw_dead(struct wav500_priv *priv)
{
	struct wav500_link *link;
	struct wav500_vif *vif;

	rcu_read_lock();
	vif = wav500_sta_vif(priv);
	link = vif ? READ_ONCE(vif->link) : NULL;
	if (link)
		wiphy_work_queue(priv->wiphy, &link->reset_work);
	rcu_read_unlock();
}

/*
 * An access point is about to set the radio to this. The client stays if what
 * it agreed on with its own access point still fits: the same primary channel,
 * no narrower where it matters, and no wider with VHT; or if that is where its
 * access point has announced to go. Otherwise it leaves: the access points go
 * first.
 */
void wav500_sta_ap_starting(struct wav500_priv *priv, u32 freq, u8 width,
			    u32 center_freq)
{
	struct wav500_vif *vif = wav500_sta_vif(priv);
	struct wav500_link *link;
	u8 chan, cf1;

	if (!vif || !vif->link->have_peer)
		return;
	link = vif->link;
	chan = ieee80211_frequency_to_channel(freq);
	cf1 = ieee80211_frequency_to_channel(center_freq);
	if (wav500_sta_fits(ieee80211_frequency_to_channel(link->freq),
			    link->width, link->cf1, link->vht,
			    chan, width, cf1))
		return;
	if (link->csa_pending &&
	    wav500_sta_fits(ieee80211_frequency_to_channel(link->csa_freq),
			    link->width, link->csa_cf1, link->vht,
			    chan, width, cf1))
		return;
	netdev_info(vif->ndev,
		    "an access point goes to %u MHz, width %u: leaving %pM\n",
		    freq, width, link->bssid);
	wav500_sta_leave(link, WLAN_REASON_UNSPECIFIED);
}

/* ---- the interface ---- */

/* wiphy mutex held; the firmware is up */
int wav500_sta_open(struct wav500_vif *vif)
{
	struct wav500_priv *priv = vif->priv;
	struct wav500_link *link;
	int ret;

	lockdep_assert_wiphy(priv->wiphy);
	if (!priv->fw_ready)
		return -ENODEV;
	if (wav500_sta_vif(priv))
		return -EBUSY;
	link = kzalloc(sizeof(*link), GFP_KERNEL);
	if (!link)
		return -ENOMEM;
	link->vif = vif;
	link->tx_slot = -1;
	skb_queue_head_init(&link->rxq);
	wiphy_delayed_work_init(&link->timeout, wav500_sta_timeout);
	wiphy_work_init(&link->rx_work, wav500_sta_rx_work);
	wiphy_work_init(&link->reset_work, wav500_sta_reset_work);
	wiphy_delayed_work_init(&link->watch, wav500_sta_watch);
	wiphy_work_init(&link->csa_rx_work, wav500_sta_csa_rx);
	wiphy_delayed_work_init(&link->csa_due, wav500_sta_csa_due);

	/* not into a sweep or a channel change: then with the first request */
	if (!priv->scanning && !priv->csa_active) {
		ret = wav500_sta_vap_up(vif);
		if (ret) {
			kfree(link);
			return ret;
		}
	}
	netif_carrier_off(vif->ndev);
	spin_lock_bh(&priv->dp_lock);
	WRITE_ONCE(vif->link, link);
	spin_unlock_bh(&priv->dp_lock);
	return 0;
}

/* wiphy mutex held; nothing for an access point */
void wav500_sta_stop(struct wav500_vif *vif)
{
	struct wav500_priv *priv = vif->priv;
	struct wav500_link *link = vif->link;

	lockdep_assert_wiphy(priv->wiphy);
	if (!link)
		return;
	wav500_sta_leave(link, WLAN_REASON_DEAUTH_LEAVING);

	spin_lock_bh(&priv->dp_lock);
	WRITE_ONCE(vif->link, NULL);
	spin_unlock_bh(&priv->dp_lock);
	synchronize_net();

	wiphy_delayed_work_cancel(priv->wiphy, &link->timeout);
	wiphy_work_cancel(priv->wiphy, &link->rx_work);
	wiphy_work_cancel(priv->wiphy, &link->reset_work);
	/* NAPI may have queued it again after the peer was gone */
	wiphy_work_cancel(priv->wiphy, &link->csa_rx_work);
	wiphy_delayed_work_cancel(priv->wiphy, &link->watch);
	wiphy_delayed_work_cancel(priv->wiphy, &link->csa_due);
	skb_queue_purge(&link->rxq);
	kfree(link->frame);
	kfree(link);

	wav500_umi_teardown_vap(priv, vif->vap_id);
	wav500_sta_radio_idle(priv);
}

/* ---- status ---- */

static ssize_t uplink_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	static const char * const states[] = { "idle", "auth", "assoc", "up" };
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_link *link;
	struct wav500_vif *vif;
	int n;

	wiphy_lock(priv->wiphy);
	vif = wav500_sta_vif(priv);
	if (!vif) {
		n = sysfs_emit(buf, "state=none\n");
		goto out;
	}
	link = vif->link;
	n = sysfs_emit(buf, "state=%s ifname=%s\n", states[link->state],
		       netdev_name(vif->ndev));
	if (link->have_peer)
		n += sysfs_emit_at(buf, n,
				   "bssid=%pM freq=%u width=%u cf1=%u sid=%u mfp=%d\n",
				   link->bssid, link->freq, link->width,
				   link->cf1, link->sid, link->mfp);
	n += sysfs_emit_at(buf, n, "beacons=%u beacon_age_ms=%d\n",
			   link->beacons,
			   link->beacons ?
			   (int)jiffies_to_msecs(jiffies - link->last_beacon) :
			   -1);
	n += sysfs_emit_at(buf, n, "rx_unknown_sid=%u last_sid=%u rx_mgmt_lost=%u\n",
			   link->rx_nosid, link->last_nosid, link->rx_lost);
	n += sysfs_emit_at(buf, n, "heard_age_ms=%d asks=%u losses=%u csa_to=%u\n",
			   link->state == WAV500_LINK_UP ?
			   (int)jiffies_to_msecs(jiffies -
						 READ_ONCE(link->last_heard)) :
			   -1, link->asks, link->losses,
			   link->csa_pending ? link->csa_freq : 0);
out:
	wiphy_unlock(priv->wiphy);
	return n;
}
DEVICE_ATTR_RO(uplink);
