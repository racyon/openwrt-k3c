/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Blue Cave OpenWrt Bringup Contributors
 *
 * Intel / Lantiq WAV500 (WAV514/WAV524, gen5b) cfg80211 driver.
 * Hardware register, CHI, and UMI protocol details derived from
 * Intel/Lantiq/ASUS GPL-2.0 vendor sources.
 */
#ifndef _WAV500_H_
#define _WAV500_H_

#include <linux/completion.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/u64_stats_sync.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/pci.h>
#include <linux/spinlock.h>
#include <linux/interrupt.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>

#include "wav500_regs.h"

/* Data-path CHI ring depth.  The vendor host-ring driver runs its data
 * rings at 4096 entries; ours at 64 wraps thousands of times during a
 * sustained bulk transfer and the firmware TX scheduler eventually stalls
 * (own_bm=0, get_hds=0, done frozen).  Deepening the data rings cuts the
 * wrap-boundary events 16x.  BSS (mgmt) rings stay shallow.
 */
/* dBm. Only the ceiling: the limit is that of the country for the channel.
 * The card also gets its factory calibration, which has a highest power for each
 * antenna (SET_TPC_GEN5).
 */
#define WAV500_TXPOWER_MAX	30
#define WAV500_DP_RING_SIZE	1024
#define WAV500_TX_STOP_HEADROOM	16
#define WAV500_TX_WAKE_HEADROOM	64
#define WAV500_TX_DB_BATCH	16
#define WAV500_BSS_RING_SIZE	64
#define WAV500_DP_HD_SIZE	20
/* Covers IEEE 802.11 max 2304B MSDU + DMA offset/headers inside one 4KiB page */
#define WAV500_RX_BUF_SIZE	2560
#define WAV500_RX_HDR_COPY	128
#define WAV500_RX_COPYBREAK	256
#define WAV500_RX_DEF_MAX	512
#define WAV500_BSS_BUF_SIZE	2448
#define WAV500_MAX_STAS		32
#define WAV500_MAX_SID		128
#define WAV500_MAX_VAPS		4

struct wav500_hd {
	__le32 w[5];
};

struct wav500_dp_ring {
	struct wav500_hd *hds;
	dma_addr_t hds_dma;
	u32 count;
	u32 read_idx;
	u32 write_idx;
	u32 doorbell_off;
	u32 int_clear_off;
	u32 get_hds_off;
	void *buf_pool;
	dma_addr_t buf_pool_dma;
	u32 buf_count;
	size_t buf_stride;
	size_t buf_pool_len;
	bool buf_pool_streaming;
	bool rx_paged;
	bool rx_cbm;
	struct page *rx_pages[WAV500_DP_RING_SIZE];
	dma_addr_t rx_dmas[WAV500_DP_RING_SIZE];
	void *rx_cbm_va[WAV500_DP_RING_SIZE];
	u32 rx_cbm_pa[WAV500_DP_RING_SIZE];
	u16 rx_cbm_gen[WAV500_DP_RING_SIZE];
	void *rx_cbm_inf_va[WAV500_DP_RING_SIZE];
	u32 rx_cbm_inf_pa[WAV500_DP_RING_SIZE];
	u16 rx_cbm_inf_gen[WAV500_DP_RING_SIZE];
	u16 rx_cbm_inf_cnt;
	struct wav500_hd rx_def_hd[WAV500_DP_RING_SIZE];
	u16 rx_def_list[WAV500_DP_RING_SIZE];
	u16 rx_def_len[WAV500_DP_RING_SIZE];
	u8 rx_def_off[WAV500_DP_RING_SIZE];
	u16 rx_def_cnt;
	unsigned long in_use[BITS_TO_LONGS(WAV500_DP_RING_SIZE)];
	u32 alloc_hint;
	u32 in_use_cnt;
	u32 tx_pending_db;
	struct sk_buff *tx_skbs[WAV500_DP_RING_SIZE];
	dma_addr_t tx_dmas[WAV500_DP_RING_SIZE];
	u64 cookies[WAV500_DP_RING_SIZE];
	u16 tx_lens[WAV500_DP_RING_SIZE];
	u8 tx_vaps[WAV500_BSS_RING_SIZE];
};

#define WAV500_MAX_SURVEY_CHANS	32

struct wav500_chan_survey {
	u32 freq;
	u64 time_ms;
	u64 busy_ms;
	s8 noise_dbm;
	bool valid;
};

struct wav500_sta_entry {
	bool used;
	bool authorized;
	u8 mac[ETH_ALEN] __aligned(2);
	u16 sid;
	u8 vap_id;
	s8 last_rssi;
	/* What the firmware last said about the link, under sta_lock */
	s8 ant_rssi[4];
	struct rate_info tx_rate, rx_rate;
	/* Per-station link liveness & traffic counters (maintained locklessly
	 * on the datapath; last_notify gates the low-ack notification cooldown).
	 */
	unsigned long connected_jiffies;
	unsigned long last_rx;
	unsigned long last_tx;
	unsigned long tx_no_rx_since;
	unsigned long last_notify;
	unsigned long asked;	/* link watchdog: when it was asked for, or 0 */
	unsigned long idle_asked;	/* wav500_sta_idle_ask(): the same, or 0 */
	u32 tx_pkts_since_rx;
	struct u64_stats_sync rx_syncp;
	struct u64_stats_sync tx_syncp;
	u64_stats_t rx_bytes;
	u64_stats_t tx_bytes;
	u32 rx_packets;
	u32 tx_packets;
};

/* Gated per-station link diagnostics (sta_link_debug=1): a small circular log
 * of recently received management frames, so the watchdog can dump what was on
 * the air around a station's death (ADDBA/DELBA churn, deauth, PS-Poll, etc.).
 * fc carries the full 802.11 frame-control word, including the PwrMgmt bit
 * (0x1000), so a station flipping power-save is visible.
 */
#define WAV500_MGMT_LOG_N	64
struct wav500_mgmt_evt {
	u64 jiffies;
	u16 fc;
	u8 cat;		/* action category (0 when not an action frame) */
	u8 act;		/* action code (ADDBA=0, DELBA=6) */
	u8 da[ETH_ALEN] __aligned(2);
	u8 sa[ETH_ALEN] __aligned(2);
	u8 vap;
};

struct thermal_zone_device;
struct thermal_cooling_device;
struct wav500_priv;
struct wav500_dc;
struct wav500_dc_flow;
struct wav500_dc_l2;
struct wav500_link;

struct wav500_vif {
	struct wireless_dev wdev;
	struct net_device *ndev;
	struct wav500_priv *priv;
	u8 vap_id;
	bool vap_added;
	bool vap_activated;	/* ADD_VAP sent, needs REMOVE_VAP */
	bool beacon_set;	/* both set: the firmware runs its traffic */
	bool wmm_set;
	bool ap_started;
	bool no_11b;	/* its stations get no 802.11b rates, see rates_11b */
	struct wav500_link *link;	/* client only, see wav500_sta.c */
	void *beacon_buf;
	dma_addr_t beacon_dma;
	size_t beacon_alloc_len;
	/* Per-VAP post-CSA beacon state */
	u8 *csa_after_head;
	size_t csa_after_head_len;
	u8 *csa_after_tail;
	size_t csa_after_tail_len;
	unsigned int csa_link_id;
	bool csa_pending;
	/* IEEE 802.11w BIP-CMAC-128 (IGTK key_idx 4..5) software signing */
	spinlock_t igtk_lock;
	u8 igtk[2][16];
	u64 igtk_ipn[2];
	bool igtk_valid[2];
	u8 igtk_active; /* 4 or 5, 0 if unset */
	/* the last deauthentication sent to everybody, under the wiphy mutex */
	bool bcast_deauth;
	unsigned long bcast_deauth_at;
	/* who was connected then and has not come back, see wav500_gone_work() */
	u8 gone[WAV500_MAX_STAS][ETH_ALEN];
	u8 n_gone;
	u8 gone_rounds;
};

struct wav500_chi {
	u32 ind_ring_off;
	u16 ind_ring_cnt;
	u16 ind_ring_idx;

	u32 req_ring_off;
	u16 req_ring_cnt;
	u16 req_ring_idx;

	u32 man_ind_bdr_off;
	u16 man_ind_bdr_cnt;

	u32 man_req_bdr_off;
	u16 man_req_bdr_cnt;

	u32 dbg_req_bdr_off;	/* count 0: the firmware offers none */
	u16 dbg_req_bdr_cnt;

	/* Parsed CHI TLV extensions */
	u32 cal_off;
	u32 cal_size;
	u32 mips_ctrl_off;
	u32 nof_sta;
	u32 nof_vap;
	u16 stats_data_size;
	u16 stats_table_size;
};

/* the firmware gives and takes signals as dBm + this */
#define WAV500_RSSI_OFFSET	65

struct wav500_priv {
	/* statistics of the firmware: a buffer that stays, so that a late answer
	 * never lands in freed memory
	 */
	struct mutex stats_lock;
	void *stats_buf;
	dma_addr_t stats_dma;
	unsigned long link_time;	/* of the last wav500_sta_link_update() */

	struct pci_dev *pdev;
	struct wiphy *wiphy;
	struct net_device *napi_dev;
	struct wav500_vif *primary_vif;
	struct wav500_vif *vifs[WAV500_MAX_VAPS];
	u8 open_vifs;
	void __iomem *bar0;
	resource_size_t bar0_len;
	u8 radio_idx;		/* PCI domain; selects cal_wlan<idx>.bin */
	u8 ant_mask;		/* populated RF chains */
	bool is_5ghz;
	u16 chip_id;
	u8 hw_type;
	u8 hw_rev;
	u16 xtal_val;
	u8 rssi_cal[128];
	u8 rssi_cal_len;
	u8 tpc_struct_size;
	u8 tpc_count;
	struct {
		u8 chan;
		u8 ant;
		u8 bw;
		u8 raw[20];
	} tpc_entries[48];
	u8 mac_addr[ETH_ALEN] __aligned(2);
	struct mutex fw_boot_lock;
	bool fw_ready;
	bool fw_booted_once;
	bool test_ap_active;
	int irq;
	bool irq_requested;
	bool pre_activated;
	bool hdk_configured;
	bool calibrated;
	void *cal_buf;
	dma_addr_t cal_dma;
	size_t cal_alloc_len;
	void *dp_rings_buf;
	dma_addr_t dp_rings_dma;
	size_t dp_rings_len;
	bool dp_inited;
	bool dp_irq_enabled;
#ifdef WAV500_DC
	struct wav500_dc *dc;	/* DirectConnect trial, else NULL */
	struct wav500_dc_flow *dcf;	/* with dc: the packet engine test flow */
	struct wav500_dc_l2 *dcl2;	/* with dc: bridged frames, probe77 */
#endif
	u32 cur_freq;
	/* Operating channel kept so a scan sweep can restore the AP width. */
	u32 op_freq;
	u8 op_width;
	u32 op_cf1;
	u16 beacon_interval;
	int cur_txpower_dbm;
	int user_txpower_dbm;	/* "txpower" of the user, 0: none */
	/* Channel Switch Announcement (CSA) state (ops->channel_switch). */
	struct wiphy_delayed_work csa_work;
	struct cfg80211_chan_def csa_chandef;
	struct net_device *csa_ndev;
	unsigned int csa_link_id;
	u8 csa_vap_id;
	u8 *csa_after_head;
	size_t csa_after_head_len;
	u8 *csa_after_tail;
	size_t csa_after_tail_len;
	bool csa_active;
	/* Radio is powered/activated by start_ap and cleared by stop_ap.
	 * A scan sweep only makes sense while the radio is on: the firmware
	 * does not complete UMI SET_CHAN when the radio is off, so scanning
	 * before bring-up or after stop_ap must not sweep.
	 */
	bool radio_on;
	bool radar_enabled;
	char reg_alpha2[2];
	enum nl80211_dfs_regions dfs_region;
	/* DFS CAC state (driven by ops->start_radar_detection / end_cac). */
	struct delayed_work cac_work;
	struct cfg80211_chan_def cac_chandef;
	struct net_device *cac_ndev;
	unsigned int cac_link_id;
	bool cac_active;
	/* cfg80211 scan: FW SET_CHAN sweep, results routed via inform_bss. */
	struct cfg80211_scan_request *scan_req;
	struct wiphy_delayed_work scan_work;
	bool scanning;
	bool scan_aborted;
	u32 scan_chan_idx;
	u32 scan_inform_count;
	struct wav500_chan_survey survey[WAV500_MAX_SURVEY_CHANS];
	/* CoC (Code of Conduct) dynamic antenna power-save (4x4 <-> 1x1) */
	struct wiphy_delayed_work coc_work;
	struct wiphy_delayed_work gone_work;
	bool coc_enabled;
	u8 cur_tx_ant;
	u8 cur_rx_ant;
	u32 coc_last_pkts;
	u32 coc_last_pps;
	u8 coc_idle_ticks;
	/* On-chip thermal zone + TX power backoff cooling device + hwmon */
	struct device *hwmon_dev;
	struct thermal_zone_device *tzd;
	struct thermal_cooling_device *cdev;
	u8 tx_power_offset;
	/* temperature queries: when a command last changed the radio (under
	 * man_lock), and the last reading (written under the wiphy mutex)
	 */
	unsigned long chg_jiffies;
	unsigned long temp_jiffies;
	bool temp_valid;
	s32 temp_cache[3];

	struct wav500_dp_ring tx_ring;
	struct wav500_dp_ring rx_ring;
	struct wav500_dp_ring bss_tx_ring;
	struct wav500_dp_ring bss_rx_ring;
	spinlock_t dp_lock;
	spinlock_t tx_lock;
	struct napi_struct napi;
	u32 rx_mgmt_count;
	u32 tx_mgmt_count;
	u32 rx_data_count;
	u32 tx_data_count;
	u32 tx_done_count;
	spinlock_t sta_lock;
#ifdef WAV500_DC
	/* the station RX counters have two writers (BSS ring, hook) */
	spinlock_t sta_rx_lock;
#endif
	struct wav500_sta_entry stas[WAV500_MAX_STAS];
	s8 sta_by_sid[WAV500_MAX_SID];
	struct timer_list sta_link_timer;
	bool sta_link_timer_on;
	bool poll_work_on;
	struct work_struct link_wd_work;
	bool link_wd_work_on;
	struct {
		u8 mac[ETH_ALEN] __aligned(2);
		u8 vap_id;
		u16 sid;
		unsigned long last_tx;
		unsigned long last_rx;
		unsigned long last_notify;
		bool asked;		/* this is the second question */
	} link_wd_cand[WAV500_MAX_STAS];
	unsigned long link_wd_hold;	/* nobody is asked until then, or 0 */
	unsigned long link_wd_look;	/* the last pause brought forward */
	unsigned long tx_empty_at;	/* the data ring held nothing */
	u32 link_wd_freq;
	/* management frames done in another order than sent, or not known */
	u8 bss_order[WAV500_BSS_RING_SIZE];
	u32 bss_ooo, bss_unknown;
	int link_wd_cand_cnt;
	u8 napi_empty_polls;
	/* Gated diagnostics state (only touched when sta_link_debug=1). */
	struct wav500_mgmt_evt mgmt_log[WAV500_MGMT_LOG_N];
	u32 mgmt_log_head;
	spinlock_t mgmt_log_lock;

	/* who was heard joining lately and how strong, under mgmt_log_lock */
	struct {
		u8 mac[ETH_ALEN];
		s8 rssi_dbm;
	} heard[8];
	u8 heard_next;
	struct work_struct poll_work;
	u16 poll_sid;
	u8 poll_vap;
	u64 mgmt_cookie;
	u32 irq_count;
	u32 chi_magic_seen;
	u32 chi_base[WAV500_CHI_BASE_SIZE / 4];

	struct wav500_chi chi;
	spinlock_t ring_lock;
	spinlock_t ind_lock;
	spinlock_t irq_mask_lock;	/* innermost: IRQ_MASK and irq_dead */
	bool irq_dead;			/* no interrupt from the card again */
	struct mutex man_lock;
	struct completion man_cfm;
	bool man_pending;
	u16 man_pending_idx;
	u16 man_pending_msg_id;
	u16 man_next_slot;
	/* requests the firmware has not answered, under ind_lock */
	DECLARE_BITMAP(man_slot_busy, WAV500_MAN_REQ_MAX_SLOTS);
	unsigned long dbg_slot_busy;	/* bit 0: the only one used */
	int man_err;
	u8 man_cfm_buf[WAV500_MAN_REQ_PAYLOAD_MAX];
	u32 man_cfm_count;
	u32 man_ind_count;
	u32 class3_count;	/* frames of devices that are not on the list */
	/* wav500_ba_hold(); wiphy mutex */
	bool ba_held;
	u8 ba_held_vap;
	unsigned long ba_missed;	/* VAPs a station came to meanwhile */
};

static inline u32 wav500_r32(struct wav500_priv *priv, u32 reg)
{
	return readl(priv->bar0 + reg);
}

static inline void wav500_w32(struct wav500_priv *priv, u32 reg, u32 val)
{
	writel(val, priv->bar0 + reg);
}

/* Unmasking races with the card being given up on another CPU; that wins. */
static inline void wav500_irq_mask_set(struct wav500_priv *priv, u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->irq_mask_lock, flags);
	wav500_w32(priv, WAV500_IRQ_MASK, priv->irq_dead ? 0 : mask);
	spin_unlock_irqrestore(&priv->irq_mask_lock, flags);
}

/* For good: the firmware is not started a second time before a reboot. */
static inline void wav500_irq_kill(struct wav500_priv *priv)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->irq_mask_lock, flags);
	priv->irq_dead = true;
	wav500_w32(priv, WAV500_IRQ_MASK, 0);
	wav500_r32(priv, WAV500_IRQ_MASK);	/* post the write */
	spin_unlock_irqrestore(&priv->irq_mask_lock, flags);
}

/* a client interface: its one station is the access point it joins */
static inline bool wav500_vif_is_client(const struct wav500_vif *vif)
{
	return vif->wdev.iftype == NL80211_IFTYPE_STATION;
}

static inline bool wav500_vap_is_client(const struct wav500_priv *priv,
					u8 vap_id)
{
	const struct wav500_vif *vif = vap_id < WAV500_MAX_VAPS ?
				       READ_ONCE(priv->vifs[vap_id]) : NULL;

	return vif && wav500_vif_is_client(vif);
}

/* wav500_ipc.c */
int wav500_chi_parse(struct wav500_priv *priv);
void wav500_ipc_poll_rx(struct wav500_priv *priv);
int wav500_ipc_send_man_req(struct wav500_priv *priv, u16 msg_id, u8 vap_idx,
			    const void *req, size_t req_len,
			    void *rsp, size_t rsp_len, unsigned int timeout_ms);
int wav500_umi_get_mib(struct wav500_priv *priv, u16 mib_id,
		       u16 *status_out, u8 *val_out, size_t val_len);
int wav500_load_progmodel(struct wav500_priv *priv, const char *filename);
int wav500_load_cal(struct wav500_priv *priv);
int wav500_umi_send_rssi_cal(struct wav500_priv *priv);
int wav500_umi_get_stats(struct wav500_priv *priv, bool layout, void *out,
			 size_t len);
void wav500_stats_init(struct wav500_priv *priv);
void wav500_sta_link_update(struct wav500_priv *priv);
void wav500_stats_debugfs(struct wav500_priv *priv);
int wav500_load_psdb(struct wav500_priv *priv);
int wav500_umi_data_path_init(struct wav500_priv *priv);
int wav500_umi_hw_dep_cfg(struct wav500_priv *priv, u32 xtal_val);
int wav500_umi_pre_activate(struct wav500_priv *priv);
int wav500_umi_hdk_config(struct wav500_priv *priv, u8 ch_mode,
			  u32 offline_mask, u32 online_mask);
int wav500_umi_set_radio_mode(struct wav500_priv *priv, bool enable);
int wav500_umi_vap_db_op(struct wav500_priv *priv, u8 vap_id, bool add);
void wav500_umi_deactivate_vap(struct wav500_priv *priv, u8 vap_id);
void wav500_umi_teardown_vap(struct wav500_priv *priv, u8 vap_id);
int wav500_umi_enable_radar(struct wav500_priv *priv, bool enable);
int wav500_umi_set_chan(struct wav500_priv *priv, u32 freq, u8 width,
			u32 center_freq);
int wav500_umi_activate_ap(struct wav500_priv *priv, u8 vap_id,
			   const u8 *bssid, const u8 *ssid, size_t ssid_len,
			   u16 beacon_int);
int wav500_umi_activate_sta(struct wav500_priv *priv, u8 vap_id, const u8 *mac);
int wav500_heard_rssi(struct wav500_priv *priv, const u8 *mac);
void wav500_umi_set_max_mpdu(struct wav500_priv *priv);
bool wav500_drop_11b(struct wav500_priv *priv);
u8 wav500_sta_rates(struct wav500_priv *priv, u8 vap_id,
		    const struct station_parameters *params, u8 *out);
int wav500_umi_set_bss(struct wav500_priv *priv, u8 vap_id);
void wav500_umi_set_bf_auto(struct wav500_priv *priv, u8 vap_id);
int wav500_umi_set_tpc_default(struct wav500_priv *priv);
int wav500_umi_set_beacon(struct wav500_priv *priv, u8 vap_id,
			  const u8 *head, size_t head_len,
			  const u8 *tail, size_t tail_len);
int wav500_umi_calibrate(struct wav500_priv *priv, u8 ch, u8 width);
int wav500_umi_set_antennas(struct wav500_priv *priv, u8 tx_mask, u8 rx_mask);
int wav500_umi_get_temperature(struct wav500_priv *priv, s32 temps[3]);
void wav500_coc_start(struct wav500_priv *priv);
void wav500_coc_stop(struct wav500_priv *priv);
int wav500_coc_set_enabled(struct wav500_priv *priv, bool enable);
int wav500_umi_set_tx_power_offset(struct wav500_priv *priv, u8 offset);
bool wav500_cfg_radio_settled(struct wav500_priv *priv);
int wav500_umi_set_tpc_config(struct wav500_priv *priv, int max_pwr_dbm);
int wav500_umi_set_tpc_gen5(struct wav500_priv *priv, u8 target_ch);
int wav500_umi_set_wmm_default(struct wav500_priv *priv, u8 vap_id);
int wav500_umi_request_sid(struct wav500_priv *priv, u8 vap_id, const u8 *mac,
			   u16 *sid_out);
int wav500_umi_remove_sid(struct wav500_priv *priv, u8 vap_id, u16 sid);
int wav500_umi_stop_sid(struct wav500_priv *priv, u8 vap_id, u16 sid);
int wav500_ba_hold(struct wav500_priv *priv, u8 vap_id);
void wav500_ba_release(struct wav500_priv *priv);
int wav500_umi_add_sta(struct wav500_priv *priv, u8 vap_id, u16 sid,
		       const u8 *mac, struct station_parameters *params);
int wav500_umi_set_held_max(struct wav500_priv *priv, u16 held, u16 slack);
int wav500_umi_poll_client(struct wav500_priv *priv, u8 vap_id, u16 sid,
			   u8 *alive_out);
int wav500_umi_remove_sta(struct wav500_priv *priv, u8 vap_id, u16 sid);
int wav500_umi_set_key(struct wav500_priv *priv, u8 vap_id, u16 sid,
		       u8 key_idx, bool pairwise, struct key_params *params);
int wav500_umi_set_default_key(struct wav500_priv *priv, u8 vap_id, u16 sid,
			       bool is_group, u8 key_idx);
int wav500_start_test_ap(struct wav500_priv *priv, int mode);

/* wav500_pci.c */
int wav500_boot_fw(struct wav500_priv *priv);

/* wav500_dma.c */
int wav500_dma_init_rings(struct wav500_priv *priv);
void wav500_dma_stop_watchdog(struct wav500_priv *priv);
void wav500_dma_cleanup_rings(struct wav500_priv *priv);
void wav500_dma_enable_irqs(struct wav500_priv *priv);
int wav500_napi_poll(struct napi_struct *napi, int budget);
int wav500_dma_tx_mgmt(struct wav500_priv *priv, u8 vap_id,
		       const u8 *buf, size_t len, u64 cookie);
int wav500_dma_tx_eapol(struct wav500_priv *priv, u8 vap_id,
			const u8 *buf, size_t len);
int wav500_dma_tx_data(struct wav500_priv *priv, u8 vap_id,
		       struct sk_buff *skb, bool xmit_more);
void wav500_dma_tx_flush_db(struct wav500_priv *priv);
int wav500_sta_find_sid(struct wav500_priv *priv, u8 vap_id, const u8 *mac, u16 *sid_out);
int wav500_sta_last_rx(struct wav500_priv *priv, u8 vap_id, const u8 *mac,
		       unsigned long *last_rx);
int wav500_cfg_move_radio(struct wav500_priv *priv,
			  struct ieee80211_channel *chan, u8 width, u32 cf1);
int wav500_sta_find_tx(struct wav500_priv *priv, u8 vap_id, const u8 *mac,
		       u16 *sid_out, bool *auth_out);
int wav500_sta_register(struct wav500_priv *priv, const u8 *mac, u16 sid,
			u8 vap_id, bool authorized);
int wav500_sta_set_authorized(struct wav500_priv *priv, u8 vap_id,
			      const u8 *mac, bool authorized);
void wav500_sta_unregister(struct wav500_priv *priv, u8 vap_id, const u8 *mac);
int wav500_sta_snapshot_vap(struct wav500_priv *priv, u8 vap_id,
			    u8 (*macs)[ETH_ALEN], u16 *sids, int max_count);
void wav500_sta_idle_ask(struct wav500_priv *priv, u8 vap_id, const u8 *mac);
int wav500_sta_fill_sinfo(struct wav500_priv *priv, u8 vap_id, const u8 *mac,
			  struct station_info *sinfo);
int wav500_sta_dump_idx(struct wav500_priv *priv, u8 vap_id, int idx,
			u8 *mac_out, struct station_info *sinfo);

/* wav500_dma.c, also used by the DC receive path */
void wav500_deliver_eth_frame(struct wav500_priv *priv, u8 hw_vap_id, u8 hw_sid,
			      const u8 *data, size_t len, bool use_gro);

/*
 * One source, two modules: WAV500_DC is defined for the DirectConnect build.
 * In the normal one wav500_dc_of() is a constant NULL, so that the compiler
 * drops what is behind it, and wav500_dc_stub.h stands in for the calls.
 */
#ifdef WAV500_DC
static inline struct wav500_dc *wav500_dc_of(const struct wav500_priv *priv)
{
	return priv->dc;
}

/* two NAPI contexts count for a station */
static inline void wav500_dc_sta_rx_lock(struct wav500_priv *priv)
{
	if (priv->dc)
		spin_lock_bh(&priv->sta_rx_lock);
}

static inline void wav500_dc_sta_rx_unlock(struct wav500_priv *priv)
{
	if (priv->dc)
		spin_unlock_bh(&priv->sta_rx_lock);
}

/* wav500_dc.c */
int wav500_dc_create(struct wav500_priv *priv, int slot);
/* probe78: two slot boot; set before the first create */
extern bool wav500_dc_two;	/* 0: slot 1 */
void wav500_dc_register_sysfs(struct wav500_priv *priv);
void wav500_dc_unregister_sysfs(struct wav500_priv *priv);
int wav500_dc_setup(struct wav500_priv *priv);
void wav500_dc_init_msg(struct wav500_priv *priv, u8 *req);
void wav500_dc_start(struct wav500_priv *priv);
void wav500_dc_stop(struct wav500_priv *priv);
bool wav500_dc_keep(struct wav500_priv *priv);
u32 wav500_dc_irq_mask(struct wav500_priv *priv);
void wav500_dc_quiesce(struct wav500_priv *priv);
void wav500_dc_fatal(struct wav500_priv *priv);
void wav500_dc_note_irq(struct wav500_priv *priv, u32 stat);
int wav500_dc_tx(struct wav500_priv *priv, struct sk_buff *skb, u32 w0, u32 tid);
bool wav500_dc_tx_full(struct wav500_priv *priv);
bool wav500_dc_tx_room(struct wav500_priv *priv);
u32 wav500_dc_tx_done(struct wav500_priv *priv);
int wav500_dc_rx(struct wav500_priv *priv, int budget);
void wav500_dc_fail(struct wav500_priv *priv, const char *why);
/* stage 5-4, for the UMT steps: dev2soc entries counted, frames returned */
u32 wav500_dc_rx_count(struct wav500_priv *priv);
u32 wav500_dc_tx_count(struct wav500_priv *priv);
/* the radio runs DC and still sends */
bool wav500_dc_running(struct wav500_priv *priv);
bool wav500_dc_mix_running(struct wav500_priv *priv);
/*
 * probe77, dc_leave: a station goes while mixed mode runs. Process context;
 * begin says whether to drain and to call end.
 */
bool wav500_dc_leave_begin(struct wav500_priv *priv);
void wav500_dc_leave_drain(struct wav500_priv *priv);
void wav500_dc_leave_end(struct wav500_priv *priv);
bool wav500_dc_card_stuck(struct wav500_priv *priv, unsigned long since);
bool wav500_dc_card_kept(struct wav500_priv *priv, unsigned long after);
bool wav500_dc_card_look(struct wav500_priv *priv, unsigned long since);
void wav500_dc_leave_idle(struct wav500_priv *priv);
int wav500_dc_route_fid(struct wav500_priv *priv, u8 fid);
bool wav500_dc_has_rxe(struct wav500_priv *priv);

/* wav500_dc_l2.c, probe77: bridged frames without the processor */
int wav500_dc_l2_create(struct wav500_priv *priv, u8 port);
void wav500_dc_l2_register_sysfs(struct wav500_priv *priv);
void wav500_dc_l2_unregister_sysfs(struct wav500_priv *priv);
void wav500_dc_l2_destroy(struct wav500_priv *priv);
bool wav500_dc_l2_on(struct wav500_priv *priv);
void wav500_dc_l2_sta_add(struct wav500_priv *priv, const u8 *mac);
void wav500_dc_l2_sta_del(struct wav500_priv *priv, const u8 *mac);
void wav500_dc_l2_off(struct wav500_priv *priv, const char *why);
void wav500_dc_l2_kick(struct wav500_priv *priv);
void wav500_dc_l2_auto(struct wav500_priv *priv);
void wav500_dc_l2_vaps(struct wav500_priv *priv);

/* wav500_dc_flow.c, stage 6-3a */
int wav500_dc_flow_create(struct wav500_priv *priv, u8 port);
void wav500_dc_flow_register_sysfs(struct wav500_priv *priv);
void wav500_dc_flow_unregister_sysfs(struct wav500_priv *priv);
void wav500_dc_flow_stop(struct wav500_priv *priv);
void wav500_dc_flow_sta_gone(struct wav500_priv *priv, const u8 *mac);
/* dc_uplink_hw: flows of the client interface go to the packet engine */
bool wav500_dc_uplink_hw(void);
void wav500_dc_flow_uplink_gone(struct wav500_priv *priv, u8 vap_id);
struct wav500_vif *wav500_netdev_vif(const struct net_device *dev);
int wav500_dc_flow_format(struct wav500_priv *priv, char *buf, size_t size);
/* station departures since the radio started, with or without a flow */
u32 wav500_dc_flow_sta_left(struct wav500_priv *priv);
int wav500_dc_flow_flush_all(struct wav500_priv *priv);
/* NULL, or why the hardware must not forward (VLAN, LAN port of its own) */
const char *wav500_dc_net_why(void);
int wav500_dc_flow_all(struct wav500_priv *priv);
/* before the firmware is told that a station goes; not with tx_lock held */
void wav500_dc_flow_sta_leaving(struct wav500_priv *priv);
/* was a session given a test subif (dc_test_subif) in this boot? */
bool wav500_dc_flow_test_subif(struct wav500_priv *priv);
#else
#include "wav500_dc_stub.h"
#endif /* WAV500_DC */

/* wav500_pci.c; the order step stops the other radio's firmware */
void wav500_put_cpus_to_reset(struct wav500_priv *priv);
int wav500_sta_touch_rx(struct wav500_priv *priv, u8 hw_vap_id, u8 hw_sid,
			u32 len, __be16 proto, bool *auth_out);

/* wav500_cfg.c */
const struct cfg80211_ops *wav500_cfg_ops(void);
bool wav500_cfg_client(void);	/* is the client role offered? */
int wav500_cfg_init_wiphy(struct wav500_priv *priv);
int wav500_cfg_register_primary_vif(struct wav500_priv *priv);
void wav500_cfg_unregister_primary_vif(struct wav500_priv *priv);
void wav500_survey_record_rx(struct wav500_priv *priv, u32 freq, int rssi_dbm);
bool wav500_any_ap_started(struct wav500_priv *priv);
/* the VAP an interface of this radio is, or -ENODEV */
int wav500_netdev_vap(struct wav500_priv *priv, const struct net_device *dev);
/* shared with the client role */
int wav500_radio_up(struct wav500_priv *priv, u32 freq, u8 width,
		    u32 center_freq, bool *turned_on);
void wav500_radio_off(struct wav500_priv *priv);
void wav500_cfg_full_antennas(struct wav500_priv *priv);
void wav500_del_one_sta(struct wav500_priv *priv, u8 vap_id, const u8 *mac,
			u16 sid);
void wav500_vif_clear_igtk(struct wav500_vif *vif);
bool wav500_bip_ok(struct wav500_vif *vif, const u8 *f, size_t len);

/* wav500_sta.c, the client role; vif->link is NULL for an access point */
enum wav500_link_state {
	WAV500_LINK_IDLE,
	WAV500_LINK_AUTH,
	WAV500_LINK_ASSOC,
	WAV500_LINK_UP,
};

int wav500_sta_open(struct wav500_vif *vif);
void wav500_sta_stop(struct wav500_vif *vif);
int wav500_sta_auth(struct wiphy *wiphy, struct net_device *dev,
		    struct cfg80211_auth_request *req);
int wav500_sta_assoc(struct wiphy *wiphy, struct net_device *dev,
		     struct cfg80211_assoc_request *req);
int wav500_sta_deauth(struct wiphy *wiphy, struct net_device *dev,
		      struct cfg80211_deauth_request *req);
int wav500_sta_disassoc(struct wiphy *wiphy, struct net_device *dev,
			struct cfg80211_disassoc_request *req);
/* NAPI; true: taken */
bool wav500_sta_rx_mgmt(struct wav500_priv *priv, const u8 *f, size_t len,
			int rssi_dbm);
/* data path, no lock */
int wav500_sta_tx_sid(const struct wav500_vif *vif, u16 *sid,
		      bool *authorized);
/* false: our own echo */
bool wav500_sta_rx_ok(const struct wav500_vif *vif, const u8 *eth);
void wav500_sta_rx_nosid(struct wav500_priv *priv, u8 vap_id, u8 sid);
int wav500_sta_peer_sid(const struct wav500_vif *vif, const u8 *da, u16 *sid);
bool wav500_sta_is_up(const struct wav500_vif *vif);
/* an AP is started or a client interface is open */
bool wav500_any_vif_active(struct wav500_priv *priv);
bool wav500_sta_has_peer(struct wav500_priv *priv);
bool wav500_sta_waiting(struct wav500_priv *priv);
bool wav500_sta_radio_settled(struct wav500_priv *priv);
void wav500_sta_tx_queued(struct wav500_vif *vif, u32 slot, const u8 *buf,
			  bool eapol);
void wav500_sta_tx_done(struct wav500_vif *vif, u32 slot);
void wav500_sta_wait_tx(struct wav500_vif *vif);
void wav500_sta_key_installed(struct wav500_vif *vif);
void wav500_sta_ap_starting(struct wav500_priv *priv, u32 freq, u8 width,
			    u32 center_freq);
void wav500_sta_fw_dead(struct wav500_priv *priv);
extern struct device_attribute dev_attr_uplink;

#endif /* _WAV500_H_ */
