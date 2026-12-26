/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * GSWIP-R register numbers, the packet MAC ingress table and the port
 * counters, taken unchanged from wav500-dc5/probe52/src/dc5.h (stages 5-0 to
 * 5-2 ran with it). Only the step log and its module parameter are left out.
 *
 * Register numbers are WORD numbers, the byte offset is four times that
 * (the switch driver's regmap uses REGMAP_UPSHIFT(2) and readl/writel).
 */
#ifndef DC5_HW_H
#define DC5_HW_H

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/string.h>
#include <linux/xrx500_dc.h>

#include "hdma_regs.h"
#include "lantiq_gswip.h"

/* ---- GSWIP-R ---- */

#define GSWR_PHYS			0x1a000000
#define GSWR_SIZE			0x4000

#define GSW_PMAP1			0x453	/* monitoring port map */
#define GSW_PMAP2			0x454	/* default multicast/broadcast */
#define GSW_PMAP3			0x455	/* default unknown unicast */
#define GSW_PCE_GCTRL_0			0x456
#define GSW_PCE_GCTRL_1			0x457
#define GSW_PCTRL_0(p)			(0x480 + (p) * 0xa)
#define  GSW_PCTRL_0_FORWARDING		0x7	/* PSTATE, bits 2:0 */
#define GSW_PCTRL_3(p)			(0x483 + (p) * 0xa)
#define  GSW_PCTRL_3_LNDIS		BIT(15)
#define GSW_VCTRL(p)			(0x485 + (p) * 0xa)
#define GSW_DEFPVID(p)			(0x486 + (p) * 0xa)
#define GSW_BM_PCFG(p)			(0x080 + (p) * 2)
#define GSW_FDMA_PCTRL(p)		(0xa80 + (p) * 6)
#define GSW_SDMA_PCTRL(p)		(0xbc0 + (p) * 6)
#define  GSW_SDMA_PCTRL_EN		BIT(0)
#define GSW_SDMA_PRIO(p)		(0xbc1 + (p) * 6)
#define  GSW_SDMA_PRIO_USIGN		0x4	/* frames without FCS */

static_assert(GSW_PMAP1 == GSWIP_PCE_PMAP1);
static_assert(GSW_PMAP2 == GSWIP_PCE_PMAP2);
static_assert(GSW_PMAP3 == GSWIP_PCE_PMAP3);
static_assert(GSW_PCE_GCTRL_0 == GSWIP_PCE_GCTRL_0);
static_assert(GSW_PCE_GCTRL_1 == GSWIP_PCE_GCTRL_1);
static_assert(GSW_PCTRL_0(8) == GSWIP_PCE_PCTRL_0p(8));
static_assert(GSW_PCTRL_0_FORWARDING ==
	      GSWIP_PCE_PCTRL_0_PSTATE_FORWARDING);
static_assert(GSW_PCTRL_3(8) == GSWIP_PCE_PCTRL_3p(8));
static_assert(GSW_PCTRL_3_LNDIS == GSWIP_PCE_PCTRL_3_LNDIS);
static_assert(GSW_VCTRL(8) == GSWIP_PCE_VCTRL(8));
static_assert(GSW_DEFPVID(8) == GSWIP_PCE_DEFPVID(8));
static_assert(GSW_BM_PCFG(8) == GSWIP_BM_PCFGp(8));
static_assert(GSW_FDMA_PCTRL(8) == GSWIP_FDMA_PCTRLp(8));
static_assert(GSW_SDMA_PCTRL(8) == GSWIP_SDMA_PCTRLp(8));
static_assert(GSW_SDMA_PCTRL_EN == GSWIP_SDMA_PCTRL_EN);

static inline u32 gsw_rd(void __iomem *base, u32 reg)
{
	return readl(base + reg * 4);
}

static inline void gsw_wr(void __iomem *base, u32 reg, u32 val)
{
	writel(val, base + reg * 4);
}

/* The GSWIP-R window as the device tree names it. */
static inline void __iomem *gsw_map(void)
{
	struct device_node *np;
	struct resource res;
	void __iomem *base;
	int err;

	np = of_find_compatible_node(NULL, NULL, "lantiq,xrx500-gswip-r");
	if (!np) {
		pr_err("no lantiq,xrx500-gswip-r node\n");
		return NULL;
	}
	err = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (err || res.start != GSWR_PHYS || resource_size(&res) != GSWR_SIZE) {
		pr_err("GSWIP-R node is not at 0x%x+0x%x\n", GSWR_PHYS,
		       GSWR_SIZE);
		return NULL;
	}
	base = ioremap(res.start, GSWR_SIZE);
	if (!base)
		pr_err("ioremap GSWIP-R failed\n");
	return base;
}

/* ---- packet MAC ingress table: one entry per DMA transmit channel ---- */

#define PMAC_TBL_VAL(x)			(0xd44 - (x))
#define PMAC_TBL_ADDR			0xd45
#define PMAC_TBL_CTRL			0xd46
#define  PMAC_TBL_CTRL_BAS		BIT(15)	/* busy / start */
#define  PMAC_TBL_CTRL_WRITE		BIT(5)	/* clear for a read */
#define  PMAC_TBL_CTRL_TABLE		GENMASK(2, 0)
#define PMAC_TABLE_INGRESS		1
#define PMAC_WORDS			5

/* word 4 of an ingress entry; a set bit means "use the default header" */
#define IG_PMAC_PRESENT			BIT(0)
#define IG_SPID_DEFAULT			BIT(1)
#define IG_SUBID_DEFAULT		BIT(2)
#define IG_CLASS_ENA			BIT(3)
#define IG_PMAP_ENA			BIT(4)
#define IG_CLASS_DEFAULT		BIT(5)
#define IG_PMAP_DEFAULT			BIT(6)
#define IG_ERR_DISCARD			BIT(7)

/* What the switch driver leaves in the entries at boot. */
static const u16 ig_boot_ch0[PMAC_WORDS] = { 0, 0x0190, 0, 0x0001, 0x00ad };
static const u16 ig_boot_ch7[PMAC_WORDS] = { 0, 0x0190, 0, 0x0080, 0x00af };

static inline int pmac_wait(void __iomem *g)
{
	int i;

	for (i = 0; i < 1000; i++) {
		if (!(gsw_rd(g, PMAC_TBL_CTRL) & PMAC_TBL_CTRL_BAS))
			return 0;
		udelay(50);
	}
	pr_err("packet MAC table stays busy, CTRL 0x%x\n",
	       gsw_rd(g, PMAC_TBL_CTRL));
	return -ETIMEDOUT;
}

/*
 * The switch driver writes this table from its setup() only, so no lock is
 * shared with it.
 */
static inline int pmac_ig_read(void __iomem *g, unsigned int chan,
			       u16 val[PMAC_WORDS])
{
	unsigned int i;
	int err;

	err = pmac_wait(g);
	if (err)
		return err;
	gsw_wr(g, PMAC_TBL_ADDR, chan);
	gsw_wr(g, PMAC_TBL_CTRL, PMAC_TBL_CTRL_BAS |
	       FIELD_PREP(PMAC_TBL_CTRL_TABLE, PMAC_TABLE_INGRESS));
	err = pmac_wait(g);
	if (err)
		return err;
	for (i = 0; i < PMAC_WORDS; i++)
		val[i] = gsw_rd(g, PMAC_TBL_VAL(i));
	return 0;
}

static inline bool pmac_same(const u16 *a, const u16 *b)
{
	return !memcmp(a, b, PMAC_WORDS * sizeof(*a));
}

static inline void pmac_ig_print(const char *what, unsigned int chan,
				 const u16 *v)
{
	pr_err("%s ingress ch%u: val0..4 %04x %04x %04x %04x %04x (present=%u spid_def=%u subid_def=%u class_ena=%u pmap_ena=%u class_def=%u pmap_def=%u errdisc=%u)\n",
	       what, chan, v[0], v[1], v[2], v[3], v[4],
	       !!(v[4] & IG_PMAC_PRESENT), !!(v[4] & IG_SPID_DEFAULT),
	       !!(v[4] & IG_SUBID_DEFAULT), !!(v[4] & IG_CLASS_ENA),
	       !!(v[4] & IG_PMAP_ENA), !!(v[4] & IG_CLASS_DEFAULT),
	       !!(v[4] & IG_PMAP_DEFAULT), !!(v[4] & IG_ERR_DISCARD));
}

/* ---- port counters ---- */

/*
 * The buffer manager's counter RAM, read the way the switch driver reads it
 * (gswip_bcm_ram_entry_read). There is no ethtool on the router and the
 * netdev statistics do not count what the switch forwards by itself.
 * The bank of a port is gswip_xrx500_rmon_table[]: ports 0 to 6 have their own
 * number, port 15 is 23. From port 8 up the bank is port + 8 (vendor
 * gsw_flow_core.c), so port 8, which the driver names no bank for, is 16.
 *
 * Ports 2 to 5 of this switch have no wire but are a way out: the routing
 * macro uses them as virtual ports for the front ports of the same number on
 * the LAN switch, and what goes there leaves on a LAN jack. Jacks per the
 * device tree: 2 = lan4, 3 = lan2, 4 = lan1, 5 = lan3.
 */
#define MIB_BANK_CPU		0
#define MIB_BANK_WAN		23
#define MIB_FRONT_FIRST		2	/* bank = port */
#define MIB_FRONT_NUM		4

/* offsets inside a bank (enum gswip_rmon_counter) */
#define MIB_TX_GOOD		0x0c
#define MIB_TX_DROPPED		0x10
#define MIB_TX_ACM_DROPPED	0x11
#define MIB_RX_DROPPED		0x18
#define MIB_RX_FILTERED		0x19
#define MIB_RX_GOOD		0x1f

/* u32 only: the difference of two samples is taken word by word */
struct dc5_mib {
	u32 wan_tx, wan_drop, wan_acm, wan_rx, cpu_tx, cpu_drop, cpu_acm;
	struct {
		u32 tx, drop, acm;
	} front[MIB_FRONT_NUM];
	u32 p8_rx, p8_filtered, p8_dropped, p8_tx, p8_txdrop, p8_txacm;
};

static inline u32 mib_read(void __iomem *g, unsigned int bank, unsigned int off)
{
	u32 v;
	int i;

	gsw_wr(g, GSWIP_BM_RAM_ADDR, off);
	v = gsw_rd(g, GSWIP_BM_RAM_CTRL) &
	    ~(GSWIP_BM_RAM_CTRL_ADDR_MASK | GSWIP_BM_RAM_CTRL_OPMOD |
	      GSWIP_BM_RAM_CTRL_BAS);
	gsw_wr(g, GSWIP_BM_RAM_CTRL, v | bank | GSWIP_BM_RAM_CTRL_BAS);
	for (i = 0; i < 1000; i++) {
		if (!(gsw_rd(g, GSWIP_BM_RAM_CTRL) & GSWIP_BM_RAM_CTRL_BAS))
			return gsw_rd(g, GSWIP_BM_RAM_VAL(0)) |
			       gsw_rd(g, GSWIP_BM_RAM_VAL(1)) << 16;
		udelay(10);
	}
	pr_err("counter RAM stays busy (bank %u, offset 0x%x)\n", bank, off);
	return ~0U;
}

/* @p8: the bank of the slot's port, its number plus 8 (16 for port 8) */
static inline void mib_sample(void __iomem *g, struct dc5_mib *m,
			      unsigned int p8)
{
	unsigned int i;

	m->wan_tx = mib_read(g, MIB_BANK_WAN, MIB_TX_GOOD);
	m->wan_drop = mib_read(g, MIB_BANK_WAN, MIB_TX_DROPPED);
	m->wan_acm = mib_read(g, MIB_BANK_WAN, MIB_TX_ACM_DROPPED);
	m->wan_rx = mib_read(g, MIB_BANK_WAN, MIB_RX_GOOD);
	m->cpu_tx = mib_read(g, MIB_BANK_CPU, MIB_TX_GOOD);
	m->cpu_drop = mib_read(g, MIB_BANK_CPU, MIB_TX_DROPPED);
	m->cpu_acm = mib_read(g, MIB_BANK_CPU, MIB_TX_ACM_DROPPED);
	for (i = 0; i < MIB_FRONT_NUM; i++) {
		unsigned int bank = MIB_FRONT_FIRST + i;

		m->front[i].tx = mib_read(g, bank, MIB_TX_GOOD);
		m->front[i].drop = mib_read(g, bank, MIB_TX_DROPPED);
		m->front[i].acm = mib_read(g, bank, MIB_TX_ACM_DROPPED);
	}
	m->p8_rx = mib_read(g, p8, MIB_RX_GOOD);
	m->p8_filtered = mib_read(g, p8, MIB_RX_FILTERED);
	m->p8_dropped = mib_read(g, p8, MIB_RX_DROPPED);
	m->p8_tx = mib_read(g, p8, MIB_TX_GOOD);
	m->p8_txdrop = mib_read(g, p8, MIB_TX_DROPPED);
	m->p8_txacm = mib_read(g, p8, MIB_TX_ACM_DROPPED);
}

/* ---- DMA1TX ---- */

#define DC5_DMA_CHAN	XRX500_DMA_CHAN(XRX500_DMA1TX, 0, 7)
/* DMA1TX channel 0: the kernel's upload relay (LAN receive into GSWIP-R) */
#define DC5_RELAY_CHAN	XRX500_DMA_CHAN(XRX500_DMA1TX, 0, 0)

/*
 * channel register; selects the channel, writes nothing else
 *
 * The kernel waits for a channel to stop or to finish a reset without the
 * controller lock, reading whichever channel is selected at that moment. The
 * only DMA1TX channel it does that to while this module runs is the relay's,
 * so after reading another one the selection is put back there.
 */
static inline u32 dc5_chan_rd(u32 chan, u32 reg)
{
	u32 v = 0xdeadbeef, park;
	int err = ltq_dma_chan_reg_rmw(chan, reg, 0, 0, &v);

	if (err)
		pr_err("DMA channel 0x%x register 0x%x: error %d\n", chan, reg,
		       err);
	if (chan != DC5_RELAY_CHAN && (chan >> 24) == XRX500_DMA1TX)
		ltq_dma_chan_reg_rmw(DC5_RELAY_CHAN, DMA_CCTRL, 0, 0, &park);
	return v;
}

/* the channel class is what names the packet MAC ingress entry */
static inline u32 dc5_cctrl_class(u32 cctrl)
{
	return ((cctrl & DMA_CCTRL_CLASS) >> DMA_CCTRL_CLASS_S) |
	       (((cctrl & DMA_CCTRL_CLASSH) >> DMA_CCTRL_CLASSH_S) << 3);
}

#endif /* DC5_HW_H */
