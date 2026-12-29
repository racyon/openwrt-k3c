// SPDX-License-Identifier: GPL-2.0-only
/*
 * DirectConnect, stage 5-4: what the card receives goes through the switch.
 *
 * The dev2soc ring of stage 4c (1024 descriptors in DRAM) is also the ring of
 * DMA1TX channel 7. The card writes a descriptor with OWN set, the DMA engine
 * reads it and the RD buffer and puts the frame into GSWIP-R, where the
 * packet MAC ingress entry of channel 7 makes it arrive from port 8. It comes
 * back to the processor on the conduit of "wan" and the hook here hands it to
 * the virtual interface of its station.
 *
 * What the CPU does with the ring by default (as stage 5-3):
 *  - count the entries the engine has completed (C set, OWN clear);
 *  - no sooner than dc_rx_hold_us later, clear their status word and only
 *    then tell the card how many it may use again. OWN may be cleared before
 *    the engine has read the whole buffer, hence the delay.
 * With dc_msg0_umt=1 the UMT tells the card (wav500_dc_umt.c). Then the CPU
 * writes neither the ring nor the doorbell: the card may reuse an entry before
 * the CPU looks at it. It counts what the engine's descriptor pointer has
 * passed, checks what it finds there, and watches for a standstill.
 * The CPU never reads a received buffer and never builds a descriptor.
 *
 * The switch settings are the ones stages 5-1 and 5-2 ran with. Anything
 * unexpected turns the channel off for good (until reboot).
 *
 * Stage 6-5: "dc_route" also lets the routing engine see port 8's frames, see
 * "hardware routing" below. 0 (off) until written.
 */

#include <linux/etherdevice.h>
#include <linux/ip.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/rcupdate.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/xrx500_dc.h>
#include <net/dsa.h>
#include <net/net_namespace.h>

#include "dc5_hw.h"
#include "wav500.h"
#include "wav500_short.h"
#include "wav500_dc_hw.h"
#include "wav500_dc_pae.h"	/* wav500_pmac_lock */
#include "wav500_dc_rx.h"
#include "wav500_dc_umt.h"

#define DC_PMAC_LEN		8
/* the slot's DMA1TX channel, 7 or 8 */
#define DC_RX_DMA(x)		XRX500_DMA_CHAN(XRX500_DMA1TX, 0, (x)->slot->chan)
#define DC_RX_STALL		HZ
#define DC_RX_LOG		8
/* per doorbell write: the largest count stage 4c is known to have written */
#define DC_RX_CHUNK		64U
#define DC_RX_STEP_MS		100
/* CDPTNR per 16-byte descriptor (seen in stages 5-1 to 5-3) */
#define DC_RX_PTR_STEP		8

#define DC_RXD_OWN		BIT(31)
#define DC_RXD_C		BIT(30)
#define DC_RXD_SOP_EOP		(BIT(29) | BIT(28))
#define DC_RXD_BOFF(ctl)	(((ctl) >> 23) & 7)

/* packet MAC ingress of the channel: default header with the slot's port as
 * the source, no port map
 */
#define DC_IG_W4	(IG_SPID_DEFAULT | IG_PMAP_ENA | IG_PMAP_DEFAULT | \
			 IG_ERR_DISCARD)
static_assert(DC_IG_W4 == 0x00d2);

static void dc_ig_new(const struct wav500_dc_hw *slot, u16 v[PMAC_WORDS])
{
	v[0] = 0;
	v[1] = (slot->ep << 4) << 8;
	v[2] = 0;
	v[3] = 0xffff;
	v[4] = DC_IG_W4;
}

/* what the switch driver wrote for a channel at boot (its loop) */
static void dc_ig_boot(unsigned int chan, u16 v[PMAC_WORDS])
{
	v[0] = 0;
	v[1] = ((((chan & 0x8) >> 3) * 2 + 1) << 8) | 0x90;
	v[2] = 0;
	v[3] = BIT(chan);
	v[4] = 0x00af;
}

/*
 * probe78, the second slot: the port of GSWIP-R nothing has used since boot.
 * These are the values port 8 had at boot on this hardware; port 9 is taken
 * to have the same, and is left alone if it does not.
 */
static const u16 dc_port_boot[5] = {
	0x0027, 0x0000, 0x0012, 0x5102, 0x0018	/* PCTRL_0, PCTRL_3, SDMA_PRIO,
						 * SDMA_PCTRL, FDMA_PCTRL
						 */
};

/* the counter RAM's address and control registers exist once */
static DEFINE_MUTEX(dc_mib_lock);

static uint dc_rx_hold_us = 200;
module_param(dc_rx_hold_us, uint, 0644);
MODULE_PARM_DESC(dc_rx_hold_us,
		 "DC trial: a completed receive entry is returned to the card no sooner than this");

static bool dc_allow_wan;
module_param(dc_allow_wan, bool, 0444);
MODULE_PARM_DESC(dc_allow_wan,
		 "DC trial: run with a link on the WAN port (not for the first run)");

/*
 * The relay (patch 960/961) uses DMA1TX channel 0 and the ingress entry of
 * that channel; this path uses channel 7 and its entry. Frames of the front
 * ports and of port 8 meet only in the processor.
 */
static bool dc_allow_relay;
module_param(dc_allow_relay, bool, 0444);
MODULE_PARM_DESC(dc_allow_relay,
		 "DC trial: run with the upload relay on, so that wired hardware offload stays");

/* a DMA1TX descriptor, as the card writes dev2soc: each pair transposed */
struct dc_rxd {
	u32 dw1;
	u32 dw0;
	u32 ctl;
	u32 addr;
};
static_assert(sizeof(struct dc_rxd) == 16);

struct dc_rx_rd {
	u32 pfn;
	u32 idx;
};

struct dc_rx_stats {
	/* NAPI of the radio */
	u32 done, returned, doorbells, max_held, bad_addr, nosopeop, excp;
	u32 pos_bad, pos_lead;	/* CDPTNR against the status words */
	u32 reused, odd;	/* dc_msg0_umt: what was found behind it */
	/* the hook: NAPI of the conduit */
	u32 hook, hook_port, hook_short, hook_nosta, hook_unauth, hook_novif;
	u32 hook_sid_diff, hook_vap_diff, hook_eapol, hook_mcast, delivered;
	u32 hook_to_sta;	/* of nosta: the destination is a station */
	u32 hook_fill, hook_cut;	/* as long as the card fills up to; cut */
};

/* one row of the switch's classification (flow) table, see "hardware routing" */
#define DC_PCE_KEYS		16
#define DC_PCE_VALS		10
#define DC_RT_ROWS		4	/* IPv4 and IPv6, TCP and UDP */

struct dc_pce_row {
	u16 key[DC_PCE_KEYS];
	u16 val[DC_PCE_VALS];
	bool valid;
};

struct wav500_dc_rxe {
	struct wav500_priv *priv;
	const struct wav500_dc_hw *slot;
	struct dc_rxd *ring;
	dma_addr_t ring_dma;
	u32 entries;		/* a power of two */
	struct dc_rx_rd *rd;	/* the RD pool, sorted by page */
	u32 rd_cnt;

	void __iomem *gsw;
	struct mutex mib_lock;	/* gsw against its removal */
	struct dc5_mib mib0;

	u16 ig_orig[PMAC_WORDS];
	u16 pctrl0_orig, pctrl3_orig, prio_orig, sdma_orig, fdma_orig;
	bool pmac_written, ports_written, hooked, requested, chan_touched;
	u8 route;		/* where our rules are, 0 nowhere; mib_lock */
	u8 route_fid;		/* dc_l2: their domain instead of 0; mib_lock */
	struct dc_pce_row rt_saved[DC_RT_ROWS];	/* what those rows held */
	u8 rt_rows;		/* how many are in; mib_lock */
	struct dc_pce_row short_saved;	/* what dc_short_row() held */
	u16 short_len;		/* 0: that rule is out; mib_lock */

	spinlock_t chan_lock;	/* chan_on and off */
	bool chan_on;
	bool off;
	bool verified;
	bool hw;		/* the UMT delivers MSG0 */

	/* free running; the ring index is the low bits. NAPI only */
	u32 chk;		/* next entry to see complete */
	u32 ret;		/* next entry to give back */
	u32 mark;		/* chk as it was at mark_time */
	ktime_t mark_time;
	u32 stall_at;
	unsigned long stall_since;
	u32 logged, hook_logged, to_sta_logged;

	struct dc_rx_stats st;
};

#define rx_info(x, fmt, ...)						\
	dev_info(&(x)->priv->pdev->dev, "DC6: " fmt "\n", ##__VA_ARGS__)
#define rx_err(x, fmt, ...)						\
	dev_err(&(x)->priv->pdev->dev, "DC6: " fmt "\n", ##__VA_ARGS__)
/* announce an access and give the line time to get out of the router */
#define rx_step(x, fmt, ...)						\
	do {								\
		rx_err(x, ">> rx: " fmt, ##__VA_ARGS__);		\
		msleep(DC_RX_STEP_MS);					\
	} while (0)

/* ---- channel off ---- */

void wav500_dc_rxe_off(struct wav500_dc_rxe *x, const char *why)
{
	unsigned long flags;
	bool was_on, stuck = false;
	int i;

	if (!x)
		return;
	/* first: nothing may go on to the card by itself */
	wav500_dc_umt_kill(x->slot->slot, why);
	spin_lock_irqsave(&x->chan_lock, flags);
	WRITE_ONCE(x->off, true);
	was_on = x->chan_on;
	if (was_on) {
		ltq_dma_chan_off(DC_RX_DMA(x));
		/* its wait is not locked against other channel selects */
		for (i = 0; i < 1000; i++) {
			if (!(dc5_chan_rd(DC_RX_DMA(x), DMA_CCTRL) & DMA_CCTRL_ON))
				break;
			udelay(1);
		}
		stuck = i == 1000;
		if (!stuck)
			x->chan_on = false;
	}
	spin_unlock_irqrestore(&x->chan_lock, flags);
	if (stuck)
		rx_err(x, "STOP: DMA1TX ch%u DID NOT STOP (%s), reboot",
		       x->slot->chan, why);
	else if (was_on)
		rx_err(x, "DMA1TX ch%u off: %s", x->slot->chan, why);
}

/* ---- the RD pool ---- */

static int dc_rx_rd_cmp(const void *a, const void *b)
{
	const struct dc_rx_rd *x = a, *y = b;

	return x->pfn < y->pfn ? -1 : x->pfn > y->pfn;
}

/*
 * The DMA engine takes the descriptor's address as a physical one. There is
 * no dma-ranges for this PCIe bus, so what the card is told is physical; check
 * that once, and remember the pages.
 */
static int dc_rx_rd_init(struct wav500_dc_rxe *x)
{
	struct wav500_dp_ring *ring = &x->priv->rx_ring;
	struct device *dev = &x->priv->pdev->dev;
	u32 i;

	x->rd_cnt = ring->buf_count;
	x->rd = devm_kmalloc_array(dev, x->rd_cnt, sizeof(*x->rd), GFP_KERNEL);
	if (!x->rd)
		return -ENOMEM;
	for (i = 0; i < x->rd_cnt; i++) {
		u64 dma = ring->rx_dmas[i];

		if (dma != (u64)page_to_phys(ring->rx_pages[i]) ||
		    offset_in_page((unsigned long)dma) || dma < PHYS_OFFSET) {
			rx_err(x, "bus address %pad of RX page %u is not its physical address",
			       &ring->rx_dmas[i], i);
			return -EINVAL;
		}
		x->rd[i].pfn = dma >> PAGE_SHIFT;
		x->rd[i].idx = i;
	}
	sort(x->rd, x->rd_cnt, sizeof(*x->rd), dc_rx_rd_cmp, NULL);
	return 0;
}

/* The RD buffer an address with its byte offset lies in, or -1 */
static int dc_rx_rd_find(const struct wav500_dc_rxe *x, u32 addr, u32 ctl)
{
	u32 pfn = addr >> PAGE_SHIFT, lo = 0, hi = x->rd_cnt;

	if ((addr & ~PAGE_MASK) + DC_RXD_BOFF(ctl) >= WAV500_RX_BUF_SIZE)
		return -1;
	while (lo < hi) {
		u32 mid = (lo + hi) / 2;

		if (x->rd[mid].pfn == pfn)
			return x->rd[mid].idx;
		if (x->rd[mid].pfn < pfn)
			lo = mid + 1;
		else
			hi = mid;
	}
	return -1;
}

/* ---- the ring, NAPI only ---- */

static void dc_rx_dump(struct wav500_dc_rxe *x, u32 n)
{
	const struct dc_rxd *d = &x->ring[n & (x->entries - 1)];

	rx_err(x, "entry %u (ring %u): dw1 %08x dw0 %08x ctl %08x addr %08x",
	       n, n & (x->entries - 1), READ_ONCE(d->dw1), READ_ONCE(d->dw0),
	       READ_ONCE(d->ctl), READ_ONCE(d->addr));
}

/*
 * Give entries back once they have been complete for dc_rx_hold_us. The
 * status words are cleared before the card learns that it may write them.
 */
static void dc_rx_release(struct wav500_dc_rxe *x)
{
	struct wav500_dp_ring *ring = &x->priv->rx_ring;
	ktime_t now = ktime_get();
	u32 i, n;

	if (x->mark == x->ret) {
		x->mark = x->chk;
		x->mark_time = now;
	}
	if (x->mark == x->ret ||
	    ktime_us_delta(now, x->mark_time) < READ_ONCE(dc_rx_hold_us))
		return;

	while (x->ret != x->mark) {
		n = min(x->mark - x->ret, DC_RX_CHUNK);
		for (i = 0; i < n; i++)
			WRITE_ONCE(x->ring[(x->ret + i) & (x->entries - 1)].ctl,
				   0);
		wmb();
		wav500_w32(x->priv, ring->doorbell_off, n);
		x->ret += n;
		x->st.returned += n;
		x->st.doorbells++;
	}
	x->mark = x->chk;
	x->mark_time = now;
}

/*
 * An entry the card has written: its buffer is one of the RD pool and it is a
 * whole frame. Fragments (no SOP or EOP) are not handled: stop.
 */
static bool dc_rx_entry_ok(struct wav500_dc_rxe *x, const struct dc_rxd *d,
			   u32 ctl)
{
	u32 addr;
	int idx;

	dma_rmb();
	addr = READ_ONCE(d->addr);
	idx = dc_rx_rd_find(x, addr, ctl);
	if (idx < 0) {
		/* the engine has already read it: stop at once */
		x->st.bad_addr++;
		dc_rx_dump(x, x->chk);
		wav500_dc_fail(x->priv, "DMA1TX completed an address outside the RD pool");
		return false;
	}
	if ((ctl & DC_RXD_SOP_EOP) != DC_RXD_SOP_EOP) {
		x->st.nosopeop++;
		dc_rx_dump(x, x->chk);
		wav500_dc_fail(x->priv, "a dev2soc entry without SOP and EOP (fragment)");
		return false;
	}
	if (x->logged < DC_RX_LOG) {
		x->logged++;
		rx_info(x, "rx[%u] dw1 %08x dw0 %08x ctl %08x addr %08x (RD %d)",
			x->chk, READ_ONCE(d->dw1), READ_ONCE(d->dw0),
			ctl, addr, idx);
	}
	return true;
}

/* CDPTNR, where the engine stands, as a ring index */
static bool dc_rx_pos(struct wav500_dc_rxe *x, u32 *pos)
{
	u32 off = dc5_chan_rd(DC_RX_DMA(x), DMA_CDPTNR) -
		  lower_32_bits(x->ring_dma);

	if (off >= x->entries * DC_RX_PTR_STEP || off % DC_RX_PTR_STEP)
		return false;
	*pos = off / DC_RX_PTR_STEP;
	return true;
}

/*
 * The CPU mode's check of what the HW mode counts with: the engine is at or
 * ahead of the CPU's count, and never past what was not given back.
 */
static void dc_rx_pos_check(struct wav500_dc_rxe *x)
{
	u32 pos, lead;

	if (!dc_rx_pos(x, &pos)) {
		x->st.pos_bad++;
		return;
	}
	lead = (pos - x->chk) & (x->entries - 1);
	if (lead > x->entries - (x->chk - x->ret))
		x->st.pos_bad++;
	else if (lead > x->st.pos_lead)
		x->st.pos_lead = lead;
}

/* count what has completed and give it back */
static int dc_rx_take_cpu(struct wav500_dc_rxe *x, int budget)
{
	int n = 0;

	/* never past the entries not yet given back: those still read done */
	while (n < budget && x->chk - x->ret < x->entries) {
		const struct dc_rxd *d = &x->ring[x->chk & (x->entries - 1)];
		u32 ctl = READ_ONCE(d->ctl);

		if ((ctl & (DC_RXD_OWN | DC_RXD_C)) != DC_RXD_C)
			break;
		if (!dc_rx_entry_ok(x, d, ctl))
			return n;
		x->chk++;
		x->st.done++;
		n++;
		WRITE_ONCE(x->verified, true);
	}
	if (x->chk - x->ret > x->st.max_held)
		x->st.max_held = x->chk - x->ret;
	dc_rx_pos_check(x);
	dc_rx_release(x);
	return n;
}

/*
 * HW mode: what the engine has passed since the last poll is new (polls come
 * about 1 ms apart, the ring holds 1024). Such an entry may already carry the
 * card's next frame (OWN set). Nothing is written.
 */
static int dc_rx_take_hw(struct wav500_dc_rxe *x, int budget)
{
	u32 mask = x->entries - 1, pos, lead;
	int n = 0;

	if (!dc_rx_pos(x, &pos)) {
		x->st.pos_bad++;
		wav500_dc_fail(x->priv, "DMA1TX: CDPTNR outside the ring");
		return 0;
	}
	lead = (pos - x->chk) & mask;
	if (lead > x->st.max_held)
		x->st.max_held = lead;
	while (n < budget && (u32)n < lead) {
		const struct dc_rxd *d = &x->ring[x->chk & mask];
		u32 ctl = READ_ONCE(d->ctl);

		if (ctl & DC_RXD_OWN)
			x->st.reused++;
		else if (!(ctl & DC_RXD_C))
			x->st.odd++;
		if (ctl && !dc_rx_entry_ok(x, d, ctl))
			return n;
		x->chk++;
		x->ret = x->chk;	/* the CPU holds nothing */
		x->st.done++;
		n++;
		WRITE_ONCE(x->verified, true);
	}
	return n;
}

/* stop if the engine has been waiting at the same entry for a second */
static void dc_rx_stall(struct wav500_dc_rxe *x, bool waiting)
{
	u32 cdptnr;

	if (!waiting) {
		x->stall_since = 0;
		return;
	}
	if (!x->stall_since || x->stall_at != x->chk) {
		x->stall_at = x->chk;
		x->stall_since = jiffies | 1;
		return;
	}
	if (!time_after(jiffies, x->stall_since + DC_RX_STALL))
		return;
	cdptnr = dc5_chan_rd(DC_RX_DMA(x), DMA_CDPTNR);
	rx_err(x, "no completion for 1 s: CCTRL %08x CDPTNR %08x, done %u returned %u",
	       dc5_chan_rd(DC_RX_DMA(x), DMA_CCTRL), cdptnr, x->st.done,
	       x->st.returned);
	dc_rx_dump(x, x->chk);
	dc_rx_dump(x, x->chk + 1);
	wav500_dc_fail(x->priv, "a dev2soc entry does not complete (fragment, or ring out of step)");
}

/*
 * An entry the card has written that does not complete: the engine stands
 * there and nothing behind it moves. A fragment the card leaves to the host
 * (OWN clear) looks like this; so does a ring out of step.
 */
static void dc_rx_stall_check(struct wav500_dc_rxe *x)
{
	u32 ctl;
	bool waiting;

	if (x->chk - x->ret >= x->entries)
		return;
	ctl = READ_ONCE(x->ring[x->chk & (x->entries - 1)].ctl);
	if ((ctl & (DC_RXD_OWN | DC_RXD_C)) == DC_RXD_C) {
		x->stall_since = 0;	/* complete, counted next time */
		return;
	}
	waiting = ctl != 0;
	if (!waiting && x->chk + 1 - x->ret < x->entries)
		/* the card wrote the next one but not this one */
		waiting = READ_ONCE(x->ring[(x->chk + 1) &
					    (x->entries - 1)].ctl) & DC_RXD_OWN;
	dc_rx_stall(x, waiting);
}

/*
 * The same in HW mode, where an entry that reads complete may be one of the
 * last round: only once the count has reached the engine.
 */
static void dc_rx_stall_check_hw(struct wav500_dc_rxe *x)
{
	u32 mask = x->entries - 1, pos, ctl;
	bool waiting;

	if (!dc_rx_pos(x, &pos) || (x->chk & mask) != pos) {
		x->stall_since = 0;
		return;
	}
	ctl = READ_ONCE(x->ring[pos].ctl);
	waiting = (ctl & DC_RXD_OWN) || (ctl && !(ctl & DC_RXD_C)) ||
		  (READ_ONCE(x->ring[(pos + 1) & mask].ctl) & DC_RXD_OWN);
	dc_rx_stall(x, waiting);
}

int wav500_dc_rxe_poll(struct wav500_dc_rxe *x, int budget)
{
	struct wav500_priv *priv;
	struct wav500_dp_ring *ring;
	int n;
	u32 c;

	if (!x || READ_ONCE(x->off))
		return 0;
	priv = x->priv;
	ring = &priv->rx_ring;

	if (x->slot->umt)
		wav500_dc_umt_poll();
	n = x->hw ? dc_rx_take_hw(x, budget) : dc_rx_take_cpu(x, budget);
	if (READ_ONCE(x->off))
		return n;

	/* In DC mode this counter counts fragment exceptions. */
	if (ring->get_hds_off && ring->int_clear_off) {
		c = wav500_r32(priv, ring->get_hds_off);
		if (c) {
			wav500_w32(priv, ring->int_clear_off, c);
			x->st.excp += c;
			wav500_dc_fail(priv, "the card reports receive exceptions (fragments)");
			return n;
		}
	}
	if (x->hw)
		dc_rx_stall_check_hw(x);
	else
		dc_rx_stall_check(x);
	return n;
}

u32 wav500_dc_rxe_chk(struct wav500_dc_rxe *x)
{
	return x ? READ_ONCE(x->chk) : 0;
}

bool wav500_dc_rxe_verified(struct wav500_dc_rxe *x)
{
	return x && READ_ONCE(x->verified);
}

/* ---- the hook: conduit NAPI, under rcu_read_lock() ---- */

/*
 * A frame to one of our stations from a source that is none, so not sent by a
 * station. A frame the packet engine forwarded to port 8 shows up here if its
 * header names port 8 (stage 6-3a); it is then not seen on any interface.
 * Counted, the first few logged, and dropped like any unknown source. skb->data
 * is the Ethernet header, the packet MAC header is just before it.
 */
static void dc_rx_to_sta(struct wav500_dc_rxe *x, const struct sk_buff *skb)
{
	const struct ethhdr *eh = (const struct ethhdr *)skb->data;
	struct iphdr ip = { };
	__be16 port[2] = { };
	bool auth;
	u16 sid;
	u8 vap;

	if (is_multicast_ether_addr(eh->h_dest))
		return;
	for (vap = 0; vap < WAV500_MAX_VAPS; vap++)
		if (!wav500_sta_find_tx(x->priv, vap, eh->h_dest, &sid, &auth))
			break;
	if (vap == WAV500_MAX_VAPS)
		return;
	x->st.hook_to_sta++;
	if (x->to_sta_logged >= DC_RX_LOG)
		return;
	x->to_sta_logged++;
	/* a copy that does not fit leaves the zeros */
	if (eh->h_proto == htons(ETH_P_IP) &&
	    !skb_copy_bits(skb, ETH_HLEN, &ip, sizeof(ip)) && ip.ihl >= 5)
		skb_copy_bits(skb, ETH_HLEN + ip.ihl * 4, port, sizeof(port));
	rx_info(x, "hook: to a station from no station: pmac %8ph type 0x%04x %pI4:%u > %pI4:%u proto %u ttl %u",
		skb->data - DC_PMAC_LEN, ntohs(eh->h_proto), &ip.saddr,
		ntohs(port[0]), &ip.daddr, ntohs(port[1]), ip.protocol, ip.ttl);
}

static bool dc_rx_hook(void *ctx, struct sk_buff *skb, struct napi_struct *napi,
		       const struct xrx500_wlan_rx_info *info)
{
	struct wav500_dc_rxe *x = ctx;
	struct wav500_priv *priv = x->priv;
	const struct ethhdr *eh;
	struct wav500_vif *vif;
	struct net_device *ndev;
	bool auth = false, found = false, eapol;
	unsigned int len;
	u16 subif, sid = 0;
	u8 vap, i;

	x->st.hook++;
	if (info->sppid != x->slot->ep)
		x->st.hook_port++;
	if (!pskb_may_pull(skb, DC_PMAC_LEN + ETH_HLEN)) {
		x->st.hook_short++;
		goto drop;
	}
	subif = get_unaligned_be16(skb->data + 4) & 0x1fff;
	skb_pull(skb, DC_PMAC_LEN);
	eh = (const struct ethhdr *)skb->data;
	len = skb->len;
	eapol = eh->h_proto == htons(ETH_P_PAE);
	if (eapol)
		x->st.hook_eapol++;
	if (is_multicast_ether_addr(eh->h_dest))
		x->st.hook_mcast++;

	/*
	 * The station by the source address, on the SSID the card says: the
	 * address is the sender's word, and one of another SSID may belong to
	 * another network.
	 */
	vap = subif >> 8;
	vif = vap < WAV500_MAX_VAPS ? READ_ONCE(priv->vifs[vap]) : NULL;
	if (vif && wav500_vif_is_client(vif)) {
		/* The sender may be any host behind the access point joined:
		 * what the card says counts, and our own echo is dropped.
		 */
		if (!wav500_sta_rx_ok(vif, skb->data))
			goto drop;
		if (wav500_sta_tx_sid(vif, &sid, &auth) ||
		    subif != ((vap << 8) | (sid & 0xff))) {
			wav500_sta_rx_nosid(priv, vap, subif & 0xff);
			x->st.hook_nosta++;
			goto drop;
		}
		found = true;
	} else {
		if (vap < WAV500_MAX_VAPS)
			found = !wav500_sta_find_tx(priv, vap, eh->h_source,
						    &sid, &auth);
		for (i = 0; !found && i < WAV500_MAX_VAPS; i++) {
			if (!wav500_sta_find_tx(priv, i, eh->h_source, &sid,
						&auth)) {
				x->st.hook_vap_diff++;
				goto drop;
			}
		}
	}
	if (x->hook_logged < DC_RX_LOG) {
		x->hook_logged++;
		rx_info(x, "hook: %u bytes, ethertype 0x%04x, subif 0x%04x, sppid %u, conduit %u, station %s vap %u sid %u",
			len, ntohs(eh->h_proto), subif, info->sppid,
			info->conduit, found ? "found" : "unknown",
			found ? vap : 0, sid);
	}
	if (!found) {
		x->st.hook_nosta++;
		dc_rx_to_sta(x, skb);
		goto drop;
	}
	if (subif != ((vap << 8) | (sid & 0xff)))
		x->st.hook_sid_diff++;
	if (!auth && !eapol) {
		x->st.hook_unauth++;
		goto drop;
	}
	wav500_sta_touch_rx(priv, vap, sid, len, eh->h_proto, &auth);
	vif = READ_ONCE(priv->vifs[vap]);
	ndev = vif ? vif->ndev : NULL;
	if (!ndev || !netif_running(ndev)) {
		x->st.hook_novif++;
		goto drop;
	}
	if (len <= WAV500_SHORT_FILL && pskb_may_pull(skb, len)) {
		unsigned int real = wav500_short_len(skb->data, len);

		x->st.hook_fill++;
		if (real < len && !pskb_trim_rcsum(skb, real)) {
			x->st.hook_cut++;
			len = real;
		}
	}
	skb->protocol = eth_type_trans(skb, ndev);
	ndev->stats.rx_packets++;
	ndev->stats.rx_bytes += len;
	priv->rx_data_count++;
	x->st.delivered++;
	napi_gro_receive(napi, skb);
	return true;

drop:
	dev_kfree_skb_any(skb);
	return true;
}

static const struct xrx500_wlan_ops dc_rx_ops = {
	.rx = dc_rx_hook,
};

/* ---- preconditions ---- */

/*
 * Frames come back through the conduit of "wan", so both have to be up; with
 * no cable, nothing that goes wrong reaches the ISP.
 */
static int dc_rx_wan(struct wav500_dc_rxe *x, bool *up_out, bool *carrier_out)
{
	struct net_device *wan, *cd;
	bool cd_up = false;

	wan = dev_get_by_name(&init_net, "wan");
	if (!wan)
		return -ENODEV;
	*up_out = netif_running(wan);
	*carrier_out = *up_out && netif_carrier_ok(wan);
	cd = dev_get_by_index(&init_net, dev_get_iflink(wan));
	if (cd) {
		cd_up = cd != wan && netif_running(cd);
		dev_put(cd);
	}
	dev_put(wan);
	return cd_up ? 0 : -ENETDOWN;
}

/* With the upload relay on, DMA1TX channel 0 feeds the same switch. */
static bool dc_rx_relay_on(u32 *cctrl)
{
	*cctrl = dc5_chan_rd(DC5_RELAY_CHAN, DMA_CCTRL);
	return *cctrl & DMA_CCTRL_ON;
}

void wav500_dc_rxe_watch(struct wav500_dc_rxe *x)
{
	bool up = false, carrier = false;
	u32 cctrl;

	if (!x || READ_ONCE(x->off))
		return;
	dc_rx_wan(x, &up, &carrier);
	if (carrier && !dc_allow_wan)
		wav500_dc_fail(x->priv, "the WAN port got a link");
	else if (!dc_allow_relay && dc_rx_relay_on(&cctrl))
		wav500_dc_fail(x->priv, "the upload relay (DMA1TX ch0) came on");
}

/* ---- packet MAC ingress entry of the channel ---- */

/* the table registers are shared with the other slot and the egress table */
static int dc_rx_ig_read(struct wav500_dc_rxe *x, unsigned int chan,
			 u16 v[PMAC_WORDS])
{
	unsigned long flags;
	int err;

	spin_lock_irqsave(&wav500_pmac_lock, flags);
	err = pmac_ig_read(x->gsw, chan, v);
	spin_unlock_irqrestore(&wav500_pmac_lock, flags);
	return err;
}

/* Read ch0 in between, so the value registers cannot still hold our words. */
static int dc_rx_ig_verify(struct wav500_dc_rxe *x, const u16 *want)
{
	u16 v[PMAC_WORDS];
	int err;

	err = dc_rx_ig_read(x, 0, v);
	if (err)
		return err;
	if (!pmac_same(v, ig_boot_ch0)) {
		pmac_ig_print("DC6: unexpected", 0, v);
		return -EIO;
	}
	err = dc_rx_ig_read(x, x->slot->chan, v);
	if (err)
		return err;
	if (!pmac_same(v, want)) {
		pmac_ig_print("DC6: wanted", x->slot->chan, want);
		pmac_ig_print("DC6: read", x->slot->chan, v);
		return -EIO;
	}
	return 0;
}

static int dc_rx_ig_write(struct wav500_dc_rxe *x, const u16 *val)
{
	unsigned long flags;
	unsigned int i;
	int err;

	spin_lock_irqsave(&wav500_pmac_lock, flags);
	err = pmac_wait(x->gsw);
	if (!err) {
		gsw_wr(x->gsw, PMAC_TBL_ADDR, x->slot->chan);
		for (i = 0; i < PMAC_WORDS; i++)
			gsw_wr(x->gsw, PMAC_TBL_VAL(i), val[i]);
		gsw_wr(x->gsw, PMAC_TBL_CTRL,
		       PMAC_TBL_CTRL_BAS | PMAC_TBL_CTRL_WRITE |
		       FIELD_PREP(PMAC_TBL_CTRL_TABLE, PMAC_TABLE_INGRESS));
		err = pmac_wait(x->gsw);
	}
	spin_unlock_irqrestore(&wav500_pmac_lock, flags);
	if (err)
		return err;
	return dc_rx_ig_verify(x, val);
}

/* ---- the slot's port, 8 or 9 ---- */

static int dc_rx_port_on(struct wav500_dc_rxe *x)
{
	void __iomem *g = x->gsw;
	u32 p0, p3, prio, sdma, fdma;
	u8 port = x->slot->ep;

	x->pctrl0_orig = gsw_rd(g, GSW_PCTRL_0(port));
	x->pctrl3_orig = gsw_rd(g, GSW_PCTRL_3(port));
	x->prio_orig = gsw_rd(g, GSW_SDMA_PRIO(port));
	x->sdma_orig = gsw_rd(g, GSW_SDMA_PCTRL(port));
	x->fdma_orig = gsw_rd(g, GSW_FDMA_PCTRL(port));
	if (x->slot->slot != 1 &&
	    (x->pctrl0_orig != dc_port_boot[0] ||
	     x->pctrl3_orig != dc_port_boot[1] ||
	     x->prio_orig != dc_port_boot[2] ||
	     x->sdma_orig != dc_port_boot[3] ||
	     x->fdma_orig != dc_port_boot[4])) {
		rx_err(x, "refused: port %u reads PCTRL_0 %04x PCTRL_3 %04x SDMA_PRIO %04x SDMA_PCTRL %04x FDMA_PCTRL %04x, not port 8's boot values: nothing written there",
		       port, x->pctrl0_orig, x->pctrl3_orig, x->prio_orig,
		       x->sdma_orig, x->fdma_orig);
		return -EIO;
	}
	p0 = x->pctrl0_orig | GSW_PCTRL_0_FORWARDING;
	p3 = x->pctrl3_orig | GSW_PCTRL_3_LNDIS;	/* no learning */
	prio = x->prio_orig | GSW_SDMA_PRIO_USIGN;	/* no FCS */
	sdma = x->sdma_orig | GSW_SDMA_PCTRL_EN;
	/* without this nothing from port 8 arrives (stage 5-1) */
	fdma = x->fdma_orig | GSWIP_FDMA_PCTRL_EN;
	rx_step(x, "write port %u: PCTRL_0 %04x->%04x PCTRL_3 %04x->%04x SDMA_PRIO %04x->%04x SDMA_PCTRL %04x->%04x FDMA_PCTRL %04x->%04x",
		port, x->pctrl0_orig, p0, x->pctrl3_orig, p3, x->prio_orig, prio,
		x->sdma_orig, sdma, x->fdma_orig, fdma);
	x->ports_written = true;
	gsw_wr(g, GSW_PCTRL_0(port), p0);
	gsw_wr(g, GSW_PCTRL_3(port), p3);
	gsw_wr(g, GSW_SDMA_PRIO(port), prio);
	gsw_wr(g, GSW_SDMA_PCTRL(port), sdma);
	gsw_wr(g, GSW_FDMA_PCTRL(port), fdma);
	if (gsw_rd(g, GSW_PCTRL_0(port)) != p0 ||
	    gsw_rd(g, GSW_PCTRL_3(port)) != p3 ||
	    gsw_rd(g, GSW_SDMA_PRIO(port)) != prio ||
	    gsw_rd(g, GSW_SDMA_PCTRL(port)) != sdma ||
	    gsw_rd(g, GSW_FDMA_PCTRL(port)) != fdma) {
		rx_err(x, "port %u registers did not take the values", port);
		return -EIO;
	}
	return 0;
}

static void dc_rx_restore(struct wav500_dc_rxe *x)
{
	void __iomem *g = x->gsw;
	u8 port = x->slot->ep;
	int err;

	if (x->pmac_written) {
		err = dc_rx_ig_write(x, x->ig_orig);
		rx_err(x, "ingress entry ch%u %s", x->slot->chan,
		       err ? "NOT RESTORED, reboot" : "restored (read back)");
		x->pmac_written = false;
	}
	if (x->ports_written) {
		gsw_wr(g, GSW_FDMA_PCTRL(port), x->fdma_orig);
		gsw_wr(g, GSW_SDMA_PCTRL(port), x->sdma_orig);
		gsw_wr(g, GSW_PCTRL_0(port), x->pctrl0_orig);
		gsw_wr(g, GSW_SDMA_PRIO(port), x->prio_orig);
		gsw_wr(g, GSW_PCTRL_3(port), x->pctrl3_orig);
		err = gsw_rd(g, GSW_FDMA_PCTRL(port)) != x->fdma_orig ||
		      gsw_rd(g, GSW_SDMA_PCTRL(port)) != x->sdma_orig ||
		      gsw_rd(g, GSW_PCTRL_0(port)) != x->pctrl0_orig ||
		      gsw_rd(g, GSW_SDMA_PRIO(port)) != x->prio_orig ||
		      gsw_rd(g, GSW_PCTRL_3(port)) != x->pctrl3_orig;
		rx_err(x, "port %u %s", port,
		       err ? "NOT RESTORED, reboot" : "restored");
		x->ports_written = false;
	}
}

/* ---- hardware routing for what arrives from port 8 ---- */

/*
 * The routing engine looks a frame up in its session table only if a rule of
 * the frame's ingress port says so. The switch driver writes such rules for the
 * external port (rows 1, 2) and, for the relayed LAN receive ring, for ports
 * 2..5 (rows 32..39): rt_rules_write() in lantiq_gswip_xrx500_rt.c. Port 8 has
 * none, so everything the card receives goes to the processor, although the
 * conduit installs an upload session for every routed flow of a station too.
 *
 * dc_route writes port 2's TCP and UDP rule with the port changed to the
 * slot's (8; slot 2: 9, rows 42, 43, and mode 1 only):
 *  1: rows 40, 41. Port 8 then looks like ports 2..5: its own row below (row 8,
 *     the port's domain), routing rules above. LAN upload is routed that way.
 *  2: rows 6, 7, should 1 have no effect: in front of row 8. They hold the own
 *     rules of ports 6 and 7, which nothing sends on; put back by 0.
 * What matches no session still goes to the processor: these rules classify
 * into domain 0, which nothing learns into.
 */
#define DC_RT_SRC_ROW		32	/* port 2: TCP, then UDP */
#define DC_RT_SRC_ROW6		46	/* the same for IPv6 */
#define DC_RT_SRC_PORT		2
/* the flow table, as lantiq_gswip_xrx500.c has it */
#define DC_PCE_TBL_FLOW		0x0f
#define DC_PCE_VAL_HI(i)	(0x43c - (i))	/* values 5 up */
#define DC_PCE_KEY0_PORT	GENMASK(4, 0)
#define DC_PCE_VAL2_FID		GENMASK(15, 8)
#define DC_PCE_KEY14_VAP	GENMASK(4, 0)	/* 0x1f: any */
#define DC_PCE_VAL9_RT		(BIT(1) | BIT(0))	/* accelerate, control */

#define DC_RT_MODES		3	/* 0 none, 1 and 2 */

/*
 * Row @i of the mode's: two for IPv4, then two for IPv6, which mode 2 does not
 * have. Mode 2 only on slot 1.
 */
static unsigned int dc_rt_row(const struct wav500_dc_rxe *x, u8 mode,
			      unsigned int i)
{
	if (i >= 2)
		return x->slot->rt_row6 + i - 2;
	return (mode == 2 ? 6 : x->slot->rt_row) + i;
}

/* the switch driver's row it is made from */
static unsigned int dc_rt_src(unsigned int i)
{
	return i >= 2 ? DC_RT_SRC_ROW6 + i - 2 : DC_RT_SRC_ROW + i;
}

/* the switch driver's data of the macro that routes: the WAN port's */
static struct gswip_priv *dc_rt_switch(void)
{
	struct net_device *wan = dev_get_by_name(&init_net, "wan");
	struct gswip_priv *g = NULL;
	struct dsa_port *dp;

	if (!wan)
		return NULL;
	dp = dsa_port_from_netdev(wan);
	if (!IS_ERR(dp) && dp->index == 15 && dp->ds->priv) {
		g = dp->ds->priv;
		if (g->ds != dp->ds || !g->dev ||
		    !of_device_is_compatible(g->dev->of_node,
					     "lantiq,xrx500-gswip-r"))
			g = NULL;
	}
	dev_put(wan);
	return g;
}

static int dc_pce_idle(struct gswip_priv *g)
{
	u32 ctrl;

	return regmap_read_poll_timeout(g->gswip, GSWIP_PCE_TBL_CTRL, ctrl,
					!(ctrl & GSWIP_PCE_TBL_CTRL_BAS),
					20, 50000);
}

static u32 dc_pce_val_reg(unsigned int i)
{
	return i < 5 ? GSWIP_PCE_TBL_VAL(i) : DC_PCE_VAL_HI(i);
}

/* the next two: g->pce_table_lock held, as the switch driver holds it */
static int dc_pce_read(struct gswip_priv *g, unsigned int row,
		       struct dc_pce_row *r)
{
	unsigned int i;
	u32 v = 0;
	int err;

	err = dc_pce_idle(g);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_ADDR, row);
	if (!err)
		err = regmap_write_bits(g->gswip, GSWIP_PCE_TBL_CTRL,
					GSWIP_PCE_TBL_CTRL_ADDR_MASK |
					GSWIP_PCE_TBL_CTRL_OPMOD_MASK |
					GSWIP_PCE_TBL_CTRL_BAS,
					DC_PCE_TBL_FLOW |
					GSWIP_PCE_TBL_CTRL_OPMOD_ADRD |
					GSWIP_PCE_TBL_CTRL_BAS);
	if (!err)
		err = dc_pce_idle(g);
	for (i = 0; !err && i < DC_PCE_KEYS; i++) {
		err = regmap_read(g->gswip, GSWIP_PCE_TBL_KEY(i), &v);
		r->key[i] = v;
	}
	for (i = 0; !err && i < DC_PCE_VALS; i++) {
		err = regmap_read(g->gswip, dc_pce_val_reg(i), &v);
		r->val[i] = v;
	}
	if (!err)
		err = regmap_read(g->gswip, GSWIP_PCE_TBL_CTRL, &v);
	r->valid = !err && (v & GSWIP_PCE_TBL_CTRL_VLD);
	return err;
}

static int dc_pce_write(struct gswip_priv *g, unsigned int row,
			const struct dc_pce_row *r)
{
	unsigned int i;
	int err;

	err = dc_pce_idle(g);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_ADDR, row);
	for (i = 0; !err && i < DC_PCE_KEYS; i++)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_KEY(i), r->key[i]);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_MASK, 0);
	for (i = 0; !err && i < DC_PCE_VALS; i++)
		err = regmap_write(g->gswip, dc_pce_val_reg(i), r->val[i]);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_CTRL,
				   GSWIP_PCE_TBL_CTRL_BAS |
				   (r->valid ? GSWIP_PCE_TBL_CTRL_VLD : 0) |
				   GSWIP_PCE_TBL_CTRL_OPMOD_ADWR |
				   DC_PCE_TBL_FLOW);
	return err ?: dc_pce_idle(g);
}

static u32 dc_pce_port(const struct dc_pce_row *r)
{
	return FIELD_GET(DC_PCE_KEY0_PORT, r->key[0]);
}

/*
 * g->pce_table_lock held. Put back what our rows held. A row that now holds
 * another port's rule is the switch driver's again and stays.
 */
static int dc_rt_clear(struct wav500_dc_rxe *x, struct gswip_priv *g)
{
	unsigned int i, row;
	struct dc_pce_row r;
	int err, ret = 0;

	for (i = 0; i < x->rt_rows; i++) {
		row = dc_rt_row(x, x->route, i);
		err = dc_pce_read(g, row, &r);
		if (!err && (!r.valid || dc_pce_port(&r) == x->slot->ep))
			err = dc_pce_write(g, row, &x->rt_saved[i]);
		ret = ret ?: err;
	}
	if (!ret)
		x->route = 0;
	return ret;
}

/* g->pce_table_lock held, x->route 0 */
static int dc_rt_add(struct wav500_dc_rxe *x, struct gswip_priv *g, u8 mode)
{
	struct dc_pce_row src[DC_RT_ROWS], got;
	unsigned int i, row, rows = mode == 2 ? 2 : DC_RT_ROWS;
	int err;

	/* everything is checked before the first write */
	for (i = 0; i < rows; i++) {
		err = dc_pce_read(g, dc_rt_src(i), &src[i]);
		if (err)
			return err;
		/* a switch driver that does not route IPv6 */
		if (i == 2 && !src[i].valid) {
			rows = 2;
			break;
		}
		if (!src[i].valid || dc_pce_port(&src[i]) != DC_RT_SRC_PORT ||
		    (src[i].val[9] & DC_PCE_VAL9_RT) != DC_PCE_VAL9_RT ||
		    FIELD_GET(DC_PCE_VAL2_FID, src[i].val[2])) {
			rx_err(x, "route: row %u is not port 2's routing rule (is hardware flow offload on?)",
			       dc_rt_src(i));
			return -ENODATA;
		}
		row = dc_rt_row(x, mode, i);
		err = dc_pce_read(g, row, &x->rt_saved[i]);
		if (err)
			return err;
		/* free, or (rows 6, 7) the port's own rule without routing */
		if (x->rt_saved[i].valid &&
		    (dc_pce_port(&x->rt_saved[i]) != row ||
		     (x->rt_saved[i].val[9] & DC_PCE_VAL9_RT))) {
			rx_err(x, "route: row %u is in use", row);
			return -EBUSY;
		}
	}
	x->route = mode;	/* from here on there is something to undo */
	x->rt_rows = rows;
	for (i = 0; i < rows; i++) {
		row = dc_rt_row(x, mode, i);
		src[i].key[0] &= ~DC_PCE_KEY0_PORT;
		src[i].key[0] |= FIELD_PREP(DC_PCE_KEY0_PORT, x->slot->ep);
		/* the source's domain is 0, checked above */
		src[i].val[2] |= FIELD_PREP(DC_PCE_VAL2_FID, x->route_fid);
		err = dc_pce_write(g, row, &src[i]);
		if (!err)
			err = dc_pce_read(g, row, &got);
		if (!err && (!got.valid ||
			     memcmp(got.key, src[i].key, sizeof(got.key)) ||
			     memcmp(got.val, src[i].val, sizeof(got.val))))
			err = -EIO;
		if (err) {
			rx_err(x, "route: row %u not written (%d)", row, err);
			if (dc_rt_clear(x, g))
				rx_err(x, "route: rows NOT put back, reboot");
			return err;
		}
	}
	return 0;
}

/* ---- short frames of a radio go to the processor ---- */

/*
 * The card fills a short frame with parts of other frames. The processor cuts
 * them off (wav500_short_len()), the switch would send them on. So a rule in
 * front of all others of the radio's port sends what is no longer than
 * dc_short to the processor's port, routed or bridged. The length is a row of
 * a table of its own, and the rule's key 7 names that row.
 *
 * The rule is what the vendor's code makes of "alternative port map: port 0"
 * and "do not learn" with every other action off, and with the routing action
 * on but not its acceleration, so that no later rule's counts. It names no
 * domain. The lowest row that matches gives a frame its domain, so without "do
 * not learn" a sender's address could end up in one that is not its SSID's.
 *
 * Row 6 for port 8 and row 7 for port 9: the slots of two ports without a
 * cable, in front of the rows 16 to 25 of dc_l2. dc_route 2 wants them too.
 */
#define DC_PCE_TBL_LEN		0x08
#define DC_PCE_KEY7_LEN		GENMASK(4, 0)	/* 0x1f: any */

static const u16 dc_short_val[DC_PCE_VALS] = {
	0x0201, BIT(0), 0x0000, 0x7f1f, 0x000e,
	0x0000, 0x0006, 0x0000, 0x0000, 0xff79,
};

static unsigned int dc_short_row(const struct wav500_dc_rxe *x)
{
	return x->slot->ep - 2;
}

/* g->pce_table_lock held. Row @idx: 0 to @max bytes; @max 0: nothing */
static int dc_len_write(struct gswip_priv *g, unsigned int idx, u16 max)
{
	u32 key = 0, mask = 0, ctrl = 0;
	unsigned int i;
	int err;

	err = dc_pce_idle(g);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_ADDR, idx);
	for (i = 0; !err && i < 4; i++)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_KEY(i), 0);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_MASK, max);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_CTRL,
				   GSWIP_PCE_TBL_CTRL_BAS |
				   (max ? GSWIP_PCE_TBL_CTRL_VLD : 0) |
				   GSWIP_PCE_TBL_CTRL_OPMOD_ADWR |
				   DC_PCE_TBL_LEN);
	if (!err)
		err = dc_pce_idle(g);
	if (err || !max)
		return err;
	/* is it there */
	err = regmap_write(g->gswip, GSWIP_PCE_TBL_MASK, 0);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_ADDR, idx);
	if (!err)
		err = regmap_write(g->gswip, GSWIP_PCE_TBL_CTRL,
				   GSWIP_PCE_TBL_CTRL_BAS |
				   GSWIP_PCE_TBL_CTRL_OPMOD_ADRD |
				   DC_PCE_TBL_LEN);
	if (!err)
		err = dc_pce_idle(g);
	if (!err)
		err = regmap_read(g->gswip, GSWIP_PCE_TBL_KEY(0), &key);
	if (!err)
		err = regmap_read(g->gswip, GSWIP_PCE_TBL_MASK, &mask);
	if (!err)
		err = regmap_read(g->gswip, GSWIP_PCE_TBL_CTRL, &ctrl);
	if (!err && (key || mask != max || !(ctrl & GSWIP_PCE_TBL_CTRL_VLD)))
		err = -EIO;
	return err;
}

/* both: g->pce_table_lock and x->mib_lock held */
static int dc_short_clear(struct wav500_dc_rxe *x, struct gswip_priv *g)
{
	int err;

	/* the rule first: without its length it would match every frame */
	err = dc_pce_write(g, dc_short_row(x), &x->short_saved);
	if (!err)
		err = dc_len_write(g, x->slot->slot - 1, 0);
	if (!err)
		x->short_len = 0;
	return err;
}

static int dc_short_add(struct wav500_dc_rxe *x, struct gswip_priv *g, u16 max)
{
	unsigned int row = dc_short_row(x), idx = x->slot->slot - 1;
	struct dc_pce_row r, got;
	int err;

	/*
	 * The keys "any" of the port's own rule. With dc_l2 that row is off,
	 * and whether the switch still gives its keys is not known: then the
	 * copy dc_l2 made of it (L2_ROW_REST).
	 */
	err = dc_pce_read(g, x->slot->ep, &r);
	if (!err && dc_pce_port(&r) != x->slot->ep)
		err = dc_pce_read(g, 24 + idx, &r);
	if (!err && dc_pce_port(&r) != x->slot->ep)
		err = -ENODATA;
	if (!err)
		err = dc_pce_read(g, row, &x->short_saved);
	/* free, or the plain rule of the port of that number */
	if (!err && x->short_saved.valid &&
	    (dc_pce_port(&x->short_saved) != row ||
	     (x->short_saved.val[9] & DC_PCE_VAL9_RT)))
		err = -EBUSY;
	if (err)
		return err;

	r.key[7] &= ~DC_PCE_KEY7_LEN;
	r.key[7] |= FIELD_PREP(DC_PCE_KEY7_LEN, idx);
	r.key[14] |= DC_PCE_KEY14_VAP;
	memcpy(r.val, dc_short_val, sizeof(r.val));
	r.valid = true;

	err = dc_len_write(g, idx, max);
	if (err) {
		dc_len_write(g, idx, 0);
		return err;
	}
	x->short_len = max;	/* from here on there is something to undo */
	err = dc_pce_write(g, row, &r);
	if (!err)
		err = dc_pce_read(g, row, &got);
	if (!err && (!got.valid || memcmp(got.key, r.key, sizeof(r.key)) ||
		     memcmp(got.val, r.val, sizeof(r.val))))
		err = -EIO;
	if (err && dc_short_clear(x, g))
		rx_err(x, "short: row %u NOT put back, reboot", row);
	return err;
}

/* x->mib_lock held */
static int dc_short_set(struct wav500_dc_rxe *x, u16 max)
{
	struct gswip_priv *g = dc_rt_switch();
	int err = 0;

	if (!g)
		return -ENODEV;
	mutex_lock(&g->pce_table_lock);
	if (x->short_len)
		err = dc_short_clear(x, g);
	if (!err && max)
		err = dc_short_add(x, g, max);
	mutex_unlock(&g->pce_table_lock);
	rx_info(x, "short: up to %u bytes asked, rc=%d, now %u", max, err,
		x->short_len);
	return err;
}

/* frames of up to @max bytes, as the switch counts them; 0: no such rule */
int wav500_dc_rxe_short(struct wav500_dc_rxe *x, u16 max)
{
	int err = 0;

	if (!x)
		return -ENODEV;
	mutex_lock(&x->mib_lock);
	if (max != x->short_len) {
		if (max && (READ_ONCE(x->off) || !x->hooked)) {
			err = -ENODEV;
			rx_info(x, "short: refused, no upload path");
		} else {
			err = dc_short_set(x, max);
		}
	}
	mutex_unlock(&x->mib_lock);
	return err;
}

/* x->mib_lock held */
static int dc_rt_set(struct wav500_dc_rxe *x, u8 mode)
{
	struct gswip_priv *g;
	int err = 0;

	if (mode == x->route)
		return 0;
	g = dc_rt_switch();
	if (!g) {
		rx_err(x, "route: the routing switch was not found");
		return -ENODEV;
	}
	mutex_lock(&g->pce_table_lock);
	if (x->route)
		err = dc_rt_clear(x, g);
	if (!err && mode)
		err = dc_rt_add(x, g, mode);
	mutex_unlock(&g->pce_table_lock);
	rx_info(x, "route: %u asked, rc=%d, now %u", mode, err, x->route);
	return err;
}

int wav500_dc_rxe_route(struct wav500_dc_rxe *x, unsigned int mode)
{
	int err;

	if (!x || mode >= DC_RT_MODES || (mode == 2 && x->slot->slot != 1))
		return -EINVAL;
	mutex_lock(&x->mib_lock);
	if (mode && (READ_ONCE(x->off) || !x->hooked))
		err = -ENODEV;
	else
		err = dc_rt_set(x, mode);
	mutex_unlock(&x->mib_lock);
	return err;
}

/*
 * dc_l2: a frame a rule matches is looked up in the rule's domain, and the
 * cabled devices' entries are in port 8's own. 0: as the source rules have it.
 * Rules that are in are written again; if that fails they are out, and the
 * uploads go to the processor.
 */
int wav500_dc_rxe_route_fid(struct wav500_dc_rxe *x, u8 fid)
{
	int err = 0;
	u8 mode;

	if (!x)
		return -ENODEV;
	mutex_lock(&x->mib_lock);
	mode = x->route;
	if (fid != x->route_fid) {
		if (mode)
			err = dc_rt_set(x, 0);
		if (!err) {
			x->route_fid = fid;
			if (mode && !READ_ONCE(x->off) && x->hooked)
				err = dc_rt_set(x, mode);
		}
	}
	mutex_unlock(&x->mib_lock);
	return err;
}

/* the routing switch, for dc_l2 */
struct gswip_priv *wav500_dc_r_switch(void)
{
	return dc_rt_switch();
}

/* the domain of @port's own rule, which is in the slot of the port's number */
int wav500_dc_r_port_fid(struct gswip_priv *g, u8 port, u8 *fid)
{
	struct dc_pce_row r;
	int err;

	mutex_lock(&g->pce_table_lock);
	err = dc_pce_read(g, port, &r);
	mutex_unlock(&g->pce_table_lock);
	if (!err && (!r.valid || dc_pce_port(&r) != port))
		err = -ENODATA;
	if (!err)
		*fid = FIELD_GET(DC_PCE_VAL2_FID, r.val[2]);
	return err;
}

/*
 * Row @to becomes the domain rule of @port in row @from, for the frames of @vap
 * and with the domain @fid. Of the rules that match a frame, the one in the
 * lowest row gives the domain, whatever the others are for (measured).
 */
int wav500_dc_r_rule_copy(struct gswip_priv *g, u8 from, u8 to, u8 port,
			  u8 vap, u8 fid)
{
	struct dc_pce_row r, got;
	int err;

	mutex_lock(&g->pce_table_lock);
	err = dc_pce_read(g, to, &got);
	if (!err && got.valid && dc_pce_port(&got) != port)
		err = -EBUSY;
	if (!err)
		err = dc_pce_read(g, from, &r);
	if (!err && (!r.valid || dc_pce_port(&r) != port ||
		     (r.val[9] & DC_PCE_VAL9_RT)))
		err = -ENODATA;
	if (!err) {
		r.key[14] &= ~DC_PCE_KEY14_VAP;
		r.key[14] |= FIELD_PREP(DC_PCE_KEY14_VAP, vap);
		r.val[2] &= ~DC_PCE_VAL2_FID;
		r.val[2] |= FIELD_PREP(DC_PCE_VAL2_FID, fid);
		err = dc_pce_write(g, to, &r);
	}
	if (!err)
		err = dc_pce_read(g, to, &got);
	if (!err && (!got.valid || memcmp(got.key, r.key, sizeof(r.key)) ||
		     memcmp(got.val, r.val, sizeof(r.val))))
		err = -EIO;
	mutex_unlock(&g->pce_table_lock);
	return err;
}

/* row @row no longer matches anything; a row of another port stays */
int wav500_dc_r_rule_drop(struct gswip_priv *g, u8 row, u8 port)
{
	struct dc_pce_row r;
	int err;

	mutex_lock(&g->pce_table_lock);
	err = dc_pce_read(g, row, &r);
	if (!err && r.valid) {
		if (dc_pce_port(&r) == port) {
			r.valid = false;
			err = dc_pce_write(g, row, &r);
			if (!err)
				err = dc_pce_read(g, row, &r);
			if (!err && r.valid)
				err = -EIO;
		} else {
			err = -EBUSY;
		}
	}
	mutex_unlock(&g->pce_table_lock);
	return err;
}

/*
 * For comparison: port 4's own row and TCP rule, a port that is routed. Then
 * the rows of dc_route 2, port 8's own row, the source and the rows of 1.
 */
int wav500_dc_rxe_route_format(struct wav500_dc_rxe *x, char *buf, size_t size)
{
	u8 rows[] = { 4, 36, 6, 7, 0, DC_RT_SRC_ROW, 0, 0, 0, 0 };
	struct gswip_priv *g;
	struct dc_pce_row r;
	unsigned int i;
	int n, err;

	if (!x)
		return scnprintf(buf, size, "route=0 (no receive path)\n");
	rows[4] = x->slot->ep;
	rows[6] = x->slot->rt_row;
	rows[7] = x->slot->rt_row + 1;
	rows[8] = x->slot->rt_row6;
	rows[9] = x->slot->rt_row6 + 1;
	mutex_lock(&x->mib_lock);
	n = scnprintf(buf, size, "route=%u\n", x->route);
	g = dc_rt_switch();
	for (i = 0; g && i < ARRAY_SIZE(rows); i++) {
		mutex_lock(&g->pce_table_lock);
		err = dc_pce_read(g, rows[i], &r);
		mutex_unlock(&g->pce_table_lock);
		if (err) {
			n += scnprintf(buf + n, size - n, "row%u err=%d\n",
				       rows[i], err);
			continue;
		}
		n += scnprintf(buf + n, size - n,
			       "row%u valid=%d port=%u flags=%04x ext=%u rt=%u fid=%u path=%u\n",
			       rows[i], r.valid, dc_pce_port(&r), r.key[12],
			       r.val[9] >> 8, (u32)(r.val[9] & DC_PCE_VAL9_RT),
			       (u32)FIELD_GET(DC_PCE_VAL2_FID, r.val[2]),
			       r.val[8]);
	}
	mutex_unlock(&x->mib_lock);
	return n;
}

/*
 * probe78: what the second slot's side of the switch holds. Reads only, by the
 * methods the first slot has used since stages 4 and 6; nothing of DMA channel
 * 8 is touched. Port 8, its rules and channel 7 beside it to compare.
 */
int wav500_dc_rxe_look2(struct wav500_dc_rxe *x, char *buf, size_t size)
{
	static const u8 rows[] = { 8, DC_SLOT_EP(1), 40, 41, 42, 43 };
	struct wav500_pae_hw eg = { .port = DC_SLOT_EP(1) };
	struct wav500_pae_eg r;
	struct gswip_priv *g;
	struct dc_pce_row row;
	unsigned int i, port;
	u16 v[PMAC_WORDS];
	int n = 0, err;

	if (!x || !x->gsw)
		return scnprintf(buf, size,
				 "look2: no receive path: the first radio's interface has to be up\n");
	mutex_lock(&x->mib_lock);
	for (port = DC_SLOT_EP(0); port <= DC_SLOT_EP(1); port++)
		n += scnprintf(buf + n, size - n,
			       "look2 port%u PCTRL_0=%04x PCTRL_3=%04x SDMA_PRIO=%04x SDMA_PCTRL=%04x FDMA_PCTRL=%04x\n",
			       port, gsw_rd(x->gsw, GSW_PCTRL_0(port)),
			       gsw_rd(x->gsw, GSW_PCTRL_3(port)),
			       gsw_rd(x->gsw, GSW_SDMA_PRIO(port)),
			       gsw_rd(x->gsw, GSW_SDMA_PCTRL(port)),
			       gsw_rd(x->gsw, GSW_FDMA_PCTRL(port)));
	for (i = 7; i <= 8; i++) {
		err = dc_rx_ig_read(x, i, v);
		if (err)
			n += scnprintf(buf + n, size - n,
				       "look2 ingress ch%u err=%d\n", i, err);
		else
			n += scnprintf(buf + n, size - n,
				       "look2 ingress ch%u %04x %04x %04x %04x %04x\n",
				       i, v[0], v[1], v[2], v[3], v[4]);
	}
	g = dc_rt_switch();
	for (i = 0; g && i < ARRAY_SIZE(rows); i++) {
		mutex_lock(&g->pce_table_lock);
		err = dc_pce_read(g, rows[i], &row);
		mutex_unlock(&g->pce_table_lock);
		if (err)
			n += scnprintf(buf + n, size - n,
				       "look2 row%u err=%d\n", rows[i], err);
		else
			n += scnprintf(buf + n, size - n,
				       "look2 row%u valid=%d port=%u rt=%u fid=%u\n",
				       rows[i], row.valid, dc_pce_port(&row),
				       (u32)(row.val[9] & DC_PCE_VAL9_RT),
				       (u32)FIELD_GET(DC_PCE_VAL2_FID,
						      row.val[2]));
	}
	eg.gsw = x->gsw;
	wav500_pae_eg_count(&eg, &r);
	n += scnprintf(buf + n, size - n,
		       "look2 egress port%u boot=%u redirected=%u other=%u\n",
		       eg.port, r.ch0, r.ch5, r.other);
	if (r.same)
		n += scnprintf(buf + n, size - n,
			       "look2 egress first other 0x%03x %04x %04x %04x %04x %04x shared_by=%u\n",
			       r.addr, r.raw[0], r.raw[1], r.raw[2], r.raw[3],
			       r.raw[4], r.same);
	mutex_unlock(&x->mib_lock);
	return n;
}

/* ---- the channel ---- */

/* a reset may drop the class, which picks the channel's ingress entry */
static u32 dc_rx_class(struct wav500_dc_rxe *x)
{
	u32 cctrl = dc5_chan_rd(DC_RX_DMA(x), DMA_CCTRL);
	u32 cls = x->slot->chan;	/* the class is the channel's number */

	if (dc5_cctrl_class(cctrl) != cls) {
		rx_step(x, "DMA1TX ch%u: put class %u back", cls, cls);
		if (ltq_dma_chan_reg_rmw(DC_RX_DMA(x), DMA_CCTRL,
					 DMA_CCTRL_CLASS | DMA_CCTRL_CLASSH,
					 (cls & 7) << DMA_CCTRL_CLASS_S |
					 (cls >> 3) << DMA_CCTRL_CLASSH_S,
					 &cctrl))
			rx_err(x, "ch%u class not written", cls);
	}
	return cctrl;
}

static int dc_rx_chan_start(struct wav500_dc_rxe *x)
{
	unsigned long flags;
	u32 cctrl, i;
	int err;

	rx_step(x, "DMA1TX ch%u: reset", x->slot->chan);
	x->chan_touched = true;
	err = ltq_dma_chan_reset(DC_RX_DMA(x));
	if (err)
		return err;
	rx_step(x, "DMA1TX ch%u: mask its interrupt, read CCTRL", x->slot->chan);
	err = ltq_dma_chan_irq_disable(DC_RX_DMA(x));
	if (err)
		return err;
	cctrl = dc_rx_class(x);
	/* another class would pick another entry, with PMAC_PRESENT set */
	if (dc5_cctrl_class(cctrl) != x->slot->chan ||
	    !(cctrl & DMA_CCTRL_DIR_TX) || (cctrl & DMA_CCTRL_ON)) {
		rx_err(x, "ch%u CCTRL %08x: want off, transmit, class %u",
		       x->slot->chan, cctrl, x->slot->chan);
		return -EIO;
	}
	rx_step(x, "DMA1TX ch%u: ring at %pad, %u descriptors", x->slot->chan,
		&x->ring_dma, x->entries);
	err = ltq_dma_chan_desc_cfg(DC_RX_DMA(x), x->ring_dma, x->entries);
	if (err)
		return err;
	/* the vendor enables the UMT before the channel */
	if (x->hw) {
		rx_step(x, "UMT: MSG0 to the card, first to DRAM");
		err = wav500_dc_umt_real_start(x->slot->slot);
		if (err && x->slot->umt)
			return err;
		if (err) {
			/* nothing has run yet: the CPU does it, as it used to */
			rx_err(x, "UMT not started (%d): MSG0 by the CPU", err);
			if (!wav500_dc_umt_kill(x->slot->slot, "not started"))
				return err;	/* it may still write */
			x->hw = false;
		}
	}
	rx_step(x, "DMA1TX ch%u: on, every descriptor OWN=0", x->slot->chan);
	err = ltq_dma_chan_on(DC_RX_DMA(x));
	if (err)
		return err;
	spin_lock_irqsave(&x->chan_lock, flags);
	x->chan_on = true;
	spin_unlock_irqrestore(&x->chan_lock, flags);
	msleep(20);
	cctrl = dc5_chan_rd(DC_RX_DMA(x), DMA_CCTRL);
	rx_info(x, "ch%u CCTRL %08x CDPTNR %08x, hook calls %u (expected 0)",
		x->slot->chan, cctrl, dc5_chan_rd(DC_RX_DMA(x), DMA_CDPTNR),
		x->st.hook);
	if (!(cctrl & DMA_CCTRL_ON) || x->st.hook)
		return -EIO;
	/* counting on CDPTNR starts from entry 0 */
	if (x->hw &&
	    dc5_chan_rd(DC_RX_DMA(x), DMA_CDPTNR) !=
	    lower_32_bits(x->ring_dma))
		return -EIO;
	for (i = 0; i < x->entries * 4; i++)
		if (READ_ONCE(((u32 *)x->ring)[i]))
			return -EIO;
	return 0;
}

/* The channel is off: leave no pointer to the ring, and give it back. */
static void dc_rx_chan_release(struct wav500_dc_rxe *x)
{
	u32 cctrl, cdba = 0;

	ltq_dma_chan_irq_disable(DC_RX_DMA(x));
	synchronize_rcu();
	if (x->chan_touched) {
		rx_step(x, "DMA1TX ch%u: reset, clear the ring address",
			x->slot->chan);
		if (ltq_dma_chan_reset(DC_RX_DMA(x)))
			rx_err(x, "ch%u reset failed", x->slot->chan);
		ltq_dma_chan_irq_disable(DC_RX_DMA(x));
		ltq_dma_chan_reg_rmw(DC_RX_DMA(x), DMA_CDBA, ~0U, 0, &cdba);
		cctrl = dc_rx_class(x);
		rx_info(x, "ch%u left with CCTRL %08x CDBA %08x", x->slot->chan,
			cctrl, cdba);
	}
	ltq_free_dma(DC_RX_DMA(x));
	synchronize_rcu();
	x->requested = false;
}

/* ---- setup and teardown ---- */

/* false: the channel did not stop, the ring must stay */
static bool dc_rx_teardown(struct wav500_dc_rxe *x)
{
	wav500_dc_rxe_off(x, "teardown");
	if (x->hooked) {
		msleep(20);	/* let what is on the way arrive */
		xrx500_wlan_unregister(&dc_rx_ops, x);
		x->hooked = false;
	}
	if (READ_ONCE(x->chan_on)) {
		rx_err(x, "STOP: DMA1TX ch%u did not stop: nothing restored, reboot",
		       x->slot->chan);
		return false;
	}
	if (x->requested)
		dc_rx_chan_release(x);
	mutex_lock(&x->mib_lock);
	if (x->short_len && dc_short_set(x, 0))
		rx_err(x, "short: row NOT put back, reboot");
	if (x->route && dc_rt_set(x, 0))
		rx_err(x, "route: rows NOT put back, reboot");
	if (x->gsw) {
		dc_rx_restore(x);
		iounmap(x->gsw);
		x->gsw = NULL;
	}
	mutex_unlock(&x->mib_lock);
	wav500_dc_umt_exit(x->slot->slot);
	return true;
}

void wav500_dc_rxe_stop(struct wav500_dc_rxe *x)
{
	if (x)
		dc_rx_teardown(x);
}

static int dc_rx_start(struct wav500_dc_rxe *x)
{
	bool up = false, carrier = false, relay;
	u16 v[PMAC_WORDS], want[PMAC_WORDS];
	u32 cctrl, p2, p3;
	int err;

	if (!x->priv->rx_ring.doorbell_off) {
		rx_err(x, "no dev2soc doorbell");
		return -ENODEV;
	}
	if (!is_power_of_2(x->entries) || x->ring_dma < PHYS_OFFSET ||
	    x->ring_dma + x->entries * 16 > PHYS_OFFSET + SZ_256M ||
	    (x->ring_dma & 15)) {
		rx_err(x, "ring at %pad does not suit DMA1TX", &x->ring_dma);
		return -EINVAL;
	}
	err = dc_rx_rd_init(x);
	if (err)
		return err;
	x->hw = wav500_dc_umt_is_real(x->slot->slot);

	/* read everything that decides whether to go on, change nothing */
	err = dc_rx_wan(x, &up, &carrier);
	if (err || !up) {
		rx_err(x, "refused: 'wan' and its conduit have to be up");
		return -ENETDOWN;
	}
	if (carrier && !dc_allow_wan) {
		rx_err(x, "refused: WAN has link, unplug the WAN cable (or dc_allow_wan=1)");
		return -EBUSY;
	}
	rx_step(x, "read DMA1TX ch0 CCTRL (upload relay running?)");
	relay = dc_rx_relay_on(&cctrl);
	if (relay && !dc_allow_relay) {
		rx_err(x, "refused: DMA1TX ch0 is on (CCTRL %08x), turn flow offload off (lan_relay=0) or load with dc_allow_relay=1",
		       cctrl);
		return -EBUSY;
	}
	rx_info(x, "upload relay %s (DMA1TX ch0 CCTRL %08x), %s",
		relay ? "on" : "off", cctrl,
		dc_allow_relay ? "may stay or change" : "has to stay off");
	/* a channel nothing has used is read only once it is ours (below) */
	if (x->slot->slot == 1) {
		rx_step(x, "read DMA1TX ch7 CCTRL");
		cctrl = dc5_chan_rd(DC_RX_DMA(x), DMA_CCTRL);
		if ((cctrl & DMA_CCTRL_ON) || !(cctrl & DMA_CCTRL_DIR_TX) ||
		    dc5_cctrl_class(cctrl) != 7) {
			rx_err(x, "ch7 CCTRL %08x: want off, transmit, class 7",
			       cctrl);
			return -EBUSY;
		}
	}
	rx_step(x, "map GSWIP-R, read ingress entries ch0 and ch%u, PMAP2, PMAP3",
		x->slot->chan);
	x->gsw = gsw_map();
	if (!x->gsw)
		return -ENODEV;
	err = dc_rx_ig_read(x, 0, v);
	if (err)
		return err;
	if (!pmac_same(v, ig_boot_ch0)) {
		pmac_ig_print("DC6: unexpected", 0, v);
		return -EIO;
	}
	err = dc_rx_ig_read(x, x->slot->chan, x->ig_orig);
	if (err)
		return err;
	dc_ig_boot(x->slot->chan, want);	/* ch7: ig_boot_ch7 */
	if (!pmac_same(x->ig_orig, want)) {
		pmac_ig_print("DC6: unexpected", x->slot->chan, x->ig_orig);
		rx_err(x, "ch%u entry is not the boot value, reboot before trying again",
		       x->slot->chan);
		return -EBUSY;
	}
	p2 = gsw_rd(x->gsw, GSW_PMAP2);
	p3 = gsw_rd(x->gsw, GSW_PMAP3);
	rx_info(x, "PMAP2 %04x PMAP3 %04x", p2, p3);
	if (p2 != BIT(0) || p3 != BIT(0)) {
		rx_err(x, "flooding is not limited to the CPU port");
		return -EIO;
	}

	if (x->slot->umt || x->hw) {
		rx_step(x, "MCPY: toe clock, read the UMT registers");
		err = wav500_dc_umt_init(x->priv, x->slot->slot);
		if (err && x->slot->umt)
			return err;
		if (err) {
			rx_err(x, "UMT not usable (%d): MSG0 by the CPU", err);
			x->hw = false;
		}
	}

	rx_step(x, "request DMA1TX ch%u", x->slot->chan);
	err = ltq_request_dma(DC_RX_DMA(x), "wav500-dc");
	if (err)
		return err;
	x->requested = true;
	if (x->slot->slot != 1) {
		rx_step(x, "read DMA1TX ch%u CCTRL", x->slot->chan);
		cctrl = dc5_chan_rd(DC_RX_DMA(x), DMA_CCTRL);
		rx_info(x, "ch%u CCTRL %08x", x->slot->chan, cctrl);
		if ((cctrl & DMA_CCTRL_ON) || !(cctrl & DMA_CCTRL_DIR_TX) ||
		    dc5_cctrl_class(cctrl) != x->slot->chan) {
			rx_err(x, "ch%u CCTRL %08x: want off, transmit, class %u",
			       x->slot->chan, cctrl, x->slot->chan);
			return -EBUSY;
		}
	}
	mutex_lock(&dc_mib_lock);
	mib_sample(x->gsw, &x->mib0, x->slot->ep + 8);
	mutex_unlock(&dc_mib_lock);

	err = dc_rx_port_on(x);
	if (err)
		return err;

	/* the entry before the channel: with PMAC_PRESENT set, the engine's
	 * frames would have their first bytes taken for a header
	 */
	dc_ig_new(x->slot, want);
	rx_step(x, "write ingress entry ch%u: %04x %04x %04x %04x %04x",
		x->slot->chan, want[0], want[1], want[2], want[3], want[4]);
	x->pmac_written = true;
	err = dc_rx_ig_write(x, want);
	if (err)
		return err;

	rx_step(x, "register the receive hook for port %u", x->slot->ep);
	err = xrx500_wlan_register(&dc_rx_ops, x, BIT(x->slot->ep));
	if (err)
		return err;
	x->hooked = true;

	return dc_rx_chan_start(x);
}

int wav500_dc_rxe_setup(struct wav500_priv *priv, u32 *ring,
			dma_addr_t ring_dma, u32 entries,
			struct wav500_dc_rxe **out, bool *stuck)
{
	struct wav500_dc_rxe *x;
	int err;

	*out = NULL;
	*stuck = false;
	x = devm_kzalloc(&priv->pdev->dev, sizeof(*x), GFP_KERNEL);
	if (!x)
		return -ENOMEM;
	x->priv = priv;
	x->slot = wav500_dc_slot(priv);
	x->ring = (struct dc_rxd *)ring;
	x->ring_dma = ring_dma;
	x->entries = entries;
	mutex_init(&x->mib_lock);
	spin_lock_init(&x->chan_lock);

	err = dc_rx_start(x);
	if (err) {
		rx_err(x, "receive path not set up (%d), undoing", err);
		*stuck = !dc_rx_teardown(x);
		return err;
	}
	*out = x;
	rx_info(x, "receive path ready: ring %pad x %u on DMA1TX ch%u, port %u, MSG0 by the %s, hold %u us (CPU mode), WAN %s",
		&x->ring_dma, x->entries, x->slot->chan, x->slot->ep,
		x->hw ? "UMT" : "CPU",
		dc_rx_hold_us,
		dc_allow_wan ? "may be connected" : "must stay unplugged");
	return 0;
}

/* ---- statistics ---- */

u32 wav500_dc_rxe_activity(struct wav500_dc_rxe *x)
{
	return x ? x->st.done + x->st.hook : 0;
}

int wav500_dc_rxe_format(struct wav500_dc_rxe *x, char *buf, size_t size)
{
	const struct dc_rx_stats *s;
	u32 cctrl = 0, cdptnr = 0, cctrl0;
	bool relay;
	struct dc5_mib *m;
	int n;

	if (!x)
		return 0;
	s = &x->st;
	if (x->requested) {
		cctrl = dc5_chan_rd(DC_RX_DMA(x), DMA_CCTRL);
		cdptnr = dc5_chan_rd(DC_RX_DMA(x), DMA_CDPTNR);
	}
	relay = dc_rx_relay_on(&cctrl0);
	n = scnprintf(buf, size,
		"rxe off=%d verified=%d chk=%u ret=%u held=%u max_held=%u done=%u returned=%u doorbells=%u bad_addr=%u nosopeop=%u excp=%u\n"
		"rxe msg0=%s pos_bad=%u pos_lead=%u reused=%u odd=%u\n"
		"rxe hook=%u delivered=%u short=%u nosta=%u unauth=%u novif=%u port=%u sid_diff=%u vap_diff=%u eapol=%u mcast=%u to_sta=%u\n"
		"rxe short_rule=%u fill=%u cut=%u\n"
		"rxe ch%u cctrl=%08x cdptnr=%08x\n"
		"rxe relay=%d allowed=%d ch0_cctrl=%08x\n",
		x->off, x->verified, x->chk, x->ret, x->chk - x->ret,
		s->max_held, s->done, s->returned, s->doorbells, s->bad_addr,
		s->nosopeop, s->excp,
		x->hw ? "umt" : "cpu", s->pos_bad, s->pos_lead, s->reused,
		s->odd,
		s->hook, s->delivered, s->hook_short, s->hook_nosta,
		s->hook_unauth, s->hook_novif, s->hook_port, s->hook_sid_diff,
		s->hook_vap_diff,
		s->hook_eapol, s->hook_mcast, s->hook_to_sta,
		x->short_len, s->hook_fill, s->hook_cut, x->slot->chan,
		cctrl, cdptnr,
		relay, dc_allow_relay, cctrl0);

	n += wav500_dc_umt_format(x->slot->slot, buf + n, size - n);
	m = kmalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return n;
	mutex_lock(&x->mib_lock);
	if (x->gsw) {
		mutex_lock(&dc_mib_lock);
		mib_sample(x->gsw, m, x->slot->ep + 8);
		mutex_unlock(&dc_mib_lock);
		n += scnprintf(buf + n, size - n,
			"mib since load: wan_tx=%u wan_rx=%u front_tx=%u,%u,%u,%u p8_rx=%u p8_filtered=%u p8_dropped=%u p8_tx=%u p8_txdrop=%u p8_txacm=%u cpu_drop=%u cpu_acm=%u\n",
			m->wan_tx - x->mib0.wan_tx, m->wan_rx - x->mib0.wan_rx,
			m->front[0].tx - x->mib0.front[0].tx,
			m->front[1].tx - x->mib0.front[1].tx,
			m->front[2].tx - x->mib0.front[2].tx,
			m->front[3].tx - x->mib0.front[3].tx,
			m->p8_rx - x->mib0.p8_rx,
			m->p8_filtered - x->mib0.p8_filtered,
			m->p8_dropped - x->mib0.p8_dropped,
			m->p8_tx - x->mib0.p8_tx,
			m->p8_txdrop - x->mib0.p8_txdrop,
			m->p8_txacm - x->mib0.p8_txacm,
			m->cpu_drop - x->mib0.cpu_drop,
			m->cpu_acm - x->mib0.cpu_acm);
	}
	mutex_unlock(&x->mib_lock);
	kfree(m);
	return n;
}
