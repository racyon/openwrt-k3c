/* SPDX-License-Identifier: GPL-2.0-only */
/* DirectConnect stage 5-5: MSG0 and MSG1 by the UMT, see wav500_dc_umt.c */
#ifndef WAV500_DC_UMT_H
#define WAV500_DC_UMT_H

#include <linux/types.h>

struct wav500_priv;

/* 5-5: what the MSG1 units wrote to DRAM since the last start */
struct wav500_msg1_counts {
	struct {
		u32 sum, nonzero, zero;
	} w[2][2];	/* [0: unit 1, 1: witness][DEST, DEST+4] */
	bool witness;
	bool guard_bad;
};

/* "tx shadow" and "tx live" of wav500_dc.c */
int wav500_dc_umt_msg1_start(bool live, u32 ep);
bool wav500_dc_umt_msg1_read(struct wav500_msg1_counts *c);
bool wav500_dc_umt_msg1_stop(const char *why, struct wav500_msg1_counts *c);

/* dc_msg0_umt=1: the UMT, not the CPU, rings the DC card's RX doorbell */
bool wav500_dc_umt_is_real(void);
/* Process context, reads and the clock only. Refuses if MCPY is in use. */
int wav500_dc_umt_init(struct wav500_priv *priv);
/* dc_msg0_umt=1: DMA1TX ch7 configured and still off. Process context. */
int wav500_dc_umt_real_start(void);
/* Unit off, reset values back, no start again until reboot. Any context. */
void wav500_dc_umt_kill(const char *why);
void wav500_dc_umt_exit(void);
/* NAPI: collects what the unit wrote to DRAM */
void wav500_dc_umt_poll(void);
/* the dc_umt file; process context */
int wav500_dc_umt_command(const char *buf);
int wav500_dc_umt_format(char *buf, size_t size);
/* the radio that is not in DC mode, the target of the order step */
void wav500_dc_umt_peer(struct wav500_priv *priv);
void wav500_dc_umt_peer_gone(struct wav500_priv *priv);

#endif
