/* SPDX-License-Identifier: GPL-2.0-only */
/* DirectConnect stage 6-3b: the hardware accesses, see wav500_dc_pae.c */
#ifndef WAV500_DC_PAE_H
#define WAV500_DC_PAE_H

#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/xrx500_dc.h>

#define DC_PAE_EG_ENTRIES	64	/* a port: 16 traffic classes x 4 flow ids */
/*
 * Enqueue port watermarks (vendor cbm_eqm.h): bits 29:16 the high one, 13:0
 * the low one, both 14 bits like the port's occupancy counter they are taken
 * to be compared with.
 */
#define DC_PAE_WM_HWM(wm)	(((wm) >> 16) & 0x3fff)

/*
 * the packet MAC table registers, of both slots and of the ingress entries. The
 * switch driver writes the tables, too, so the lock is the kernel's.
 */
#define wav500_pmac_lock	xrx500_pmac_tbl_lock

struct wav500_pae_hw {
	u8 port;		/* the slot's switch port, set in create */
	void __iomem *gsw;	/* GSWIP-R */
	void __iomem *eqm;	/* enqueue port of DMA1RX channel 5 */
	void __iomem *sdesc;	/* its two staging descriptors */
};

struct wav500_pae_eqm {
	u32 cfg, wm, pocc, eqpc, dicc;
	u32 disc[4];		/* the last discarded descriptor */
};

/* What the 64 entries of port 8 hold, by their words 0..2 */
struct wav500_pae_eg {
	u32 ch5, ch0, other;	/* redirected, boot value, neither/unread */
	/* the first one read that is not at the boot value; @same 0: none */
	u32 addr, same;		/* its address; how many hold its words 0..2 */
	u16 raw[5];		/* all five value registers as read */
};

/* Process context. Maps once; the mappings stay until reboot. */
int wav500_pae_hw_map(struct wav500_pae_hw *hw);
/*
 * 0: the 64 entries of the slot's port, and the one of port 2 looked at with them, hold
 * what the switch driver wrote at boot. If not, the log says what they hold.
 */
int wav500_pae_eg_check(struct wav500_pae_hw *hw);
/*
 * Entry @i of port 8 to DMA1RX channel 5 (@redirect) or back to the boot
 * value, and read back. Any context.
 */
int wav500_pae_eg_write(struct wav500_pae_hw *hw, unsigned int i,
			bool redirect);
/* All 64 back to the boot value. Any context. 0: read back. */
int wav500_pae_eg_restore(struct wav500_pae_hw *hw);
void wav500_pae_eg_count(struct wav500_pae_hw *hw, struct wav500_pae_eg *r);
void wav500_pae_eqm_read(struct wav500_pae_hw *hw, struct wav500_pae_eqm *r);
/* Staging descriptor @i (0 or 1) as descriptor words 0..3 */
void wav500_pae_sdesc_read(struct wav500_pae_hw *hw, unsigned int i, u32 dw[4]);

#endif
