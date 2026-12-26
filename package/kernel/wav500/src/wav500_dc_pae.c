// SPDX-License-Identifier: GPL-2.0-only
/*
 * DirectConnect, stage 6-3b: the three pieces of hardware it needs. The mode
 * itself is in wav500_dc.c.
 *
 * - The packet MAC egress table of switch port 8, 64 entries. The switch
 *   driver leaves them as {0, 0, PMAC header, 0, 0}: receive channel 0, the
 *   CPU's ring. Redirected they are {0, 5, 0, 0, 0}: DMA1RX channel 5, no
 *   header, no FCS, as the vendor sets a DirectConnect port, except that the
 *   vendor uses channel 0 (the CPU's here) and 5 is the buffer manager's,
 *   which carries the routed wired download already.
 * - The enqueue port of that channel (buffer manager port 8 = DMA ingress
 *   port 8), read only: its counters and the registers that keep the last
 *   discarded descriptor.
 * - The two standard buffer descriptors of that port in the descriptor memory,
 *   read only. The DMA engine writes a received frame's descriptor there
 *   before it is enqueued.
 *
 * Nothing here reads the descriptor window of dequeue port 4.
 */

#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_address.h>

#include "dc5_hw.h"
#include "wav500_dc_pae.h"

/*
 * probe78: the value and address registers of the packet MAC tables exist once.
 * Two slots and the receive side's ingress entries share them.
 */
DEFINE_SPINLOCK(wav500_pmac_lock);

#define PMAC_TABLE_EGRESS	2
/* egress entry: word 1 bits 3:0 receive channel, word 2 bit 0 PMAC header */
#define DC_PAE_CHAN		5

static const u16 pae_eg_boot[PMAC_WORDS] = { 0, 0, 1, 0, 0 };
static const u16 pae_eg_redir[PMAC_WORDS] = { 0, DC_PAE_CHAN, 0, 0, 0 };
/* port 2, the routed wired download: channel 5 with the header */
static const u16 pae_eg_port2[PMAC_WORDS] = { 0, DC_PAE_CHAN, 1, 0, 0 };

/*
 * An egress entry has words 0..2 only: the vendor reads no more back. Value
 * registers 3 and 4 then show what some former access left there (seen: ffff
 * 00d2 where the switch driver had written 0), so they are not compared. They
 * are still written as 0, as the switch driver does.
 */
#define PAE_EG_WORDS		3

static bool pae_eg_same(const u16 *a, const u16 *b)
{
	return !memcmp(a, b, PAE_EG_WORDS * sizeof(*a));
}

static_assert(sizeof_field(struct wav500_pae_eg, raw) ==
	      PMAC_WORDS * sizeof(u16));

/* the buffer manager's windows, as the device tree names them */
#define DC_EQM_PHYS		0x1e780000
#define DC_EQM_SIZE		0x20000
#define DC_DESC_PHYS		0x1e500000
/* DMA ingress port 8 (vendor CFG_DMA_IGP_5 + 3 ports), standard buffers */
#define DC_EQM_PORT8		(0x15000 + 3 * 0x1000)
#define DC_EQM_PORT_BYTES	0x40
#define DC_SDESC_PORT8		(3 * 0x1000)
#define DC_SDESC_BYTES		0x20

#define IGP_CFG			0x00
#define IGP_WM			0x04
#define IGP_POCC		0x08
#define IGP_EQPC		0x0c
#define IGP_DISC(w)		(0x10 + (w) * 4)
#define IGP_DICC		0x38

/* the CPU reads every register: this poll is short, it may run with irqs off */
static int pae_pmac_wait(void __iomem *g)
{
	int i;

	for (i = 0; i < 2000; i++) {
		if (!(gsw_rd(g, PMAC_TBL_CTRL) & PMAC_TBL_CTRL_BAS))
			return 0;
		udelay(1);
	}
	pr_err("DC6: packet MAC table stays busy, CTRL 0x%x\n",
	       gsw_rd(g, PMAC_TBL_CTRL));
	return -ETIMEDOUT;
}

/* address: destination port, traffic class in bits 7:4, flow id in 9:8 */
static u32 pae_eg_addr(u32 port, unsigned int i)
{
	return port | (i >> 2) << 4 | (i & 3) << 8;
}

/* wav500_pmac_lock held */
static int pae_eg_read(void __iomem *g, u32 addr, u16 v[PMAC_WORDS])
{
	unsigned int w;
	int err;

	err = pae_pmac_wait(g);
	if (err)
		return err;
	gsw_wr(g, PMAC_TBL_ADDR, addr);
	gsw_wr(g, PMAC_TBL_CTRL, PMAC_TBL_CTRL_BAS |
	       FIELD_PREP(PMAC_TBL_CTRL_TABLE, PMAC_TABLE_EGRESS));
	err = pae_pmac_wait(g);
	if (err)
		return err;
	for (w = 0; w < PMAC_WORDS; w++)
		v[w] = gsw_rd(g, PMAC_TBL_VAL(w));
	return 0;
}

/* wav500_pmac_lock held */
static int pae_eg_write(void __iomem *g, u32 port, unsigned int i,
			const u16 *val)
{
	u32 addr = pae_eg_addr(port, i);
	u16 v[PMAC_WORDS];
	unsigned int w;
	int err;

	err = pae_pmac_wait(g);
	if (err)
		return err;
	gsw_wr(g, PMAC_TBL_ADDR, addr);
	for (w = 0; w < PMAC_WORDS; w++)
		gsw_wr(g, PMAC_TBL_VAL(w), val[w]);
	gsw_wr(g, PMAC_TBL_CTRL, PMAC_TBL_CTRL_BAS | PMAC_TBL_CTRL_WRITE |
	       FIELD_PREP(PMAC_TBL_CTRL_TABLE, PMAC_TABLE_EGRESS));
	/* port 2 in between, so the value registers cannot still hold ours */
	err = pae_eg_read(g, pae_eg_addr(2, i), v);
	if (!err)
		err = pae_eg_read(g, addr, v);
	if (err)
		return err;
	if (!pae_eg_same(v, val)) {
		pr_err("DC6: egress port %u entry 0x%03x reads %04x %04x %04x %04x %04x, wanted %04x %04x %04x\n",
		       port, addr, v[0], v[1], v[2], v[3], v[4],
		       val[0], val[1], val[2]);
		return -EIO;
	}
	return 0;
}

int wav500_pae_eg_write(struct wav500_pae_hw *hw, unsigned int i, bool redirect)
{
	unsigned long flags;
	int err;

	if (i >= DC_PAE_EG_ENTRIES)
		return -EINVAL;
	spin_lock_irqsave(&wav500_pmac_lock, flags);
	err = pae_eg_write(hw->gsw, hw->port, i,
			   redirect ? pae_eg_redir : pae_eg_boot);
	spin_unlock_irqrestore(&wav500_pmac_lock, flags);
	return err;
}

int wav500_pae_eg_restore(struct wav500_pae_hw *hw)
{
	unsigned int i;
	int err, ret = 0;

	for (i = 0; i < DC_PAE_EG_ENTRIES; i++) {
		err = wav500_pae_eg_write(hw, i, false);
		if (err && err != -ETIMEDOUT)	/* once more */
			err = wav500_pae_eg_write(hw, i, false);
		if (err)
			ret = err;
		/* a table that stays busy: no 64 such polls with irqs off */
		if (err == -ETIMEDOUT)
			break;
	}
	return ret;
}

int wav500_pae_eg_check(struct wav500_pae_hw *hw)
{
	struct wav500_pae_eg eg;
	unsigned long flags;
	u16 v[PMAC_WORDS];
	int err;

	spin_lock_irqsave(&wav500_pmac_lock, flags);
	err = pae_eg_read(hw->gsw, pae_eg_addr(2, 0), v);
	spin_unlock_irqrestore(&wav500_pmac_lock, flags);
	if (err)
		return err;
	if (!pae_eg_same(v, pae_eg_port2)) {
		pr_err("DC6: egress port 2 entry reads %04x %04x %04x %04x %04x, not the boot value\n",
		       v[0], v[1], v[2], v[3], v[4]);
		err = -EIO;
	}
	wav500_pae_eg_count(hw, &eg);
	if (eg.ch0 != DC_PAE_EG_ENTRIES) {
		pr_err("DC6: egress port %u: %u of %u entries hold the boot value\n",
		       hw->port, eg.ch0, DC_PAE_EG_ENTRIES);
		if (eg.same)
			pr_err("DC6: egress port %u: first other entry 0x%03x reads %04x %04x %04x %04x %04x, %u entries share its words 0..2\n",
			       hw->port, eg.addr, eg.raw[0], eg.raw[1], eg.raw[2],
			       eg.raw[3], eg.raw[4], eg.same);
		err = -EIO;
	}
	return err;
}

void wav500_pae_eg_count(struct wav500_pae_hw *hw, struct wav500_pae_eg *r)
{
	unsigned long flags;
	u16 v[PMAC_WORDS];
	unsigned int i;
	u32 addr;
	int err;

	memset(r, 0, sizeof(*r));
	for (i = 0; i < DC_PAE_EG_ENTRIES; i++) {
		addr = pae_eg_addr(hw->port, i);
		spin_lock_irqsave(&wav500_pmac_lock, flags);
		err = pae_eg_read(hw->gsw, addr, v);
		spin_unlock_irqrestore(&wav500_pmac_lock, flags);
		if (err) {
			r->other++;
			continue;
		}
		if (pae_eg_same(v, pae_eg_boot)) {
			r->ch0++;
			continue;
		}
		if (pae_eg_same(v, pae_eg_redir))
			r->ch5++;
		else
			r->other++;
		if (!r->same) {
			r->addr = addr;
			memcpy(r->raw, v, sizeof(r->raw));
			r->same = 1;
		} else if (pae_eg_same(v, r->raw)) {
			r->same++;
		}
	}
}

void wav500_pae_eqm_read(struct wav500_pae_hw *hw, struct wav500_pae_eqm *r)
{
	unsigned int w;

	r->cfg = __raw_readl(hw->eqm + IGP_CFG);
	r->wm = __raw_readl(hw->eqm + IGP_WM);
	r->pocc = __raw_readl(hw->eqm + IGP_POCC);
	r->eqpc = __raw_readl(hw->eqm + IGP_EQPC);
	r->dicc = __raw_readl(hw->eqm + IGP_DICC);
	for (w = 0; w < 4; w++)
		r->disc[w] = __raw_readl(hw->eqm + IGP_DISC(w));
}

/* In memory a big endian descriptor is DW1, DW0, DW3, DW2. */
void wav500_pae_sdesc_read(struct wav500_pae_hw *hw, unsigned int i, u32 dw[4])
{
	void __iomem *d = hw->sdesc + (i & 1) * 16;

	dw[3] = __raw_readl(d + 0x8);	/* the commit word first */
	rmb();
	dw[1] = __raw_readl(d + 0x0);
	dw[0] = __raw_readl(d + 0x4);
	dw[2] = __raw_readl(d + 0xc);
}

/* the window @name of the buffer manager starts at @phys */
static int pae_window(struct device_node *np, const char *name, u32 phys,
		      u32 size)
{
	struct resource res;
	int idx = of_property_match_string(np, "reg-names", name);

	if (idx < 0 || of_address_to_resource(np, idx, &res) ||
	    res.start != phys || resource_size(&res) < size) {
		pr_err("DC6: the buffer manager's %s window is not at 0x%x\n",
		       name, phys);
		return -ENODEV;
	}
	return 0;
}

int wav500_pae_hw_map(struct wav500_pae_hw *hw)
{
	struct device_node *np;
	int err;

	if (hw->sdesc)
		return 0;
	np = of_find_compatible_node(NULL, NULL, "lantiq,xrx500-cbm");
	if (!np)
		return -ENODEV;
	err = pae_window(np, "eqm", DC_EQM_PHYS, DC_EQM_SIZE);
	if (!err)
		err = pae_window(np, "dma-desc", DC_DESC_PHYS,
				 DC_SDESC_PORT8 + DC_SDESC_BYTES);
	of_node_put(np);
	if (err)
		return err;
	if (!hw->gsw)
		hw->gsw = gsw_map();
	if (!hw->eqm)
		hw->eqm = ioremap(DC_EQM_PHYS + DC_EQM_PORT8,
				  DC_EQM_PORT_BYTES);
	if (!hw->gsw || !hw->eqm)
		return -ENOMEM;
	hw->sdesc = ioremap(DC_DESC_PHYS + DC_SDESC_PORT8, DC_SDESC_BYTES);
	return hw->sdesc ? 0 : -ENOMEM;
}
