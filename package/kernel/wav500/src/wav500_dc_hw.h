/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * probe78: the hardware of one DirectConnect slot, and what the two radios of
 * a two slot boot have in common.
 *
 * Slot 1 is what stages 1..6 and the probes up to 77 ran on. Slot 2 is the
 * second one of the stock system: dequeue port 24, queue 38, endpoint 9,
 * DMA1TX channel 8. None of its hardware had run on this unit before.
 */
#ifndef WAV500_DC_HW_H
#define WAV500_DC_HW_H

#include <linux/types.h>

struct wav500_dc_hw {
	u8 slot;	/* 1, 2 */
	u8 port;	/* dequeue port and egress port */
	u8 qid;		/* traffic manager queue */
	u8 ep;		/* datapath endpoint; also the port of GSWIP-R */
	u8 chan;	/* DMA1TX channel, which is also its class */
	u8 rt_row;	/* the first of its two upload rules (mode 1) */
	u8 rt_row6;	/* the same for IPv6 */
	/* UMT unit 0 for receive, 1 and 2 for transmit; else 3 for receive only */
	bool umt;
};

#define DC_SLOTS	2
/* GSWIP-R port of slot @i (0 or 1), the port 8 of every earlier build first */
#define DC_SLOT_EP(i)	(8 + (i))

extern const struct wav500_dc_hw wav500_dc_hws[DC_SLOTS];

struct wav500_priv;
/* the slot of a radio that has priv->dc */
const struct wav500_dc_hw *wav500_dc_slot(struct wav500_priv *priv);

#endif
