/* SPDX-License-Identifier: GPL-2.0-only */
/* DirectConnect stage 5-4: the receive path, see wav500_dc_rx.c */
#ifndef WAV500_DC_RX_H
#define WAV500_DC_RX_H

#include <linux/types.h>

struct gswip_priv;
struct wav500_priv;
struct wav500_dc_rxe;

/*
 * Process context, before DATA_PATH_INIT. @ring is the dev2soc ring, all
 * zero. On failure everything done here is undone; *stuck is set if the DMA
 * channel could not be stopped, then the ring must not be freed.
 */
int wav500_dc_rxe_setup(struct wav500_priv *priv, u32 *ring,
			dma_addr_t ring_dma, u32 entries,
			struct wav500_dc_rxe **out, bool *stuck);
/* Channel off, no more counting or returns. Any context. */
void wav500_dc_rxe_off(struct wav500_dc_rxe *x, const char *why);
/* probe78, dc_look2: the switch side of the second slot, read only */
int wav500_dc_rxe_look2(struct wav500_dc_rxe *x, char *buf, size_t size);
/* Off, hook gone, switch registers restored. Process context. */
void wav500_dc_rxe_stop(struct wav500_dc_rxe *x);
/*
 * NAPI only: count completions; give the entries back to the card unless the
 * UMT does that.
 */
int wav500_dc_rxe_poll(struct wav500_dc_rxe *x, int budget);
/* true once a completed entry carried an address of the RD pool */
bool wav500_dc_rxe_verified(struct wav500_dc_rxe *x);
/* entries counted since setup, free running */
u32 wav500_dc_rxe_chk(struct wav500_dc_rxe *x);
/* about once a second, process context */
void wav500_dc_rxe_watch(struct wav500_dc_rxe *x);
u32 wav500_dc_rxe_activity(struct wav500_dc_rxe *x);
/* process context; appends lines, returns their length */
int wav500_dc_rxe_format(struct wav500_dc_rxe *x, char *buf, size_t size);
/*
 * Process context: rules that send port 8's frames to the routing engine (1 or
 * 2, where they go), or none (0). And what the switch holds, for reading.
 */
int wav500_dc_rxe_route(struct wav500_dc_rxe *x, unsigned int mode);
/* frames of up to @max bytes go to the processor, not on by hardware; 0: off */
int wav500_dc_rxe_short(struct wav500_dc_rxe *x, u16 max);
int wav500_dc_rxe_route_format(struct wav500_dc_rxe *x, char *buf, size_t size);
/* probe77, for dc_l2; process context */
int wav500_dc_rxe_route_fid(struct wav500_dc_rxe *x, u8 fid);
struct gswip_priv *wav500_dc_r_switch(void);
int wav500_dc_r_port_fid(struct gswip_priv *g, u8 port, u8 *fid);
/* a rule for the frames of one SSID (sub-interface bits 11:8), or of all */
#define DC_VAP_ANY	0x1f
int wav500_dc_r_rule_copy(struct gswip_priv *g, u8 from, u8 to, u8 port,
			  u8 vap, u8 fid);
int wav500_dc_r_rule_drop(struct gswip_priv *g, u8 row, u8 port);

#endif
