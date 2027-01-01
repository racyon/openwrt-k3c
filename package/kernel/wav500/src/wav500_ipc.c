// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Blue Cave OpenWrt Bringup Contributors
 *
 * Intel / Lantiq WAV500 (WAV514/WAV524, gen5b) IPC & CHI layer.
 * Hardware register, CHI, and UMI protocol details derived from
 * Intel/Lantiq/ASUS GPL-2.0 vendor sources.
 *
 * Implements CHI base + TLV extension parsing, Host<->FW management rings,
 * and synchronous UMI management request/confirm transactions.
 */

#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/moduleparam.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/firmware.h>
#include <linux/rtnetlink.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/printk.h>

#include "wav500.h"

/* Gated on-wire UMI byte capture (umi_hexdump_debug=1): dumps the exact
 * STA_ADD / SET_BSS request bytes handed to the firmware, for byte-order and
 * MCS-map verification. Default off; read-only diagnostic, no data-path effect.
 */
static bool umi_hexdump_debug;
module_param_named(umi_hexdump_debug, umi_hexdump_debug, bool, 0644);
MODULE_PARM_DESC(umi_hexdump_debug,
		 "Dump raw STA_ADD/SET_BSS request bytes to the kernel log");

/* Emit the exact on-wire request bytes via dev_info (16 bytes/line). Uses the
 * same logging path as the UMI confirm lines, which reliably reaches dmesg
 * (print_hex_dump_bytes was observed not to emit on this build).
 */
static void wav500_umi_hexdump(struct wav500_priv *priv, const char *tag,
			       const u8 *req, size_t len)
{
	struct device *dev = &priv->pdev->dev;
	size_t i;

	if (!umi_hexdump_debug)
		return;

	for (i = 0; i < len; i += 16) {
		u8 line[16 * 3 + 1] = { };
		size_t j, n = min_t(size_t, 16, len - i);
		int off = 0;

		for (j = 0; j < n; j++)
			off += scnprintf((char *)line + off, sizeof(line) - off,
					 "%02x ", req[i + j]);
		dev_info(dev, "%s[%02zx]: %s\n", tag, i, line);
	}
}

static void wav500_shram_read_bytes(struct wav500_priv *priv, u32 off,
				    void *dst, size_t len)
{
	u8 *out = dst;
	size_t words = len / 4;
	size_t i;

	for (i = 0; i < words; i++)
		put_unaligned_le32(wav500_r32(priv, off + i * 4), out + i * 4);
}

static void wav500_shram_write_bytes(struct wav500_priv *priv, u32 off,
				     const void *src, size_t len)
{
	const u8 *in = src;
	size_t words = len / 4;
	size_t i;

	for (i = 0; i < words; i++)
		wav500_w32(priv, off + i * 4, get_unaligned_le32(in + i * 4));
	wmb();
}

int wav500_chi_parse(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	struct wav500_chi *chi = &priv->chi;
	u32 off;
	int ext_count = 0;

	memset(chi, 0, sizeof(*chi));
	bitmap_zero(priv->man_slot_busy, WAV500_MAN_REQ_MAX_SLOTS);
	priv->dbg_slot_busy = 0;

	chi->ind_ring_off = priv->chi_base[WAV500_CHI_IND_RING_OFF_IDX];
	chi->ind_ring_cnt = priv->chi_base[WAV500_CHI_IND_RING_CNT_IDX] & 0xffff;
	chi->req_ring_off = priv->chi_base[WAV500_CHI_REQ_RING_OFF_IDX];
	chi->req_ring_cnt = priv->chi_base[WAV500_CHI_REQ_RING_CNT_IDX] & 0xffff;

	chi->man_ind_bdr_off = priv->chi_base[WAV500_CHI_MAN_IND_OFF_IDX];
	chi->man_ind_bdr_cnt = priv->chi_base[WAV500_CHI_MAN_IND_CNT_IDX] & 0xff;
	chi->man_req_bdr_off = priv->chi_base[WAV500_CHI_MAN_REQ_OFF_IDX];
	chi->man_req_bdr_cnt = priv->chi_base[WAV500_CHI_MAN_REQ_CNT_IDX] & 0xffff;
	chi->dbg_req_bdr_off = priv->chi_base[WAV500_CHI_DBG_REQ_OFF_IDX];
	chi->dbg_req_bdr_cnt = priv->chi_base[WAV500_CHI_DBG_REQ_CNT_IDX] & 0xffff;
	if ((chi->dbg_req_bdr_off & 3) || chi->dbg_req_bdr_off < 0x1000 ||
	    (u64)chi->dbg_req_bdr_off + WAV500_DBG_REQ_SLOT_SIZE > priv->bar0_len)
		chi->dbg_req_bdr_cnt = 0;

	dev_info(dev,
		 "CHI rings: ind=0x%06x/%u req=0x%06x/%u man_ind=0x%06x/%u man_req=0x%06x/%u dbg_req=0x%06x/%u\n",
		 chi->ind_ring_off, chi->ind_ring_cnt,
		 chi->req_ring_off, chi->req_ring_cnt,
		 chi->man_ind_bdr_off, chi->man_ind_bdr_cnt,
		 chi->man_req_bdr_off, chi->man_req_bdr_cnt,
		 chi->dbg_req_bdr_off, chi->dbg_req_bdr_cnt);

	if (!chi->ind_ring_cnt || !chi->req_ring_cnt ||
	    !chi->man_req_bdr_cnt || !chi->man_ind_bdr_cnt ||
	    ((chi->ind_ring_off | chi->req_ring_off | chi->man_ind_bdr_off |
	      chi->man_req_bdr_off) & 3) ||
	    (u64)chi->ind_ring_off + chi->ind_ring_cnt * 4 > priv->bar0_len ||
	    (u64)chi->req_ring_off + chi->req_ring_cnt * 4 > priv->bar0_len ||
	    (u64)chi->man_ind_bdr_off +
	    chi->man_ind_bdr_cnt * WAV500_MAN_IND_SLOT_SIZE > priv->bar0_len ||
	    (u64)chi->man_req_bdr_off +
	    chi->man_req_bdr_cnt * WAV500_MAN_REQ_SLOT_SIZE > priv->bar0_len) {
		dev_err(dev, "CHI ring parameters invalid\n");
		return -EIO;
	}

	/* Walk TLV extensions immediately following CHI_MAGIC at SHRAM+0xcc */
	off = WAV500_CHI_EXT_OFF;
	while (off + 12 < 0x1000 && ext_count < 16) {
		u32 magic = wav500_r32(priv, off);
		u32 ext_id, ext_len;

		if (magic != WAV500_CHI_MAGIC)
			break;

		ext_id = wav500_r32(priv, off + 4);
		ext_len = wav500_r32(priv, off + 8);
		off += 12;

		if (ext_len > 0x200 || (ext_len & 3) || ext_len > 0x1000 - off) {
			dev_warn(dev, "CHI ext %u invalid len %u\n", ext_id, ext_len);
			break;
		}

		if (wav500_dc_of(priv))
			dev_info(dev, "CHI ext %u len %u: %08x %08x %08x %08x\n",
			 ext_id, ext_len,
			 ext_len > 0 ? wav500_r32(priv, off) : 0,
			 ext_len > 4 ? wav500_r32(priv, off + 4) : 0,
			 ext_len > 8 ? wav500_r32(priv, off + 8) : 0,
			 ext_len > 12 ? wav500_r32(priv, off + 12) : 0);

		switch (ext_id) {
		case WAV500_CHI_EXT_CAL:
			if (ext_len == 8) {
				chi->cal_off = wav500_r32(priv, off);
				chi->cal_size = wav500_r32(priv, off + 4);
			}
			break;
		case WAV500_CHI_EXT_MIPS_CTRL:
			if (ext_len == 4)
				chi->mips_ctrl_off = wav500_r32(priv, off);
			break;
		case WAV500_CHI_EXT_NOF_STA:
			if (ext_len == 4)
				chi->nof_sta = wav500_r32(priv, off);
			break;
		case WAV500_CHI_EXT_NOF_VAP:
			if (ext_len == 4)
				chi->nof_vap = wav500_r32(priv, off);
			break;
		case WAV500_CHI_EXT_STATS_MGR:
			if (ext_len >= 4) {
				u32 w0 = wav500_r32(priv, off);

				chi->stats_data_size = w0 & 0xffff;
				chi->stats_table_size = (w0 >> 16) & 0xffff;
			}
			break;
		default:
			break;
		}

		off += ext_len;
		ext_count++;
	}

	dev_info(dev,
		 "CHI extensions (%d): cal=0x%06x/%u mips_ctrl=0x%06x max_sta=%u max_vap=%u stats=%u/%u\n",
		 ext_count, chi->cal_off, chi->cal_size,
		 chi->mips_ctrl_off, chi->nof_sta, chi->nof_vap,
		 chi->stats_data_size, chi->stats_table_size);
	return 0;
}

static void wav500_ipc_ring_push(struct wav500_priv *priv, u32 entry)
{
	struct wav500_chi *chi = &priv->chi;
	unsigned long flags;

	spin_lock_irqsave(&priv->ring_lock, flags);
	wav500_w32(priv, chi->req_ring_off + chi->req_ring_idx * 4, entry);
	chi->req_ring_idx++;
	if (chi->req_ring_idx >= chi->req_ring_cnt)
		chi->req_ring_idx = 0;
	wmb();
	wav500_w32(priv, WAV500_HOST_DOORBELL, 1);
	wmb();
	spin_unlock_irqrestore(&priv->ring_lock, flags);
}

/*
 * 31/4/166 says only that the transmit sequencer has stopped itself. Where and
 * why it left in its own memory: state, file, line, reserved, r0 to r15; the
 * line is one of its microcode's. The last registers have not been read before.
 */
static void wav500_sender_dump(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	u32 v[20];
	int i;

	if (priv->bar0_len < 0x2e4050)
		return;
	for (i = 0; i < ARRAY_SIZE(v); i++)
		v[i] = wav500_r32(priv, 0x2e4000 + i * 4);
	dev_err(dev, "sender: state=%u file=%u line=%u\n", v[0], v[1], v[2]);
	dev_err(dev, "sender: r0-r7 %*ph\n", 32, &v[4]);
	dev_err(dev, "sender: r8-r15 %*ph\n", 32, &v[12]);
	dev_err(dev, "sender: 2e0160=%08x\n", wav500_r32(priv, 0x2e0160));
	for (i = 0; i < 4; i++)
		dev_err(dev, "sender: cipher %d: %08x\n", i,
			wav500_r32(priv, 0x2100f8 + i * 0x200));
}

/*
 * Devices talk to an access point that does not have them on its list (any
 * more): one put out while it slept does not know. hostapd tells them, and they
 * come back. u8 number, then up to 8 of { u8 vap, u8 reserved, u8 mac[6] }.
 */
static void wav500_class3_error(struct wav500_priv *priv, u32 off)
{
	u8 m[ALIGN(1 + 8 * 8, 4)];	/* read in words */
	int i;

	wav500_shram_read_bytes(priv, off, m, sizeof(m));
	for (i = 0; i < min_t(int, m[0], 8); i++) {
		const u8 *e = &m[1 + i * 8];
		struct wav500_vif *vif;

		vif = e[0] < WAV500_MAX_VAPS ? READ_ONCE(priv->vifs[e[0]]) :
					       NULL;
		if (!vif || !vif->ndev || !vif->ap_started ||
		    wav500_vif_is_client(vif) || !is_valid_ether_addr(&e[2]))
			continue;
		priv->class3_count++;
		dev_info_ratelimited(&priv->pdev->dev,
				     "%s: %pM is not on the list and is told so\n",
				     vif->ndev->name, &e[2]);
		cfg80211_rx_spurious_frame(vif->ndev, &e[2], -1, GFP_ATOMIC);
	}
}

void wav500_ipc_poll_rx(struct wav500_priv *priv)
{
	struct wav500_chi *chi = &priv->chi;
	struct device *dev = &priv->pdev->dev;
	unsigned long flags;
	unsigned int budget;

	spin_lock_irqsave(&priv->ind_lock, flags);
	if (!priv->fw_ready || !chi->ind_ring_cnt) {
		spin_unlock_irqrestore(&priv->ind_lock, flags);
		return;
	}

	for (budget = 0; budget < chi->ind_ring_cnt; budget++) {
		u32 slot_off = chi->ind_ring_off + chi->ind_ring_idx * 4;
		u32 entry = wav500_r32(priv, slot_off);
		u32 type = entry & WAV500_RING_TYPE_MASK;
		u16 idx = (entry & 0x7fff) >> 5;

		if (!type)
			break;

		/* Consume ring slot and acknowledge host interrupt */
		wav500_w32(priv, slot_off, 0);
		wmb();
		wav500_w32(priv, WAV500_IRQ_CLEAR, 1);

		chi->ind_ring_idx++;
		if (chi->ind_ring_idx >= chi->ind_ring_cnt)
			chi->ind_ring_idx = 0;

		if (type == WAV500_RING_TYPE_MAN_REQ ||
		    type == WAV500_RING_TYPE_DBG_REQ) {
			bool dbg = type == WAV500_RING_TYPE_DBG_REQ;
			u16 cnt = dbg ? min_t(u16, chi->dbg_req_bdr_cnt, 1) :
				  chi->man_req_bdr_cnt;

			if (idx >= cnt) {
				dev_warn_ratelimited(dev, "%s_REQ idx %u >= %u\n",
						     dbg ? "DBG" : "MAN", idx, cnt);
				continue;
			}
			u32 bdr_off = dbg ? chi->dbg_req_bdr_off :
				      chi->man_req_bdr_off +
				      idx * WAV500_MAN_REQ_SLOT_SIZE;
			u32 hdr1 = wav500_r32(priv, bdr_off + 4);
			u16 msg_id = (hdr1 >> 16) & 0xffff;

			priv->man_cfm_count++;
			/* also a late answer: the slot can be used again */
			if (dbg)
				priv->dbg_slot_busy = 0;
			else if (idx < WAV500_MAN_REQ_MAX_SLOTS)
				__clear_bit(idx, priv->man_slot_busy);
			if (priv->man_pending && idx == priv->man_pending_idx &&
			    (msg_id & 0x0fff) == (priv->man_pending_msg_id & 0x0fff)) {
				wav500_shram_read_bytes(priv,
							bdr_off + WAV500_MAN_REQ_HDR_SIZE,
							priv->man_cfm_buf,
							WAV500_MAN_REQ_PAYLOAD_MAX);
				priv->man_err = 0;
				priv->man_pending = false;
				complete(&priv->man_cfm);
			}
		} else if (type == WAV500_RING_TYPE_MAN_IND) {
			if (idx >= chi->man_ind_bdr_cnt) {
				dev_warn_ratelimited(dev, "MAN_IND idx %u >= %u\n",
						     idx, chi->man_ind_bdr_cnt);
				continue;
			}
			u32 bdr_off = chi->man_ind_bdr_off +
				      idx * WAV500_MAN_IND_SLOT_SIZE;
			u32 hdr1 = wav500_r32(priv, bdr_off + 4);
			u32 p0 = wav500_r32(priv, bdr_off + 0x10);
			u32 p1 = wav500_r32(priv, bdr_off + 0x14);
			u16 ind_id = (hdr1 >> 16) & 0xffff;

			priv->man_ind_count++;
			if (ind_id == 0x3338 && (p0 & 0xff) == 4) {
				u32 origin = wav500_r32(priv, bdr_off + 0x18);
				u32 ts     = wav500_r32(priv, bdr_off + 0x1c);
				u32 line   = wav500_r32(priv, bdr_off + 0x20);
				u32 fid    = wav500_r32(priv, bdr_off + 0x2c);
				u32 gid    = wav500_r32(priv, bdr_off + 0x30);

				dev_err(dev,
					"MAC_FATAL (%s): GroupID=%u FileID=%u Line=%u TS=0x%08x (p0=0x%08x p1=0x%08x) - marking radio offline\n",
					origin ? "upper" : "lower",
					gid, fid, line, ts, p0, p1);
				if (gid == 31 && fid == 4)
					wav500_sender_dump(priv);
				priv->fw_ready = false;
				priv->radio_on = false;
				WRITE_ONCE(priv->test_ap_active, false);
				priv->hdk_configured = false;
				priv->calibrated = false;
				priv->radar_enabled = false;
				priv->cac_active = false;
				priv->dp_irq_enabled = false;
				/* nobody would acknowledge it any more: the
				 * level interrupt would never go away
				 */
				wav500_irq_kill(priv);
				if (wav500_dc_of(priv))
					wav500_dc_fatal(priv);
				{
					int v;

					for (v = 0; v < WAV500_MAX_VAPS; v++) {
						struct wav500_vif *vif = READ_ONCE(priv->vifs[v]);

						if (vif) {
							vif->vap_added = false;
							vif->vap_activated = false;
							vif->beacon_set = false;
							vif->wmm_set = false;
							vif->ap_started = false;
							if (vif->ndev)
								netif_carrier_off(vif->ndev);
						}
					}
				}
				wav500_sta_fw_dead(priv);
				if (priv->man_pending) {
					priv->man_err = -EIO;
					priv->man_pending = false;
					complete(&priv->man_cfm);
				}
				/* nothing more is given to this firmware */
				break;
			} else if (ind_id == WAV500_UMI_IND_CLASS3_ERROR) {
				wav500_class3_error(priv, bdr_off + 0x10);
			} else if (ind_id == WAV500_UMI_IND_RADAR_DETECTED) {
				u8 chan = p0 & 0xff;
				u8 rtype = (p0 >> 8) & 0xff;
				struct cfg80211_chan_def chandef = { };
				struct net_device *cac_ndev = NULL;
				unsigned int cac_link_id = 0;
				bool have_chandef = false;

				dev_info(dev, "RADAR detected ch=%u type=%u\n",
					 chan, rtype);
				if (priv->cac_active && priv->cac_chandef.chan) {
					priv->cac_active = false;
					cac_ndev = priv->cac_ndev;
					cac_link_id = priv->cac_link_id;
					priv->cac_ndev = NULL;
					chandef = priv->cac_chandef;
					have_chandef = true;
					cancel_delayed_work(&priv->cac_work);
				} else {
					struct ieee80211_channel *ch =
						ieee80211_get_channel(priv->wiphy,
								      priv->op_freq);

					if (ch) {
						chandef.chan = ch;
						chandef.width =
							priv->op_width == 2 ? NL80211_CHAN_WIDTH_80 :
							priv->op_width == 1 ? NL80211_CHAN_WIDTH_40 :
									      NL80211_CHAN_WIDTH_20;
						chandef.center_freq1 = priv->op_cf1;
						have_chandef = true;
					}
				}
				if (cac_ndev && have_chandef)
					cfg80211_cac_event(cac_ndev, &chandef,
							   NL80211_RADAR_CAC_ABORTED,
							   GFP_ATOMIC, cac_link_id);
				if (have_chandef)
					cfg80211_radar_event(priv->wiphy,
							     &chandef, GFP_ATOMIC);
			} else if (ind_id != 0x332a) {
				dev_dbg(dev, "MAN_IND rx: idx=%u msg_id=0x%04x p0=0x%08x p1=0x%08x\n",
					idx, ind_id, p0, p1);
			}
			/* Return indication descriptor to firmware */
			wav500_ipc_ring_push(priv,
					     WAV500_RING_TYPE_MAN_IND |
					     ((u32)(idx & 0x3ff) << 5));
		} else {
			dev_dbg(dev, "FW ring msg: type=%u idx=%u raw=0x%08x\n",
				type, idx, entry);
		}
	}
	spin_unlock_irqrestore(&priv->ind_lock, flags);
}

/* The firmware stops with MAC_FATAL when the temperature is asked for while the
 * radio is being changed (seen right after CALIBRATE and the start of a scan, and
 * right after REMOVE_VAP). So only a settled radio is asked: an AP running, no
 * scan, channel switch or radar check, no cfg80211 request in progress, and no
 * command that changes anything in the last temp_quiet_ms.
 */
static bool temp_query = true;
module_param(temp_query, bool, 0644);
MODULE_PARM_DESC(temp_query,
		 "Ask the firmware for the card temperature (default on). Off: no reading and no thermal back-off.");
static unsigned int temp_quiet_ms = 5000;
module_param(temp_quiet_ms, uint, 0644);
MODULE_PARM_DESC(temp_quiet_ms,
		 "No temperature query for this long after a command that changes the radio (default 5000)");

/* how long the last reading stands in while the radio cannot be asked */
#define WAV500_TEMP_CACHE_MS	60000

static bool wav500_msg_changes_radio(u16 msg_id)
{
	switch (msg_id) {
	case WAV500_UMI_MAN_GET_MIB_REQ:
	case WAV500_UMI_MAN_GET_TEMPERATURE_REQ:
	case WAV500_UMI_MAN_GET_STATS_TBL:
	case WAV500_UMI_MAN_GET_STATS_DATA:
	case WAV500_UMI_MAN_GET_PHY_STATUS:
	case WAV500_UMI_MAN_POLL_CLIENT_REQ:
	case WAV500_UMI_MAN_PD_THRESH_REQ:
	case WAV500_UMI_DBG_CLI_REQ:
		return false;
	}
	return true;
}

int wav500_ipc_send_man_req(struct wav500_priv *priv, u16 msg_id, u8 vap_idx,
			    const void *req, size_t req_len,
			    void *rsp, size_t rsp_len, unsigned int timeout_ms)
{
	struct wav500_chi *chi = &priv->chi;
	u8 aligned_buf[WAV500_MAN_REQ_PAYLOAD_MAX];
	u32 slot_off, ring_word;
	u16 slot_idx, nslots, k;
	unsigned long deadline, flags;
	u8 type = (msg_id >> 8) & 0xf;
	bool dbg = type == WAV500_RING_TYPE_DBG_REQ;
	int ret = 0;

	if (!READ_ONCE(priv->fw_ready) || !chi->man_req_bdr_cnt)
		return -ENODEV;
	if (dbg && !chi->dbg_req_bdr_cnt)
		return -EOPNOTSUPP;
	if (req_len > WAV500_MAN_REQ_PAYLOAD_MAX ||
	    rsp_len > WAV500_MAN_REQ_PAYLOAD_MAX)
		return -EINVAL;

	mutex_lock(&priv->man_lock);
	if (!READ_ONCE(priv->fw_ready)) {
		mutex_unlock(&priv->man_lock);
		return -ENODEV;
	}
	if ((msg_id == WAV500_UMI_MAN_GET_TEMPERATURE_REQ &&
	     (!READ_ONCE(priv->radio_on) || !READ_ONCE(priv->calibrated) ||
	      !READ_ONCE(priv->cur_freq) || READ_ONCE(priv->scanning))) ||
	    ((msg_id == WAV500_UMI_MAN_SET_ANTENNAS_REQ ||
	      msg_id == WAV500_UMI_MAN_SET_TX_PWR_LIM) &&
	     !READ_ONCE(priv->radio_on))) {
		mutex_unlock(&priv->man_lock);
		return -ENODATA;
	}

	if (msg_id == WAV500_UMI_MAN_GET_TEMPERATURE_REQ &&
	    time_in_range(jiffies, priv->chg_jiffies, priv->chg_jiffies +
			  msecs_to_jiffies(READ_ONCE(temp_quiet_ms)))) {
		mutex_unlock(&priv->man_lock);
		return -ENODATA;
	}

	/* A request that timed out still belongs to the firmware: writing the
	 * next one over it corrupts both, and its late answer would be taken
	 * for the answer to the new one.
	 */
	nslots = dbg ? 1 : min_t(u16, chi->man_req_bdr_cnt,
				 WAV500_MAN_REQ_MAX_SLOTS);
	spin_lock_irqsave(&priv->ind_lock, flags);
	if (dbg) {
		slot_idx = 0;
		k = priv->dbg_slot_busy ? nslots : 0;
		priv->dbg_slot_busy = 1;
	} else {
		for (k = 0; k < nslots; k++) {
			slot_idx = (priv->man_next_slot + k) % nslots;
			if (!test_bit(slot_idx, priv->man_slot_busy))
				break;
		}
	}
	if (!dbg && k < nslots) {
		__set_bit(slot_idx, priv->man_slot_busy);
		priv->man_next_slot = (slot_idx + 1) % nslots;
	}
	spin_unlock_irqrestore(&priv->ind_lock, flags);
	if (k == nslots) {
		dev_warn_ratelimited(&priv->pdev->dev,
				     "UMI id=0x%04x not sent: firmware left %u requests unanswered, reboot if this stays\n",
				     msg_id, nslots);
		mutex_unlock(&priv->man_lock);
		return -EBUSY;
	}

	if (wav500_msg_changes_radio(msg_id))
		priv->chg_jiffies = jiffies;

	slot_off = dbg ? chi->dbg_req_bdr_off :
		   chi->man_req_bdr_off + slot_idx * WAV500_MAN_REQ_SLOT_SIZE;

	/* Write 16-byte BDR header (msg_id in word 1 bits [31:16]) */
	wav500_w32(priv, slot_off + 0x00, 0);
	wav500_w32(priv, slot_off + 0x04, ((u32)msg_id) << 16);
	wav500_w32(priv, slot_off + 0x08, 0);
	wav500_w32(priv, slot_off + 0x0c, 0);

	/* Write 32-bit aligned LE payload */
	memset(aligned_buf, 0, sizeof(aligned_buf));
	if (req && req_len)
		memcpy(aligned_buf, req, req_len);
	wav500_shram_write_bytes(priv, slot_off + WAV500_MAN_REQ_HDR_SIZE,
				 aligned_buf, ALIGN(max_t(size_t, req_len, 4), 4));

	spin_lock_irqsave(&priv->ind_lock, flags);
	reinit_completion(&priv->man_cfm);
	priv->man_pending_idx = slot_idx;
	priv->man_pending_msg_id = msg_id;
	priv->man_err = 0;
	priv->man_pending = true;
	spin_unlock_irqrestore(&priv->ind_lock, flags);

	ring_word = (dbg ? WAV500_RING_TYPE_DBG_REQ : WAV500_RING_TYPE_MAN_REQ) |
		    ((u32)(slot_idx & 0x3ff) << 5) |
		    ((u32)(vap_idx & 0xf) << 15);
	wav500_ipc_ring_push(priv, ring_word);

	/* Wait for IRQ completion, with short polling fallback for bring-up */
	deadline = jiffies + msecs_to_jiffies(timeout_ms);
	while (READ_ONCE(priv->man_pending) && time_before(jiffies, deadline)) {
		if (wait_for_completion_timeout(&priv->man_cfm,
						msecs_to_jiffies(20)))
			break;
		wav500_ipc_poll_rx(priv);
	}

	spin_lock_irqsave(&priv->ind_lock, flags);
	if (priv->man_pending) {
		priv->man_pending = false;
		ret = -ETIMEDOUT;
	} else if (priv->man_err) {
		ret = priv->man_err;
	} else if (rsp && rsp_len) {
		memcpy(rsp, priv->man_cfm_buf, rsp_len);
	}
	spin_unlock_irqrestore(&priv->ind_lock, flags);

	if (ret == -ETIMEDOUT)
		dev_info(&priv->pdev->dev,
			 "UMI TIMEOUT id=0x%04x vap=%u after %ums\n",
			 msg_id, vap_idx, timeout_ms);

	/* the quiet time counts from the firmware's answer */
	if (wav500_msg_changes_radio(msg_id))
		priv->chg_jiffies = jiffies;

	mutex_unlock(&priv->man_lock);
	return ret;
}

int wav500_umi_get_mib(struct wav500_priv *priv, u16 mib_id,
		       u16 *status_out, u8 *val_out, size_t val_len)
{
	u8 req[0x54] = { };
	u8 rsp[0x54] = { };
	u16 st;
	int ret;

	req[0] = mib_id & 0xff;
	req[1] = (mib_id >> 8) & 0xff;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_GET_MIB_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 2000);
	if (ret)
		return ret;

	st = rsp[2] | ((u16)rsp[3] << 8);
	if (status_out)
		*status_out = st;
	if (val_out && val_len)
		memcpy(val_out, rsp + 4, min_t(size_t, val_len, 0x50));
	return 0;
}

int wav500_load_progmodel(struct wav500_priv *priv, const char *filename)
{
	struct device *dev = &priv->pdev->dev;
	const struct firmware *fw;
	size_t pos = 0;
	u32 pm_ver;
	int ret;

	ret = request_firmware(&fw, filename, dev);
	if (ret) {
		dev_err(dev, "missing ProgModel '%s' (%d)\n", filename, ret);
		return ret;
	}
	if (!fw->size || (fw->size & 3)) {
		dev_err(dev, "invalid ProgModel size %zu for '%s'\n",
			fw->size, filename);
		release_firmware(fw);
		return -EINVAL;
	}

	/* Step 1: Prepare firmware for ProgModel download (UMI 0x041b) */
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_PREPARE_PM_REQ, 0,
				      NULL, 0, NULL, 0, 5000);
	if (ret) {
		dev_err(dev, "UMI PREPARE_PM (0x041b) failed: %d\n", ret);
		release_firmware(fw);
		return ret;
	}

	/* Step 2: Stream ProgModel in <=8000-byte chunks to SHRAM+0x14 */
	while (pos < fw->size) {
		size_t chunk = min_t(size_t, fw->size - pos, WAV500_PM_CHUNK_MAX);

		wav500_shram_write_bytes(priv, WAV500_PM_SHRAM_OFF,
					 fw->data + pos, chunk);
		/* Trailing 12-byte zero terminator expected by FW */
		wav500_w32(priv, WAV500_PM_SHRAM_OFF + chunk + 0, 0);
		wav500_w32(priv, WAV500_PM_SHRAM_OFF + chunk + 4, 0);
		wav500_w32(priv, WAV500_PM_SHRAM_OFF + chunk + 8, 0);
		wmb();

		ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_DOWNLOAD_PM_REQ, 0,
					      NULL, 0, NULL, 0, 5000);
		if (ret) {
			dev_err(dev, "UMI DOWNLOAD_PM (0x0402) failed at %zu/%zu: %d\n",
				pos, fw->size, ret);
			release_firmware(fw);
			return ret;
		}
		pos += chunk;
	}

	release_firmware(fw);

	pm_ver = wav500_r32(priv, WAV500_PROGMODEL_VER);
	dev_info(dev, "ProgModel '%s' (%zu B) LOADED! hw_ver=%u (raw=0x%08x)\n",
		 filename, pos, pm_ver & 0xffff, pm_ver);
	return 0;
}

int wav500_load_cal(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	const char *cal_name = priv->radio_idx == 0 ?
		"wav500/cal_wlan0.bin" : "wav500/cal_wlan1.bin";
	const struct firmware *fw;
	size_t off;
	int ret;

	priv->xtal_val = 0x8c;
	priv->rssi_cal_len = 0;
	priv->tpc_struct_size = 0;
	priv->tpc_count = 0;

	ret = request_firmware(&fw, cal_name, dev);
	if (ret) {
		dev_warn(dev, "calibration '%s' not found (%d), keeping current MAC %pM\n",
			 cal_name, ret, priv->mac_addr);
		return ret;
	}

	/* Walk v5 CIS TLV list starting at offset 0x29 */
	for (off = 0x29; off + 2 <= fw->size; ) {
		u8 tag = fw->data[off];
		u8 len = fw->data[off + 1];
		const u8 *val = &fw->data[off + 2];

		if (tag == 0xff || tag == 0x00 || off + 2 + len > fw->size)
			break;

		if (tag == 0x80 && len >= 13) {
			u8 cal_mac[ETH_ALEN];

			priv->hw_type = val[0];
			priv->hw_rev = val[1];
			memcpy(cal_mac, &val[5], ETH_ALEN);
			/*
			 * K3C: both radios' calibration carries the same Lantiq
			 * placeholder (ac:9a:96:..). Keep the per-radio random
			 * address; userspace sets a stable one.
			 */
			if (is_valid_ether_addr(cal_mac) &&
			    !(cal_mac[0] == 0xac && cal_mac[1] == 0x9a &&
			      cal_mac[2] == 0x96)) {
				struct wav500_vif *pvif = READ_ONCE(priv->primary_vif);
				struct net_device *ndev = pvif ? pvif->ndev : NULL;

				/*
				 * Only adopt calibration MAC when the interface is
				 * not yet UP; changing dev_addr mid-start_ap breaks
				 * hostapd's SA check in cfg80211_mlme_mgmt_tx().
				 * Use rtnl_trylock() so we never invert fw_boot_lock/wiphy_lock
				 * against rtnl_lock.
				 */
				if (ndev && netif_running(ndev)) {
					memcpy(priv->mac_addr, ndev->dev_addr, ETH_ALEN);
				} else {
					memcpy(priv->mac_addr, cal_mac, ETH_ALEN);
					memcpy(priv->wiphy->perm_addr,
					       priv->mac_addr, ETH_ALEN);
					if (ndev && rtnl_trylock()) {
						if (!netif_running(ndev))
							eth_hw_addr_set(ndev, priv->mac_addr);
						rtnl_unlock();
					}
				}
			}
		} else if (tag == 0x84 && len >= 2) {
			priv->xtal_val = get_unaligned_le16(val);
		} else if (tag == 0x8b && len <= sizeof(priv->rssi_cal)) {
			memcpy(priv->rssi_cal, val, len);
			priv->rssi_cal_len = len;
		} else if (tag >= 0x87 && tag <= 0x8a && len > 1) {
			/* 0x87/0x8a: 4 antennas, 0x88/0x89: 3 antennas */
			int ant_n = (tag == 0x88 || tag == 0x89) ? 3 : 4;
			u8 ss = val[0];
			size_t p = 1;

			if (ss >= 7 && ss <= 20) {
				priv->tpc_struct_size = ss;
				while (p + 1 + ant_n * ss <= len) {
					u8 ch = val[p++];
					int a;

					for (a = 0; a < ant_n; a++) {
						if (priv->tpc_count < ARRAY_SIZE(priv->tpc_entries)) {
							int idx = priv->tpc_count++;

							priv->tpc_entries[idx].chan = ch;
							priv->tpc_entries[idx].ant = val[p] >> 6;
							priv->tpc_entries[idx].bw = val[p + 1] >> 6;
							memcpy(priv->tpc_entries[idx].raw, &val[p], ss);
						}
						p += ss;
					}
				}
			}
		}
		off += 2 + len;
	}

	dev_info(dev, "loaded '%s' (%zu B): hw_type=0x%02x('%c') hw_rev=0x%02x('%c') xtal=0x%04x rssi=%uB tpc=%u(ss=%u) MAC=%pM\n",
		 cal_name, fw->size, priv->hw_type, priv->hw_type,
		 priv->hw_rev, priv->hw_rev, priv->xtal_val,
		 priv->rssi_cal_len, priv->tpc_count, priv->tpc_struct_size,
		 priv->mac_addr);

	release_firmware(fw);
	return 0;
}

int wav500_umi_send_rssi_cal(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[132] = { };
	int ret;

	if (!priv->rssi_cal_len)
		return 0;

	req[0] = priv->rssi_cal_len;
	memcpy(&req[1], priv->rssi_cal, priv->rssi_cal_len);
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_RSSI_CAL_REQ, 0,
				      req, 1 + priv->rssi_cal_len,
				      NULL, 0, 5000);
	if (ret) {
		dev_err(dev, "UMI SET_RSSI_CAL (0x045b) failed: %d\n", ret);
		return ret;
	}
	dev_info(dev, "UMI SET_RSSI_CAL (0x045b, %u B) cfm: ok\n",
		 priv->rssi_cal_len);
	return 0;
}

int wav500_load_psdb(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	const struct firmware *fw;
	const u8 *d;
	size_t off, blk_off = 0;
	bool found = false;
	u32 nrows = 0, ncols = 0, r;
	u8 target_type = priv->hw_type ? priv->hw_type : (priv->is_5ghz ? 'P' : 'V');
	u8 target_rev = priv->hw_rev ? priv->hw_rev : (priv->is_5ghz ? 'S' : 'C');
	int tables_loaded = 0, ret;

	ret = request_firmware(&fw, "wav500/PSD.bin", dev);
	if (ret) {
		dev_warn(dev, "PSD.bin not found (%d)\n", ret);
		return ret;
	}
	d = fw->data;

	/* Scan 0xaaaa5555 platform blocks to find our (chip_id, hw_type, hw_rev) */
	for (off = 0; off + 20 < fw->size; off += 4) {
		u32 marker = get_unaligned_le32(d + off);
		u32 cid = 0, ht = 0, hr = 0;

		if (marker == 0x66669999)
			break;
		if (marker != 0xaaaa5555)
			continue;

		nrows = get_unaligned_le32(d + off + 4);
		ncols = get_unaligned_le32(d + off + 8);
		if (ncols != 2 || nrows == 0 || nrows > 120 ||
		    off + 12 + nrows * 8 > fw->size)
			continue;

		for (r = 0; r < nrows; r++) {
			u32 k = get_unaligned_le32(d + off + 12 + r * 8);
			u32 v = get_unaligned_le32(d + off + 16 + r * 8);

			if (k == 1)
				cid = v;
			else if (k == 0x0b)
				ht = v;
			else if (k == 0x0c)
				hr = v;
		}
		if (cid == priv->chip_id && ht == target_type && hr == target_rev) {
			blk_off = off;
			found = true;
			break;
		}
	}

	if (!found) {
		dev_err(dev, "PSD.bin: no block for chip=0x%04x type=0x%02x rev=0x%02x\n",
			priv->chip_id, target_type, target_rev);
		release_firmware(fw);
		return -ENOENT;
	}

	/* 1) Send PSDB fields array via UMI 0x0457 ([nrows, ncols, k0, v0, ...]) */
	if (8 + nrows * 8 <= WAV500_MAN_REQ_PAYLOAD_MAX) {
		ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_PSDB_FIELDS_REQ, 0,
					      d + blk_off + 4, 8 + nrows * 8,
					      NULL, 0, 5000);
		if (ret) {
			dev_err(dev, "UMI PSDB_FIELDS (0x0457) failed: %d\n", ret);
			release_firmware(fw);
			return ret;
		}
	}

	/* 2) Send every FW table referenced in the platform block via UMI 0x0458 */
	for (r = 0; r < nrows; r++) {
		u32 key = get_unaligned_le32(d + blk_off + 12 + r * 8);
		u32 toff = get_unaligned_le32(d + blk_off + 16 + r * 8);
		u32 tr, tc, twords;
		u8 req[4];

		if (key < 0x10000 || !toff)
			continue;
		if (toff > fw->size || fw->size - toff < 12)
			continue;
		if (get_unaligned_le32(d + toff) != 0x66669999)
			continue;

		tr = get_unaligned_le32(d + toff + 4);
		tc = get_unaligned_le32(d + toff + 8);
		if (tr > 2000 || tc > 2000)
			continue;
		twords = 2 + tr * tc;
		if (twords > 2000 || (size_t)twords * 4 > fw->size - (size_t)toff - 4)
			continue;

		wav500_shram_write_bytes(priv, WAV500_PM_SHRAM_OFF,
					 d + toff + 4, twords * 4);
		put_unaligned_le32(key, req);
		ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_PSDB_TABLE_REQ, 0,
					      req, sizeof(req), NULL, 0, 5000);
		if (ret) {
			dev_warn(dev, "UMI PSDB_TABLE(0x%08x) failed: %d\n", key, ret);
			continue;
		}
		tables_loaded++;
	}

	release_firmware(fw);
	dev_info(dev, "PSD.bin loaded (blk@0x%zx type='%c' rev='%c'): fields=%u tables=%d\n",
		 blk_off, target_type, target_rev, nrows, tables_loaded);
	return 0;
}

int wav500_umi_data_path_init(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	const u32 ring_bytes = WAV500_DP_RING_SIZE * WAV500_DP_HD_SIZE;
	const u32 bss_ring_bytes = WAV500_BSS_RING_SIZE * WAV500_DP_HD_SIZE;
	u8 req[0x48] = { };
	u8 rsp[0x48] = { };
	int ret;

	if (priv->dp_inited)
		return 0;

	/* SW internal rings mode (mode 0): TX in/out, RX in/out, BSS_TX, BSS_RX */
	put_unaligned_le32((u32)priv->tx_ring.hds_dma,     &req[0x00]);
	put_unaligned_le32(ring_bytes,                     &req[0x04]);
	put_unaligned_le32((u32)priv->tx_ring.hds_dma,     &req[0x08]);
	put_unaligned_le32(ring_bytes,                     &req[0x0c]);
	put_unaligned_le32((u32)priv->rx_ring.hds_dma,     &req[0x10]);
	put_unaligned_le32(ring_bytes,                     &req[0x14]);
	put_unaligned_le32((u32)priv->rx_ring.hds_dma,     &req[0x18]);
	put_unaligned_le32(ring_bytes,                     &req[0x1c]);
	put_unaligned_le32((u32)priv->bss_tx_ring.hds_dma, &req[0x20]);
	put_unaligned_le32(bss_ring_bytes,                 &req[0x24]);
	put_unaligned_le32((u32)priv->bss_rx_ring.hds_dma, &req[0x28]);
	put_unaligned_le32(bss_ring_bytes,                 &req[0x2c]);
	req[0x40] = 0; /* PCI SW internal rings mode */
	req[0x41] = 1;
	req[0x42] = 1;
	req[0x43] = priv->radio_idx;
	req[0x44] = 1; /* rtlog max_nof_streams >= 1 */
	if (wav500_dc_of(priv))
		wav500_dc_init_msg(priv, req);

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_DATA_PATH_INIT, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI DATA_PATH_INIT (0x040e) failed: %d\n", ret);
		return ret;
	}
	priv->dp_inited = true;
	dev_info(dev, "UMI DATA_PATH_INIT (0x040e, dma=%pad) cfm: ok\n",
		 &priv->dp_rings_dma);
	return 0;
}

int wav500_umi_hw_dep_cfg(struct wav500_priv *priv, u32 xtal_val)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[12] = { };
	u8 rsp[12] = { };
	int ret;

	put_unaligned_le32(xtal_val, &req[0]);
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_HW_DEP_CFG_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI HW_DEP_CFG (0x041c) failed: %d\n", ret);
		return ret;
	}
	dev_info(dev, "UMI HW_DEP_CFG (0x041c, xtal=0x%02x) cfm: ok\n", xtal_val);
	return 0;
}

static int wav500_umi_set_mib_raw(struct wav500_priv *priv, u16 mib_id,
				  const u8 *val, size_t len)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[0x54] = { };
	u8 rsp[0x54] = { };
	u16 st;
	int ret;

	put_unaligned_le16(mib_id, &req[0]);
	if (val && len)
		memcpy(&req[4], val, min_t(size_t, len, 0x50));
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_MIB_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI SET_MIB(0x%04x) failed: %d\n", mib_id, ret);
		return ret;
	}
	st = get_unaligned_le16(&rsp[2]);
	dev_info(dev, "UMI SET_MIB(0x%04x) cfm: status=0x%04x\n", mib_id, st);
	return 0;
}

int wav500_umi_pre_activate(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	u8 mib_pre[0x50] = { };
	u8 mib_spec[4] = { 0, 0, 0, 0 };
	u8 req[16] = { };
	u8 rsp[16] = { };
	u16 st;
	int ret;

	if (priv->pre_activated)
		return 0;

	/* Set MIB_PRE_ACTIVATE (0x0109), spectrum mode (0x1202), and IEEE MAC (0x0040) */
	mib_pre[3] = priv->is_5ghz ? 8 : 5; /* 11anac / 11bgn */
	put_unaligned_le32(priv->is_5ghz ? 0x00000ff0 : 0x00000fff, &mib_pre[8]);
	put_unaligned_le32(priv->is_5ghz ? 0x00000150 : 0x0000000f, &mib_pre[12]);
	wav500_umi_set_mib_raw(priv, 0x0109, mib_pre, sizeof(mib_pre));
	wav500_umi_set_mib_raw(priv, 0x1202, mib_spec, 1);
	wav500_umi_set_mib_raw(priv, 0x0040, priv->mac_addr, ETH_ALEN);

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_PRE_ACTIVATE_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI PRE_ACTIVATE (0x0452) failed: %d\n", ret);
		return ret;
	}

	st = rsp[0] | ((u16)rsp[1] << 8);
	dev_info(dev, "UMI PRE_ACTIVATE (0x0452) cfm: status=0x%04x\n", st);
	if (st == 0)
		priv->pre_activated = true;
	return st ? -EIO : 0;
}

int wav500_umi_hdk_config(struct wav500_priv *priv, u8 ch_mode,
			  u32 offline_mask, u32 online_mask)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[24] = { };
	u8 rsp[24] = { };
	size_t cal_sz = priv->chi.cal_size ? priv->chi.cal_size : 131072;
	int ret;

	if (!priv->cal_buf) {
		priv->cal_alloc_len = ALIGN(cal_sz, PAGE_SIZE);
		priv->cal_buf = dma_alloc_coherent(dev, priv->cal_alloc_len,
						   &priv->cal_dma, GFP_KERNEL);
		if (!priv->cal_buf)
			return -ENOMEM;
		memset(priv->cal_buf, 0, priv->cal_alloc_len);
	}

	/* 0x00..0x03: host calibration DMA buffer physical address (LE) */
	put_unaligned_le32((u32)priv->cal_dma, &req[0]);
	/* 0x04: setChannelMode (0=FULL, 1=SKIP_AND_SET) */
	req[4] = ch_mode;
	/* 0x08: max TX antennas (4), 0x09: max RX antennas (4) */
	req[8] = hweight8(priv->ant_mask);
	req[9] = hweight8(priv->ant_mask);
	/* 0x0a..0x0b: EEPROM version (5), 0x0c..0x0d: TPC points */
	req[10] = 5;
	req[11] = 0;
	req[12] = 2;
	req[13] = 2;
	/* 0x0e: band (0 = 5GHz, 1 = 2.4GHz) */
	req[14] = priv->is_5ghz ? 0 : 1;
	put_unaligned_le32(offline_mask, &req[16]);
	put_unaligned_le32(online_mask, &req[20]);

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_HDK_CONFIG_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI HDK_CONFIG (0x0450) failed: %d\n", ret);
		return ret;
	}

	dev_info(dev, "UMI HDK_CONFIG (0x0450, mode=%u band=%u off=0x%x on=0x%x cal_dma=%pad) cfm: status=%02x %02x\n",
		 ch_mode, req[14], offline_mask, online_mask,
		 &priv->cal_dma, rsp[0], rsp[1]);
	priv->hdk_configured = true;
	return 0;
}

int wav500_umi_set_radio_mode(struct wav500_priv *priv, bool enable)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[4] = { enable ? 1 : 0, 0, 0, 0 };
	u8 rsp[4] = { };
	int ret;

	/* no temperature query before the next SET_CHAN: MAC_FATAL */
	if (!enable)
		WRITE_ONCE(priv->cur_freq, 0);

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_RADIO_MODE_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI RADIO_MODE (0x045c, en=%d) failed: %d\n",
			enable, ret);
		return ret;
	}

	dev_info(dev, "UMI RADIO_MODE (0x045c, en=%d) cfm: val=%02x %02x\n",
		 enable, rsp[0], rsp[1]);
	return 0;
}

/*
 * Firmware counterpart of ADD_VAP (UMI ACTIVATE). Without STOP_VAP_TRAFFIC and
 * REMOVE_VAP, VAP_DB_DEL followed by a new VAP_DB_ADD ends in MAC_FATAL
 * (hostapd restart, wifi down/up).
 *
 * This is the only sender of the two messages. vif->vap_activated gates it, so
 * however many callers there are, each activation gets one STOP and one REMOVE.
 */
void wav500_umi_deactivate_vap(struct wav500_priv *priv, u8 vap_id)
{
	static const struct {
		u16 id;
		const char *name;
	} msgs[] = {
		{ WAV500_UMI_MAN_STOP_VAP_TRAFFIC_REQ, "STOP_VAP_TRAFFIC" },
		{ WAV500_UMI_MAN_REMOVE_VAP_REQ, "REMOVE_VAP" },
	};
	struct wav500_vif *vif =
		(vap_id < WAV500_MAX_VAPS) ? priv->vifs[vap_id] : NULL;
	struct device *dev = &priv->pdev->dev;
	bool traffic;
	int i, ret;

	if (!vif || !vif->vap_activated)
		return;
	vif->vap_activated = false;
	/* a client has no beacon; the vendor driver stops its VAP as well */
	traffic = vif->wmm_set &&
		  (vif->beacon_set || wav500_vif_is_client(vif));
	vif->beacon_set = false;
	vif->wmm_set = false;

	/* A failed STOP does not skip REMOVE; dead firmware skips both. */
	for (i = 0; i < ARRAY_SIZE(msgs); i++) {
		u8 req[4] = { 0, 0, vap_id, 0 };	/* u16 status, u8 vap */
		u8 rsp[4] = { };

		if (!READ_ONCE(priv->fw_ready))
			return;
		/* The firmware does not answer a STOP for a VAP that never had
		 * traffic: one that only served a scan or a channel check.
		 */
		if (msgs[i].id == WAV500_UMI_MAN_STOP_VAP_TRAFFIC_REQ && !traffic)
			continue;
		ret = wav500_ipc_send_man_req(priv, msgs[i].id, vap_id,
					      req, sizeof(req),
					      rsp, sizeof(rsp), 5000);
		if (ret) {
			dev_err(dev, "UMI %s(vap=%u) failed: %d\n",
				msgs[i].name, vap_id, ret);
			continue;
		}
		dev_info(dev, "UMI %s(vap=%u) cfm: status=0x%04x\n",
			 msgs[i].name, vap_id, get_unaligned_le16(rsp));
		msleep(50);	/* let queued frames confirm */
	}
}

int wav500_umi_vap_db_op(struct wav500_priv *priv, u8 vap_id, bool add)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[4] = { add ? 1 : 0, vap_id, 0, 0 };
	u8 rsp[4] = { };
	u16 st;
	int ret;

	/* never delete the entry of a VAP that is still activated */
	if (!add)
		wav500_umi_deactivate_vap(priv, vap_id);

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_VAP_DB_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI VAP_DB_%s(vap=%u) failed: %d\n",
			add ? "ADD" : "DEL", vap_id, ret);
		return ret;
	}

	st = rsp[2] | ((u16)rsp[3] << 8);
	dev_info(dev, "UMI VAP_DB_%s(vap=%u) cfm: status=0x%04x\n",
		 add ? "ADD" : "DEL", vap_id, st);
	if (st == 0 && vap_id < WAV500_MAX_VAPS && priv->vifs[vap_id])
		priv->vifs[vap_id]->vap_added = add;
	return st ? -EIO : 0;
}

void wav500_umi_teardown_vap(struct wav500_priv *priv, u8 vap_id)
{
	struct wav500_vif *vif =
		(vap_id < WAV500_MAX_VAPS) ? priv->vifs[vap_id] : NULL;

	wav500_umi_deactivate_vap(priv, vap_id);
	if (!vif)
		return;
	if (vif->vap_added && priv->fw_ready)
		wav500_umi_vap_db_op(priv, vap_id, false);
	vif->vap_added = false;
}

int wav500_umi_calibrate(struct wav500_priv *priv, u8 ch, u8 width)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[0x2c] = { };
	u8 rsp[0x2c] = { };
	u32 status;
	int ret;

	req[8] = ch;
	req[0x28] = 1; /* num_chans = 1 */
	req[0x29] = width;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_CALIBRATE_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 20000);
	if (ret) {
		dev_err(dev, "UMI CALIBRATE(ch=%u w=%u) failed: %d\n",
			ch, width, ret);
		return ret;
	}
	status = get_unaligned_le32(&rsp[4]);
	dev_info(dev, "UMI CALIBRATE(ch=%u w=%u) cfm: status=0x%08x\n",
		 ch, width, status);
	return status ? -EIO : 0;
}

int wav500_umi_set_chan(struct wav500_priv *priv, u32 freq, u8 width,
			u32 center_freq)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[20] = { };
	u8 rsp[20] = { };
	int low_ch, pri_ch;
	u32 bw_half;
	int ret;

	if (!center_freq)
		center_freq = freq;

	bw_half = (width == 4) ? 40 : ((20U << (width & 0x1f)) >> 1);
	low_ch = ieee80211_frequency_to_channel((center_freq + 10) - bw_half);
	pri_ch = ieee80211_frequency_to_channel(freq);
	if (low_ch <= 0 || pri_ch < low_ch || ((pri_ch - low_ch) & 3)) {
		dev_err(dev, "UMI SET_CHAN: bad channel, freq=%u cf1=%u w=%u\n",
			freq, center_freq, width);
		return -EINVAL;
	}

	req[0] = (u8)low_ch;
	req[2] = width;
	req[3] = (u8)((pri_ch - low_ch) >> 2);
	req[14] = 1; /* chan switch type: normal */

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_CHAN_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI SET_CHAN(freq=%u ch=%d w=%u) failed: %d\n",
			freq, pri_ch, width, ret);
		return ret;
	}

	if (rsp[10]) {
		dev_err(dev, "UMI SET_CHAN(freq=%u ch=%d low=%d w=%u) refused: status=%02x %02x\n",
			freq, pri_ch, low_ch, width, rsp[1], rsp[10]);
		return -EIO;
	}

	WRITE_ONCE(priv->cur_freq, freq);
	dev_info(dev, "UMI SET_CHAN(freq=%u ch=%d low=%d w=%u) cfm: status=%02x %02x\n",
		 freq, pri_ch, low_ch, width, rsp[1], rsp[10]);
	return 0;
}

int wav500_umi_enable_radar(struct wav500_priv *priv, bool enable)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[4] = { };
	u8 rsp[8] = { };
	int ret;

	req[0] = enable ? 1 : 0;
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_ENABLE_RADAR_IND_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI ENABLE_RADAR(%d) failed: %d\n", enable, ret);
		return ret;
	}
	priv->radar_enabled = enable;
	dev_info(dev, "UMI ENABLE_RADAR(%d) cfm: status=%02x %02x\n",
		 enable, rsp[0], rsp[1]);
	return 0;
}

/* ACTIVATE with the basic rates of the band; the rest of @req is the caller's */
static int wav500_umi_activate(struct wav500_priv *priv, u8 vap_id, u8 *req,
			       u8 *rsp)
{
	static const u8 basic_5g[] = { 0x0c, 0x18, 0x30 };       /* 6, 12, 24 Mbps */
	static const u8 basic_2g[] = { 0x02, 0x04, 0x0b, 0x16 }; /* 1, 2, 5.5, 11 Mbps */
	const u8 *rates = priv->is_5ghz ? basic_5g : basic_2g;
	size_t rlen = priv->is_5ghz ? sizeof(basic_5g) : sizeof(basic_2g);
	int ret;

	req[10] = vap_id;
	/* 0x0c..0x2b: basic rates in 500kbps units (no 0x80 bit), 0x2c: count */
	memcpy(&req[12], rates, rlen);
	req[44] = (u8)rlen;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_ACTIVATE_REQ, vap_id,
				      req, 63, rsp, 63, 5000);
	if (!ret && vap_id < WAV500_MAX_VAPS && priv->vifs[vap_id])
		priv->vifs[vap_id]->vap_activated = true;
	return ret;
}

int wav500_umi_activate_ap(struct wav500_priv *priv, u8 vap_id,
			   const u8 *bssid, const u8 *ssid, size_t ssid_len,
			   u16 beacon_int)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[64] = { };
	u8 rsp[64] = { };
	u16 st;
	int ret;

	memcpy(&req[0], bssid, ETH_ALEN);
	put_unaligned_le16(beacon_int ? beacon_int : 100, &req[6]); /* beacon_period */
	put_unaligned_le16(2, &req[8]);                             /* dtim_period */
	req[11] = 0; /* AP mode */

	ret = wav500_umi_activate(priv, vap_id, req, rsp);
	if (ret) {
		dev_err(dev, "UMI ACTIVATE_AP(vap=%u) failed: %d\n", vap_id, ret);
		return ret;
	}

	st = rsp[6] | ((u16)rsp[7] << 8);
	dev_info(dev, "UMI ACTIVATE_AP(vap=%u bssid=%pM rates=%u) cfm: bcn_int=%u\n",
		 vap_id, bssid, req[44], st);
	return 0;
}

/*
 * The VAP of a client: its own address, no beacon period and DTIM, mode 3, as
 * the vendor driver sends it (NOTES-wireless-uplink.md).
 */
int wav500_umi_activate_sta(struct wav500_priv *priv, u8 vap_id, const u8 *mac)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[64] = { };
	u8 rsp[64] = { };
	int ret;

	memcpy(&req[0], mac, ETH_ALEN);
	req[11] = 3; /* station */

	ret = wav500_umi_activate(priv, vap_id, req, rsp);
	if (ret) {
		dev_err(dev, "UMI ACTIVATE_STA(vap=%u) failed: %d\n", vap_id, ret);
		return ret;
	}
	dev_info(dev, "UMI ACTIVATE_STA(vap=%u %pM) done\n", vap_id, mac);
	return 0;
}

/*
 * Beamforming mode of the radio. Only sent when the AP offers to beamform
 * (hostapd's vht_capab); without it the firmware is left as it boots. A failure
 * is logged and the AP starts without it.
 */
void wav500_umi_set_bf_auto(struct wav500_priv *priv, u8 vap_id)
{
	u8 req[4] = { WAV500_UMI_BF_MODE_AUTO };
	u8 rsp[4] = { };
	int ret;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_BF_MODE_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	dev_info(&priv->pdev->dev, "UMI BF_MODE auto: ret=%d status=%u\n",
		 ret, rsp[1]);
}

#ifdef WAV500_DC
/* probe79, from the diagnostic build: 256-QAM on 2.4 GHz (a vendor extension) */
static bool vht_2g;
module_param_named(vht_2g, vht_2g, bool, 0644);
MODULE_PARM_DESC(vht_2g,
		 "Offer VHT MCS (256-QAM) to the firmware on 2.4 GHz, read when the access point starts; hostapd needs vendor_vht (N)");
#else
#define vht_2g	false
#endif

/*
 * How long a frame the firmware may make by packing several into one (A-MSDU).
 * For an HT station it keeps to 3839 or 4095, but once it has found out by trial
 * that the station understands 256-QAM (its "QAMplus", on by itself) it goes up
 * to its general limit of 11454, more than the station said it takes. The stock
 * driver sets that limit to 3072, two full frames, on every start.
 */
static uint max_mpdu_2g = 3072;
module_param(max_mpdu_2g, uint, 0644);
MODULE_PARM_DESC(max_mpdu_2g,
		 "Longest frame in bytes on 2.4 GHz, read when an access point starts (3072)");

void wav500_umi_set_max_mpdu(struct wav500_priv *priv)
{
	u32 len = clamp(READ_ONCE(max_mpdu_2g), 2304U, 11454U);
	u8 req[4] = { };
	u8 rsp[4] = { };
	int ret;

	/* no QAMplus on 5 GHz: there the stations' own limits hold */
	if (priv->is_5ghz)
		return;
	put_unaligned_le32(len, req);
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_MAX_MPDU_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret)
		dev_warn(&priv->pdev->dev, "UMI MAX_MPDU(%u) failed: %d\n",
			 len, ret);
	else
		dev_info(&priv->pdev->dev, "UMI MAX_MPDU(%u) cfm: ok\n", len);
}

/*
 * Ask before a burst (RTS) and send it only when the station answers. A phone
 * shares its 2.4 GHz antenna with Bluetooth and is deaf to Wi-Fi for moments: with
 * no protection a fifth to a third of the bursts to an iPhone got no answer, and
 * the firmware took that for a bad link and went down to the lowest rates. With RTS
 * only the short question is lost.
 */
static uint protection_2g = 2;
module_param(protection_2g, uint, 0644);
MODULE_PARM_DESC(protection_2g,
		 "2.4 GHz: 0 none, 1 not forced, 2 RTS/CTS before each burst, read when an access point starts (2)");

int wav500_umi_set_bss(struct wav500_priv *priv, u8 vap_id)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[0x38] = { };
	u8 rsp[0x38] = { };
	static const u8 basic_5g[] = { 0x0c, 0x18, 0x30 };
	static const u8 basic_2g[] = { 0x02, 0x04, 0x0b, 0x16 };
	int ret;

	req[0] = vap_id;
	/* protection_mode; none on 5 GHz, where there is no Bluetooth */
	req[1] = priv->is_5ghz ? 0 : min(READ_ONCE(protection_2g), 2U);
	req[2] = 1; /* short_slot = 1 */
	/* 0x03..0x22: basic rates in 500kbps units (no 0x80 bit), 0x23: count */
	if (priv->is_5ghz) {
		memcpy(&req[3], basic_5g, sizeof(basic_5g));
		req[0x23] = sizeof(basic_5g);
	} else {
		memcpy(&req[3], basic_2g, sizeof(basic_2g));
		req[0x23] = sizeof(basic_2g);
	}
	/* HT MCS 0..31 (4x4) */
	req[0x24] = 0xff;
	req[0x25] = 0xff;
	req[0x26] = 0xff;
	req[0x27] = hweight8(priv->ant_mask) > 3 ? 0xff : 0;
	/* VHT MCS 0..9 on 4 streams */
	if (priv->is_5ghz || vht_2g) {
		req[0x2e] = hweight8(priv->ant_mask) > 3 ? 0xaa : 0xea;
		req[0x2f] = 0xff;
	}
	req[0x37] = 1; /* short_preamble */

	wav500_umi_hexdump(priv, "SET_BSS", req, sizeof(req));

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_BSS_SET_BSS_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI SET_BSS(vap=%u) failed: %d\n", vap_id, ret);
		return ret;
	}
	dev_info(dev, "UMI SET_BSS(vap=%u) cfm: ok\n", vap_id);
	return 0;
}

/*
 * The last two bytes of SET_TPC_CFG. The second one is the vendor setting 0x0e,
 * open or closed loop power control; which value means which is not proven.
 *   0x0001  what this driver has always sent
 *   0x0000  the Blue Cave driver since 2026-12 ("closed loop")
 *   0x0100  the vendor driver of the K3C
 * It is taken with the next limit: "iw phy <phy> set txpower ..." or wifi up.
 */
static uint tpc_cfg = 0x0001;
module_param(tpc_cfg, uint, 0644);
MODULE_PARM_DESC(tpc_cfg,
		 "Power control mode, two bytes of SET_TPC_CFG (default 0x0001; vendor 0x0100; Blue Cave 0x0000)");

int wav500_umi_set_tpc_config(struct wav500_priv *priv, int max_pwr_dbm)
{
	u16 mode = READ_ONCE(tpc_cfg) & 0x0101;
	struct device *dev = &priv->pdev->dev;
	u8 req[0x18] = { };
	u8 rsp[0x18] = { };
	u16 lim;
	int i, ret;

	max_pwr_dbm = clamp(max_pwr_dbm, 1, WAV500_TXPOWER_MAX);
	lim = (u16)(max_pwr_dbm * 8);

	/* 10 power limit entries in 1/8 dBm (e.g. 160 = 20 dBm, 184 = 23 dBm) */
	for (i = 0; i < 10; i++)
		put_unaligned_le16(lim, &req[i * 2]);
	req[20] = mode >> 8;
	req[21] = mode & 0xff;
	req[22] = 0xff;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_TPC_CFG_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI SET_TPC_CFG (0x044f) failed: %d\n", ret);
		return ret;
	}
	priv->cur_txpower_dbm = max_pwr_dbm;
	dev_info(dev, "UMI SET_TPC_CFG (0x044f, %ddBm, mode %04x) cfm: ok\n",
		 max_pwr_dbm, mode);
	return 0;
}

int wav500_umi_set_antennas(struct wav500_priv *priv, u8 tx_mask, u8 rx_mask)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[4] = { tx_mask, rx_mask, 0, 0 };
	u8 rsp[4] = { };
	int ret;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_ANTENNAS_REQ, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_warn(dev, "UMI SET_ANTENNAS(0x%02x/0x%02x) failed: %d\n",
			 tx_mask, rx_mask, ret);
		return ret;
	}
	priv->cur_tx_ant = tx_mask;
	priv->cur_rx_ant = rx_mask;
	dev_dbg(dev, "UMI SET_ANTENNAS(tx=0x%02x rx=0x%02x) cfm: st=%u\n",
		tx_mask, rx_mask, rsp[2]);
	return 0;
}

int wav500_umi_get_temperature(struct wav500_priv *priv, s32 temps[3])
{
	__le32 req[4] = { 0, 0, 0, 0 };
	__le32 rsp[4] = { 0, 0, 0, 0 };
	int ret = -ENODATA, i;

	/* WAV500 FW requires radio_on (SET_RADIO_MODE=1 + CALIBRATE) before
	 * UMI 0x042c; querying while radio is off or uncalibrated triggers MAC_FATAL.
	 */
	if (!READ_ONCE(temp_query) || !READ_ONCE(priv->fw_ready) ||
	    !READ_ONCE(priv->radio_on) || !READ_ONCE(priv->calibrated))
		return -ENODATA;

	/* Every cfg80211 request and wiphy work item holds this mutex, so while
	 * it is ours none of their command sequences is half done. It is not
	 * waited for: a busy radio is not asked.
	 */
	if (mutex_trylock(&priv->wiphy->mtx)) {
		if (wav500_cfg_radio_settled(priv) ||
		    wav500_sta_radio_settled(priv))
			ret = wav500_ipc_send_man_req(priv,
					WAV500_UMI_MAN_GET_TEMPERATURE_REQ,
					0, req, sizeof(req), rsp, sizeof(rsp),
					5000);
		if (!ret && !READ_ONCE(priv->fw_ready))
			ret = -ENODATA;
		if (!ret) {
			for (i = 0; i < 3; i++)
				WRITE_ONCE(priv->temp_cache[i],
					   (s32)le32_to_cpu(rsp[i]));
			WRITE_ONCE(priv->temp_jiffies, jiffies);
			WRITE_ONCE(priv->temp_valid, true);
		}
		mutex_unlock(&priv->wiphy->mtx);
	}

	/* busy or just changed: the last reading, for a while. A real error
	 * (time-out, dead firmware) is passed on.
	 */
	if (ret && (ret != -ENODATA || !READ_ONCE(priv->temp_valid) ||
		    time_after(jiffies, READ_ONCE(priv->temp_jiffies) +
			       msecs_to_jiffies(WAV500_TEMP_CACHE_MS))))
		return ret;
	for (i = 0; i < 3; i++)
		temps[i] = READ_ONCE(priv->temp_cache[i]);
	return 0;
}

int wav500_umi_set_tx_power_offset(struct wav500_priv *priv, u8 offset)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[4] = { offset, 0, 0, 0 };
	u8 rsp[4] = { };
	int ret;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_TX_PWR_LIM, 0,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_warn(dev, "UMI SET_TX_PWR_LIM(%u) failed: %d\n", offset, ret);
		return ret;
	}
	dev_info(dev, "UMI SET_TX_PWR_LIM(offset=%u) cfm: ok\n", offset);
	return 0;
}

int wav500_umi_set_tpc_gen5(struct wav500_priv *priv, u8 target_ch)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[0x94];
	u8 rsp[0x94];
	int ant, bw, i, ret, last_slots = 0;

	if (!priv->tpc_count || !priv->tpc_struct_size)
		return 0;

	for (ant = 0; ant < 4; ant++) {
		int slot = 0;

		if (!(priv->ant_mask & BIT(ant)))
			continue;

		memset(req, 0, sizeof(req));
		memset(rsp, 0, sizeof(rsp));
		req[0] = (u8)ant;
		req[1] = priv->tpc_struct_size;

		for (bw = 0; bw < 3; bw++) {
			int lo = -1, hi = -1;

			for (i = 0; i < priv->tpc_count; i++) {
				u8 c;

				if (priv->tpc_entries[i].ant != ant ||
				    priv->tpc_entries[i].bw != bw)
					continue;
				c = priv->tpc_entries[i].chan;
				if (c <= target_ch) {
					if (lo < 0 || c > priv->tpc_entries[lo].chan)
						lo = i;
				}
				if (c >= target_ch) {
					if (hi < 0 || c < priv->tpc_entries[hi].chan)
						hi = i;
				}
			}
			if (lo >= 0 && slot < 6) {
				u8 *dst = &req[4 + slot * 24];

				dst[0] = priv->tpc_entries[lo].chan;
				memcpy(&dst[1], priv->tpc_entries[lo].raw,
				       priv->tpc_struct_size);
				slot++;
			}
			if (hi >= 0 && hi != lo && slot < 6) {
				u8 *dst = &req[4 + slot * 24];

				dst[0] = priv->tpc_entries[hi].chan;
				memcpy(&dst[1], priv->tpc_entries[hi].raw,
				       priv->tpc_struct_size);
				slot++;
			}
		}
		last_slots = slot;

		ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_TPC_REQ, 0,
					      req, sizeof(req), rsp, sizeof(rsp), 5000);
		if (ret) {
			dev_err(dev, "UMI SET_TPC_GEN5(ant=%d) failed: %d\n", ant, ret);
			return ret;
		}
	}
	dev_info(dev, "UMI SET_TPC_GEN5(ch=%u ss=%u slots=%d ant=0..3) cfm: ok\n",
		 target_ch, priv->tpc_struct_size, last_slots);
	return 0;
}

int wav500_umi_set_tpc_default(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[0x94];
	u8 rsp[0x94];
	int ant, ret;

	for (ant = 0; ant < 4; ant++) {
		memset(req, 0, sizeof(req));
		memset(rsp, 0, sizeof(rsp));
		req[0] = (u8)ant;
		req[1] = 0x18; /* TPC frequency / valid flag */
		/* Moderate safe bring-up max power (120 = 15.0 dBm in 1/8 dBm units) */
		req[4] = 120;
		req[5] = 120;
		req[6] = 120;
		req[7] = 120;
		ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_TPC_REQ, 0,
					      req, sizeof(req), rsp, sizeof(rsp), 5000);
		if (ret) {
			dev_warn(dev, "UMI SET_TPC(ant=%d) failed: %d\n", ant, ret);
			return ret;
		}
	}
	dev_info(dev, "UMI SET_TPC(ant=0..3) cfm: ok\n");
	return 0;
}

int wav500_umi_set_beacon(struct wav500_priv *priv, u8 vap_id,
			  const u8 *head, size_t head_len,
			  const u8 *tail, size_t tail_len)
{
	struct device *dev = &priv->pdev->dev;
	struct wav500_vif *vif;
	size_t total = head_len + tail_len;
	u8 req[16] = { };
	u8 rsp[16] = { };
	int ret;

	if (!head || !head_len || total > 1024 || vap_id >= WAV500_MAX_VAPS)
		return -EINVAL;

	vif = priv->vifs[vap_id];
	if (!vif)
		return -ENODEV;

	if (!vif->beacon_buf) {
		vif->beacon_alloc_len = 1024;
		vif->beacon_buf = dma_alloc_coherent(dev, vif->beacon_alloc_len,
						     &vif->beacon_dma, GFP_KERNEL);
		if (!vif->beacon_buf)
			return -ENOMEM;
	}

	memcpy(vif->beacon_buf, head, head_len);
	if (tail && tail_len)
		memcpy((u8 *)vif->beacon_buf + head_len, tail, tail_len);
	wmb();

	{
		size_t after_tim1 = 0, after_tim2 = 0, after_tim3 = 0;
		const u8 *p = tail;
		const u8 *end = tail ? tail + tail_len : NULL;

		while (p && p + 2 <= end) {
			u8 eid = p[0];
			size_t elen = (size_t)p[1] + 2;

			if (p + elen > end)
				break;
			switch (eid) {
			case 7: case 8: case 9: case 32:
				after_tim1 += elen;
				break;
			case 35: case 40: case 41: case 42: case 48: case 50:
				after_tim2 += elen;
				break;
			default:
				after_tim3 += elen;
				break;
			}
			p += elen;
		}
		put_unaligned_le32((u32)vif->beacon_dma, &req[0]);
		put_unaligned_le16((u16)head_len, &req[4]);
		put_unaligned_le16((u16)after_tim1, &req[6]);
		put_unaligned_le16((u16)after_tim2, &req[8]);
		put_unaligned_le16((u16)after_tim3, &req[10]);
	}
	req[12] = vap_id;
	req[13] = 0;
	req[14] = 0;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_BEACON_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI SET_BEACON(vap=%u) failed: %d\n", vap_id, ret);
		return ret;
	}

	dev_dbg(dev, "UMI SET_BEACON(vap=%u dma=%pad len=%zu+%zu) cfm: status=%u\n",
		vap_id, &vif->beacon_dma, head_len, tail_len, rsp[13]);
	if (rsp[13])
		return -EIO;
	vif->beacon_set = true;
	return 0;
}

static void wav500_check_inbound_dma(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	dma_addr_t dma;
	u32 *buf;
	u8 req[8] = { };
	u8 rsp[8] = { };
	int ret;

	buf = dma_alloc_coherent(dev, 4096, &dma, GFP_KERNEL);
	if (!buf)
		return;
	buf[0] = 0xdeadbeef;
	buf[1] = 0xcafebabe;
	buf[2] = 0x12345678;
	buf[3] = 0x87654321;
	wmb();

	put_unaligned_le32((u32)dma, &req[0]);
	put_unaligned_le16(256, &req[4]);
	req[6] = 0;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_GET_STATS_TBL, 0,
				      req, 7, rsp, 7, 5000);
	rmb();
	dev_info(dev,
		 "INBOUND DMA TEST (0x042e dma=%pad ret=%d st=%u): buf[0..3]=%08x %08x %08x %08x\n",
		 &dma, ret, rsp[6], buf[0], buf[1], buf[2], buf[3]);
	dma_free_coherent(dev, 4096, buf, dma);
}

int wav500_umi_set_wmm_default(struct wav500_priv *priv, u8 vap_id)
{
	struct device *dev = &priv->pdev->dev;
	/* UMI_SET_WMM_PARAMETERS: vap id, status, then per AC (BE, BK, VI, VO)
	 * le16 cwmin, le16 cwmax, le16 txop, u8 aifsn, u8 acm
	 */
	static const u8 ac_cwmin[4] = { 4, 4, 3, 2 };
	static const u8 ac_cwmax[4] = { 6, 10, 4, 3 };
	static const u8 ac_aifs[4]  = { 3, 7, 1, 1 };
	static const u16 ac_txop[4] = { 0, 0, 94, 47 };
	/* a client waits longer than an access point (802.11 table 9-155) */
	static const u8 sta_cwmax[4] = { 10, 10, 4, 3 };
	static const u8 sta_aifs[4] = { 3, 7, 2, 2 };
	bool client = wav500_vap_is_client(priv, vap_id);
	u8 req[0x22] = { };
	u8 rsp[0x22] = { };
	int i, ret;

	req[0] = vap_id;
	for (i = 0; i < 4; i++) {
		u8 *p = &req[2 + i * 8];

		put_unaligned_le16((1U << ac_cwmin[i]) - 1, &p[0]);
		put_unaligned_le16((1U << (client ? sta_cwmax[i] :
						    ac_cwmax[i])) - 1, &p[2]);
		put_unaligned_le16(ac_txop[i], &p[4]);
		p[6] = client ? sta_aifs[i] : ac_aifs[i];
		p[7] = 0;
	}
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_WMM_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret)
		dev_warn(dev, "UMI SET_WMM (0x040a) failed: %d\n", ret);
	else
		dev_info(dev, "UMI SET_WMM (0x040a) cfm: ok\n");
	/* unanswered: it may have been applied, so teardown sends the STOP */
	if ((!ret || ret == -ETIMEDOUT) && vap_id < WAV500_MAX_VAPS &&
	    priv->vifs[vap_id])
		priv->vifs[vap_id]->wmm_set = true;
	return ret;
}

#define WAV500_STATS_MAX	SZ_32K

void wav500_stats_init(struct wav500_priv *priv)
{
	mutex_init(&priv->stats_lock);
}

/* Filled by WAV500_UMI_MAN_GET_PHY_STATUS, little endian */
struct wav500_phy_status {
	u8 noise[4];
	u8 gain[4];
	__le16 load;
	u8 reserved[2];
	struct {
		s8 rssi[4];	/* dBm + WAV500_RSSI_OFFSET, one per antenna */
		__le16 rate;	/* of the last frame, 100 kbit/s */
		s8 max_rssi;
		u8 reserved;
	} sta[WAV500_MAX_SID];
} __packed;

/* Where the rates for sending are in the statistics of the one firmware this
 * was read from: [station][bandwidth], but the bandwidth itself [station].
 */
#define WAV500_STATS_SIZE	20092
#define WAV500_STATS_MODE	11532
#define WAV500_STATS_SGI	14220
#define WAV500_STATS_BW		14732
#define WAV500_STATS_NSS	15372
#define WAV500_STATS_MCS	16140

enum { WAV500_MODE_AG, WAV500_MODE_B, WAV500_MODE_HT, WAV500_MODE_VHT };

/* Sends one request that makes the firmware write @sz bytes to stats_buf. */
static int wav500_stats_fetch(struct wav500_priv *priv, u16 msg, u16 sz)
{
	bool phy = msg == WAV500_UMI_MAN_GET_PHY_STATUS;
	u8 req[8] = { };
	u8 rsp[8] = { };
	size_t len = phy ? 8 : 7;
	int ret;

	lockdep_assert_held(&priv->stats_lock);
	if (sz < 4 || sz > WAV500_STATS_MAX)
		return -EOPNOTSUPP;
	if (!priv->stats_buf)
		priv->stats_buf = dmam_alloc_coherent(&priv->pdev->dev,
						      WAV500_STATS_MAX,
						      &priv->stats_dma,
						      GFP_KERNEL);
	if (!priv->stats_buf)
		return -ENOMEM;

	put_unaligned_le32((u32)priv->stats_dma, &req[0]);
	put_unaligned_le16(sz, &req[4]);
	ret = wav500_ipc_send_man_req(priv, msg, 0, req, len, rsp, len, 1000);
	if (ret)
		return ret;
	/* the PHY request has no status, there these are bytes of the size */
	if (!phy && rsp[6])
		return -EIO;
	rmb();

	return 0;
}

/* The statistics of the firmware, or with @layout the table that says what is
 * where in them. Returns the number of bytes copied.
 */
int wav500_umi_get_stats(struct wav500_priv *priv, bool layout, void *out,
			 size_t len)
{
	u16 sz = layout ? priv->chi.stats_table_size : priv->chi.stats_data_size;
	int ret;

	guard(mutex)(&priv->stats_lock);
	ret = wav500_stats_fetch(priv, layout ? WAV500_UMI_MAN_GET_STATS_TBL :
				 WAV500_UMI_MAN_GET_STATS_DATA, sz);
	if (ret)
		return ret;
	len = min_t(size_t, len, sz);
	memcpy(out, priv->stats_buf, len);

	return len;
}

static struct rate_info wav500_rate(u8 mode, u8 bw, bool sgi, u8 mcs, u8 nss)
{
	static const u16 ag[] = { 60, 90, 120, 180, 240, 360, 480, 540 };
	static const u8 bws[] = {
		RATE_INFO_BW_20, RATE_INFO_BW_40, RATE_INFO_BW_80,
	};
	struct rate_info r = { };

	if (bw >= ARRAY_SIZE(bws) || nss > 4)
		return r;
	nss = nss ?: 1;
	if (mode == WAV500_MODE_AG && mcs < ARRAY_SIZE(ag)) {
		r.legacy = ag[mcs];
	} else if (mode == WAV500_MODE_HT && mcs < 32) {
		/* with two streams the firmware says 8 to 15, as the standard does */
		r.flags = RATE_INFO_FLAGS_MCS;
		r.mcs = mcs < 8 ? mcs + 8 * (nss - 1) : mcs;
	} else if (mode == WAV500_MODE_VHT && mcs < 10) {
		r.flags = RATE_INFO_FLAGS_VHT_MCS;
		r.mcs = mcs;
		r.nss = nss;
	} else {
		return r;
	}
	r.bw = bws[bw];
	if (r.flags && sgi)
		r.flags |= RATE_INFO_FLAGS_SHORT_GI;

	return r;
}

/* Ask the firmware for signal and rates of all stations, at most once a
 * second. Under DirectConnect no frame passes here that would tell them.
 */
void wav500_sta_link_update(struct wav500_priv *priv)
{
	const struct wav500_phy_status *phy;
	const u8 *st;
	int i;

	if (!READ_ONCE(priv->radio_on) || !READ_ONCE(priv->calibrated) ||
	    READ_ONCE(priv->scanning))
		return;

	guard(mutex)(&priv->stats_lock);
	if (priv->link_time && time_before(jiffies, priv->link_time + HZ))
		return;
	priv->link_time = jiffies ?: 1;

	if (wav500_stats_fetch(priv, WAV500_UMI_MAN_GET_PHY_STATUS,
			       sizeof(*phy)))
		return;
	phy = priv->stats_buf;
	scoped_guard(spinlock_irqsave, &priv->sta_lock) {
		for (i = 0; i < WAV500_MAX_STAS; i++) {
			struct wav500_sta_entry *s = &priv->stas[i];
			int a, max = -128;

			if (!s->used || s->sid >= WAV500_MAX_SID)
				continue;
			for (a = 0; a < 4; a++) {
				int v = phy->sta[s->sid].rssi[a];

				v = v > 0 ? v - WAV500_RSSI_OFFSET : -128;
				s->ant_rssi[a] = v;
				max = max(max, v);
			}
			if (max > -128)
				WRITE_ONCE(s->last_rssi, max);
			/* a plain number: no mode, width or streams with it */
			s->rx_rate = (struct rate_info) {
				.legacy = le16_to_cpu(phy->sta[s->sid].rate),
			};
		}
	}

	if (priv->chi.stats_data_size != WAV500_STATS_SIZE ||
	    wav500_stats_fetch(priv, WAV500_UMI_MAN_GET_STATS_DATA,
			       WAV500_STATS_SIZE))
		return;
	st = priv->stats_buf;
	guard(spinlock_irqsave)(&priv->sta_lock);
	for (i = 0; i < WAV500_MAX_STAS; i++) {
		struct wav500_sta_entry *s = &priv->stas[i];
		u8 bw;
		int k;

		if (!s->used || s->sid >= WAV500_MAX_SID)
			continue;
		bw = st[WAV500_STATS_BW + s->sid];
		if (bw > 2)
			continue;
		k = 3 * s->sid + bw;
		s->tx_rate = wav500_rate(st[WAV500_STATS_MODE + k], bw,
					 st[WAV500_STATS_SGI + k],
					 st[WAV500_STATS_MCS + k],
					 st[WAV500_STATS_NSS + k]);
	}
}

static ssize_t wav500_phy_status_read(struct file *file, char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct wav500_priv *priv = file->private_data;
	int ret;

	guard(mutex)(&priv->stats_lock);
	ret = wav500_stats_fetch(priv, WAV500_UMI_MAN_GET_PHY_STATUS,
				 sizeof(struct wav500_phy_status));
	if (ret)
		return ret;

	return simple_read_from_buffer(ubuf, count, ppos, priv->stats_buf,
				       sizeof(struct wav500_phy_status));
}

static const struct file_operations wav500_phy_status_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = wav500_phy_status_read,
};

static ssize_t wav500_stats_read(struct file *file, char __user *ubuf,
				 size_t count, loff_t *ppos, bool layout)
{
	struct wav500_priv *priv = file->private_data;
	void *buf = kvmalloc(WAV500_STATS_MAX, GFP_KERNEL);
	ssize_t ret;

	if (!buf)
		return -ENOMEM;
	ret = wav500_umi_get_stats(priv, layout, buf, WAV500_STATS_MAX);
	if (ret > 0)
		ret = simple_read_from_buffer(ubuf, count, ppos, buf, ret);
	kvfree(buf);

	return ret;
}

static ssize_t wav500_stats_data_read(struct file *file, char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	return wav500_stats_read(file, ubuf, count, ppos, false);
}

static ssize_t wav500_stats_layout_read(struct file *file, char __user *ubuf,
					size_t count, loff_t *ppos)
{
	return wav500_stats_read(file, ubuf, count, ppos, true);
}

static const struct file_operations wav500_stats_data_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = wav500_stats_data_read,
};

static const struct file_operations wav500_stats_layout_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = wav500_stats_layout_read,
};

/* Raw, read with one large block: dd bs=32k. Goes away with the wiphy. */
void wav500_stats_debugfs(struct wav500_priv *priv)
{
	debugfs_create_file("fw_stats", 0400, priv->wiphy->debugfsdir, priv,
			    &wav500_stats_data_fops);
	debugfs_create_file("fw_stats_layout", 0400, priv->wiphy->debugfsdir,
			    priv, &wav500_stats_layout_fops);
	debugfs_create_file("fw_phy_status", 0400, priv->wiphy->debugfsdir,
			    priv, &wav500_phy_status_fops);
}

static void wav500_check_beacon_stats(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	u16 sz = priv->chi.stats_data_size;
	size_t alloc_sz;
	dma_addr_t dma;
	u32 *buf, *snap;
	u8 req[8] = { };
	u8 rsp[8] = { };
	int i, diffs = 0, ret;

	if (sz < 4 || sz > SZ_32K || (sz & 3))
		return;
	alloc_sz = ALIGN(sz, PAGE_SIZE);
	buf = dma_alloc_coherent(dev, alloc_sz, &dma, GFP_KERNEL);
	snap = kmalloc(sz, GFP_KERNEL);
	if (!buf || !snap) {
		kfree(snap);
		if (buf)
			dma_free_coherent(dev, alloc_sz, buf, dma);
		return;
	}
	memset(buf, 0, sz);
	wmb();

	put_unaligned_le32((u32)dma, &req[0]);
	put_unaligned_le16(sz, &req[4]);
	req[6] = 0;
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_GET_STATS_DATA, 0,
				      req, 7, rsp, 7, 5000);
	rmb();
	memcpy(snap, buf, sz);

	msleep(600);

	req[6] = 0;
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_GET_STATS_DATA, 0,
				      req, 7, rsp, 7, 5000);
	rmb();
	for (i = 0; i < sz / 4 && diffs < 16; i++) {
		u32 v0 = le32_to_cpu((__le32)snap[i]);
		u32 v1 = le32_to_cpu((__le32)buf[i]);

		if (v0 != v1) {
			dev_info(dev, "STATS_DELTA off=0x%04x: %u -> %u (+%u)\n",
				 i * 4, v0, v1, v1 - v0);
			diffs++;
		}
	}
	if (!diffs)
		dev_info(dev, "STATS_DELTA: no counters changed in 600ms (sz=%u ret=%d st=%u)\n",
			 sz, ret, rsp[6]);

	/* Also fetch 0x042e stats schema table to dump live 1-byte RF/TX-power fields */
	if (priv->chi.stats_table_size && priv->chi.stats_table_size <= 4096) {
		dma_addr_t tdma;
		u8 *tbuf = dma_alloc_coherent(dev, 4096, &tdma, GFP_KERNEL);

		if (tbuf) {
			u8 treq[8] = { }, trsp[8] = { };
			u8 *db = (u8 *)buf;
			int nent = priv->chi.stats_table_size / 8;
			int printed = 0;

			memset(tbuf, 0, priv->chi.stats_table_size);
			wmb();
			put_unaligned_le32((u32)tdma, &treq[0]);
			put_unaligned_le16(priv->chi.stats_table_size, &treq[4]);
			if (!wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_GET_STATS_TBL, 0,
						     treq, 7, trsp, 7, 5000)) {
				rmb();
				for (i = 0; i < nent && printed < 20; i++) {
					u16 w0 = (u16)(tbuf[i * 8] << 8) | tbuf[i * 8 + 1];
					u16 off = (u16)(tbuf[i * 8 + 4] << 8) | tbuf[i * 8 + 5];
					u8 cnt = tbuf[i * 8 + 6];
					u8 usz = (w0 & 0x7fff) >> 12;
					u8 typ = (w0 & 0x0fff) >> 8;

					if (usz == 1 && off + 4 <= sz &&
					    (cnt == 4 || cnt == 1 || cnt == 0)) {
						dev_info(dev,
							 "RF_STAT[%d] typ=%u cnt=%u off=0x%04x: %02x %02x %02x %02x\n",
							 i, typ, cnt, off,
							 db[off], db[off + 1],
							 db[off + 2], db[off + 3]);
						printed++;
					}
				}
			}
			dma_free_coherent(dev, 4096, tbuf, tdma);
		}
	}

	kfree(snap);
	dma_free_coherent(dev, alloc_sz, buf, dma);
}

int wav500_start_test_ap(struct wav500_priv *priv, int mode)
{
	struct device *dev = &priv->pdev->dev;
	const char *ssid = priv->is_5ghz ? "OpenWrt-BlueCave-5G" : "OpenWrt-BlueCave-2G";
	size_t slen = strlen(ssid);
	u32 freq = priv->is_5ghz ? 5180 : 2437;
	u8 ch = priv->is_5ghz ? 36 : 6;
	u8 bcn[128] = { };
	size_t pos = 0;
	bool added_vap = false;
	bool activated_vap = false;
	bool turned_radio_on = false;
	int v, ret;

	if (!priv->fw_ready)
		return -ENODEV;

	/*
	 * test_ap is a cold bring-up helper that runs HDK_CONFIG + RADIO_MODE +
	 * CALIBRATE. Re-entering it once the firmware has already been
	 * pre-activated/calibrated or while any AP/scan/CAC/CSA is active
	 * trips MAC_FATAL (CALIBRATE failed: -5) and permanently wedges the
	 * radio until reboot.
	 */
	if (priv->pre_activated || priv->hdk_configured || priv->calibrated ||
	    priv->radio_on || priv->scanning || priv->cac_active ||
	    priv->csa_active || wav500_any_ap_started(priv)) {
		dev_warn(dev,
			 "test_ap: refusing re-entry (pre=%d hdk=%d cal=%d radio=%d scan=%d cac=%d csa=%d)\n",
			 priv->pre_activated, priv->hdk_configured,
			 priv->calibrated, priv->radio_on, priv->scanning,
			 priv->cac_active, priv->csa_active);
		return -EBUSY;
	}
	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		if (priv->vifs[v] &&
		    (priv->vifs[v]->vap_added || priv->vifs[v]->vap_activated)) {
			dev_warn(dev, "test_ap: refusing while vap%d is already active\n", v);
			return -EBUSY;
		}
	}
	if (!priv->vifs[0])
		return -ENODEV;

	wav500_coc_stop(priv);
	wav500_check_inbound_dma(priv);

	ret = wav500_umi_pre_activate(priv);
	if (ret)
		return ret;

	if (mode == 0)
		ret = wav500_umi_hdk_config(priv, 1, 0, 0);
	else if (mode == 1)
		ret = wav500_umi_hdk_config(priv, 0, 0x000003ff, 0x000000ff);
	else
		ret = wav500_umi_hdk_config(priv, 0, 0, 0);
	if (ret)
		return ret;

	ret = wav500_umi_vap_db_op(priv, 0, true);
	if (ret)
		return ret;
	added_vap = true;
	ret = wav500_umi_activate_ap(priv, 0, priv->mac_addr, ssid, slen, 100);
	if (ret)
		goto err_rollback;
	activated_vap = true;

	if (mode != 2) {
		ret = wav500_umi_set_radio_mode(priv, true);
		if (ret)
			goto err_rollback;
		turned_radio_on = true;
		msleep(200);
	}

	if (mode == 1) {
		u32 *cb;
		size_t nz = 0, j;

		ret = wav500_umi_calibrate(priv, ch, 0);
		if (ret)
			goto err_rollback;
		WRITE_ONCE(priv->calibrated, true);
		rmb();
		cb = priv->cal_buf;
		if (cb) {
			for (j = 0; j < priv->cal_alloc_len / 4; j++)
				if (cb[j])
					nz++;
			dev_info(dev, "cal_buf: nonzero_words=%zu/%zu\n",
				 nz, priv->cal_alloc_len / 4);
		}
	}

	if (mode != 2) {
		WRITE_ONCE(priv->radio_on, true);
		wav500_umi_set_antennas(priv, priv->ant_mask, priv->ant_mask);
	}
	if (priv->tx_power_offset)
		wav500_umi_set_tx_power_offset(priv, priv->tx_power_offset);
	wav500_umi_set_tpc_config(priv, 20);
	wav500_umi_set_tpc_gen5(priv, ch);

	ret = wav500_umi_set_chan(priv, freq, 0, freq);
	if (ret)
		goto err_rollback;

	priv->op_freq = freq;
	priv->op_width = 0;
	priv->op_cf1 = freq;

	if (mode == 2) {
		ret = wav500_umi_set_radio_mode(priv, true);
		if (ret)
			goto err_rollback;
		turned_radio_on = true;
		WRITE_ONCE(priv->radio_on, true);
		wav500_umi_set_antennas(priv, priv->ant_mask, priv->ant_mask);
	}

	/* Minimal 802.11 Beacon frame header (24B MAC + 12B fixed) */
	bcn[0] = 0x80; bcn[1] = 0x00;			/* Frame Control: Beacon */
	memset(&bcn[4], 0xff, 6);			/* DA: Broadcast */
	memcpy(&bcn[10], priv->mac_addr, ETH_ALEN);	/* SA */
	memcpy(&bcn[16], priv->mac_addr, ETH_ALEN);	/* BSSID */
	/* Fixed fields: timestamp(8B=0), beacon_int(100 TU), cap(ESS) */
	bcn[32] = 100; bcn[33] = 0;
	bcn[34] = 0x01; bcn[35] = 0x04;			/* ESS | Short Slot */
	pos = 36;

	/* SSID IE */
	bcn[pos++] = 0;
	bcn[pos++] = slen;
	memcpy(&bcn[pos], ssid, slen);
	pos += slen;

	/* Supported Rates IE */
	bcn[pos++] = 1;
	if (priv->is_5ghz) {
		static const u8 rates_5g[] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };

		bcn[pos++] = sizeof(rates_5g);
		memcpy(&bcn[pos], rates_5g, sizeof(rates_5g));
		pos += sizeof(rates_5g);
	} else {
		static const u8 rates_2g[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };

		bcn[pos++] = sizeof(rates_2g);
		memcpy(&bcn[pos], rates_2g, sizeof(rates_2g));
		pos += sizeof(rates_2g);
	}

	/* DS Parameter Set IE (Channel) */
	bcn[pos++] = 3;
	bcn[pos++] = 1;
	bcn[pos++] = ch;

	{
		/* Tail IEs after TIM: ERP (2.4G) + WMM Parameter Element */
		static const u8 wmm_ie[] = {
			0xdd, 0x18, 0x00, 0x50, 0xf2, 0x02, 0x01, 0x01,
			0x80, 0x00,
			0x03, 0xa4, 0x00, 0x00,
			0x27, 0xa4, 0x00, 0x00,
			0x42, 0x43, 0x5e, 0x00,
			0x62, 0x32, 0x2f, 0x00,
		};
		u8 tail[40] = { };
		size_t tpos = 0;

		if (!priv->is_5ghz) {
			/* ERP Information IE (id=42, len=1, val=0) */
			tail[tpos++] = 42;
			tail[tpos++] = 1;
			tail[tpos++] = 0x00;
		}
		memcpy(&tail[tpos], wmm_ie, sizeof(wmm_ie));
		tpos += sizeof(wmm_ie);

		ret = wav500_umi_set_beacon(priv, 0, bcn, pos, tail, tpos);
	}
	if (ret)
		goto err_rollback;

	wav500_umi_set_wmm_default(priv, 0);

	ret = wav500_umi_set_bss(priv, 0);
	if (ret)
		goto err_rollback;

	WRITE_ONCE(priv->test_ap_active, true);
	wav500_dma_enable_irqs(priv);
	wav500_check_beacon_stats(priv);
	return 0;

err_rollback:
	if (activated_vap)
		wav500_umi_deactivate_vap(priv, 0);
	if (added_vap) {
		if (priv->fw_ready)
			wav500_umi_vap_db_op(priv, 0, false);
		if (priv->vifs[0])
			priv->vifs[0]->vap_added = false;
	}
	if (turned_radio_on) {
		WRITE_ONCE(priv->radio_on, false);
		if (priv->fw_ready)
			wav500_umi_set_radio_mode(priv, false);
	}
	return ret;
}

/*
 * The number of the vap goes with every command about a station, not only in the
 * payload: with REQUEST_SID the firmware connects the station's queues to that
 * vap in the hardware, with REMOVE_SID it disconnects them (upper-FW 0x800127f4,
 * 0x80012860). A station of a second SSID connected to vap 0 associates, but
 * no frame for it is sent and none from it is delivered.
 */
int wav500_umi_request_sid(struct wav500_priv *priv, u8 vap_id, const u8 *mac,
			   u16 *sid_out)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[12] = { };
	u8 rsp[12] = { };
	int ret;

	memcpy(&req[0], mac, ETH_ALEN);
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_REQUEST_SID_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret)
		return ret;
	if (rsp[8]) {
		dev_err(dev, "UMI REQUEST_SID(%pM) status=%u\n", mac, rsp[8]);
		return -EIO;
	}
	*sid_out = get_unaligned_le16(&rsp[6]);
	dev_info(dev, "UMI REQUEST_SID(vap=%u %pM) -> sid=%u\n",
		 vap_id, mac, *sid_out);
	return 0;
}

int wav500_umi_remove_sid(struct wav500_priv *priv, u8 vap_id, u16 sid)
{
	u8 req[4] = { };
	u8 rsp[4] = { };
	int ret;

	put_unaligned_le16(sid, &req[0]);
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_REMOVE_SID_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret)
		return ret;
	return rsp[2] ? -EIO : 0;
}

/* The upper-FW requires per-SID traffic to be quiesced (CSM state machine)
 * before the station can be removed; removing without it trips a
 * MAC_FATAL (GroupID=10 ChannelSwitchManager, "illegal event").
 */
int wav500_umi_stop_sid(struct wav500_priv *priv, u8 vap_id, u16 sid)
{
	u8 req[4] = { };
	u8 rsp[4] = { };
	int ret;

	put_unaligned_le16(sid, &req[0]);
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_STOP_TRAFFIC_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret)
		return ret;
	return rsp[2] ? -EIO : 0;
}

/*
 * The firmware lowers the rate of a station that does not answer, for whatever
 * reason, down to the slowest one it was given. For an HT station on 2.4 GHz that
 * was 802.11b, a trap: no A-MPDU there, but two frames in one, 12 ms on the air
 * at 2 Mbit/s and 24 ms at 1. An iPhone answered next to none of them, though it
 * was a metre away, and without an answer the rate does not rise: 0.1 Mbit/s for
 * minutes, against 10 and more at the slowest HT rates. HT MCS 0 is the end now.
 *
 * All stations of an SSID or none: the firmware (lower 0x80007e40) looks for the
 * rates they have in common, at or below the rate of the one that changes, and
 * writes through an index it never set if there is none. 6 Mbit/s and up is
 * common to all but 802.11b-only stations; those are refused.
 */
static bool rates_11b;
module_param(rates_11b, bool, 0644);
MODULE_PARM_DESC(rates_11b,
		 "2.4 GHz: let the firmware send to stations at 802.11b rates, read when the AP starts (N)");

bool wav500_drop_11b(struct wav500_priv *priv)
{
	return !priv->is_5ghz && !READ_ONCE(rates_11b);
}

/* up to 32 rates for STA_ADD, in units of 500 kbit/s; returns how many, 0: none left */
u8 wav500_sta_rates(struct wav500_priv *priv, u8 vap_id,
		    const struct station_parameters *params, u8 *out)
{
	static const u8 r5[] = { 12, 18, 24, 36, 48, 72, 96, 108 };
	static const u8 r2[] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
	const u8 *in = priv->is_5ghz ? r5 : r2;
	size_t i, n = priv->is_5ghz ? sizeof(r5) : sizeof(r2);
	bool no_11b = vap_id < WAV500_MAX_VAPS && priv->vifs[vap_id] &&
		      priv->vifs[vap_id]->no_11b;
	u8 k = 0;

	if (params && params->link_sta_params.supported_rates &&
	    params->link_sta_params.supported_rates_len) {
		in = params->link_sta_params.supported_rates;
		n = min_t(size_t, params->link_sta_params.supported_rates_len, 32);
	}
	for (i = 0; i < n; i++) {
		u8 r = in[i] & 0x7f;	/* without the basic bit */

		/* only 6 to 54 Mbit/s: not 1, 2, 5.5, 11 nor 22 of 802.11b+ */
		if (no_11b && !memchr(r5, r, sizeof(r5)))
			continue;
		out[k++] = r;
	}
	return k;
}

/*
 * Whether the firmware starts block ack with a new station by itself: one switch
 * for the whole card. The stations of @vap_id lose what they have agreed on, and
 * start again if @on.
 */
static int wav500_umi_auto_ba(struct wav500_priv *priv, u8 vap_id, bool on)
{
	/* vap, block ack, A-MSDU: what the vendor sends is 1, 1 */
	u8 req[3] = { vap_id, on, 1 };
	u8 rsp[3] = { };
	int ret;

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_TS_VAP_CONFIG_REQ,
				      vap_id, req, sizeof(req), rsp,
				      sizeof(rsp), 5000);
	dev_info(&priv->pdev->dev, "UMI TS_VAP_CONFIG(vap=%u ba=%u): %d\n",
		 vap_id, on, ret);
	return ret;
}

/*
 * A peer with MFP is given no block ack request before there is a key, see
 * wav500_umi_add_sta(). For the client's VAP, which has no station yet.
 */
int wav500_ba_hold(struct wav500_priv *priv, u8 vap_id)
{
	int ret;

	if (priv->ba_held)
		return 0;
	ret = wav500_umi_auto_ba(priv, vap_id, false);
	/* on again whatever became of it: wav500_ba_release() */
	priv->ba_held = true;
	priv->ba_held_vap = vap_id;
	priv->ba_missed = 0;
	return ret;
}

void wav500_ba_release(struct wav500_priv *priv)
{
	int v;

	if (!priv->ba_held)
		return;
	priv->ba_held = false;
	if (!priv->fw_ready)
		return;		/* it starts with the switch on */
	wav500_umi_auto_ba(priv, priv->ba_held_vap, true);
	for_each_set_bit(v, &priv->ba_missed, WAV500_MAX_VAPS)
		if (priv->vifs[v])
			wav500_umi_auto_ba(priv, v, true);
}

int wav500_umi_add_sta(struct wav500_priv *priv, u8 vap_id, u16 sid,
		       const u8 *mac, struct station_parameters *params)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[0x54] = { };
	u8 rsp[0x54] = { };
	/* bit 1 = WME, bit 2 = Authorized (bit 0 is WDS, must be 0!).
	 * Vendor mtlk.ko only sends UMI_STA_ADD once on add_station (WAV500 FW
	 * has no UMI_STA_CHANGE command); pre-auth TX/RX port control is
	 * strictly enforced fail-closed in host wav500_dma.c via hardware
	 * (hw_vap_id, hw_sid) lookup and sta->authorized. Without Authorized
	 * (opened later with 0x0446) no EAPOL came through from the access point
	 * a client joins.
	 * With Authorized and HT the firmware asks for block ack on all TIDs at
	 * once, and 0.5 to 0.8 s later, unanswered, it sends a DELBA. To a peer
	 * with MFP that is to be encrypted, and without a key yet the card stops
	 * for good (MAC_FATAL 31/4/166): wav500_ba_hold() for the client. An
	 * access point's station with MFP whose handshake takes that long can
	 * still stop it.
	 */
	u8 flags = 0x06;
	int ret, rssi;
	u16 aid;

	/* the access point a client joins may be without WMM (vendor 0x5be0) */
	if (wav500_vap_is_client(priv, vap_id) &&
	    !(params && (params->sta_flags_set & BIT(NL80211_STA_FLAG_WME))))
		flags &= ~0x02;
	if (priv->ba_held && vap_id != priv->ba_held_vap)
		__set_bit(vap_id, &priv->ba_missed);

	if (params && (params->sta_flags_set & BIT(NL80211_STA_FLAG_MFP)))
		flags |= 0x08; /* bit 3 = MFP */

	put_unaligned_le16(sid, &req[0]);
	req[2] = vap_id;
	/* Vendor UMI_STA_ADD byte layout (from _mtlk_core_ap_add_sta_req):
	 *   byte4 = u8ListenInterval, byte5 = u8BSS_Coex_20/40,
	 *   byte6 = u8UAPSD_Queues,   byte7 = u8Max_SP.
	 * These drive the firmware's power-save buffering/TIM for this STA.
	 * Leaving ListenInterval at 0 (we previously mislabelled byte4 as
	 * "band") starves a power-save client's downlink unicast: the FW
	 * never delivers the buffered DHCP ACK/OFFER to the sleeping phone,
	 * so it retransmits and is aged out ~18s later. Populate the listen
	 * interval from the association request (hostapd fills
	 * params->listen_interval); keep U-APSD off (UAPSD_Queues=Max_SP=0).
	 */
	if (params && params->listen_interval > 0)
		req[4] = (u8)min_t(int, params->listen_interval, 0xff);
	req[5] = 0; /* BSS_Coex_20/40 */
	req[6] = 0; /* UAPSD_Queues (U-APSD disabled) */
	req[7] = 0; /* Max_SP */
	/* the access point a client has joined has no AID: 0, as the vendor */
	/* a station is told the same, wav500_sta_own_aid() */
	aid = wav500_vap_is_client(priv, vap_id) ? 0 : sid + 1;
	put_unaligned_le16(aid, &req[8]);

	memcpy(&req[10], mac, ETH_ALEN);

	req[0x3d] = wav500_sta_rates(priv, vap_id, params, &req[16]);

	if (params && params->link_sta_params.ht_capa) {
		const struct ieee80211_ht_cap *ht = params->link_sta_params.ht_capa;

		flags |= 0x10; /* bit 4 = HT */
		/* HT_Cap_Info u16 at byte48. The FW reads this message
		 * little-endian, and the vendor builder stores the value
		 * LSB-first (byte48 = cap & 0xff, byte49 = cap >> 8). ht->cap_info
		 * is __le16 on the wire, so reproducing the wire bytes with
		 * put_unaligned_le16 matches the vendor byte order.
		 *
		 * A/B NOTE: a prior commit switched these cap_info fields to
		 * put_unaligned_be16/be32, which byte-swaps them against the
		 * little-endian FW. VHT80 unicast regressed from ~26 MB/s to ~0
		 * right after that commit, so this revert restores the working
		 * little-endian layout. (On-wire bytes are now confirmed via the
		 * gated umi_hexdump_debug dump below.)
		 */
		put_unaligned_le16(le16_to_cpu(ht->cap_info), &req[0x30]);
		req[0x32] = ht->ampdu_params_info;
		memcpy(&req[0x33], ht->mcs.rx_mask, 10);
	}
	if (params && params->link_sta_params.vht_capa) {
		const struct ieee80211_vht_cap *vht = params->link_sta_params.vht_capa;

		flags |= 0x20; /* bit 5 = VHT */
		/* VHT_Cap_Info u32 at byte64, little-endian (matches the
		 * little-endian FW and the wire IE bytes). See the HT note above
		 * for the A/B revert rationale.
		 */
		put_unaligned_le32(le32_to_cpu(vht->vht_cap_info), &req[0x40]);
		memcpy(&req[0x44], &vht->supp_mcs, 8);
	}
	req[0x3e] = flags;
	/* The signal it was heard with: the firmware chooses the first rate by
	 * it. 0 would mean -WAV500_RSSI_OFFSET dBm.
	 */
	rssi = wav500_heard_rssi(priv, mac);
	req[0x3f] = rssi ? (u8)(s8)(rssi + WAV500_RSSI_OFFSET) : 0;

	wav500_umi_hexdump(priv, "STA_ADD", req, sizeof(req));

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_STA_ADD_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI STA_ADD(sid=%u %pM) failed: %d\n", sid, mac, ret);
		return ret;
	}
	dev_info(dev, "UMI STA_ADD(vap=%u sid=%u %pM flags=0x%02x aid=%u li=%d %d dBm) cfm: st=%u\n",
		 vap_id, sid, mac, flags, aid,
		 params ? params->listen_interval : -1000, rssi, rsp[3]);
	return rsp[3] ? -EIO : 0;
}

/* POLL_CLIENT (0x0451): ask the firmware whether a station is still alive.
 * The stock driver's poll_client_req sends the SID in byte 0 and reads the
 * liveness back from byte 1, no status: nonzero if the station was heard since it was
 * last asked for (seen here: 1, then 0 a second later for one long gone).
 * This is a blocking IPC call: only call it from process context (a work item),
 * never from the softirq link-watchdog timer.
 */
int wav500_umi_poll_client(struct wav500_priv *priv, u8 vap_id, u16 sid,
			   u8 *alive_out)
{
	u8 req[4] = { };
	u8 rsp[4] = { };
	int ret;

	put_unaligned_le16(sid, &req[0]);
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_POLL_CLIENT_REQ,
				      vap_id, req, sizeof(req), rsp, sizeof(rsp),
				      2000);
	dev_dbg(&priv->pdev->dev, "POLL_CLIENT sid=%u: %d, %4ph\n", sid, ret, rsp);
	if (alive_out)
		*alive_out = rsp[1];
	return ret;
}

static int wav500_umi_pd_thresh(struct wav500_priv *priv, u8 mode)
{
	u8 req[4] = { };
	u8 rsp[4] = { };

	put_unaligned_le16(300, &req[0]);	/* for the dynamic mode: as set */
	req[2] = mode;
	return wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_PD_THRESH_REQ, 0,
				       req, sizeof(req), rsp, sizeof(rsp), 1000);
}

/*
 * The firmware throws frames away when few of its 4096 descriptors are free:
 * the oldest of the longest queues, until there is room again. By default that
 * begins with 512 free, that is 3584 frames held, and only while one station's
 * queue is 300 longer than another's. This makes it begin with more than @held
 * frames, whoever they are for, and end at @held - @slack. The firmware takes
 * the number when the mode goes from off to forced. -EAGAIN: the radio is being
 * changed, ask again later; like the temperature, this does not go in between.
 */
int wav500_umi_set_held_max(struct wav500_priv *priv, u16 held, u16 slack)
{
	u32 total = wav500_r32(priv, WAV500_HIA_FREE_PD_INIT) & WAV500_HIA_PD_MASK;
	u8 req[24] = { };
	u8 rsp[24] = { };
	int ret;

	if (!held || slack >= held || held >= total)
		return -ERANGE;
	if (!mutex_trylock(&priv->wiphy->mtx))
		return -EAGAIN;
	ret = -EAGAIN;
	if (!wav500_cfg_radio_settled(priv))
		goto unlock;
	ret = wav500_umi_pd_thresh(priv, WAV500_PD_THRESH_OFF);
	if (ret)
		goto back;
	put_unaligned_le32(WAV500_CLI_SET_AGER, &req[0]);
	put_unaligned_le32(3, &req[4]);
	put_unaligned_le32(total - held, &req[8]);
	put_unaligned_le32(slack, &req[12]);
	put_unaligned_le32(50, &req[16]);	/* the dynamic mode's: as it was */
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_DBG_CLI_REQ, 0, req,
				      sizeof(req), rsp, sizeof(rsp), 1000);
	if (!ret)
		ret = wav500_umi_pd_thresh(priv, WAV500_PD_THRESH_FORCED);
back:
	if (ret)
		wav500_umi_pd_thresh(priv, WAV500_PD_THRESH_DYNAMIC);
unlock:
	mutex_unlock(&priv->wiphy->mtx);
	return ret;
}

int wav500_umi_remove_sta(struct wav500_priv *priv, u8 vap_id, u16 sid)
{
	u8 req[4] = { };
	u8 rsp[4] = { };
	int ret;

	put_unaligned_le16(sid, &req[0]);
	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_STA_REMOVE_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret)
		return ret;
	return rsp[2] ? -EIO : 0;
}

int wav500_umi_set_key(struct wav500_priv *priv, u8 vap_id, u16 sid,
		       u8 key_idx, bool pairwise, struct key_params *params)
{
	struct device *dev = &priv->pdev->dev;
	u8 req[0x3a] = { };
	u8 rsp[0x3a] = { };
	u16 cipher_id;
	u16 use_sid;
	int ret;

	if (!params || !params->key || !params->key_len)
		return -EINVAL;

	/* WAV500 FW UMI_SET_KEY (0x0405) only accepts key_idx 0..3; passing
	 * IGTK indices 4..5 trips MAC_FATAL (GroupID=87). IGTK (BIP-CMAC-128)
	 * is handled in software in wav500_cfg.c before calling here.
	 */
	if (key_idx > 3)
		return -EINVAL;

	/* WAV500 UMI cipher IDs: 0=TKIP, 1=WEP40, 2=CCMP, 4=BIP(CMAC), 5=WEP104 */
	switch (params->cipher) {
	case WLAN_CIPHER_SUITE_TKIP:
		cipher_id = 0;
		break;
	case WLAN_CIPHER_SUITE_WEP40:
		cipher_id = 1;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
		cipher_id = 2;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
		cipher_id = 4;
		break;
	case WLAN_CIPHER_SUITE_WEP104:
		cipher_id = 5;
		break;
	default:
		return -EOPNOTSUPP;
	}

	/* [0..1] status, [2..3] sid, [4..5] key_type, [6..7] cipher,
	 * [8..9] key_idx, [10..17] rx_seq, [18..25] tx_seq, [26..57] key (32B)
	 */
	use_sid = pairwise ? sid : 0x3ffa;
	put_unaligned_le16(use_sid, &req[2]);
	put_unaligned_le16(pairwise ? 0 : 1, &req[4]);
	put_unaligned_le16(cipher_id, &req[6]);
	put_unaligned_le16(key_idx, &req[8]);
	if (params->seq && params->seq_len)
		memcpy(&req[10], params->seq, min_t(size_t, params->seq_len, 8));
	req[18] = 1; /* initial TxSeqNum */
	memcpy(&req[26], params->key, min_t(size_t, params->key_len, 32));

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_KEY_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret) {
		dev_err(dev, "UMI SET_KEY(sid=0x%x idx=%u) failed: %d\n", use_sid, key_idx, ret);
		return ret;
	}
	{
		u16 st = get_unaligned_le16(&rsp[0]);

		dev_info(dev, "UMI SET_KEY(vap=%u sid=0x%x idx=%u cipher=%u pw=%d) cfm: st=%u\n",
			 vap_id, use_sid, key_idx, cipher_id, pairwise, st);
		return st ? -EIO : 0;
	}
}

int wav500_umi_set_default_key(struct wav500_priv *priv, u8 vap_id, u16 sid,
			       bool is_group, u8 key_idx)
{
	u8 req[8] = { };
	u8 rsp[8] = { };
	int ret;

	if (key_idx > 3)
		return 0;

	put_unaligned_le16(is_group ? 0x3ffa : sid, &req[2]);
	req[4] = is_group ? 1 : 0;
	put_unaligned_le16(key_idx, &req[6]);

	ret = wav500_ipc_send_man_req(priv, WAV500_UMI_MAN_SET_DEF_KEY_REQ, vap_id,
				      req, sizeof(req), rsp, sizeof(rsp), 5000);
	if (ret)
		return ret;
	return get_unaligned_le16(&rsp[0]) ? -EIO : 0;
}
