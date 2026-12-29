/* SPDX-License-Identifier: GPL-2.0-only */
/* The normal build of wav500: no DirectConnect. Included by wav500.h only. */
#ifndef _WAV500_DC_STUB_H_
#define _WAV500_DC_STUB_H_

static inline struct wav500_dc *wav500_dc_of(const struct wav500_priv *priv)
{
	return NULL;
}

static inline void wav500_dc_sta_rx_lock(struct wav500_priv *priv)
{
}

static inline void wav500_dc_sta_rx_unlock(struct wav500_priv *priv)
{
}

static inline void wav500_dc_register_sysfs(struct wav500_priv *priv)
{
}

static inline void wav500_dc_unregister_sysfs(struct wav500_priv *priv)
{
}

static inline int wav500_dc_setup(struct wav500_priv *priv)
{
	return 0;
}

static inline void wav500_dc_init_msg(struct wav500_priv *priv, u8 *req)
{
}

static inline void wav500_dc_start(struct wav500_priv *priv)
{
}

static inline void wav500_dc_stop(struct wav500_priv *priv)
{
}

static inline bool wav500_dc_keep(struct wav500_priv *priv)
{
	return false;
}

static inline u32 wav500_dc_irq_mask(struct wav500_priv *priv)
{
	return 0;
}

static inline void wav500_dc_quiesce(struct wav500_priv *priv)
{
}

static inline void wav500_dc_fatal(struct wav500_priv *priv)
{
}

static inline void wav500_dc_note_irq(struct wav500_priv *priv, u32 stat)
{
}

static inline int wav500_dc_tx(struct wav500_priv *priv, struct sk_buff *skb,
			       u32 w0, u32 tid)
{
	return -ENODEV;
}

static inline bool wav500_dc_tx_full(struct wav500_priv *priv)
{
	return false;
}

static inline bool wav500_dc_tx_room(struct wav500_priv *priv)
{
	return true;
}

static inline bool wav500_dc_uplink_hw(void)
{
	return false;
}

static inline void wav500_dc_flow_uplink_gone(struct wav500_priv *priv,
					      u8 vap_id)
{
}

static inline u32 wav500_dc_tx_done(struct wav500_priv *priv)
{
	return 0;
}

static inline int wav500_dc_rx(struct wav500_priv *priv, int budget)
{
	return 0;
}

static inline bool wav500_dc_leave_begin(struct wav500_priv *priv)
{
	return false;
}

static inline void wav500_dc_leave_drain(struct wav500_priv *priv)
{
}

static inline bool wav500_dc_card_stuck(struct wav500_priv *priv,
					unsigned long since)
{
	return false;
}

static inline bool wav500_dc_card_kept(struct wav500_priv *priv,
				       unsigned long after)
{
	return false;
}

static inline bool wav500_dc_card_look(struct wav500_priv *priv,
				       unsigned long since)
{
	return false;
}

static inline void wav500_dc_leave_end(struct wav500_priv *priv)
{
}

static inline void wav500_dc_leave_idle(struct wav500_priv *priv)
{
}

static inline bool wav500_dc_l2_on(struct wav500_priv *priv)
{
	return false;
}

static inline void wav500_dc_l2_vaps(struct wav500_priv *priv)
{
}

static inline void wav500_dc_l2_sta_add(struct wav500_priv *priv, const u8 *mac)
{
}

static inline void wav500_dc_l2_sta_del(struct wav500_priv *priv, const u8 *mac)
{
}

static inline void wav500_dc_flow_sta_gone(struct wav500_priv *priv, const u8 *mac)
{
}

static inline void wav500_dc_flow_sta_leaving(struct wav500_priv *priv)
{
}

static inline void wav500_dc_umt_peer(struct wav500_priv *priv)
{
}

static inline void wav500_dc_umt_peer_gone(struct wav500_priv *priv)
{
}

#endif /* _WAV500_DC_STUB_H_ */
