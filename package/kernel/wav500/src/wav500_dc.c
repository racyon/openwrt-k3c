// SPDX-License-Identifier: GPL-2.0-only
/*
 * DirectConnect, stage 6-1 and 6-2: what forwarding by the packet engine needs
 * on the transmit side, tried with frames the CPU inserts. Based on stage 5-5.
 * Stage 6-3a, one flow routed by the packet engine to port 8 and only watched,
 * is wav500_dc_flow.c.
 *
 *  - announce (6-1, dc_tx_announce): the card is told how many more frames the
 *    port holds by a timer that reads the port's dequeue counter, by the UMT
 *    (MSG1) or, as in stage 5, by the CPU at enqueue. Exactly one of them.
 *  - returns (6-2, dc_ret_direct): the card writes the port's return registers
 *    itself, or (default) a DRAM ring the CPU checks entry by entry. The ring
 *    is prefilled with DC_RET_EMPTY so that any other write of the card shows.
 *    A zero is counted and passed over as in stage 5: nothing to release here,
 *    but into the registers it might free address 0, so no dc_ret_direct then.
 *  - where a returned buffer went: the free segment manager shows the segment
 *    last put on the free list (read here, never written). The timers look for
 *    the segments of our frames there (tail_seen). Other traffic frees
 *    buffers too, so one miss says little; no hit at all says the card did not
 *    return what it was given.
 *
 * Receive is stage 5-4: DMA1TX channel 7 and GSWIP-R (wav500_dc_rx.c). Who
 * tells the card what it may use again (MSG0) is the CPU, or with
 * dc_msg0_umt=1 the copy engine's UMT (wav500_dc_umt.c).
 *
 * One radio (dc_fw_2g or dc_fw_5g) runs the stock DC host interface firmware in
 * DC mode 0.
 * A frame to the card is copied into a buffer manager segment
 * (xrx500_cbm_enqueue), queued in traffic manager queue 32 and put by the
 * dequeue manager into the 32 descriptor window of dequeue port 4, which the
 * card reads. The pointers it has finished with (soc2dev_ret) are in DRAM.
 * What is received (dev2soc) is written to a DRAM ring that is also the ring
 * of the DMA channel; the CPU only counts (and by default returns) its entries.
 *
 * What the CPU does per frame to the card:
 *  - announce: when the port's dequeue counter moves by n, tell the card n.
 *    The CPU NEVER reads the descriptor window: reading an empty slot with cfg
 *    bit 3 set is a data bus error (seen), and a second read of a filled slot
 *    returned something else (seen once). Which frames the n are is known only
 *    from the order they were enqueued in.
 *  - release: a pointer from soc2dev_ret that is exactly one the card was told
 *    about and has not returned yet is written once to the port's return
 *    register, and the port's two return counters must account for it.
 *
 * DATA TX GOES NOWHERE ELSE. Until dc_port_arm is written, after the armed
 * frames are used up, and after any error, data frames of this radio (ARP and
 * DHCP too) are dropped. EAPOL and management use the BSS ring as always.
 *
 * Rules:
 *  - endpoint 8 is open only while armed frames remain;
 *  - at most dc_cap (<= 512) frames are unreturned, at most dc_budget per boot.
 *    The port has 32 descriptor slots and a slot is free once the card has read
 *    it, so above 32 frames wait in queue 32 for a slot;
 *  - anything unexpected closes endpoint 8, stops the doorbell and turns
 *    DMA1TX channel 7 off until reboot. A return or a return counter that does
 *    not check out also stops all writes to the return registers. Segments are
 *    then leaked, never guessed at;
 *  - nothing is freed for being old, and nothing with xrx500_cbm_buf_free().
 *
 * Once ring addresses have been given to the firmware they are never freed and
 * the module is pinned: the card can write them until the SoC is reset.
 *
 * Stage 6-4 step 4, mixed mode ("mix" to dc_pae, only after "on" and only with
 * direct returns): CPU frames and the packet engine's share queue 32 and one
 * announcer, the run's timer. Which frame is which is not known once it is in
 * the queue, so the CPU keeps no owner entry for its frames then: the card
 * frees every buffer itself, and what the queue cannot take is discarded. The
 * ledger is counts only: what left the queue (port dequeue counter), what the
 * card was told of, what the port counted back. Now and then nothing is told
 * until the card holds nothing, and the pool is compared with queue 32, the
 * port window and the card. "off" lets the queue run empty first.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/hrtimer.h>
#include <linux/icmp.h>
#include <linux/io.h>
#include <linux/ip.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/gswip_xrx500_rt.h>
#include <linux/xrx500_dc.h>
#include <net/ip.h>

#include "drv_tmu_ll.h"	/* the kernel's traffic manager offsets and bits */
#include "wav500.h"
#include "wav500_dc_hw.h"
#include "wav500_dc_pae.h"
#include "wav500_dc_rx.h"
#include "wav500_dc_umt.h"

/* soc2dev_ret and dev2soc, both in DRAM */
#define DC_ENTRIES		1024
#define DC_TXOUT_BYTES		(DC_ENTRIES * 4)
#define DC_RXOUT_BYTES		(DC_ENTRIES * 16)

/* One coherent block; everything that is not a ring is guard. */
#define DC_BLOCK_BYTES		0x20000
#define DC_TXOUT_OFF		0x0c000
#define DC_RXOUT_OFF		0x11000
#define DC_GUARD_WORD		0x5ac35ac3U

/* The part of each RX page behind the RD buffer is a guard too. */
#define DC_TAIL_BYTES		(PAGE_SIZE - WAV500_RX_BUF_SIZE)
#define DC_TAIL_WORD		0x5c5c5c5cU
#define DC_TAIL_SCAN		128

/*
 * The hardware a radio uses is its slot's, wav500_dc_hws[]. Nothing else in
 * this kernel uses dequeue port 4 or 24, queue 32 or 38 or datapath endpoint 8
 * or 9; setup refuses if that is not so.
 */
#define DC_PORT_DESCS		32	/* the port's slots and return registers */
#define DC_CAP_MAX		512	/* owner table: most frames unreturned */
#define DC_CAP_DEFAULT		128	/* dc_port_arm written without a cap */
/* Where the stock system marks the frame's WMM priority for the card: bits 7:4
 * of descriptor word 1 ("resv1"; dc_dp_mark_pkt_devqos, and the switch egress
 * table for forwarded frames).
 */
#define DC_DW1_DEVQOS		GENMASK(7, 4)
#define DC_SBID(hw)		((hw)->qid - 16U)

/* probe77 */
#define DC_QTHT0_DMOD		0x00010000U	/* WRED, else tail drop */
/* probe78: threshold word 0 of a queue nobody set up (read on queue 32) */
#define DC_QTHT0_BOOT		0x00011320U
#define DC_LEAVE_PAUSE_LIMIT_MS	100	/* dc_leave: then the pause is skipped */
#define DC_LEAVE_DRAIN_MS	200	/* queue 32 before a station goes */

/* Dequeue manager, CPU port registers, relative to the port's 4 KiB */
#define DQM_PORT_OFF(p)		(0x10000 + (p) * 0x1000)
#define DQM_WINDOW_BYTES	0x30000
#define DQM_CFG			0x00
#define DQM_DQPC		0x04	/* descriptors dequeued */
#define DQM_IRNEN		0x28
#define DQM_DPTR		0x30
#define DQM_BPRC		0x34	/* buffers returned */
#define DQM_BRPTR		0x38	/* buffer return index */
#define DQM_BRPTR_MASK		0x1fU
#define DQM_PTR_RTN(i)		(0x80 + (i) * 4)
#define DQM_DESC(i, w)		(0x100 + (i) * 16 + (w) * 4)
#define DQM_DESC_BYTES		(DC_PORT_DESCS * 16)
#define DQM_CFG_DQREQ		BIT(0)
#define DQM_CFG_DQBPEN		BIT(3)
/* request, buffer return, return back pressure, dequeue counter: the stock
 * value 0x10f without bit 3.
 */
#define DC_PORT_CFG(port)	(0x107U | ((u32)(port) << 16))

#define DC_QIDT_SELS		64	/* index bits above the endpoint */
#define DC_QIDT_DROP		0xffffffffU
#define DC_QIDT_QUEUE(qid)	((qid) * 0x01010101U)
#define DC_SBIN(hw)		(DC_SBID(hw) << 3)
const struct wav500_dc_hw wav500_dc_hws[DC_SLOTS] = {
	{ .slot = 1, .port = 4, .qid = 32, .ep = DC_SLOT_EP(0), .chan = 7,
	  .rt_row = 40, .rt_row6 = 56, .umt = true },
	/* second radio: UMT unit 3 for receive only (dc_msg0_umt2) */
	{ .slot = 2, .port = 24, .qid = 38, .ep = DC_SLOT_EP(1), .chan = 8,
	  .rt_row = 42, .rt_row6 = 58, .umt = false },
};

/*
 * Queue 32's drop threshold, units of 8 segments: 640 segments. It is only the
 * backstop behind dc_cap, and a frame dropped here would stop transmit (the
 * announce order no longer matches), so it stays above DC_CAP_MAX. The other
 * limits, not set here: egress port 4 (queue 32 only) 2304 segments, all
 * queues together 6082, the standard pool 9216 buffers.
 */
#define DC_QUEUE_UNITS		80
#define DC_TMU_POLLS		1000	/* udelay(1) apart */
/* table read command that drv_tmu_ll.h does not name (vendor's) */
#define DC_QMTC_QTR		0x00040000
#define DC_QMTC_QOR		0x00080000
#define DC_QMTC_QDR		0x00200000

#define DC_SINGLE_FRAMES	16	/* returns, one unreturned at a time until */
#define DC_TAIL_WATCH		2048	/* first frames looked for on the free list */
#define DC_FSQM_OFSQ		0x24	/* head in bits 14:0, tail in 30:16 */
#define DC_SEG_BYTES		2048
#define DC_OFFSET		128	/* frame start in the segment */
#define DC_OFFSET_PAE		194	/* where the packet engine's frames start */
#define DC_PAE_ANN_MAX		64	/* 6-4: most of them for one "ann" */
#define DC_PAE_BUDGET		500	/* 6-4: most announced per boot, DRAM ring */
#define DC_PAE_BUDGET_DIRECT	150000	/* 6-4 stage 3: the card frees them */
#define DC_PAE_RUN_S		60	/* a run ends by itself after this */
/* stage 3: how often a run stops announcing to look at the ledger */
#define DC_PAE_PAUSE_EVERY_MS	2000
#define DC_PAE_PAUSE_LIMIT_MS	1000	/* everything has to be back by then */
#define DC_PAE_SETTLE_MS	20	/* ... and nothing more may come */
#define DC_PAE_LOG		4	/* returns with a line: it is slow */
/*
 * Stage 4. Most frames at the card with direct returns: 32 is what stages 1..3
 * proved, never more than the port has return registers. Above that the card
 * can come round to a register and relies on the buffer manager having taken
 * the earlier write. The vendor's DC mode 0 has no flow control there, so
 * "card <n>" raises it step by step. 128 is what both radios run with.
 */
#define DC_CARD_MAX		1024
/* a full card that gives back fewer in dc_card_clog ms: see dc_card_widen() */
#define DC_CLOG_FRAMES		128
#define DC_CLOG_PAUSE_MS	50	/* ... or as many in a pause, 100 ms */
#define DC_AGE_SLACK		64	/* the card throws that many away at once */
#define DC_WIDE_LOG		(60 * HZ)	/* not more often */
#define DC_MIX_PAUSE_EVERY_MS	3000	/* for the first DC_MIX_PAUSES_OFTEN */
#define DC_MIX_PAUSES_OFTEN	20
#define DC_MIX_PAUSE_RARE_MS	15000
#define DC_MIX_PAUSE_MAX_MS	60000	/* doubled up to this by skipped ones */
#define DC_CARD_FULL_MS		5000	/* a full card that returns nothing: told */
#define DC_CARD_DEAD_MS		180000	/* ... and given up */
#define DC_SKIPS_TOLD		30	/* skipped pauses in a row: told */
#define DC_MIX_PAUSE_LIMIT_MS	3000	/* a dozing station keeps a frame long */
#define DC_MIX_UNACC_LOW	128	/* fewer gone than held: freed twice */
#define DC_MIX_UNACC_HIGH	256	/* for "card": ACKs queued for the CPU fit */
#define DC_MIX_EXTRA_FREE	256	/* more free than at entry: the same */
#define DC_MIX_DRAIN_MS		5000
#define DC_PAE_SEEN_BITS	16384	/* pool segments: 9216 here */
#define DC_SEG_MASK		0xfffff800U
#define DC_OLD			(2 * HZ)	/* reported only */
#define DC_HOLE_WAIT_US		1000000
#define DC_LOG_FRAMES		16	/* port frames logged step by step */
#define DC_SLOW_FRAMES		4	/* of those, with a pause before each access */
#define DC_RTN_POLLS		100	/* udelay(1) apart, for the return counters */
#define DC_RTN_LAG_TICKS	20	/* ms the counters may disagree */
#define DC_W0_GROUP		0x4000U	/* multicast, in descriptor word 0 */
#define DC_MSG1_STALL		(10 * HZ)	/* 5-5 live: no return at all */
#define DC_RET_EMPTY		0xa5a5a5a5U	/* no pointer looks like this */
#define DC_RET_SCAN_MAX		64	/* rings this small are scanned whole */
#define DC_CHECK_SLACK		16	/* pool count: wired queues hold some */
#define DC_DRAIN_POLLS		750	/* 20 ms apart: 15 s for DC_CAP_MAX frames */

/* HostIfAcc accumulator counts, read only (GenRISC 0x1b7000 = BAR0 0x2b7000) */
#define DC_HIA_RXIN_CNT		0x002b7118
#define DC_HIA_TXIN_CNT		0x002b711c
#define DC_HIA_RXOUT_CNT	0x002b7120
#define DC_HIA_TXOUT_CNT	0x002b7124


#define DC_IRQ_STORM		20000	/* interrupts per second */

static uint dc_cap = 1;
module_param(dc_cap, uint, 0444);
MODULE_PARM_DESC(dc_cap,
		 "DC: most frames unreturned at a time, 1..512, until dc_port_arm is written (default 1); arming without a cap sets 128; above 32 not with dc_ret_direct, and never above half of dc_ret_entries");

/*
 * 6-4 step 0.5: the CPU's frames in the shape the packet engine gives its own.
 * At 194 the kernel writes descriptor word 2 = segment + 0xc0 and byte offset 2.
 * (Bit 30 of word 3, which the engine also sets, cannot be set this way: the
 * kernel clears bits 31..28 of the caller's word.)
 */
static uint dc_tx_offset = DC_OFFSET;

static int dc_offset_param_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v;
	int ret = kstrtouint(val, 0, &v);

	if (ret)
		return ret;
	if (v != DC_OFFSET && v != DC_OFFSET_PAE)
		return -EINVAL;
	WRITE_ONCE(dc_tx_offset, v);
	return 0;
}

static const struct kernel_param_ops dc_offset_param_ops = {
	.set = dc_offset_param_set,
	.get = param_get_uint,
};
module_param_cb(dc_tx_offset, &dc_offset_param_ops, &dc_tx_offset, 0644);
MODULE_PARM_DESC(dc_tx_offset,
		 "DC test: where a CPU frame starts in its segment, 128 (default) or 194 (the packet engine's shape)");

static uint dc_pae_pool_limit = 1500;
module_param(dc_pae_pool_limit, uint, 0644);
MODULE_PARM_DESC(dc_pae_pool_limit,
		 "DC: PAE mode goes off if this many more pool buffers are gone than at entry, not counting what waits in the queues, the port windows or at the cards; 0: no guard");

static bool dc_leave;
module_param(dc_leave, bool, 0644);
MODULE_PARM_DESC(dc_leave,
		 "DC probe77: mixed mode goes on when a station leaves, skips a late pause and falls back to CPU transmit on a mild fault (N)");

static bool dc_test_busy;
module_param(dc_test_busy, bool, 0644);
MODULE_PARM_DESC(dc_test_busy,
		 "test: take the card for one that never runs empty, so that every pause is skipped (N)");

static uint dc_budget;
module_param(dc_budget, uint, 0444);
MODULE_PARM_DESC(dc_budget,
		 "DC: most frames sent through a slot's dequeue port per boot (default 0: nothing can be armed)");

static bool dc_port_any;
module_param(dc_port_any, bool, 0644);
MODULE_PARM_DESC(dc_port_any,
		 "DC: send any data frame while armed, not only unicast IPv4 ICMP echo");

static bool dc_rtn_strict = true;
module_param(dc_rtn_strict, bool, 0644);
MODULE_PARM_DESC(dc_rtn_strict,
		 "DC: check the port's return counters after every return, not only once a tick (default Y)");

static uint dc_step_ms = 30;
module_param(dc_step_ms, uint, 0644);
MODULE_PARM_DESC(dc_step_ms,
		 "DC: pause after each \">>\" line, before the access it names (default 30; the transmit path caps it at 30)");

/* wired queues hold some segments too: well above that, well below the pool */
static uint dc_leak_limit = 2048;
module_param(dc_leak_limit, uint, 0644);
MODULE_PARM_DESC(dc_leak_limit,
		 "DC: stop transmitting when the pool's free count, corrected for our unreturned segments, is this far from its starting value (0 = never)");

static uint dc_deadman_s = 720;
module_param(dc_deadman_s, uint, 0644);
MODULE_PARM_DESC(dc_deadman_s,
		 "DC trial: restart the SoC from the kernel after this many seconds (0 = never)");

/* Who tells the card that the port holds more frames. */
enum { DC_ANN_DOORBELL, DC_ANN_TIMER, DC_ANN_HW };

static const char * const dc_ann_name[] = { "doorbell", "timer", "hw" };

static int dc_tx_announce = DC_ANN_TIMER;

static int dc_ann_param_set(const char *val, const struct kernel_param *kp)
{
	int i = sysfs_match_string(dc_ann_name, val);

	if (i < 0)
		return i;
	WRITE_ONCE(dc_tx_announce, i);
	return 0;
}

static int dc_ann_param_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%s\n", dc_ann_name[READ_ONCE(dc_tx_announce)]);
}

static const struct kernel_param_ops dc_ann_param_ops = {
	.set = dc_ann_param_set,
	.get = dc_ann_param_get,
};
module_param_cb(dc_tx_announce, &dc_ann_param_ops, NULL, 0644);
MODULE_PARM_DESC(dc_tx_announce,
		 "DC: who writes the card's TX in count, taken over at the next arming: timer (default), hw (UMT MSG1; dc_msg0_umt=1 and a passed \"tx shadow\"), doorbell (CPU at enqueue)");

/* stock: 40 us on a hardware thread of its own */
static uint dc_tx_timer_us = 300;
module_param(dc_tx_timer_us, uint, 0644);
MODULE_PARM_DESC(dc_tx_timer_us,
		 "DC: period of the announce timer, us, 20..10000 (default 300)");

static bool dc_ret_direct;
module_param(dc_ret_direct, bool, 0444);
MODULE_PARM_DESC(dc_ret_direct,
		 "DC: the card writes transmit returns into the port's return registers; the CPU neither sees nor checks them (default N)");

static bool dc_auto;
module_param(dc_auto, bool, 0444);
MODULE_PARM_DESC(dc_auto,
		 "DC probe79: once a radio runs, bring DirectConnect up by itself, no station needed; implies dc_ret_direct, dc_leave, dc_port_any, dc_rtn_strict=0 (N)");

static uint dc_auto_card = 128;
module_param(dc_auto_card, uint, 0444);
MODULE_PARM_DESC(dc_auto_card,
		 "DC probe79: most frames at the card with dc_auto, 32..1024 (128)");

static uint dc_card_wide = 640;
module_param(dc_card_wide, uint, 0644);
MODULE_PARM_DESC(dc_card_wide,
		 "DC: most frames at the card while it gives them back slowly, as with a station that does not take its own; 0: no more than dc_auto_card (640)");

/*
 * Not less: a station that looks for other access points is away for 0.1 s and
 * more at a time, and would lose frames that it can still take.
 */
static uint dc_card_clog = 300;
module_param(dc_card_clog, uint, 0644);
MODULE_PARM_DESC(dc_card_clog,
		 "DC: a full card is slow, for dc_card_wide, when it gives back fewer than 128 frames in that many ms (300)");

static uint dc_card_age = 384;
module_param(dc_card_age, uint, 0444);
MODULE_PARM_DESC(dc_card_age,
		 "DC: with more frames than this the card throws the oldest away, of the longest queues first; below dc_card_wide, so that room is left for other stations; 0: leave the firmware as it is (384)");

static uint dc_ret_entries = DC_ENTRIES;
module_param(dc_ret_entries, uint, 0444);
MODULE_PARM_DESC(dc_ret_entries,
		 "DC: entries of the DRAM return ring with dc_ret_direct=N, 32..1024, even (default 1024, as in stages 4 and 5; caps above 32 need twice the cap)");

static bool dc_tid_mark = true;
module_param(dc_tid_mark, bool, 0644);
MODULE_PARM_DESC(dc_tid_mark,
		 "DC: give the card the frame's TID also in descriptor word 1 bits 7:4, where the stock system marks WMM priority (default Y; N: bits 3:0 only, as before)");

/* The port, queue and endpoint of a slot are set up once per boot. */
static bool dc_port_used[DC_SLOTS];

static const struct {
	u32 start, end;
} dc_guards[] = {
	{ 0, DC_TXOUT_OFF },
	{ DC_TXOUT_OFF + DC_TXOUT_BYTES, DC_RXOUT_OFF },
	{ DC_RXOUT_OFF + DC_RXOUT_BYTES, DC_BLOCK_BYTES },
};

/*
 * 5-5, who tells the card that the port holds frames. OFF: the CPU's doorbell
 * (dc_relay). SHADOW: still the CPU; the UMT counts into DRAM beside it.
 * LIVE: the UMT, and the CPU writes no TX doorbell.
 */
enum { DC_MSG1_OFF, DC_MSG1_SHADOW, DC_MSG1_LIVE };

static const char * const dc_msg1_name[] = { "off", "shadow", "live" };

/* A segment the CPU sent. LEAKED: the card returned it, we did not release it */
enum { DC_OWN_FREE, DC_OWN_QUEUED, DC_OWN_CARD, DC_OWN_LEAKED };

struct dc_own {
	u32 seg;		/* 2 KiB segment the kernel gave us */
	u32 ptr;		/* data pointer the descriptor carries */
	u32 n;			/* port frame number, from 1 */
	u8 state;
	unsigned long since;
	ktime_t sent;		/* announced */
	u16 lsa;		/* the segment's number in the pool */
	bool watch;		/* not seen at the free list tail yet */
};

/*
 * 6-3b: the packet engine's frames for switch port 8 go to queue 32. Anything
 * but NEVER: CPU transmit and every announcement are off until reboot, because
 * the card reads the port window in order and is only told a number, so frames
 * of the CPU and of the packet engine must never be in it together.
 */
enum { DC_PAE_NEVER, DC_PAE_ENTERING, DC_PAE_ON, DC_PAE_OFF };
static const char * const dc_pae_name[] = { "never", "entering", "on", "off" };

/* counters when the mode was entered */
struct dc_pae_mark {
	u32 dqpc, bprc, announced, done, taken;
	u32 eqpc, dicc, pocc;
	int free;
};

struct wav500_dc_stats {
	u32 tail_frames, tail_seen;	/* watched, and found on the free list */
	u32 tx_announced, tx_done, tx_full, tx_nosta, tx_wait_order;
	u32 tx_unarmed, tx_filtered, tx_off_drop;
	u32 tx_pae_drop;
	u32 mix_sent;		/* CPU frames enqueued in mixed mode */
	u32 tx_toolong, tx_enq_err, tx_nobufs;
	u32 card_max, leaked;
	u32 held_max;		/* most seen at the card less its TX in */
	u32 tx_tid[8];		/* frames enqueued, by TID */
	u32 ret_unknown, ret_near, ret_dup, ret_early;
	u32 race, hole_healed, hole_perm, hole_jump, ret_late, port_stall;
	u32 ret_ahead;		/* MSG1 live: back before we read dqpc */
	/* 6-4 step 0.5: frames sent at offset 194, and which address came back:
	 * descriptor word 2 (segment + 0xc0) or the data's (segment + 0xc2)
	 */
	u32 off_sent, off_ret_desc, off_ret_data;
	/* 6-4 step 1: the packet engine's frames */
	u32 pae_ann, pae_ret, pae_c0, pae_c2, pae_other, pae_bad_ret;
	u32 pae_writes, pae_wmax, pae_card_max, pae_txin_max;
	u32 pae_pauses, pae_pause_fail, pae_pause_max_us;
	/* probe77, dc_leave */
	u32 leaves, leave_max_us, leave_timeouts, pause_skip, card_full;
	u32 card_wide;		/* times dc_card_widen() raised the limit */
	int pae_unacc_last, pae_unacc_min, pae_unacc_max;	/* at pauses */
	u32 ann_ticks, ann_writes, ann_max;	/* timer runs, TX in writes */
	u32 ret_zero, ret_stray, ret_extra;	/* writes that are no return */
	u32 acc_txout;
	u32 irq_bit[6], stat_bit[6], storm;
	u32 guard_bad;
};

struct wav500_dc {
	struct wav500_priv *priv;
	const struct wav500_dc_hw *hw;	/* set in create, never changes */

	u8 *block;
	dma_addr_t block_dma;
	u32 *txout, *rxout;
	dma_addr_t tail_dma[DC_ENTRIES];
	u32 tail_cnt;
	u32 tail_scan;

	/* buffer manager */
	void __iomem *port;	/* dequeue port hw->port, NULL until it is ours */
	dma_addr_t soc2dev_dma;	/* its descriptor window, as the card sees it */
	u32 seq;		/* number of the last ">>" line */
	bool ready;		/* port configured and queue 32 wired to it */

	bool handed;		/* addresses sent to the firmware */
	bool halted;
	bool running;
	bool stopping;
	const char *tx_off;	/* why transmit is off for good, or NULL */
	bool rtn_off;		/* no more return register writes; with tx_off */

	struct mutex arm_lock;	/* the arm file against radio stop */
	spinlock_t ep_lock;	/* QIDT words of DC_EP and ep_open; innermost */
	bool ep_open;

	/* TX, under priv->tx_lock */
	struct dc_own own[DC_CAP_MAX];
	u16 fifo[DC_CAP_MAX];	/* own[] indices in enqueue order */
	u32 fifo_w, fifo_r;	/* enqueued, announced */
	u32 out;		/* entries not free */
	u32 card;		/* announced, not returned */
	u16 free_q[DC_CAP_MAX];	/* free own[] entries, longest free first */
	u32 free_w, free_r;
	u16 *seg_map;		/* per pool segment: own[] index + 1 that last had it */
	u32 cap, budget;
	u32 cap_hi;		/* highest cap since the port was last idle */
	u32 arm_left, taken;	/* armed frames still to take, frames taken */
	unsigned long last_enq;
	u32 dqpc_done;		/* announced, on the port's counter */
	u32 rtn_idx;		/* writes to the return registers */
	u32 bprc_base, brptr_base;
	u32 rtn_lag;
	bool pool_empty;
	u32 txout_r;
	bool hole_wait;
	u32 hole_idx, stuck_at;
	ktime_t hole_since;
	u32 ret_logged, badret_logged, off_logged;

	/* pool accounting */
	int free_base, free_now, free_min;
	u32 pool_bad;
	bool stalled;		/* dc_work only */

	/* 5-5, changed under tx_lock */
	u8 msg1;		/* DC_MSG1_* */
	bool msg1_passed;	/* "tx shadow" then "tx end" came out exact */
	u32 msg1_base;		/* dqpc when the units started */
	u32 msg1_checked;	/* dqpc - base at the last "tx check" */
	u32 msg1_snap;		/* dqpc - base half a second ago */
	unsigned long msg1_snap_at;
	u32 msg1_done, msg1_dqpc;	/* live: seen at msg1_moved */
	unsigned long msg1_moved;

	/* 6-1: the CPU side of the announcements (MSG1 live overrides it) */
	u8 ann;			/* DC_ANN_DOORBELL or _TIMER, under tx_lock */
	struct hrtimer ann_timer;

	/* 6-2: returns */
	void __iomem *fsqm;	/* free segment manager of the standard pool */
	u32 pool, pool_size;	/* its buffers, physical */
	u32 watching;		/* owner entries not seen at the tail yet */
	u32 check_tail_frames, check_tail_seen;	/* at the last dc_check */
	bool direct;		/* the card writes the return registers */
	u32 ret_n;		/* entries of the ring the card is given */
	dma_addr_t rtn_dma;	/* the return registers as the card sees them */
	DECLARE_BITMAP(zero_seen, DC_ENTRIES);	/* zeros already counted */
	u32 ret_seen;		/* direct: port return count taken in */
	u32 fifo_done;		/* direct: fifo positions taken as returned */
	u32 check_taken;	/* frames at the last dc_check */

	/* 6-3b */
	u8 pae;			/* DC_PAE_*; set under tx_lock, leaves ON under ep_lock */
	bool pae_redir;		/* egress port 8 may not hold its boot value; ep_lock */
	const char *pae_why;	/* why it is off */
	struct wav500_pae_hw paehw;
	struct dc_pae_mark pae_mark;
	u32 pae_bad;		/* ticks the pool was below the limit */
	/* 6-4 step 1 */
	u32 pae_sta_left;	/* wav500_dc_flow_sta_left() at entry */
	u32 pae_logged;
	ktime_t pae_ann_at;	/* the last write to TX in */
	/* stage 2: a run of the timer, under tx_lock */
	struct hrtimer pae_timer;
	bool pae_run_on;
	u32 pae_run_left;	/* frames it may still announce */
	const char *pae_run_end;	/* why the last one ended */
	bool pae_pausing, pae_empty;	/* stage 3: the ledger check */
	ktime_t pae_pause_due, pae_pause_at, pae_empty_at;
	ktime_t pae_run_at, pae_run_wrote, pae_ret_at;
	DECLARE_BITMAP(pae_seen, DC_PAE_SEEN_BITS);	/* returned segments */
	/* stage 4, under tx_lock. mix: set once, for the rest of the boot */
	bool mix;
	bool mix_drain;		/* "off": no more CPU frames */
	bool mix_drained;	/* queue, window and card ran empty */
	u32 card_limit;		/* most at the card with direct returns */
	u32 card_norm;		/* ... while it gives them back */
	bool card_short;	/* the last announce left frames for that */
	bool wide;		/* dc_card_widen(): the limit is raised */
	ktime_t slow_at;	/* the card has been full since; 0: is not */
	u32 slow_ret;		/* st.pae_ret then */
	ktime_t clog_ran;	/* when dc_card_widen() last ran */
	u32 clog_ret;		/* st.pae_ret then */
	bool age_asked;
	bool aged;		/* the firmware took dc_card_age */
	u32 wides_logged;
	unsigned long wide_log_at;
	unsigned long wide_since;	/* jiffies */
	bool wide_told;
	u32 card_mark_pauses;	/* pauses passed when it was last set */
	u32 mix_qdrop;		/* queue 32 discards when "mix" was given */
	/* probe77, dc_leave; under tx_lock */
	bool cpu_only;		/* mixed mode: the CPU's frames only now */
	const char *cpu_why;
	u32 skip_run;		/* leader: pauses skipped in a row */
	ktime_t full_at;	/* the card has been full since; 0: is not */
	unsigned long card_empty_at;	/* jiffies, when the card last held none */
	unsigned long card_kept_at;	/* ... and at a pause that it did not pass */
	bool card_kept;		/* such a pause since it last held none */
	bool look;		/* a pause is wanted now */
	bool full_told;
	u32 full_logged;	/* st.card_full, as last logged */
	bool skip_told;
	int fb_lost;		/* buffers gone when the pool watch fell back */
	bool hold;		/* "hold 1": nothing is announced (shadow test) */
	struct work_struct cpu_work;
	/* probe78, the joint pause of two slots. The other slot writes hold_req
	 * and peer_ask; hold_ack and hold_since are this one's.
	 */
	u32 pause_gen;		/* this one's pause, when it leads */
	u32 hold_req;		/* 0: announce; else the other one's pause */
	u32 hold_ack;		/* the pause this one has stopped for */
	ktime_t hold_since;
	const char *peer_ask;	/* fall back or end the run, and why */

	/* RX: wav500_dc_rx.c. learned: the ring has delivered a good entry */
	struct wav500_dc_rxe *rxe;
	bool ring_stuck;	/* channel 7 did not stop: keep the block */
	bool learned;

	/* probe79, dc_auto: the bring-up and the watch over it */
	struct delayed_work auto_work;
	u16 auto_short;		/* dc_short as last asked for */
	u8 short_tries;		/* left for that value */
	u8 auto_state;		/* DC_AUTO_*; the dc_auto file reads it */
	bool auto_entering;	/* "learned" is not asked for while it enters */
	bool by_auto;		/* mixed mode was entered by it */
	bool auto_flow;		/* the flow hook is on */
	bool auto_route;	/* the uploads' rules are in */
	const char *net_why;	/* not NULL: the hardware forwards nothing */
	const char *auto_why;
	u32 auto_tries;		/* periods waited */
	u32 auto_calm;		/* checks in a row with the pool idle */
	u32 auto_sta_at_up;	/* stations of this radio when it came up */
	unsigned long auto_since, auto_up_at;

	struct hrtimer timer;
	struct delayed_work work;
	u32 sample_div;
	u32 log_div;
	u32 logged_activity;

	unsigned long irq_window;
	u32 irq_in_window;
	bool irq_bss_off;
	bool irq_off;		/* management bit stormed too: polled */
	unsigned long handed_at;

	struct wav500_dc_stats st;
};

#define dc_plog(dc, fmt, ...)						\
	dev_err(&(dc)->priv->pdev->dev, "DC6: " fmt "\n", ##__VA_ARGS__)

/*
 * Announce a hardware access, then wait long enough for the line to be in
 * ramoops: after a hang or a bus error the last ">>" line names the access.
 * Process context only.
 */
#define dc_step(dc, fmt, ...)						\
do {									\
	dc_plog(dc, ">> %u " fmt, ++(dc)->seq, ##__VA_ARGS__);		\
	msleep(min(READ_ONCE(dc_step_ms), 1000U));			\
} while (0)

/* The same on the transmit side, which cannot sleep: the first frames only. */
#define dc_fstep(dc, frame, fmt, ...)					\
do {									\
	if ((frame) <= DC_SLOW_FRAMES) {				\
		dc_plog(dc, ">> %u " fmt, ++(dc)->seq, ##__VA_ARGS__);	\
		mdelay(min(READ_ONCE(dc_step_ms), 30U));		\
	}								\
} while (0)

/* Buffer manager registers take native (big endian) words. */
static u32 dc_r(struct wav500_dc *dc, u32 off)
{
	return __raw_readl(dc->port + off);
}

static void dc_w(struct wav500_dc *dc, u32 off, u32 val)
{
	__raw_writel(val, dc->port + off);
}

/* probe78, the other slot: further down */
static int dc_peer_held(struct wav500_dc *dc, bool with_card);
static bool dc_has_peer(const struct wav500_dc *dc);
static int dc_extra_free(struct wav500_dc *dc);
static void dc_peer_break(struct wav500_dc *dc, const char *why);
static bool dc_peer_in_pae(struct wav500_dc *dc);

/* ---- queue index table: the slot's endpoint ---- */

static void __iomem *dc_qidt_word(const struct wav500_dc *dc, u32 sel, u32 cls)
{
	return g_cbm_qidt_base + ((sel << 8 | dc->hw->ep << 4) + cls * 4);
}

static bool dc_qidt_all(const struct wav500_dc *dc, u32 val)
{
	u32 sel, cls;

	for (sel = 0; sel < DC_QIDT_SELS; sel++)
		for (cls = 0; cls < 4; cls++)
			if (__raw_readl(dc_qidt_word(dc, sel, cls)) != val)
				return false;
	return true;
}

static void dc_qidt_write(const struct wav500_dc *dc, u32 val)
{
	u32 sel, cls;

	for (sel = 0; sel < DC_QIDT_SELS; sel++)
		for (cls = 0; cls < 4; cls++)
			__raw_writel(val, dc_qidt_word(dc, sel, cls));
	wmb();
}

/* Not opened once transmit is off. */
static void dc_ep_open(struct wav500_dc *dc)
{
	unsigned long flags;

	spin_lock_irqsave(&dc->ep_lock, flags);
	if (!dc->ep_open && !READ_ONCE(dc->tx_off)) {
		dc_qidt_write(dc, DC_QIDT_QUEUE(dc->hw->qid));
		dc->ep_open = true;
	}
	spin_unlock_irqrestore(&dc->ep_lock, flags);
}

/*
 * The slot's switch port back to the CPU's ring, if it was redirected.
 * ep_lock held.
 * 1: done now, -1: not read back (tried again at the next call), 0: nothing.
 */
static int dc_pae_unredirect(struct wav500_dc *dc)
{
	if (!dc->pae_redir)
		return 0;
	if (wav500_pae_eg_restore(&dc->paehw))
		return -1;
	dc->pae_redir = false;
	return 1;
}

/*
 * Closes once per opening, from any context. Every way the endpoint closes goes
 * through here: the egress table of port 8 is put back first.
 */
static void dc_ep_close(struct wav500_dc *dc)
{
	unsigned long flags;
	bool closed = false;
	int restored;

	spin_lock_irqsave(&dc->ep_lock, flags);
	restored = dc_pae_unredirect(dc);
	if (dc->pae == DC_PAE_ENTERING || dc->pae == DC_PAE_ON) {
		if (!dc->pae_why)	/* closed by a stop */
			dc->pae_why = READ_ONCE(dc->tx_off);
		WRITE_ONCE(dc->pae, DC_PAE_OFF);
	}
	if (dc->ep_open) {
		dc_qidt_write(dc, DC_QIDT_DROP);
		dc->ep_open = false;
		closed = true;
	}
	spin_unlock_irqrestore(&dc->ep_lock, flags);
	if (restored)
		dc_plog(dc, "PAE: egress port %u %s", dc->hw->ep,
			restored > 0 ? "back to the CPU's ring (64 entries read back)" :
				       "NOT RESTORED, reboot");
	if (closed)
		dc_plog(dc, "endpoint %u closed (drop)", dc->hw->ep);
}

/* ---- errors ---- */

/*
 * Stop transmitting for good: no frame is taken, the endpoint is closed and the
 * doorbell is not rung again. Frames already announced are still released when
 * the card returns them exactly. Any context, with or without tx_lock.
 */
static void dc_break(struct wav500_dc *dc, const char *why)
{
	bool first = !cmpxchg(&dc->tx_off, (const char *)NULL, why);

	dc_ep_close(dc);
	wav500_dc_umt_kill(dc->hw->slot, why);	/* also before dc->rxe is set */
	wav500_dc_rxe_off(dc->rxe, why);
	wav500_dc_l2_kick(dc->priv);
	if (first)
		dc_plog(dc, "STOP: %s", why);
}

/* The receive side found something wrong. Not before wav500_dc_setup(). */
void wav500_dc_fail(struct wav500_priv *priv, const char *why)
{
	dc_break(priv->dc, why);
}

/*
 * A return, or the port's count of returns, did not check out: the return
 * registers are not written again. Under tx_lock.
 */
static void dc_rtn_break(struct wav500_dc *dc, const char *why)
{
	if (!dc->rtn_off) {
		dc->rtn_off = true;
		dc_plog(dc, "STOP: no more buffer releases: %s", why);
	}
	dc_break(dc, why);
}

/* No more admissions to our queue and no more dequeue requests. Frames still
 * in the queue or the port keep their segments until the SoC is reset.
 */
static void dc_port_stop(struct wav500_dc *dc)
{
	dc_ep_close(dc);
	if (!dc->port)
		return;
	dc_w(dc, DQM_CFG, DC_PORT_CFG(dc->hw->port) & ~DQM_CFG_DQREQ);
	wmb();
}

const struct wav500_dc_hw *wav500_dc_slot(struct wav500_priv *priv)
{
	return priv->dc->hw;
}

bool wav500_dc_keep(struct wav500_priv *priv)
{
	return priv->dc && priv->dc->handed;
}

u32 wav500_dc_irq_mask(struct wav500_priv *priv)
{
	/* Data ring bits (0x03) stay masked: the data rings are polled. */
	if (priv->dc->halted || priv->dc->irq_off)
		return 0;
	return priv->dc->irq_bss_off ? 0x20 : 0x2c;
}

/* Shutdown or corruption: nothing more from the card reaches DRAM. */
void wav500_dc_quiesce(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;

	dc->halted = true;
	wav500_irq_kill(priv);
	dc_break(dc, "shutdown");
	dc_port_stop(dc);
	pci_clear_master(priv->pdev);
}

/* MAC_FATAL. Segments the card still holds stay allocated until reboot. */
void wav500_dc_fatal(struct wav500_priv *priv)
{
	dc_break(priv->dc, "MAC_FATAL");
}

void wav500_dc_note_irq(struct wav500_priv *priv, u32 stat)
{
	struct wav500_dc *dc = priv->dc;
	int i;

	for (i = 0; i < 6; i++)
		if (stat & BIT(i))
			dc->st.irq_bit[i]++;
	if (time_after(jiffies, dc->irq_window + HZ)) {
		dc->irq_window = jiffies;
		dc->irq_in_window = 0;
	}
	if (++dc->irq_in_window >= DC_IRQ_STORM) {
		u32 was = wav500_dc_irq_mask(priv);

		if (dc->irq_bss_off)
			dc->irq_off = true;
		dc->irq_bss_off = true;
		dc->irq_window = jiffies;
		dc->irq_in_window = 0;
		dc->st.storm++;
		wav500_irq_mask_set(priv, wav500_dc_irq_mask(priv));
		dev_warn(&priv->pdev->dev,
			 "DC6: interrupt storm, status=0x%08x mask 0x%x -> 0x%x\n",
			 stat, was, wav500_dc_irq_mask(priv));
	}
}

/* ---- statistics. Port registers only, never the descriptor window ---- */

static int dc_format(struct wav500_dc *dc, char *buf, size_t size)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_dc_stats *s = &dc->st;
	const char *off = READ_ONCE(dc->tx_off);
	u32 reg[6] = { }, port[5] = { }, queued = 0, card = 0, held = 0, i;
	int now = xrx500_cbm_free_count();
	struct wav500_msg1_counts c;

	if (dc->handed) {
		reg[0] = wav500_r32(priv, DC_HIA_RXIN_CNT);
		reg[1] = wav500_r32(priv, DC_HIA_TXIN_CNT);
		reg[2] = wav500_r32(priv, DC_HIA_RXOUT_CNT);
		reg[3] = wav500_r32(priv, DC_HIA_TXOUT_CNT);
		reg[4] = wav500_r32(priv, WAV500_IRQ_STATUS);
		reg[5] = wav500_r32(priv, WAV500_IRQ_MASK);
	}
	if (READ_ONCE(dc->ready)) {
		port[0] = dc_r(dc, DQM_CFG);
		port[1] = dc_r(dc, DQM_DQPC);
		port[2] = dc_r(dc, DQM_DPTR);
		port[3] = dc_r(dc, DQM_BPRC);
		port[4] = dc_r(dc, DQM_BRPTR);
	}
	for (i = 0; i < DC_CAP_MAX; i++) {
		u8 state = dc->own[i].state;

		if (state == DC_OWN_QUEUED)
			queued++;
		else if (state == DC_OWN_CARD)
			card++;
		else
			continue;
		if (time_after(jiffies, dc->own[i].since + DC_OLD))
			held++;
	}

	if (dc->hw->umt)
		wav500_dc_umt_msg1_read(&c);	/* counts so far, also after "off" */
	else
		memset(&c, 0, sizeof(c));

	return scnprintf(buf, size,
		"msg1 mode=%s passed=%d dqpc=+%u unit1=%u/%u writes=%u+%u witness=%u/%u writes=%u+%u guard=%d ahead=%u\n"
		"state handed=%d ready=%d halted=%d tx_off=%s rtn_off=%d learned=%d\n"
		"arm ep_open=%d left=%u taken=%u budget=%u cap=%u any=%d strict=%d\n"
		"tx sub=%u announced=%u done=%u out=%u queued=%u card=%u card_max=%u card_held_max=%u held_2s=%u leaked=%u full=%u nobufs=%u enq_err=%u toolong=%u\n"
		"tx dropped unarmed=%u filtered=%u off=%u nosta=%u wait_order=%u\n"
		"tx tid_mark=%d tid=%u/%u/%u/%u/%u/%u/%u/%u\n"
		"ret unknown=%u near=%u dup=%u early=%u race=%u healed=%u perm=%u jump=%u late=%u txout_r=%u\n"
		"port cfg=%08x dqpc=%u dptr=%08x bprc=%u brptr=%u rtn=%u no_progress=%u\n"
		"pool start=%d now=%d min=%d out=%u diff=%d\n"
		"acc drained txout=%u now rxin=%u txin=%u rxout=%u txout=%u\n"
		"irq total=%u bits0-5=%u,%u,%u,%u,%u,%u storm=%u status_samples0-5=%u,%u,%u,%u,%u,%u status=0x%08x mask=0x%08x\n"
		"guard bad=%u\n"
		"ann now=%s want=%s period_us=%u ticks=%u writes=%u max=%u\n"
		"ret_to=%s entries=%u zero=%u stray=%u extra=%u port_returns=%u\n"
		"tail seen=%u of=%u watching=%u\n",
		dc_msg1_name[dc->msg1], dc->msg1_passed,
		dc->msg1 != DC_MSG1_OFF && dc->ready ?
			port[1] - dc->msg1_base : 0,
		c.w[0][0].sum, c.w[0][1].sum, c.w[0][1].nonzero, c.w[0][1].zero,
		c.w[1][0].sum, c.w[1][1].sum, c.w[1][1].nonzero, c.w[1][1].zero,
		c.guard_bad, s->ret_ahead,
		dc->handed, dc->ready, dc->halted, off ? off : "no", dc->rtn_off,
		dc->learned,
		dc->ep_open, dc->arm_left, dc->taken, dc->budget, dc->cap,
		dc_port_any, dc_rtn_strict,
		dc->taken, s->tx_announced, s->tx_done, dc->out, queued, card,
		s->card_max, s->held_max, held, s->leaked, s->tx_full, s->tx_nobufs,
		s->tx_enq_err, s->tx_toolong,
		s->tx_unarmed, s->tx_filtered, s->tx_off_drop, s->tx_nosta,
		s->tx_wait_order,
		READ_ONCE(dc_tid_mark), s->tx_tid[0], s->tx_tid[1],
		s->tx_tid[2], s->tx_tid[3], s->tx_tid[4], s->tx_tid[5],
		s->tx_tid[6], s->tx_tid[7],
		s->ret_unknown, s->ret_near, s->ret_dup, s->ret_early, s->race,
		s->hole_healed, s->hole_perm, s->hole_jump, s->ret_late,
		dc->txout_r,
		port[0], port[1], port[2], port[3], port[4], dc->rtn_idx,
		s->port_stall,
		dc->free_base, now, dc->free_min, dc->out,
		dc->free_base - now - (int)dc->out - dc_peer_held(dc, true),
		s->acc_txout,
		reg[0], reg[1], reg[2], reg[3],
		priv->irq_count, s->irq_bit[0], s->irq_bit[1], s->irq_bit[2],
		s->irq_bit[3], s->irq_bit[4], s->irq_bit[5], s->storm,
		s->stat_bit[0], s->stat_bit[1], s->stat_bit[2], s->stat_bit[3],
		s->stat_bit[4], s->stat_bit[5],
		reg[4], reg[5], s->guard_bad,
		dc->msg1 == DC_MSG1_LIVE ? dc_ann_name[DC_ANN_HW] :
					   dc_ann_name[dc->ann],
		dc_ann_name[READ_ONCE(dc_tx_announce)], dc_tx_timer_us, s->ann_ticks, s->ann_writes, s->ann_max,
		dc->direct ? "registers" : "dram", dc->ret_n, s->ret_zero,
		s->ret_stray, s->ret_extra,
		READ_ONCE(dc->ready) ? port[3] - dc->bprc_base : 0,
		s->tail_seen, s->tail_frames, dc->watching);
}

static int dc_format_tmu(struct wav500_dc *dc, char *buf, size_t size);
static int dc_q32_occ(struct wav500_dc *dc);

/* dc_format() and the receive side's lines; process context */
static int dc_format_all(struct wav500_dc *dc, char *buf)
{
	int n = dc_format(dc, buf, PAGE_SIZE);

	n += dc_format_tmu(dc, buf + n, PAGE_SIZE - n);
	n += wav500_dc_flow_format(dc->priv, buf + n, PAGE_SIZE - n);
	/* only with a second slot: with one the file reads as it did */
	if (dc_has_peer(dc))
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "slot=%u port=%u queue=%u ep=%u chan=%u peer_held=%d peer_queued=%d\n",
			       dc->hw->slot, dc->hw->port, dc->hw->qid,
			       dc->hw->ep, dc->hw->chan, dc_peer_held(dc, true),
			       dc_peer_held(dc, false));
	return n + wav500_dc_rxe_format(dc->rxe, buf + n, PAGE_SIZE - n);
}

static void dc_log(struct wav500_dc *dc)
{
	char *buf = kmalloc(PAGE_SIZE, GFP_KERNEL), *p, *line;

	if (!buf)
		return;
	dc_format_all(dc, buf);
	p = buf;
	while ((line = strsep(&p, "\n")) != NULL)
		if (*line)
			dev_info(&dc->priv->pdev->dev, "DC6: %s\n", line);
	kfree(buf);
}

/* ---- guards ---- */

/* The card wrote where it must not: cut it off and restart before any dirty
 * page reaches flash. ramoops keeps the log.
 */
static void dc_halt(struct wav500_dc *dc, const char *why, u32 off, u32 val)
{
	struct wav500_priv *priv = dc->priv;

	dc->st.guard_bad++;
	if (dc->halted)
		return;
	wav500_dc_quiesce(priv);
	dc_peer_break(dc, "the other radio's guard is corrupted");
	panic("DC6: GUARD CORRUPTED (%s) offset=0x%x value=0x%08x", why, off, val);
}

static void dc_check_guards(struct wav500_dc *dc)
{
	u32 i, off, v;

	for (i = 0; i < ARRAY_SIZE(dc_guards); i++) {
		/* the second area starts behind the return ring, if in DRAM */
		off = dc_guards[i].start;
		if (off == DC_TXOUT_OFF + DC_TXOUT_BYTES)
			off = DC_TXOUT_OFF + (dc->direct ? 0 : dc->ret_n * 4);
		for (; off < dc_guards[i].end; off += 4) {
			v = READ_ONCE(*(u32 *)(dc->block + off));
			if (v != DC_GUARD_WORD) {
				dc_halt(dc, "ring block", off, v);
				return;
			}
		}
	}
}

static void dc_check_tail(struct wav500_dc *dc, u32 idx, bool full)
{
	struct wav500_priv *priv = dc->priv;
	const u32 words = DC_TAIL_BYTES / 4;
	const u32 *tail;
	u32 i;

	if (idx >= dc->tail_cnt)
		return;
	dma_sync_single_for_device(&priv->pdev->dev, dc->tail_dma[idx],
				   DC_TAIL_BYTES, DMA_BIDIRECTIONAL);
	tail = page_address(priv->rx_ring.rx_pages[idx]) + WAV500_RX_BUF_SIZE;
	for (i = 0; i < words; i++) {
		if (!full && i == 4)
			i = words - 4;
		if (tail[i] != DC_TAIL_WORD) {
			dc_halt(dc, "rx buffer tail", idx * PAGE_SIZE +
				WAV500_RX_BUF_SIZE + i * 4, tail[i]);
			return;
		}
	}
}

/* ---- owner table, all under priv->tx_lock ---- */

/*
 * No search of own[] on the frame paths: seg_map names the entry that last had
 * a pool segment. With the DRAM ring an entry that holds a segment is always
 * that one, because a held segment is never taken into a second entry (checked
 * in dc_own_add); with direct returns nothing looks an entry up by segment.
 * The caller still compares: the entry may have moved on to another segment.
 */
static struct dc_own *dc_own_last(struct wav500_dc *dc, u32 addr)
{
	u32 off = addr - dc->pool;
	u16 i;

	if (off >= dc->pool_size)
		return NULL;
	i = dc->seg_map[off / DC_SEG_BYTES];
	return i ? &dc->own[i - 1] : NULL;
}

/* The entry, not free, for a segment */
static struct dc_own *dc_own_by_seg(struct wav500_dc *dc, u32 seg)
{
	struct dc_own *o = dc_own_last(dc, seg);

	return o && o->state != DC_OWN_FREE && o->seg == seg ? o : NULL;
}

/*
 * The entry in @state whose card pointer is @ptr: the data address, or that
 * rounded down to 8 bytes, which is what descriptor word 2 holds for a frame
 * that starts at DC_OFFSET_PAE. At DC_OFFSET the two are the same.
 */
static struct dc_own *dc_own_by_ptr(struct wav500_dc *dc, u32 ptr, u8 state)
{
	struct dc_own *o = dc_own_last(dc, ptr);

	return o && o->state == state &&
	       (o->ptr == ptr || (o->ptr & ~7U) == ptr) ? o : NULL;
}

/* The entry is free again: to the back of the line. */
static void dc_own_put(struct wav500_dc *dc, const struct dc_own *o)
{
	dc->free_q[dc->free_w++ % DC_CAP_MAX] = o - dc->own;
}

/* Record the frame just enqueued, at the tail of the announce order. */
static void dc_own_add(struct wav500_dc *dc, u32 seg, u32 offset)
{
	struct dc_own *o, *last;
	u32 n;

	/* without a number in the pool its return could not be matched */
	if (seg - dc->pool >= dc->pool_size) {
		dc_rtn_break(dc, "the kernel gave a segment outside the standard pool");
		return;
	}
	/* the order is off, or the pool has a segment twice */
	if (!dc->direct && dc_own_by_seg(dc, seg)) {
		dc_rtn_break(dc, "the pool handed out a segment we still hold");
		return;
	}
	/* first free, first taken: a freed pointer stays known for a while */
	if (dc->free_r == dc->free_w || dc->fifo_w - dc->fifo_r >= DC_CAP_MAX) {
		dc_break(dc, "owner table full");
		return;
	}
	n = dc->free_q[dc->free_r++ % DC_CAP_MAX];
	o = &dc->own[n];
	/* this segment, or this entry, was never seen: a miss */
	last = dc_own_last(dc, seg);
	if (last && last->watch && last->seg == seg) {
		last->watch = false;
		dc->watching--;
	}
	if (o->watch) {
		o->watch = false;
		dc->watching--;
	}
	if (dc->taken <= DC_TAIL_WATCH) {
		o->lsa = (seg - dc->pool) / DC_SEG_BYTES;
		o->watch = true;
		dc->watching++;
		dc->st.tail_frames++;
	}
	o->seg = seg;
	o->ptr = seg + offset;
	o->n = dc->taken;
	o->since = jiffies;
	o->state = DC_OWN_QUEUED;
	dc->seg_map[(seg - dc->pool) / DC_SEG_BYTES] = n + 1;
	dc->fifo[dc->fifo_w++ % DC_CAP_MAX] = n;
	WRITE_ONCE(dc->out, dc->out + 1);
}

/* ---- announce ---- */

/*
 * Tell the card how many more descriptors the port holds. This is the job of
 * the UMT counter block in the stock system, which does not read them either.
 * The only soc2dev doorbell; never more in total than the port's counter.
 */
static void dc_relay(struct wav500_dc *dc, bool timer)
{
	struct wav500_priv *priv = dc->priv;
	u32 dqpc, avail, queued, first, i;

	/* the port holds the packet engine's frames: never announce them */
	if (READ_ONCE(dc->pae))
		return;
	/*
	 * With MSG1 live the card learns of frames by itself, also after a stop
	 * until the unit is off: go on recording which frames it can return.
	 */
	if ((dc->tx_off && dc->msg1 != DC_MSG1_LIVE) || dc->halted || !dc->ready)
		return;
	/* one writer of TX in: with the timer, nobody else records or writes */
	if (!timer && dc->ann == DC_ANN_TIMER && dc->msg1 != DC_MSG1_LIVE)
		return;
	dqpc = dc_r(dc, DQM_DQPC);
	avail = dqpc - dc->dqpc_done;
	if (!avail)
		return;
	/* stopped already (MSG1 live goes on recording): do not report again */
	if (dc->tx_off &&
	    (avail > DC_PORT_DESCS || avail > dc->fifo_w - dc->fifo_r))
		return;
	/*
	 * Not the cap: the queue manager fills only free slots and the card
	 * reads only what it was told about, so no more than the slots can be
	 * new here. More would mean the card read slots nobody announced.
	 */
	if (avail > DC_PORT_DESCS) {
		dc_plog(dc, "dqpc %u, announced %u", dqpc, dc->dqpc_done);
		dc_break(dc, "the port dequeue counter jumped");
		return;
	}
	queued = dc->fifo_w - dc->fifo_r;
	if (avail > queued) {
		dc_plog(dc, "dqpc %u, announced %u, enqueued and not announced %u",
			dqpc, dc->dqpc_done, queued);
		dc_break(dc, "the port took more frames than were enqueued");
		return;
	}
	first = dc->own[dc->fifo[dc->fifo_r % DC_CAP_MAX]].n;
	for (i = 0; i < avail; i++) {
		struct dc_own *o = &dc->own[dc->fifo[dc->fifo_r++ % DC_CAP_MAX]];

		o->state = DC_OWN_CARD;
		o->sent = ktime_get();
	}
	dc->dqpc_done = dqpc;
	dc->card += avail;
	if (dc->card > dc->st.card_max)
		dc->st.card_max = dc->card;
	dc->st.tx_announced += avail;
	if (first <= DC_LOG_FRAMES)
		dc_plog(dc, "announce %u from port frame %u (dqpc %u, dptr 0x%08x)",
			avail, first, dqpc, dc_r(dc, DQM_DPTR));
	if (dc->msg1 == DC_MSG1_LIVE)
		return;		/* 5-5b: no TX doorbell from the CPU */
	dc_fstep(dc, first, "doorbell %u: the card will read the port %u window",
		 avail, dc->hw->port);
	if (READ_ONCE(dc->tx_off))	/* stopped from elsewhere meanwhile */
		return;
	wmb();
	wav500_w32(priv, priv->tx_ring.doorbell_off, avail);	/* soc2dev enqueue */
	dc->st.ann_writes++;
	if (avail > dc->st.ann_max)
		dc->st.ann_max = avail;
}

/*
 * Is one of our segments the last on the free list? With the DRAM ring a
 * segment can only get there after we released it, with direct returns after
 * the card wrote it to the port. One register read, nothing written. Under
 * tx_lock.
 */
static void dc_tail_poll(struct wav500_dc *dc)
{
	struct dc_own *o;
	u32 tail;

	if (!dc->watching || dc->halted)
		return;
	tail = (__raw_readl(dc->fsqm + DC_FSQM_OFSQ) >> 16) & 0x7fff;
	/* only the entry that last had the segment can still be watched */
	o = dc_own_last(dc, dc->pool + tail * DC_SEG_BYTES);
	if (!o || !o->watch || o->lsa != tail || o->state == DC_OWN_QUEUED ||
	    (!dc->direct && o->state != DC_OWN_FREE))
		return;
	o->watch = false;
	dc->watching--;
	dc->st.tail_seen++;
}

static ktime_t dc_ann_period(void)
{
	return us_to_ktime(clamp(READ_ONCE(dc_tx_timer_us), 20U, 10000U));
}

/*
 * The stock system's SW mode MSG1: read the dequeue counter, tell the card the
 * difference. With dc_tx_announce=timer this is the only writer of TX in. It
 * stops by itself once transmit is off.
 */
static enum hrtimer_restart dc_ann_tick(struct hrtimer *t)
{
	struct wav500_dc *dc = container_of(t, struct wav500_dc, ann_timer);
	struct wav500_priv *priv = dc->priv;
	unsigned long flags;

	if (READ_ONCE(dc->ann) != DC_ANN_TIMER || READ_ONCE(dc->tx_off) ||
	    READ_ONCE(dc->halted) || READ_ONCE(dc->stopping) ||
	    READ_ONCE(dc->pae))
		return HRTIMER_NORESTART;
	dc->st.ann_ticks++;
	if (READ_ONCE(dc->watching)) {
		spin_lock_irqsave(&priv->tx_lock, flags);
		dc_tail_poll(dc);
		spin_unlock_irqrestore(&priv->tx_lock, flags);
	}
	/* nothing new costs one register read and no lock */
	if (dc_r(dc, DQM_DQPC) != READ_ONCE(dc->dqpc_done)) {
		spin_lock_irqsave(&priv->tx_lock, flags);
		if (dc->ann == DC_ANN_TIMER)
			dc_relay(dc, true);
		spin_unlock_irqrestore(&priv->tx_lock, flags);
	}
	hrtimer_forward_now(t, dc_ann_period());
	return HRTIMER_RESTART;
}

/* The armed frames are used up: close the endpoint once the last is through. */
static void dc_ep_drain(struct wav500_dc *dc)
{
	/* in PAE mode the endpoint stays open with nothing armed */
	if (!dc->ep_open || dc->arm_left || READ_ONCE(dc->pae))
		return;
	if (dc->fifo_w != dc->fifo_r && !time_after(jiffies, dc->last_enq + HZ / 10))
		return;
	dc_ep_close(dc);
}

/*
 * ---- release. Every return of a buffer to the hardware is in these two
 * functions; if the card-free release probe shows it works differently, change
 * it here. ----
 */

/* Does the port account for exactly the returns written since setup? */
static bool dc_rtn_counted(struct wav500_dc *dc)
{
	u32 bprc = dc_r(dc, DQM_BPRC), brptr = dc_r(dc, DQM_BRPTR);

	return bprc - dc->bprc_base == dc->rtn_idx &&
	       (brptr & DQM_BRPTR_MASK) ==
	       ((dc->brptr_base + dc->rtn_idx) & DQM_BRPTR_MASK);
}

/*
 * The card has returned @o: give the segment back through the port it left by,
 * on the return registers in the order of the returns, once. The slot is not
 * written (the frame's slot may not be the one with this index).
 * The value is the data pointer, as the vendor's port flush and the release
 * probe write it; the register takes bits 31..11, the segment.
 * False: the port did not count it. Under tx_lock.
 */
static bool dc_release(struct wav500_dc *dc, const struct dc_own *o)
{
	u32 idx = dc->rtn_idx % DC_PORT_DESCS, i;

	/* Above cap 32 a burst of releases would come round to a register
	 * again: never have as many writes the port has not counted as it has
	 * registers, also with dc_rtn_strict=N.
	 */
	if (dc->cap_hi > DC_PORT_DESCS) {
		for (i = 0; dc->rtn_idx - (dc_r(dc, DQM_BPRC) - dc->bprc_base) >=
			    DC_PORT_DESCS; i++) {
			if (i == DC_RTN_POLLS)
				return false;	/* not written */
			udelay(1);
		}
	}
	dc_fstep(dc, o->n, "write port%u ptr_rtn[%u] = 0x%08x", dc->hw->port,
		 idx, o->ptr);
	dc_w(dc, DQM_PTR_RTN(idx), o->ptr);
	wmb();
	dc->rtn_idx++;
	if (!READ_ONCE(dc_rtn_strict))
		return true;	/* dc_check_returns() still counts them */
	for (i = 0; i < DC_RTN_POLLS; i++) {
		if (dc_rtn_counted(dc))
			return true;
		udelay(1);
	}
	return dc_rtn_counted(dc);
}

/* Once a tick: the running totals. Under tx_lock. */
static void dc_check_returns(struct wav500_dc *dc)
{
	if (dc->direct || dc->rtn_off || dc->halted || !dc->ready)
		return;
	if (dc_rtn_counted(dc)) {
		dc->rtn_lag = 0;
		return;
	}
	if (++dc->rtn_lag >= DC_RTN_LAG_TICKS) {
		dc_plog(dc, "bprc %u brptr %u after %u releases",
			dc_r(dc, DQM_BPRC), dc_r(dc, DQM_BRPTR), dc->rtn_idx);
		dc_rtn_break(dc, "the port return counters do not match the releases");
	}
}

/* ---- returns from the card ---- */

/* A return that is not an outstanding pointer: nothing is released any more. */
static void dc_bad_return(struct wav500_dc *dc, u32 ptr)
{
	struct wav500_dc_stats *s = &dc->st;
	const char *what;
	struct dc_own *o;

	o = dc_own_by_seg(dc, ptr & DC_SEG_MASK);
	if (o && o->state == DC_OWN_QUEUED) {
		s->ret_early++;
		what = "not announced yet";
	} else if (o) {
		s->ret_near++;
		what = "right segment, wrong address or returned before";
	} else if (dc_own_by_ptr(dc, ptr, DC_OWN_FREE)) {
		s->ret_dup++;
		what = "released already";
	} else {
		s->ret_unknown++;
		what = "unknown";
	}
	if (dc->badret_logged < 16) {
		dc->badret_logged++;
		dc_plog(dc, "soc2dev_ret[%u]=%08x not released: %s",
			dc->txout_r, ptr, what);
	}
	dc_rtn_break(dc, "a pointer in soc2dev_ret is not an outstanding frame");
}

/*
 * A return once the packet engine owns the port: what "ann" told the card of
 * comes back. Recorded and checked, NOTHING is released: no write to the port's
 * return registers, the segments stay allocated until reboot. So no segment can
 * come back twice unless the card wrote its pointer twice. Under tx_lock.
 */
static void dc_pae_return(struct wav500_dc *dc, u32 ptr)
{
	struct wav500_dc_stats *s = &dc->st;
	u32 off = ptr - dc->pool, low = ptr & ~DC_SEG_MASK;
	const char *what = NULL;

	if (!dc->card)
		what = "more returns than frames announced";
	else if (off >= dc->pool_size)
		what = "outside the standard pool";
	else if (__test_and_set_bit(off / DC_SEG_BYTES, dc->pae_seen))
		what = "this segment came back before, and nothing was released";
	if (what) {
		s->pae_bad_ret++;
		if (dc->badret_logged < 16) {
			dc->badret_logged++;
			dc_plog(dc, "PAE: soc2dev_ret[%u]=%08x: %s",
				dc->txout_r, ptr, what);
		}
		dc_rtn_break(dc, "a packet engine return did not check out");
		return;
	}
	dc->card--;
	s->pae_ret++;
	dc->pae_ret_at = ktime_get();
	if (low == 0xc0)
		s->pae_c0++;
	else if (low == 0xc2)
		s->pae_c2++;
	else
		s->pae_other++;
	if (dc->pae_logged < DC_PAE_LOG) {
		dc->pae_logged++;
		dc_plog(dc, "PAE: return %u: 0x%08x (segment + 0x%03x), %lld us after the last write",
			s->pae_ret, ptr, low,
			ktime_us_delta(ktime_get(), dc->pae_ann_at));
	}
}

/* One soc2dev_ret entry. Only an exact outstanding pointer is released, once. */
static void dc_tx_return(struct wav500_dc *dc, u32 raw)
{
	u32 ptr = be32_to_cpu((__force __be32)raw);
	struct dc_own *o;

	/* from PAE entry on there is no CPU frame out: all returns are its */
	if (dc->pae != DC_PAE_NEVER) {
		dc_pae_return(dc, ptr);
		return;
	}
	o = dc_own_by_ptr(dc, ptr, DC_OWN_CARD);
	if (!o && dc->msg1 == DC_MSG1_LIVE) {
		/* the card can be told before the CPU has read dqpc */
		dc_relay(dc, false);
		o = dc_own_by_ptr(dc, ptr, DC_OWN_CARD);
		if (o)
			dc->st.ret_ahead++;
	}
	if (!o) {
		dc_bad_return(dc, ptr);
		return;
	}
	if (o->ptr & 7) {
		if (ptr == o->ptr)
			dc->st.off_ret_data++;
		else
			dc->st.off_ret_desc++;
		if (dc->off_logged < 8) {
			dc->off_logged++;
			dc_plog(dc, "offset frame %u: data at 0x%08x, returned as 0x%08x",
				o->n, o->ptr, ptr);
		}
	}
	dc->card--;
	if (dc->rtn_off || !dc_release(dc, o)) {
		o->state = DC_OWN_LEAKED;	/* never written (again) */
		dc->st.leaked++;
		if (!dc->rtn_off) {
			dc_plog(dc, "frame %u: bprc %u brptr %u after %u releases",
				o->n, dc_r(dc, DQM_BPRC), dc_r(dc, DQM_BRPTR),
				dc->rtn_idx);
			dc_rtn_break(dc, "the port did not count a buffer release");
		}
		return;
	}
	if (dc->ret_logged < DC_LOG_FRAMES) {
		dc->ret_logged++;
		dc_plog(dc, "port frame %u returned after %lld us, pointer 0x%08x, released: bprc %u brptr %u",
			o->n, ktime_us_delta(ktime_get(), o->sent), ptr,
			dc_r(dc, DQM_BPRC), dc_r(dc, DQM_BRPTR));
	}
	o->state = DC_OWN_FREE;		/* under the same lock as the CARD test */
	dc_own_put(dc, o);
	WRITE_ONCE(dc->out, dc->out - 1);
	WRITE_ONCE(dc->st.tx_done, dc->st.tx_done + 1);
	dc->priv->tx_done_count++;
}

/*
 * No return in entry @i (holding @raw) yet? A zero the card wrote is none
 * either. It is counted once and left alone: a CPU write could hit the pointer
 * that follows it.
 */
static bool dc_ret_empty(struct wav500_dc *dc, u32 i, u32 raw)
{
	if (raw == DC_RET_EMPTY)
		return true;
	if (raw)
		return false;
	if (!__test_and_set_bit(i, dc->zero_seen)) {
		if (++dc->st.ret_zero <= 4)
			dc_plog(dc, "soc2dev_ret[%u]: the card wrote 0, reader at %u (no dc_ret_direct with this)",
				i, dc->txout_r);
	}
	return true;
}

/* The entry has been taken: empty again */
static void dc_ret_clear(struct wav500_dc *dc, u32 i)
{
	__clear_bit(i, dc->zero_seen);
	WRITE_ONCE(dc->txout[i], DC_RET_EMPTY);
}

/*
 * The firmware writes returns in pairs. An empty entry with a filled one after
 * it is read again before anything is skipped: both may have landed between our
 * two reads. Under tx_lock. Returns how many entries were taken.
 */
static u32 dc_tx_reap(struct wav500_dc *dc)
{
	u32 n, raw, next, taken = 0;

	for (n = 0; n < dc->ret_n; n++) {
		next = (dc->txout_r + 1) % dc->ret_n;
		raw = READ_ONCE(dc->txout[dc->txout_r]);
		if (dc_ret_empty(dc, dc->txout_r, raw)) {
			if (dc_ret_empty(dc, next, READ_ONCE(dc->txout[next])))
				break;
			dma_rmb();
			raw = READ_ONCE(dc->txout[dc->txout_r]);
			if (!dc_ret_empty(dc, dc->txout_r, raw)) {
				dc->st.race++;
			} else {
				if (!dc->hole_wait || dc->hole_idx != dc->txout_r) {
					dc->hole_wait = true;
					dc->hole_idx = dc->txout_r;
					dc->hole_since = ktime_get();
					break;
				}
				if (ktime_us_delta(ktime_get(), dc->hole_since) <
				    DC_HOLE_WAIT_US)
					break;
				dc->hole_wait = false;
				dc->st.hole_perm++;
				dc->txout_r = next;
				continue;
			}
		}
		if (dc->hole_wait && dc->hole_idx == dc->txout_r) {
			dc->hole_wait = false;
			dc->st.hole_healed++;
		}
		dc_tx_return(dc, raw);
		dc_ret_clear(dc, dc->txout_r);
		dc->txout_r = next;
		taken++;
	}
	return taken;
}

/*
 * The card returns in ring order and has no more to return than it was told
 * about: everything else of the ring must still be empty. A filler or a stale
 * word the reader would never come to shows here. Under tx_lock.
 */
static void dc_ret_stray(struct wav500_dc *dc, bool all)
{
	u32 i, k, raw;

	/* a large ring is scanned whole only for dc_check ("all") */
	if (dc->direct || dc->rtn_off || dc->halted || !dc->ready ||
	    (!all && dc->ret_n > DC_RET_SCAN_MAX))
		return;
	for (k = dc->card; k < dc->ret_n; k++) {
		i = (dc->txout_r + k) % dc->ret_n;
		raw = READ_ONCE(dc->txout[i]);
		if (dc_ret_empty(dc, i, raw))
			continue;
		/*
		 * MSG1 live: it may have been told more than we have recorded.
		 * Not in PAE mode: what waits in the window was never announced
		 * and cannot come back.
		 */
		if (!dc->pae &&
		    k < dc->card + (dc_r(dc, DQM_DQPC) - dc->dqpc_done))
			continue;
		dc->st.ret_stray++;
		dc_plog(dc, "soc2dev_ret[%u]=%08x with %u frames at the card and the reader at %u",
			i, raw, dc->card, dc->txout_r);
		dc_rtn_break(dc, "soc2dev_ret was written where no return is due");
		return;
	}
}

/*
 * 6-2, direct returns: only their number is visible, the port counts every
 * write to its return registers. The oldest announced entries stand for the
 * returned ones: right for the cap and the pool count, not for saying which
 * segment came back. More returns than frames at the card is a write that was
 * no return (a filler, a pointer twice): the free list is not to be trusted
 * and the card is cut off the bus. Under tx_lock.
 */
static u32 dc_tx_direct(struct wav500_dc *dc)
{
	u32 n, done, i;

	if (!dc->ready || dc->halted)
		return 0;
	/* read before the dequeue counter: it cannot be ahead of that */
	n = dc_r(dc, DQM_BPRC) - dc->bprc_base;
	done = n - dc->ret_seen;
	if (!done)
		return 0;
	if (dc->msg1 == DC_MSG1_LIVE)
		dc_relay(dc, false);	/* the card can be told before us */
	if (done > dc->card) {
		dc->st.ret_extra++;
		dc_plog(dc, "port return count +%u with %u frames at the card (returns %u, announced %u)",
			done, dc->card, n, dc->st.tx_announced);
		dc_break(dc, "the card wrote the return registers more often than it has frames");
		wav500_dc_quiesce(dc->priv);
		return 0;
	}
	/*
	 * 6-4 stage 3: from PAE entry on every frame at the card is the packet
	 * engine's. The CPU has no ledger entry for it, only the count.
	 */
	if (dc->pae != DC_PAE_NEVER) {
		dc->ret_seen = n;
		dc->card -= done;
		dc->st.pae_ret += done;
		dc->pae_ret_at = ktime_get();
		return done;
	}
	for (i = 0; i < done; i++) {
		struct dc_own *o = &dc->own[dc->fifo[dc->fifo_done++ %
						     DC_CAP_MAX]];

		o->state = DC_OWN_FREE;
		dc_own_put(dc, o);
	}
	dc->ret_seen = n;
	dc->card -= done;
	WRITE_ONCE(dc->out, dc->out - done);
	WRITE_ONCE(dc->st.tx_done, dc->st.tx_done + done);
	dc->priv->tx_done_count += done;
	return done;
}

/* ---- transmit ---- */

/* Would a frame be taken now, with fewer than @limit unreturned? */
static bool dc_room(struct wav500_dc *dc, u32 limit)
{
	u32 out = READ_ONCE(dc->out);

	/* frames are refused anyway: never leave the queue stopped */
	if (READ_ONCE(dc->tx_off) || dc->halted ||
	    !READ_ONCE(dc->priv->fw_ready))
		return true;
	/* mixed mode: queue 32 discards what it cannot take, no cap */
	if (READ_ONCE(dc->mix))
		return !READ_ONCE(dc->pool_empty);
	if (!READ_ONCE(dc->arm_left) || READ_ONCE(dc->pae))
		return true;
	if (READ_ONCE(dc->pool_empty))
		return false;
	/* one at a time at first: a wrong return shows after a single frame */
	if (READ_ONCE(dc->st.tx_done) < DC_SINGLE_FRAMES && out)
		return false;
	return out < limit;
}

bool wav500_dc_tx_full(struct wav500_priv *priv)
{
	return !dc_room(priv->dc, READ_ONCE(priv->dc->cap));
}

bool wav500_dc_tx_room(struct wav500_priv *priv)
{
	u32 cap = READ_ONCE(priv->dc->cap);

	return dc_room(priv->dc, cap - cap / 4);
}

/* Wake the data queues once there is room again. */
static void dc_wake(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	int v;

	smp_mb();	/* pairs with the stop in ndo_start_xmit */
	if (!wav500_dc_tx_room(priv))
		return;
	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		struct wav500_vif *vif = READ_ONCE(priv->vifs[v]);

		if (vif && vif->ndev && netif_running(vif->ndev) &&
		    netif_queue_stopped(vif->ndev))
			netif_wake_queue(vif->ndev);
	}
}

/* Returns, announcements, wake-up. Any context but hard interrupt. */
static u32 dc_tx_poll(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	unsigned long flags;
	u32 taken;

	spin_lock_irqsave(&priv->tx_lock, flags);
	WRITE_ONCE(dc->pool_empty, false);
	/* announce first: a swapped pair could otherwise be returned before it is marked */
	dc_relay(dc, false);
	taken = dc->direct ? dc_tx_direct(dc) : dc_tx_reap(dc);
	dc_ep_drain(dc);
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	dc_wake(dc);
	return taken;
}

u32 wav500_dc_tx_done(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;
	u32 taken, c;

	if (!dc->handed || dc->halted)
		return 0;

	taken = dc_tx_poll(dc);

	/* Nothing in DC mode consumes this counter for us. */
	if (priv->tx_ring.get_hds_off && priv->tx_ring.int_clear_off) {
		c = wav500_r32(priv, priv->tx_ring.get_hds_off);
		if (c) {
			wav500_w32(priv, priv->tx_ring.int_clear_off, c);
			dc->st.acc_txout += c;
		}
	}
	return taken;
}

static bool dc_have_sta(struct wav500_priv *priv)
{
	int i;

	for (i = 0; i < WAV500_MAX_STAS; i++)
		if (smp_load_acquire(&priv->stas[i].used) &&
		    READ_ONCE(priv->stas[i].authorized))
			return true;
	return false;
}

/* Unicast IPv4 ICMP echo, request or reply, or a later fragment of ICMP */
static bool dc_is_echo(const struct sk_buff *skb, u32 w0)
{
	const struct icmphdr *icmp;
	const struct iphdr *ip;
	struct icmphdr icmp_buf;
	struct iphdr ip_buf;

	if ((w0 & DC_W0_GROUP) || skb->protocol != htons(ETH_P_IP))
		return false;
	ip = skb_header_pointer(skb, ETH_HLEN, sizeof(ip_buf), &ip_buf);
	if (!ip || ip->protocol != IPPROTO_ICMP || ip->ihl < 5)
		return false;
	if (ip->frag_off & htons(IP_OFFSET))
		return true;
	icmp = skb_header_pointer(skb, ETH_HLEN + ip->ihl * 4, sizeof(icmp_buf),
				  &icmp_buf);
	return icmp && (icmp->type == ICMP_ECHO || icmp->type == ICMP_ECHOREPLY);
}

/* What a port frame is, without addresses, to match it with a ping. */
static void dc_describe(struct wav500_dc *dc, const struct sk_buff *skb,
			u32 n, u32 w0, u32 tid)
{
	const struct icmphdr *icmp = NULL;
	const struct iphdr *ip = NULL;
	struct icmphdr icmp_buf;
	struct iphdr ip_buf;

	if (skb->protocol == htons(ETH_P_IP))
		ip = skb_header_pointer(skb, ETH_HLEN, sizeof(ip_buf), &ip_buf);
	if (ip && ip->protocol == IPPROTO_ICMP && ip->ihl >= 5 &&
	    !(ip->frag_off & htons(IP_OFFSET)))
		icmp = skb_header_pointer(skb, ETH_HLEN + ip->ihl * 4,
					  sizeof(icmp_buf), &icmp_buf);
	dc_plog(dc, "port frame %u: %u bytes, ethertype 0x%04x, ip proto %d, icmp type %d id %d seq %d, w0 0x%08x tid %u",
		n, skb->len, ntohs(skb->protocol), ip ? ip->protocol : -1,
		icmp ? icmp->type : -1,
		icmp ? ntohs(icmp->un.echo.id) : -1,
		icmp ? ntohs(icmp->un.echo.sequence) : -1, w0, tid);
}

/*
 * The frame is copied into a buffer manager segment. We consume the skb on
 * success; the caller keeps it on error. -EBUSY: stop the queue and try again,
 * it is woken from here.
 */
int wav500_dc_tx(struct wav500_priv *priv, struct sk_buff *skb, u32 w0, u32 tid)
{
	struct wav500_dc *dc = priv->dc;
	u32 offset = READ_ONCE(dc_tx_offset);
	struct xrx500_cbm_txd txd = {
		.dw0 = w0,
		.dw1 = FIELD_PREP(XRX500_CBM_DW1_EP, dc->hw->ep) |
		       FIELD_PREP(XRX500_CBM_DW1_COLOR,
				  XRX500_CBM_DW1_COLOR_GREEN) |
		       FIELD_PREP(XRX500_CBM_DW1_CLASS, tid) |
		       FIELD_PREP(DC_DW1_DEVQOS,
				  READ_ONCE(dc_tid_mark) ? tid : 0),
		.offset = offset,
	};
	unsigned long flags;
	u32 len, n, seg = 0;
	int ret = -ENETDOWN;
	bool mix;

	if (!dc->handed || !dc->running || dc->halted ||
	    !READ_ONCE(priv->fw_ready) || !priv->tx_ring.doorbell_off)
		return -ENETDOWN;
	/* the hardware sends the bytes as they are */
	if (skb->ip_summed == CHECKSUM_PARTIAL && skb_checksum_help(skb))
		return -EINVAL;
	len = skb->len;
	if (len > DC_SEG_BYTES - offset) {
		dc->st.tx_toolong++;
		return -EMSGSIZE;
	}

	spin_lock_irqsave(&priv->tx_lock, flags);
	if (dc->tx_off) {
		dc->st.tx_off_drop++;
		goto out;
	}
	/*
	 * Mixed mode takes CPU frames only while its timer announces: without
	 * it they would sit in the queue for good.
	 */
	mix = dc->mix && dc->pae == DC_PAE_ON && dc->pae_run_on &&
	      !dc->mix_drain;
	if (dc->pae && !mix) {
		dc->st.tx_pae_drop++;
		goto out;
	}
	if (!dc_have_sta(priv)) {
		dc->st.tx_nosta++;
		goto out;
	}
	/* a dev2soc entry shows the firmware runs in DC mode, big endian */
	if (!dc->learned) {
		dc->st.tx_wait_order++;
		goto out;
	}
	if (!mix && !dc->arm_left) {
		dc->st.tx_unarmed++;
		goto out;
	}
	if (!READ_ONCE(dc_port_any) && !dc_is_echo(skb, w0)) {
		dc->st.tx_filtered++;
		goto out;
	}
	if (!dc_room(dc, dc->cap)) {
		dc->st.tx_full++;
		ret = -EBUSY;
		goto out;
	}

	n = dc->taken + 1;
	if (!mix) {
		if (n <= DC_LOG_FRAMES)
			dc_describe(dc, skb, n, w0, tid);
		dc_fstep(dc, n,
			 "xrx500_cbm_enqueue, %u bytes, dw0 0x%08x dw1 0x%08x",
			 len, txd.dw0, txd.dw1);
	}
	ret = xrx500_cbm_enqueue(skb, &txd, &seg);
	if (ret == -ENOBUFS) {
		dc->st.tx_nobufs++;
		WRITE_ONCE(dc->pool_empty, true);	/* until the next tick */
		ret = -EBUSY;
		goto out;
	}
	if (ret) {
		dc->st.tx_enq_err++;
		goto out;
	}
	dc->st.tx_tid[tid & 7]++;
	if (mix) {
		/*
		 * No owner entry and no announcement here: the card frees the
		 * buffer, the run's timer tells it. Counted as sent now; in
		 * tx_data_count when it is told (dc_pae_announce).
		 */
		dc->st.mix_sent++;
		priv->tx_done_count++;
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		dev_consume_skb_any(skb);
		return 0;
	}
	dc->taken = n;
	WRITE_ONCE(dc->arm_left, dc->arm_left - 1);
	dc->last_enq = jiffies;
	priv->tx_data_count++;
	/* no return is processed before this is recorded: same lock */
	if (n <= DC_LOG_FRAMES)
		dc_plog(dc, "port frame %u: segment 0x%08x", n, seg);
	if (offset != DC_OFFSET && ++dc->st.off_sent <= 8)
		dc_plog(dc, "port frame %u: offset %u, %u bytes, segment 0x%08x",
			n, offset, len, seg);
	if (seg)
		dc_own_add(dc, seg, offset);
	else
		dc_break(dc, "no segment address from the kernel (not the stage 3b image)");
	dc_relay(dc, false);
	spin_unlock_irqrestore(&priv->tx_lock, flags);

	dev_consume_skb_any(skb);
	return 0;
out:
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	return ret;
}

/* ---- receive: wav500_dc_rx.c ---- */

u32 wav500_dc_rx_count(struct wav500_priv *priv)
{
	return wav500_dc_rxe_chk(priv->dc->rxe);
}

u32 wav500_dc_tx_count(struct wav500_priv *priv)
{
	return READ_ONCE(priv->dc->st.tx_done);
}

bool wav500_dc_running(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;

	return dc->handed && dc->running && !dc->stopping && !dc->halted &&
	       !READ_ONCE(dc->tx_off) && READ_ONCE(priv->fw_ready);
}

/*
 * Mixed mode announces: a frame the packet engine sends to port 8 reaches the
 * station. Without tx_lock, for the flow hook's choice.
 */
bool wav500_dc_mix_running(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;

	return READ_ONCE(dc->mix) && READ_ONCE(dc->pae) == DC_PAE_ON &&
	       READ_ONCE(dc->pae_run_on) && !READ_ONCE(dc->mix_drain) &&
	       !READ_ONCE(dc->cpu_only);
}

/* NAPI of the radio */
int wav500_dc_rx(struct wav500_priv *priv, int budget)
{
	struct wav500_dc *dc = priv->dc;
	int work;

	if (!dc->handed || dc->halted)
		return 0;
	work = wav500_dc_rxe_poll(dc->rxe, budget);
	if (!dc->learned && wav500_dc_rxe_verified(dc->rxe)) {
		WRITE_ONCE(dc->learned, true);
		dev_info(&priv->pdev->dev,
			 "DC6: first dev2soc entry completed, transmit may be armed\n");
	}
	return work;
}

/* ---- timers ---- */

/* The pool is shared with the wired side. Too few free segments means a leak;
 * too many means something is freed twice. Either way stop early.
 */
static int dc_queued_frames(struct wav500_dc *dc);

static void dc_check_pool(struct wav500_dc *dc)
{
	u32 limit = READ_ONCE(dc_leak_limit);
	int now = xrx500_cbm_free_count();
	int gone;

	if (now < 0)
		return;
	dc->free_now = now;
	if (now < dc->free_min)
		dc->free_min = now;
	gone = dc->free_base - now - (int)READ_ONCE(dc->out);
	/* the packet engine's frames are in none of the CPU's records */
	if (limit && gone > (int)limit && READ_ONCE(dc->pae) == DC_PAE_ON)
		gone = dc->free_base - now - dc_queued_frames(dc);
	/* nor are uploads that wait for the WAN port (xrx500_cbm.wan_buffer) */
	if (limit && gone > (int)limit)
		gone -= max(gswip_xrx500_cbm_wan_waiting(), 0);
	/* what the other slot holds is not lost either */
	if (limit && abs(gone) > (int)limit / 2)
		gone -= dc_peer_held(dc, true);
	if (limit && abs(gone) > (int)limit) {
		if (++dc->pool_bad == 20)
			dc_break(dc, "the buffer pool count is off by more than dc_leak_limit");
	} else {
		dc->pool_bad = 0;
	}
}

/*
 * 5-5, every tick while the units run: their counts against the port's dequeue
 * counter. A unit writes what it counted since its last write, every period, to
 * the same words, so the DRAM ones have a 100 ms period and are collected here.
 * More than the port dequeued is wrong at once; less is wrong if it is still
 * missing half a second later.
 */
static void dc_msg1_watch(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_msg1_counts c;
	const char *why = NULL;
	u32 delta, total, txin = 0, i;
	unsigned long flags;
	bool half;

	spin_lock_irqsave(&priv->tx_lock, flags);
	if (dc->msg1 == DC_MSG1_OFF || dc->tx_off ||
	    !wav500_dc_umt_msg1_read(&c))
		goto out;
	/* the counter is read after the words: they cannot be ahead of it */
	delta = dc_r(dc, DQM_DQPC) - dc->msg1_base;
	half = time_after(jiffies, dc->msg1_snap_at + HZ / 2);
	for (i = 0; i < 2 && !why; i++) {
		/* in DRAM: unit 1 in shadow only, the witness if wanted */
		if (i ? !c.witness : dc->msg1 == DC_MSG1_LIVE)
			continue;
		total = c.w[i][0].sum + c.w[i][1].sum;
		if (c.w[i][0].sum && c.w[i][1].sum)
			why = "MSG1: counts in both words of DEST";
		else if ((s32)(total - delta) > 0)
			why = "MSG1 counted more frames than the port dequeued";
		else if (half && (s32)(total - dc->msg1_snap) < 0)
			why = "MSG1 lost counts: dequeues of 0.5 s ago are not all reported";
	}
	if (c.guard_bad)
		why = "MSG1: written outside DEST";
	if (half) {
		dc->msg1_snap = delta;
		dc->msg1_snap_at = jiffies;
	}
	if (dc->msg1 == DC_MSG1_LIVE) {
		/* more announced and not yet taken than the port can hold; above
		 * 32 unreturned the card may count a slot's refill before it has
		 * counted down the frame read from it: allow the cap there
		 */
		txin = wav500_r32(priv, DC_HIA_TXIN_CNT);
		if (txin > max_t(u32, DC_PORT_DESCS, dc->cap_hi))
			why = "MSG1 live: card TX in is above what can be out";
		if (!dc->card || dc->st.tx_done != dc->msg1_done ||
		    delta != dc->msg1_dqpc) {
			dc->msg1_done = dc->st.tx_done;
			dc->msg1_dqpc = delta;
			dc->msg1_moved = jiffies;
		} else if (time_after(jiffies, dc->msg1_moved + DC_MSG1_STALL)) {
			why = "MSG1 live: frames in the port, none dequeued or returned for 10 s";
		}
	}
	if (why)
		dc_plog(dc, "msg1 %s: dqpc +%u, unit1 %u/%u, witness %u/%u, TX_IN %u, out %u card %u",
			dc_msg1_name[dc->msg1], delta, c.w[0][0].sum,
			c.w[0][1].sum, c.w[1][0].sum, c.w[1][1].sum, txin,
			dc->out, dc->card);
out:
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (why)
		dc_break(dc, why);	/* the units off, CBM_CTRL back */
}

/*
 * How many frames the card itself has held: announced and unreturned, less
 * those it has not read yet (its TX in count). The card is read only when the
 * first number could raise the record. Under tx_lock, once a tick.
 */
static void dc_note_held(struct wav500_dc *dc)
{
	u32 txin;

	if (dc->card <= dc->st.held_max || !READ_ONCE(dc->priv->fw_ready))
		return;
	txin = wav500_r32(dc->priv, DC_HIA_TXIN_CNT);
	if (txin <= dc->card && dc->card - txin > dc->st.held_max)
		dc->st.held_max = dc->card - txin;
}

/*
 * dc_leave: something mild is wrong with the packet engine's side. Its bridged
 * entries and sessions go and port 8 goes back to the CPU's ring, so that its
 * frames stop; the CPU's frames go on through queue 32 and the timer. The
 * work is done outside tx_lock, which is held here.
 */
static void dc_fallback_locked(struct wav500_dc *dc, const char *why)
{
	if (dc->cpu_only || !dc->mix || dc->mix_drain || !dc->pae_run_on ||
	    dc->pae != DC_PAE_ON || dc->stopping)
		return;
	dc->cpu_why = why;
	WRITE_ONCE(dc->cpu_only, true);
	schedule_work(&dc->cpu_work);
}

static void dc_cpu_work(struct work_struct *w)
{
	struct wav500_dc *dc = container_of(w, struct wav500_dc, cpu_work);
	unsigned long flags;
	int restored = 0, n;

	dc_plog(dc, "PAE: fallback to CPU transmit: %s", dc->cpu_why);
	wav500_dc_l2_off(dc->priv, "fallback to CPU transmit");
	n = wav500_dc_flow_flush_all(dc->priv);
	mutex_lock(&dc->arm_lock);
	spin_lock_irqsave(&dc->ep_lock, flags);
	if (dc->pae == DC_PAE_ON)
		restored = dc_pae_unredirect(dc);
	spin_unlock_irqrestore(&dc->ep_lock, flags);
	mutex_unlock(&dc->arm_lock);
	dc_plog(dc, "PAE: fallback: %d session(s) flushed, egress port %u %s", n,
		dc->hw->ep, restored > 0 ? "back to the CPU's ring (64 entries read back)" :
		restored ? "NOT RESTORED, reboot" : "was not redirected");
}

/* any context */
static void dc_pae_off(struct wav500_dc *dc, const char *why)
{
	u8 state = READ_ONCE(dc->pae);

	if (state != DC_PAE_ENTERING && state != DC_PAE_ON)
		return;
	dc->pae_why = why;
	dc_plog(dc, "PAE: off: %s; CPU transmit stays off until reboot", why);
	dc_ep_close(dc);
}

/*
 * Every tick. Queue 32's threshold is on its average length, so with the packet
 * engine's frames it holds far more than its 640 segments at times (1658 seen,
 * under the port's 2304): what waits there, in the port window, at the card or
 * for the WAN port (xrx500_cbm.wan_buffer) is not lost. If the free count keeps
 * falling beyond that, stop the frames before the pool is empty and the wired
 * side dies with it.
 */
static void dc_pae_watch(struct wav500_dc *dc)
{
	u32 limit = READ_ONCE(dc_pae_pool_limit);
	unsigned long flags;
	int gone, queued;

	/* mixed mode: the card frees: a buffer freed twice raises the count */
	if (READ_ONCE(dc->pae) == DC_PAE_ON && READ_ONCE(dc->mix) &&
	    dc_extra_free(dc) > DC_MIX_EXTRA_FREE) {
		dc_plog(dc, "PAE: the pool has %d more buffers than at entry",
			dc_extra_free(dc));
		dc_pae_off(dc, "buffers may have been freed twice");
		return;
	}

	gone = dc->pae_mark.free - dc->free_now - dc->fb_lost;
	if (READ_ONCE(dc->pae) != DC_PAE_ON || !limit || gone <= (int)limit) {
		dc->pae_bad = 0;
		return;
	}
	/* a read of the traffic manager: only when the plain count is over */
	queued = dc_queued_frames(dc) + dc_peer_held(dc, true) +
		 max(gswip_xrx500_cbm_wan_waiting(), 0);
	if (gone - queued <= (int)limit) {
		dc->pae_bad = 0;
		return;
	}
	if (++dc->pae_bad != 20)
		return;
	dc_plog(dc, "PAE: %d buffers gone since entry, %d of them queued or at the card",
		dc->pae_mark.free - dc->free_now, queued);
	if (READ_ONCE(dc_leave) && dc->mix && !READ_ONCE(dc->cpu_only)) {
		spin_lock_irqsave(&dc->priv->tx_lock, flags);
		/* from here on only a further loss counts */
		dc->fb_lost += gone - queued;
		dc_fallback_locked(dc, "the buffer pool is losing buffers");
		spin_unlock_irqrestore(&dc->priv->tx_lock, flags);
		dc->pae_bad = 0;
		return;
	}
	dc_pae_off(dc, "the buffer pool is losing buffers");
}

static enum hrtimer_restart dc_tick(struct hrtimer *t)
{
	struct wav500_dc *dc = container_of(t, struct wav500_dc, timer);
	struct wav500_priv *priv = dc->priv;
	unsigned long flags;

	/* covers a dead userspace; the start script has its own timer */
	if (dc_deadman_s && time_after(jiffies, dc->handed_at + dc_deadman_s * HZ)) {
		dc_break(dc, "dead-man");	/* the UMT off first */
		/* no shutdown hooks run: no card write into the new boot */
		pci_clear_master(priv->pdev);
		dc_peer_break(dc, "dead-man");
		emergency_restart();
	}
	if (dc->irq_off)
		wav500_ipc_poll_rx(priv);

	if (dc->handed && !dc->halted) {
		dc_tx_poll(dc);
		dc_msg1_watch(dc);
		spin_lock_irqsave(&priv->tx_lock, flags);
		dc_check_returns(dc);
		dc_ret_stray(dc, false);
		dc_tail_poll(dc);	/* also without the announce timer */
		dc_note_held(dc);
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		dc_check_pool(dc);
		dc_pae_watch(dc);
	}

	if (priv->dp_inited && priv->dp_irq_enabled) {
		if (!(++dc->sample_div & 15)) {
			u32 stat = wav500_r32(priv, WAV500_IRQ_STATUS);
			int i;

			for (i = 0; i < 6; i++)
				if (stat & BIT(i))
					dc->st.stat_bit[i]++;
		}
		napi_schedule(&priv->napi);
	}
	hrtimer_forward_now(t, ms_to_ktime(1));
	return HRTIMER_RESTART;
}

/* Frames that do not move: the port not taking them, or the card not giving
 * them back. Only reported, once per episode; nothing is freed.
 */
static void dc_check_progress(struct wav500_dc *dc)
{
	u32 i, queued = 0, card = 0;
	/* A full queue of a high cap takes a while to drain at a slow rate:
	 * 2 s up to cap 64, in proportion above (16 s at 512).
	 */
	unsigned long old = DC_OLD * max_t(u32, 1, dc->cap_hi / 64);

	for (i = 0; i < DC_CAP_MAX; i++) {
		if (dc->own[i].state == DC_OWN_FREE ||
		    !time_after(jiffies, dc->own[i].since + old))
			continue;
		if (dc->own[i].state == DC_OWN_QUEUED)
			queued++;
		else if (dc->own[i].state == DC_OWN_CARD)
			card++;
	}
	if (!queued && !card) {
		dc->stalled = false;
		return;
	}
	if (dc->stalled)
		return;
	dc->stalled = true;
	dc->st.port_stall++;
	dev_warn(&dc->priv->pdev->dev,
		 "DC6: no progress for %lu s: %u frames not announced (dequeued %u), %u not returned by the card\n",
		 old / HZ, queued, dc_r(dc, DQM_DQPC), card);
	dc_log(dc);
}

static bool dc_log_holder(struct wav500_dc *dc);

static void dc_work(struct work_struct *w)
{
	struct wav500_dc *dc = container_of(to_delayed_work(w), struct wav500_dc, work);
	struct wav500_priv *priv = dc->priv;
	unsigned long flags;
	u32 i, k, activity;

	if (dc->handed) {
		dc_check_guards(dc);
		for (i = 0; i < DC_TAIL_SCAN && dc->tail_cnt; i++) {
			dc_check_tail(dc, dc->tail_scan, true);
			dc->tail_scan = (dc->tail_scan + 1) % dc->tail_cnt;
		}
	}

	if (dc->handed && !dc->halted)
		wav500_dc_rxe_watch(dc->rxe);

	/* the ledger waits for a card that never runs empty */
	if (READ_ONCE(dc->skip_run) < DC_SKIPS_TOLD) {
		dc->skip_told = false;
	} else if (!dc->skip_told) {
		dc->skip_told = true;
		dc_plog(dc, "PAE: %u pauses skipped in a row, %u frames at the card: the buffers have not been counted since",
			READ_ONCE(dc->skip_run), READ_ONCE(dc->card));
	}

	if (!READ_ONCE(dc->wide)) {
		dc->wide_told = false;
	} else if (!dc->halted) {
		i = READ_ONCE(dc->st.card_wide);
		if (dc->wides_logged != i &&
		    !time_before(jiffies, dc->wide_log_at) && dc_log_holder(dc)) {
			dc->wides_logged = i;
			dc->wide_log_at = jiffies + DC_WIDE_LOG;
		}
		if (!dc->wide_told &&
		    time_after(jiffies, READ_ONCE(dc->wide_since) +
			       msecs_to_jiffies(DC_CARD_DEAD_MS))) {
			dc->wide_told = true;
			dc_plog(dc, "PAE: the card has been slow to give frames back for %u s",
				DC_CARD_DEAD_MS / 1000);
		}
	}

	if (dc->full_logged != READ_ONCE(dc->st.card_full)) {
		dc->full_logged = READ_ONCE(dc->st.card_full);
		dc_plog(dc, "PAE: the card has held %u frames for %u s and returned none (seen %u times)",
			READ_ONCE(dc->card), DC_CARD_FULL_MS / 1000,
			dc->full_logged);
	}

	if (dc->handed && !dc->halted) {
		spin_lock_irqsave(&priv->tx_lock, flags);
		dc_relay(dc, false);
		if (dc->direct)
			dc_tx_direct(dc);
		else
			dc_tx_reap(dc);
		/* In a ring of the port's size "ahead" and "behind" are the
		 * same entries: there dc_ret_stray() watches instead.
		 */
		if (!dc->direct && dc->ret_n > DC_RET_SCAN_MAX) {
			/* two empty entries in a row: jump only if it lasts.
			 * As far ahead as frames can be out; behind, half the
			 * ring, which is never less than that (dc_cap_limit).
			 */
			u32 ahead = max_t(u32, DC_RET_SCAN_MAX, dc->cap_hi);
			u32 mark = 0;

			i = (dc->txout_r + 1) % dc->ret_n;
			if (dc_ret_empty(dc, dc->txout_r,
					 READ_ONCE(dc->txout[dc->txout_r])) &&
			    dc_ret_empty(dc, i, READ_ONCE(dc->txout[i]))) {
				for (k = 2; k <= ahead && k < dc->ret_n; k++) {
					i = (dc->txout_r + k) % dc->ret_n;
					if (dc_ret_empty(dc, i,
							 READ_ONCE(dc->txout[i])))
						continue;
					if (dc->stuck_at == dc->txout_r + 1) {
						dc->st.hole_jump++;
						dc->txout_r = i;
						dc_tx_reap(dc);
					} else {
						mark = dc->txout_r + 1;
					}
					break;
				}
			}
			dc->stuck_at = mark;
			/* entries written behind us */
			for (k = 1; k <= dc->ret_n / 2; k++) {
				u32 raw;

				i = (dc->txout_r + dc->ret_n - k) % dc->ret_n;
				raw = READ_ONCE(dc->txout[i]);
				if (dc_ret_empty(dc, i, raw))
					continue;
				dc->st.ret_late++;
				dc_tx_return(dc, raw);
				dc_ret_clear(dc, i);
			}
		}
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		dc_check_progress(dc);
	}

	/* not in mixed mode: the console is slow and would show in the load */
	if (!READ_ONCE(dc->mix) && ++dc->log_div >= 10) {
		dc->log_div = 0;
		activity = dc->taken + dc->st.tx_done + dc->st.tx_nosta +
			   wav500_dc_rxe_activity(dc->rxe) + dc->st.tx_wait_order +
			   dc->st.tx_unarmed + dc->st.guard_bad + dc->st.storm;
		if (activity != dc->logged_activity) {
			dc->logged_activity = activity;
			dc_log(dc);
		}
	}
	schedule_delayed_work(&dc->work, HZ);
}

/* ---- sysfs ---- */

static ssize_t dc_stats_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));

	return dc_format_all(priv->dc, buf);
}
static DEVICE_ATTR_RO(dc_stats);

static int dc_msg1_command(struct wav500_dc *dc, const char *cmd);

/*
 * "shadow idle", "shadow", "zero", "order", "off": wav500_dc_umt.c (unit 0).
 * "tx shadow", "tx live", "tx check", "tx end": MSG1, further down.
 */
static ssize_t dc_umt_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	return wav500_dc_umt_format(1, buf, PAGE_SIZE);
}

static ssize_t dc_umt_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc *dc = priv->dc;
	int err;

	if (!dc->handed || !dc->running || dc->stopping || dc->halted)
		return -ENODEV;
	if (!strncmp(buf, "tx ", 3)) {
		if (mutex_lock_interruptible(&dc->arm_lock))
			return -ERESTARTSYS;
		err = dc_msg1_command(dc, buf + 3);
		mutex_unlock(&dc->arm_lock);
	} else {
		err = wav500_dc_umt_command(buf);
	}
	return err ? err : count;
}
static DEVICE_ATTR_RW(dc_umt);

static ssize_t dc_port_arm_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc *dc = priv->dc;
	const char *off = READ_ONCE(dc->tx_off);

	struct wav500_dc_stats *s = &dc->st;
	int n;

	n = sysfs_emit(buf, "armed=%u taken=%u ok=%u budget=%u cap=%u ep_open=%d ready=%d tx_off=%s\n",
		       dc->arm_left, dc->taken, dc->st.tx_done, dc->budget,
		       dc->cap, dc->ep_open, dc->ready, off ? off : "no");
	/* memory only: reading this costs the path under test nothing */
	n += sysfs_emit_at(buf, n,
		"mix on=%d run=%d drain=%d limit=%u ann=%u ret=%u card=%u card_max=%u cpu_sent=%u pae_drop=%u pauses=%u pause_fail=%u pause_max_us=%u unacc=%d unacc_min=%d unacc_max=%d end=%s\n",
		dc->mix, dc->pae_run_on, dc->mix_drain, dc->card_limit,
		s->pae_ann, s->pae_ret, dc->card, s->pae_card_max, s->mix_sent,
		s->tx_pae_drop, s->pae_pauses, s->pae_pause_fail,
		s->pae_pause_max_us, s->pae_unacc_last, s->pae_unacc_min,
		s->pae_unacc_max, dc->pae_run_end ?: "-");
	return n;
}

/* Why nothing can be armed now, or NULL. */
static const char *dc_arm_refusal(struct wav500_dc *dc)
{
	if (!dc->handed || !dc->running || dc->stopping)
		return "the radio is not running";
	if (dc->halted || !READ_ONCE(dc->priv->fw_ready))
		return "the firmware is not running";
	if (READ_ONCE(dc->tx_off))
		return "DC transmit is stopped";
	if (READ_ONCE(dc->pae))
		return "PAE mode was entered: nothing is armed any more in this boot";
	if (!dc->ready)
		return "the port is not set up";
	/*
	 * dc_auto enters with no station: nothing is announced before the
	 * first good entry all the same (dc_pae_announce).
	 */
	if (!READ_ONCE(dc->learned) && !dc->auto_entering)
		return "no completed dev2soc entry yet (have the station send something)";
	return NULL;
}

static int dc_ann_apply(struct wav500_dc *dc);

/*
 * The highest cap this load can take. Above 32 the CPU must see every return
 * (with direct returns the card writes the port's 32 registers by itself and
 * nobody checks a pointer) and the DRAM ring must hold them with room to spare.
 */
static u32 dc_cap_limit(const struct wav500_dc *dc)
{
	return dc->direct ? DC_PORT_DESCS :
	       clamp_t(u32, dc->ret_n / 2, DC_PORT_DESCS, DC_CAP_MAX);
}

/*
 * "<frames> [<unreturned at a time>]": the next <frames> eligible frames go
 * through the port; endpoint 8 is open until they are used up. 0 disarms.
 * Without the second number: DC_CAP_DEFAULT, or less if this load cannot.
 */
static ssize_t dc_port_arm_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc *dc = priv->dc;
	u32 n, cap = 0;
	unsigned long flags;
	const char *why;
	ssize_t ret;
	int fields;

	fields = sscanf(buf, "%u %u", &n, &cap);
	if (fields < 1 || (fields == 2 && (cap < 1 || cap > DC_CAP_MAX)))
		return -EINVAL;
	if (fields == 1)
		cap = min_t(u32, DC_CAP_DEFAULT, dc_cap_limit(dc));

	if (mutex_lock_interruptible(&dc->arm_lock))
		return -ERESTARTSYS;
	ret = count;
	if (!n) {
		spin_lock_irqsave(&priv->tx_lock, flags);
		WRITE_ONCE(dc->arm_left, 0);	/* the tick closes the endpoint */
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		dc_plog(dc, "disarmed");
		goto out;
	}
	why = dc_arm_refusal(dc);
	if (why) {
		dc_plog(dc, "not armed: %s", why);
		ret = -EPERM;
		goto out;
	}
	if (cap > dc_cap_limit(dc)) {
		dc_plog(dc, "not armed: cap %u, at most %u with %s",
			cap, dc_cap_limit(dc),
			dc->direct ? "dc_ret_direct (returns not checked)" :
				     "this dc_ret_entries");
		ret = -EINVAL;
		goto out;
	}
	if (dc->taken >= dc->budget) {
		dc_plog(dc, "not armed: all %u frames of dc_budget are used",
			dc->budget);
		ret = -ENOSPC;
		goto out;
	}
	ret = dc_ann_apply(dc);
	if (ret) {
		dc_plog(dc, "not armed: announce %s not taken over, error %zd",
			dc_ann_name[READ_ONCE(dc_tx_announce)], ret);
		goto out;
	}
	ret = count;
	if (!dc->ep_open)
		dc_step(dc, "write QIDT endpoint %u, 256 words = 0x%08x",
			dc->hw->ep, DC_QIDT_QUEUE(dc->hw->qid));

	spin_lock_irqsave(&priv->tx_lock, flags);
	why = dc_arm_refusal(dc);
	if (!why) {
		n = min(n, dc->budget - dc->taken);
		WRITE_ONCE(dc->cap, cap);
		dc->cap_hi = dc->out ? max(dc->cap_hi, cap) : cap;
		dc_ep_open(dc);
		WRITE_ONCE(dc->arm_left, n);
	}
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (why) {
		dc_plog(dc, "not armed: %s", why);
		ret = -EPERM;
		goto out;
	}
	dc_plog(dc, "armed: the next %u eligible frames, %u unreturned at a time",
		n, dc->cap);
out:
	mutex_unlock(&dc->arm_lock);
	return ret;
}
static DEVICE_ATTR_RW(dc_port_arm);

/* ---- 5-5: MSG1 by the UMT. Process context, arm_lock held ---- */

/* nothing armed, nothing in queue or port, the card has returned everything */
static bool dc_msg1_idle(struct wav500_dc *dc)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&dc->priv->tx_lock, flags);
	idle = !dc->arm_left && !dc->ep_open && !dc->out &&
	       dc->fifo_w == dc->fifo_r;
	spin_unlock_irqrestore(&dc->priv->tx_lock, flags);
	return idle;
}

static int dc_msg1_start(struct wav500_dc *dc, bool live)
{
	struct wav500_priv *priv = dc->priv;
	const char *why = dc_arm_refusal(dc);
	unsigned long flags;
	u32 dqpc;
	int err;

	if (!why && !dc->hw->umt)
		why = "the UMT serves slot 1 only";
	if (!why && dc->msg1 != DC_MSG1_OFF)
		why = "\"tx end\" first";
	if (!why && READ_ONCE(dc->st.tx_done) < DC_LOG_FRAMES)
		why = "send 16 frames through the port first (arm, ping)";
	if (!why && live && !dc->msg1_passed)
		why = "\"tx shadow\" has not passed in this boot";
	if (!why && !dc_msg1_idle(dc))
		why = "disarm (0 to dc_port_arm) and let every frame come back first";
	if (!why && wav500_r32(priv, DC_HIA_TXIN_CNT))
		why = "the card's TX in count is not 0";
	if (why)
		goto refuse;

	spin_lock_irqsave(&priv->tx_lock, flags);
	dc_relay(dc, false);
	dqpc = dc_r(dc, DQM_DQPC);
	if (dqpc != dc->dqpc_done || dc->tx_off) {
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		why = "the port counter is not where the announcements are";
		goto refuse;
	}
	dc->msg1_base = dqpc;
	dc->msg1_checked = 0;
	dc->msg1_snap = 0;
	dc->msg1_snap_at = jiffies;
	dc->msg1_done = 0;
	dc->msg1_dqpc = 0;
	dc->msg1_moved = jiffies;
	/* before the unit can write to the card: never both doorbells */
	dc->msg1 = live ? DC_MSG1_LIVE : DC_MSG1_SHADOW;
	spin_unlock_irqrestore(&priv->tx_lock, flags);

	err = wav500_dc_umt_msg1_start(live, dc->hw->ep);
	if (err) {
		spin_lock_irqsave(&priv->tx_lock, flags);
		dc->msg1 = DC_MSG1_OFF;
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		dc_plog(dc, "msg1 not started: error %d", err);
		/* -EIO: registers did not take; anything else wrote nothing */
		if (err == -EIO)
			dc_break(dc, "the MSG1 units would not start");
		return err;
	}
	dc_plog(dc, "msg1 %s from dqpc %u: now arm",
		dc_msg1_name[live ? DC_MSG1_LIVE : DC_MSG1_SHADOW], dqpc);
	return 0;
refuse:
	dc_plog(dc, "msg1 not started: %s", why);
	return -EPERM;
}

/*
 * The run so far, with nothing armed: every count exactly once? "tx end" also
 * turns the units off, puts CBM_CTRL back and returns to the CPU's doorbell.
 * A lost or an extra count stops transmit.
 */
static int dc_msg1_check(struct wav500_dc *dc, bool end)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_dc_stats *s = &dc->st;
	const char *fail = NULL, *weak = NULL;
	u8 mode = dc->msg1;
	bool live = mode == DC_MSG1_LIVE, drained, restored = true;
	struct wav500_msg1_counts c;
	u32 delta, txin, bad, u1, wit, out, card, i;
	unsigned long flags;

	if (mode == DC_MSG1_OFF) {
		dc_plog(dc, "msg1 is off: nothing to check");
		return -EINVAL;
	}
	if (READ_ONCE(dc->arm_left)) {
		dc_plog(dc, "msg1: disarm first (0 to dc_port_arm)");
		return -EBUSY;
	}
	for (i = 0; i < DC_DRAIN_POLLS && !dc_msg1_idle(dc) &&
		    !READ_ONCE(dc->tx_off); i++)
		msleep(20);
	drained = dc_msg1_idle(dc);
	msleep(300);	/* more than two periods of the units writing to DRAM */
	if (end)
		restored = wav500_dc_umt_msg1_stop("tx end", &c);
	else
		wav500_dc_umt_msg1_read(&c);

	spin_lock_irqsave(&priv->tx_lock, flags);
	delta = dc_r(dc, DQM_DQPC) - dc->msg1_base;
	out = dc->out;
	card = dc->card;
	bad = s->ret_unknown + s->ret_near + s->ret_dup + s->ret_early +
	      s->leaked + s->ret_stray + s->ret_extra;
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	txin = wav500_r32(priv, DC_HIA_TXIN_CNT);
	u1 = c.w[0][0].sum + c.w[0][1].sum;
	wit = c.w[1][0].sum + c.w[1][1].sum;

	if (READ_ONCE(dc->tx_off))
		fail = "transmit is stopped";
	else if (!restored)
		fail = "the units or CBM_CTRL did not go back";
	else if (c.guard_bad)
		fail = "written outside DEST";
	else if (!live && u1 != delta)
		fail = "unit 1 and the port differ (a lost or extra count)";
	else if (c.witness && wit != delta)
		fail = "the witness and the port differ (a lost or extra count)";
	else if (bad)
		fail = "bad or unreleased returns";
	else if (live && !drained)
		fail = "frames in the port never returned (a lost count)";
	else if (live && txin)
		fail = "card TX in not back to 0 (an extra count)";
	else if (!drained || txin)
		weak = "not all frames are back, repeat";
	else if (c.w[0][0].sum || c.w[1][0].sum)
		weak = "MSG1 arrives at DEST, not DEST+4: \"tx live\" is not possible";
	else if (live && delta == (end ? 0 : dc->msg1_checked))
		weak = "no new frame to judge";
	else if (!live && delta < 1000)
		weak = "not enough traffic (1000 frames at least)";

	dc_plog(dc, "msg1 %s %s: dqpc +%u (+%u since the last check), unit1 DEST %u DEST+4 %u, witness %s DEST %u DEST+4 %u, card TX_IN %u, out %u card %u, bad %u, ahead %u: %s%s%s",
		dc_msg1_name[mode], end ? "end" : "check", delta,
		delta - dc->msg1_checked, c.w[0][0].sum, c.w[0][1].sum,
		c.witness ? "on" : "OFF", c.w[1][0].sum, c.w[1][1].sum, txin,
		out, card, bad, s->ret_ahead,
		fail ? "FAIL: " : weak ? "NOT PASSED: " : "PASS",
		fail ? fail : "", !fail && weak ? weak : "");
	dc->msg1_checked = delta;

	if (fail) {
		dc_break(dc, "the MSG1 check failed");	/* units, CBM_CTRL */
		return 0;
	}
	if (end) {
		spin_lock_irqsave(&priv->tx_lock, flags);
		dc->msg1 = DC_MSG1_OFF;
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		if (!live && !weak)
			dc->msg1_passed = true;
		dc_plog(dc, "msg1 off, TX in is written by: %s",
			dc_ann_name[dc->ann]);
	}
	return 0;
}

/* ---- 6-1: who writes TX in. Process context, arm_lock held ---- */

static int dc_ann_now(struct wav500_dc *dc)
{
	return dc->msg1 == DC_MSG1_LIVE ? DC_ANN_HW : dc->ann;
}

/* The CPU side. Nothing is in flight. */
static void dc_ann_cpu(struct wav500_dc *dc, u8 ann)
{
	unsigned long flags;

	spin_lock_irqsave(&dc->priv->tx_lock, flags);
	dc->ann = ann;
	spin_unlock_irqrestore(&dc->priv->tx_lock, flags);
	if (ann == DC_ANN_TIMER)
		hrtimer_start(&dc->ann_timer, dc_ann_period(),
			      HRTIMER_MODE_REL_SOFT);
	else
		hrtimer_cancel(&dc->ann_timer);
}

static int dc_msg1_command(struct wav500_dc *dc, const char *cmd)
{
	bool live = dc->msg1 == DC_MSG1_LIVE;
	int err;

	if (sysfs_streq(cmd, "shadow"))
		return dc_msg1_start(dc, false);
	/* by hand or by dc_tx_announce, the parameter says what is wanted */
	if (sysfs_streq(cmd, "live")) {
		u8 was = dc->ann;

		/* no announce timer beside the unit */
		if (!dc_arm_refusal(dc))
			dc_ann_cpu(dc, DC_ANN_DOORBELL);
		err = dc_msg1_start(dc, true);
		if (!err)
			WRITE_ONCE(dc_tx_announce, DC_ANN_HW);
		else if (!dc_arm_refusal(dc))
			dc_ann_cpu(dc, was);
		return err;
	}
	if (sysfs_streq(cmd, "check"))
		return dc_msg1_check(dc, false);
	if (sysfs_streq(cmd, "end")) {
		err = dc_msg1_check(dc, true);
		if (!err && live)
			WRITE_ONCE(dc_tx_announce, dc->ann);
		return err;
	}
	return -EINVAL;
}

/*
 * Make dc_tx_announce the writer. A change needs an idle port, so that no
 * frame is announced twice or by nobody.
 */
static int dc_ann_apply(struct wav500_dc *dc)
{
	int want = READ_ONCE(dc_tx_announce), now = dc_ann_now(dc), err;

	if (want == now) {
		if (want == DC_ANN_TIMER && !hrtimer_active(&dc->ann_timer))
			dc_ann_cpu(dc, DC_ANN_TIMER);
		return 0;
	}
	if (want == DC_ANN_HW && !dc->hw->umt) {
		dc_plog(dc, "announce %s: the UMT serves slot 1 only",
			dc_ann_name[want]);
		return -EPERM;
	}
	if (!dc_msg1_idle(dc)) {
		dc_plog(dc, "announce %s -> %s: disarm and wait a second first",
			dc_ann_name[now], dc_ann_name[want]);
		return -EBUSY;
	}
	if (now == DC_ANN_HW) {
		err = dc_msg1_check(dc, true);	/* verdict, units off */
		if (err)
			return err;
		if (dc->msg1 != DC_MSG1_OFF || READ_ONCE(dc->tx_off))
			return -EIO;
	}
	if (want == DC_ANN_HW) {
		dc_ann_cpu(dc, DC_ANN_DOORBELL);	/* no timer beside it */
		err = dc_msg1_start(dc, true);
		if (err)
			return err;
	} else {
		dc_ann_cpu(dc, want);
	}
	dc_plog(dc, "announce %s -> %s", dc_ann_name[now], dc_ann_name[want]);
	return 0;
}

static int dc_pae_check(struct wav500_dc *dc, char *buf);

/*
 * One verdict on everything sent in this boot. Reading the file waits for the
 * port to drain (disarm first), then compares the port's two counters with the
 * frames enqueued and returned, and the pool's free count with its start.
 */
static ssize_t dc_check_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc *dc = priv->dc;
	struct wav500_dc_stats *s = &dc->st;
	u32 dqpc, ret, taken, done, out, card, txin, bad, i;
	const char *fail = NULL;
	unsigned long flags;
	int pool, now;
	ssize_t n;

	if (mutex_lock_interruptible(&dc->arm_lock))
		return -ERESTARTSYS;
	if (!dc->ready || !dc->running || dc->stopping) {
		n = sysfs_emit(buf, "NOT CHECKED: the port is not set up\n");
		goto out;
	}
	if (dc->pae) {
		n = dc_pae_check(dc, buf);
		dc_plog(dc, "%.*s", (int)n - 1, buf);
		goto out;
	}
	if (READ_ONCE(dc->arm_left)) {
		n = sysfs_emit(buf, "NOT CHECKED: disarm first (0 to dc_port_arm)\n");
		goto out;
	}
	for (i = 0; i < DC_DRAIN_POLLS && !dc_msg1_idle(dc) &&
		    !READ_ONCE(dc->tx_off); i++)
		msleep(20);
	msleep(100);	/* for a late write or a late count */

	spin_lock_irqsave(&priv->tx_lock, flags);
	dc_ret_stray(dc, true);
	dc_tail_poll(dc);
	dqpc = dc_r(dc, DQM_DQPC);
	ret = dc_r(dc, DQM_BPRC) - dc->bprc_base;
	taken = dc->taken;
	done = s->tx_done;
	out = dc->out;
	card = dc->card;
	bad = s->ret_unknown + s->ret_near + s->ret_dup + s->ret_early +
	      s->leaked + s->hole_perm + s->hole_jump + s->ret_late;
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	txin = wav500_r32(priv, DC_HIA_TXIN_CNT);
	now = xrx500_cbm_free_count();
	pool = dc->free_base - now - (int)out - dc_peer_held(dc, true);

	if (READ_ONCE(dc->tx_off))
		fail = "transmit is stopped";
	else if (s->guard_bad)
		fail = "a guard is corrupted";
	else if (s->ret_stray || s->ret_extra)
		fail = "the card wrote something that is no return";
	else if (dc->direct && s->tail_frames && !s->tail_seen)
		fail = "no returned buffer was seen at the free list tail";
	else if (bad)
		fail = "bad, skipped or unreleased returns";
	else if (out || card)
		fail = "frames not returned (lost)";
	else if (dqpc != taken)
		fail = "enqueued frames did not leave the queue (lost)";
	else if (s->tx_announced != dqpc)
		fail = "announced and dequeued differ";
	else if (done != taken || ret != taken)
		fail = "the port's return count is not the frame count";
	else if (txin)
		fail = "card TX in not back to 0 (announced too many)";
	else if (now < 0 || abs(pool) > DC_CHECK_SLACK)
		fail = "the pool's free count is off";

	n = sysfs_emit(buf,
		       "CHECK announce=%s ret_to=%s frames=%u(+%u) dqpc=%u announced=%u returned=%u port_returns=%u out=%u txin=%u zero=%u stray=%u extra=%u bad=%u pool=%d tail_seen=%u/%u(+%u/+%u) offset194=%u back_c0=%u back_c2=%u: %s%s\n",
		       dc_ann_name[dc_ann_now(dc)],
		       dc->direct ? "registers" : "dram", taken,
		       taken - dc->check_taken, dqpc, s->tx_announced, done,
		       ret, out, txin, s->ret_zero, s->ret_stray, s->ret_extra,
		       bad, pool, s->tail_seen, s->tail_frames,
		       s->tail_seen - dc->check_tail_seen,
		       s->tail_frames - dc->check_tail_frames,
		       s->off_sent, s->off_ret_desc, s->off_ret_data,
		       fail ? "FAIL: " : "PASS",
		       fail ? fail :
		       s->ret_zero ? ", but the card wrote 0: no dc_ret_direct" :
		       s->tail_frames && !s->tail_seen ?
		       ", but the free list tail never showed a return: no dc_ret_direct" :
		       "");
	dc->check_taken = taken;
	dc->check_tail_seen = s->tail_seen;
	dc->check_tail_frames = s->tail_frames;
	dc_plog(dc, "%.*s", (int)n - 1, buf);
out:
	mutex_unlock(&dc->arm_lock);
	return n;
}
static DEVICE_ATTR_RO(dc_check);

/* ---- traffic manager: the accesses of cbmprobe's path_add(), which is the
 * wiring that was seen to carry a frame from queue 32 to port 4. It makes the
 * writes of tmu_create_flat_egress_path(1, 4, 16, 32, 1), with bounded polls.
 */

struct dc_tmu_tbl {
	const char *name;
	u32 creg, done, rcmd, wcmd;
	u32 n;
	u32 data[5];
};

static const struct dc_tmu_tbl dc_t_qemt = {
	"QEMT", TMU_QMTC_OFFSET, TMU_QMTC_QEV, 0, TMU_QMTC_QEW,
	1, { TMU_QEMT_OFFSET } };
static const struct dc_tmu_tbl dc_t_qsmt = {
	"QSMT", TMU_QMTC_OFFSET, TMU_QMTC_QSV, 0, TMU_QMTC_QSW,
	1, { TMU_QSMT_OFFSET } };
static const struct dc_tmu_tbl dc_t_qtht = {
	"QTHT", TMU_QMTC_OFFSET, TMU_QMTC_QTV, DC_QMTC_QTR, TMU_QMTC_QTW,
	5, { TMU_QTHT0_OFFSET, TMU_QTHT1_OFFSET, TMU_QTHT2_OFFSET,
	     TMU_QTHT3_OFFSET, TMU_QTHT4_OFFSET } };
static const struct dc_tmu_tbl dc_t_epmt = {
	"EPMT", TMU_EPMTC_OFFSET, TMU_EPMTC_VAL, 0, TMU_EPMTC_EMW,
	1, { TMU_EPMT_OFFSET } };
static const struct dc_tmu_tbl dc_t_sbit = {
	"SBIT", TMU_SBITC_OFFSET, TMU_SBITC_VAL, 0,
	TMU_SBITC_RW_W | TMU_SBITC_SEL,
	4, { TMU_SBITR0_OFFSET, TMU_SBITR1_OFFSET, TMU_SBITR2_OFFSET,
	     TMU_SBITR3_OFFSET } };
static const struct dc_tmu_tbl dc_t_sbot = {	/* configuration fields only */
	"SBOT-cfg", TMU_SBOTC_OFFSET, TMU_SBOTC_VAL, 0, TMU_SBOTC_RW_W,
	1, { TMU_SBOTR0_OFFSET } };
static const struct dc_tmu_tbl dc_t_cfgcmd = {
	"CFGCMD", TMU_CFGCMD_OFFSET, TMU_CFGCMD_VAL, 0, 0, 0, { 0 } };

/* stage the payload, issue the command, poll (bounded), fetch the result */
static int dc_tmu_xfer(struct wav500_dc *dc, const struct dc_tmu_tbl *t,
		       u32 cmd, const u32 *wr, u32 *rd)
{
	unsigned long flags;
	bool done = false;
	u32 i, polls;

	xrx500_tmu_lock(&flags);
	if (wr)
		for (i = 0; i < t->n; i++)
			__raw_writel(wr[i], g_cbm_tmu_base + t->data[i]);
	__raw_writel(cmd, g_cbm_tmu_base + t->creg);
	for (polls = 0; polls < DC_TMU_POLLS; polls++) {
		if (__raw_readl(g_cbm_tmu_base + t->creg) & t->done) {
			done = true;
			break;
		}
		udelay(1);
	}
	if (done && rd)
		for (i = 0; i < t->n; i++)
			rd[i] = __raw_readl(g_cbm_tmu_base + t->data[i]);
	xrx500_tmu_unlock(flags);

	if (!done) {
		dc_plog(dc, "TIMEOUT: TMU %s command 0x%08x", t->name, cmd);
		return -ETIMEDOUT;
	}
	return 0;
}

static const struct dc_tmu_tbl dc_t_qoct = {
	"QOCT", TMU_QMTC_OFFSET, TMU_QMTC_QOV, DC_QMTC_QOR, 0,
	3, { TMU_QOCT0_OFFSET, TMU_QOCT1_OFFSET, TMU_QOCT2_OFFSET } };
static const struct dc_tmu_tbl dc_t_qdct = {
	"QDCT", TMU_QMTC_OFFSET, TMU_QMTC_QDV, DC_QMTC_QDR, 0,
	4, { TMU_QDCT0_OFFSET, TMU_QDCT1_OFFSET, TMU_QDCT2_OFFSET,
	     TMU_QDCT3_OFFSET } };
static const struct dc_tmu_tbl dc_t_eptt = {
	"EPTT", TMU_EPMTC_OFFSET, TMU_EPMTC_ETV, TMU_EPMTC_ETR, 0,
	2, { TMU_EPTT0_OFFSET, TMU_EPTT1_OFFSET } };
static const struct dc_tmu_tbl dc_t_epdt = {
	"EPDT", TMU_EPMTC_OFFSET, TMU_EPMTC_EDV, TMU_EPMTC_EDR, 0,
	4, { TMU_EPDT0_OFFSET, TMU_EPDT1_OFFSET, TMU_EPDT2_OFFSET,
	     TMU_EPDT3_OFFSET } };

/*
 * For dc_stats, read only; slot 2 keeps the names of slot 1 in the line (q32 is
 * its queue 38, port4 its port 24). Queue 32 and port 4 (occupancy, thresholds, frames
 * discarded per colour 0..3, ours are colour 1) and the discards at the global
 * threshold, which the wired queues share. Process context.
 */
static int dc_format_tmu(struct wav500_dc *dc, char *buf, size_t size)
{
	u32 oct[3], qdc[4], ept[2], epd[4], qtht[5];

	if (!READ_ONCE(dc->ready) || dc->halted)
		return 0;
	if (dc_tmu_xfer(dc, &dc_t_qoct, dc_t_qoct.rcmd | dc->hw->qid, NULL, oct) ||
	    dc_tmu_xfer(dc, &dc_t_qdct, dc_t_qdct.rcmd | dc->hw->qid, NULL, qdc) ||
	    dc_tmu_xfer(dc, &dc_t_eptt, dc_t_eptt.rcmd | dc->hw->port, NULL, ept) ||
	    dc_tmu_xfer(dc, &dc_t_epdt, dc_t_epdt.rcmd | dc->hw->port, NULL, epd) ||
	    dc_tmu_xfer(dc, &dc_t_qtht, dc_t_qtht.rcmd | dc->hw->qid, NULL, qtht))
		return 0;
	return scnprintf(buf, size,
		"tmu q32_occ=%u q32_drop=%u/%u/%u/%u port4_drop=%u/%u/%u/%u global_drop=%u/%u/%u/%u global_occ=%u port4_thr=%08x q32_avg=%u q32_qtht0=%08x\n",
		oct[1] & TMU_QOCT1_QOCC_MASK, qdc[0], qdc[1], qdc[2], qdc[3],
		epd[0], epd[1], epd[2], epd[3],
		__raw_readl(g_cbm_tmu_base + TMU_GPDCR0_OFFSET),
		__raw_readl(g_cbm_tmu_base + TMU_GPDCR1_OFFSET),
		__raw_readl(g_cbm_tmu_base + TMU_GPDCR2_OFFSET),
		__raw_readl(g_cbm_tmu_base + TMU_GPDCR3_OFFSET),
		__raw_readl(g_cbm_tmu_base + TMU_GOCCR_OFFSET), ept[0],
		(oct[2] & TMU_QOCT2_QAVG_MASK) >> 8, qtht[0]);
}

static int dc_tmu_queue_read(struct wav500_dc *dc, u32 qtht[5])
{
	int ret;

	dc_step(dc, "TMU read QTHT[%u]", dc->hw->qid);
	ret = dc_tmu_xfer(dc, &dc_t_qtht, dc_t_qtht.rcmd | dc->hw->qid, NULL, qtht);
	if (!ret)
		dc_plog(dc, "   = %08x %08x %08x %08x %08x", qtht[0], qtht[1],
			qtht[2], qtht[3], qtht[4]);
	return ret;
}

static int dc_tmu_write(struct wav500_dc *dc, const struct dc_tmu_tbl *t,
			u32 idx, const u32 *val)
{
	dc_step(dc, "TMU write %s[%u], first word 0x%08x", t->name, idx, val[0]);
	return dc_tmu_xfer(dc, t, t->wcmd | idx, val, NULL);
}

static int dc_tmu_cmd(struct wav500_dc *dc, u32 cmd)
{
	dc_step(dc, "TMU command 0x%08x", cmd);
	return dc_tmu_xfer(dc, &dc_t_cfgcmd, cmd, NULL, NULL);
}

/* slot 1: queue 32 -> scheduler block 16 -> egress port 4; slot 2: 38 -> 22 -> 24 */
static int dc_path_add(struct wav500_dc *dc)
{
	static const u32 qtht[5] = {
		0x00011320 | TMU_QTHT0_QE_EN,
		DC_QUEUE_UNITS << 16 | DC_QUEUE_UNITS,
		DC_QUEUE_UNITS << 16 | DC_QUEUE_UNITS,
		TMU_QTHT3_WRED_DEFAULT << 16 | TMU_QTHT3_WRED_DEFAULT,
		TMU_QTHT4_1_DEFAULT << 16 | TMU_QTHT4_0_DEFAULT,
	};
	const u32 sbot0 = TMU_SBOTR0_SOE_EN | dc->hw->port;
	const u32 epmt_link = DC_SBID(dc->hw);
	const u32 epmt_on = TMU_EPMT_EPE | DC_SBID(dc->hw);
	const u32 qemt = dc->hw->port;
	const u32 qsmt = DC_SBIN(dc->hw);
	const u32 sbit[4] = { TMU_SBITR0_SIE_EN | dc->hw->qid, 255, 0, 0 };
	u32 rd[5];

	if (dc_tmu_write(dc, &dc_t_sbot, DC_SBID(dc->hw), &sbot0) ||
	    dc_tmu_write(dc, &dc_t_epmt, dc->hw->port, &epmt_link) ||
	    dc_tmu_write(dc, &dc_t_epmt, dc->hw->port, &epmt_on) ||
	    dc_tmu_cmd(dc, TMU_CFGCMD_CMD_EP_ON | dc->hw->port) ||
	    dc_tmu_write(dc, &dc_t_qemt, dc->hw->qid, &qemt) ||
	    dc_tmu_write(dc, &dc_t_qsmt, dc->hw->qid, &qsmt) ||
	    dc_tmu_write(dc, &dc_t_qtht, dc->hw->qid, qtht) ||
	    dc_tmu_cmd(dc, TMU_CFGCMD_CMD_SB_INPUT_ON | DC_SBIN(dc->hw)) ||
	    dc_tmu_write(dc, &dc_t_sbit, DC_SBIN(dc->hw), sbit) ||
	    dc_tmu_queue_read(dc, rd))
		return -EIO;
	return rd[0] & TMU_QTHT0_QE_EN ? 0 : -EIO;
}

/* ---- 6-3b: PAE mode. Process context, arm_lock held ---- */

/* Is the CPU's side of transmit at rest, nothing left to announce? tx_lock. */
static const char *dc_pae_ledger(struct wav500_dc *dc)
{
	struct wav500_dc_stats *s = &dc->st;

	if (dc->arm_left || dc->ep_open || dc->out || dc->card ||
	    dc->fifo_w != dc->fifo_r)
		return "disarm and wait until every frame has come back";
	if (dc_r(dc, DQM_DQPC) != dc->dqpc_done || dc->dqpc_done != dc->taken ||
	    s->tx_announced != dc->taken || s->tx_done != dc->taken)
		return "enqueued, announced and returned frames differ";
	if (dc->rtn_off || s->leaked || s->ret_stray || s->ret_extra ||
	    dc_r(dc, DQM_BPRC) - dc->bprc_base != dc->taken)
		return "the buffer returns do not add up";
	if (wav500_r32(dc->priv, DC_HIA_TXIN_CNT))
		return "the card's TX in count is not 0";
	return NULL;
}

/*
 * From here on: queue 32 takes what the packet engine sends to switch port 8,
 * and nobody tells the card. The port window fills with up to 32 of those
 * frames, the queue with up to its threshold, the rest is discarded. All of
 * them stay until reboot. One way for this boot.
 */
static int dc_pae_on(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_pae_eqm q;
	struct dc_pae_mark *m = &dc->pae_mark;
	unsigned long flags;
	const char *why;
	u32 oct[3], hwm, nbufs;
	unsigned int i;
	int err, wan;

	why = dc_arm_refusal(dc);
	if (!why && (dc->msg1 != DC_MSG1_OFF || dc_ann_now(dc) == DC_ANN_HW ||
		     READ_ONCE(dc_tx_announce) == DC_ANN_HW))
		why = "MSG1 (announce by hardware) is on or wanted";
	if (!why && !dc_msg1_idle(dc))
		why = "disarm and wait until every frame has come back";
	if (why)
		goto refuse;

	/* reads only, so a failed check costs nothing */
	err = wav500_pae_hw_map(&dc->paehw);
	if (err)
		return err;
	wav500_pae_eqm_read(&dc->paehw, &q);
	hwm = DC_PAE_WM_HWM(q.wm);
	nbufs = dc->pool_size / DC_SEG_BYTES;
	/* enqueue port 8 is the packet engine's DMA1RX channel: one for both slots */
	dc_plog(dc, "PAE: enqueue port 8 cfg %08x wm %08x (high %u, pool %u buffers) pocc %u eqpc %u dicc %u",
		q.cfg, q.wm, hwm, nbufs, q.pocc, q.eqpc, q.dicc);
	/* enqueue on; "discard halt" (bit 3) would stop the wired download too */
	if (!(q.cfg & BIT(0)) || (q.cfg & BIT(3))) {
		why = "enqueue port 8 is not set up as expected";
		goto refuse;
	}
	/*
	 * Back pressure of this port is on (cfg bit 10), and the wired download
	 * uses its channel too. With the high watermark at least the pool size,
	 * the number of buffers kept cannot alone set it off.
	 */
	if (hwm < nbufs) {
		why = "the high watermark of enqueue port 8 is below the pool size";
		goto refuse;
	}
	err = wav500_pae_eg_check(&dc->paehw);
	if (err) {
		why = "the egress table is not as the switch driver left it";
		goto refuse;
	}
	err = dc_tmu_xfer(dc, &dc_t_qoct, dc_t_qoct.rcmd | dc->hw->qid, NULL, oct);
	if (err)
		return err;
	if (oct[1] & TMU_QOCT1_QOCC_MASK) {
		why = "its queue is not empty";
		goto refuse;
	}

	if (nbufs > DC_PAE_SEEN_BITS) {
		why = "the pool has more segments than the return bitmap";
		goto refuse;
	}

	spin_lock_irqsave(&priv->tx_lock, flags);
	why = dc_pae_ledger(dc);
	if (!why) {
		WRITE_ONCE(dc->pae, DC_PAE_ENTERING);
		dc->pae_sta_left = wav500_dc_flow_sta_left(priv);
	}
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (why)
		goto refuse;
	/* dc_relay() does nothing from here on; the timer goes too */
	hrtimer_cancel(&dc->ann_timer);

	m->dqpc = dc_r(dc, DQM_DQPC);
	m->bprc = dc_r(dc, DQM_BPRC) - dc->bprc_base;
	m->announced = dc->st.tx_announced;
	m->done = dc->st.tx_done;
	m->taken = dc->taken;
	wav500_pae_eqm_read(&dc->paehw, &q);
	m->eqpc = q.eqpc;
	m->dicc = q.dicc;
	m->pocc = q.pocc & 0x3fff;
	/*
	 * Uploads that wait for the WAN port come back, too. Read first: a mark
	 * that is a little high does no harm, a low one looks like buffers freed
	 * twice.
	 */
	wan = max(gswip_xrx500_cbm_wan_waiting(), 0);
	m->free = wan + xrx500_cbm_free_count() + dc_peer_held(dc, true);

	dc_step(dc, "PAE: write QIDT endpoint %u, 256 words = 0x%08x",
		dc->hw->ep, DC_QIDT_QUEUE(dc->hw->qid));
	dc_ep_open(dc);
	dc_step(dc, "PAE: egress port %u, 64 entries to DMA1RX channel 5",
		dc->hw->ep);
	/*
	 * One entry at a time under ep_lock: a stop that closed the endpoint in
	 * between has put the table back, and nothing more may be written.
	 */
	err = 0;
	for (i = 0; !err && i < DC_PAE_EG_ENTRIES; i++) {
		spin_lock_irqsave(&dc->ep_lock, flags);
		if (dc->pae != DC_PAE_ENTERING || !dc->ep_open) {
			err = -ECANCELED;
		} else {
			dc->pae_redir = true;
			err = wav500_pae_eg_write(&dc->paehw, i, true);
		}
		spin_unlock_irqrestore(&dc->ep_lock, flags);
	}
	spin_lock_irqsave(&dc->ep_lock, flags);
	if (!err && dc->pae == DC_PAE_ENTERING && dc->ep_open)
		WRITE_ONCE(dc->pae, DC_PAE_ON);
	else if (!err)
		err = -ECANCELED;
	spin_unlock_irqrestore(&dc->ep_lock, flags);
	if (err) {
		dc_pae_off(dc, "the egress table was not redirected");
		/* once more, if the table did not read back */
		dc_ep_close(dc);
		return err;
	}
	dc_plog(dc, "PAE: on: port %u to DMA1RX channel 5, endpoint %u to queue %u, nothing is announced; dqpc %u, free %d",
		dc->hw->ep, dc->hw->ep, dc->hw->qid, m->dqpc, m->free);
	return 0;
refuse:
	dc_plog(dc, "PAE: not entered: %s", why);
	return -EPERM;
}

static void dc_pae_run_stop(struct wav500_dc *dc, const char *why);

/* by hand: the table first, a moment for what is on the way, then the queue */
static void dc_pae_stop(struct wav500_dc *dc)
{
	unsigned long flags;
	int restored;

	wav500_dc_l2_off(dc->priv, "pae off");
	dc_pae_run_stop(dc, "pae off");
	spin_lock_irqsave(&dc->ep_lock, flags);
	restored = dc_pae_unredirect(dc);
	spin_unlock_irqrestore(&dc->ep_lock, flags);
	dc_plog(dc, "PAE: egress port %u %s", dc->hw->ep, restored > 0 ?
		"back to the CPU's ring (64 entries read back)" :
		restored ? "NOT RESTORED, reboot" : "was not redirected");
	msleep(20);
	dc_pae_off(dc, "asked");
}

/* mixed mode with dc_leave: what would end the run is dealt with */
static bool dc_keep_mix(const struct wav500_dc *dc)
{
	return dc->mix && READ_ONCE(dc_leave);
}

/*
 * 6-4: may the card be told of more of the packet engine's frames? The reason
 * why not, or NULL. Under tx_lock: a station that leaves is counted under it.
 */
static const char *dc_pae_refusal(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_dc_stats *s = &dc->st;

	if (dc->pae != DC_PAE_ON)
		return "PAE mode is not on";
	if (READ_ONCE(dc->tx_off) || dc->rtn_off)
		return "DC transmit is stopped";
	if (dc->halted || !dc->running || dc->stopping || !dc->ready ||
	    !READ_ONCE(priv->fw_ready) || !priv->tx_ring.doorbell_off)
		return "the radio or its firmware is not running";
	if (dc->msg1 != DC_MSG1_OFF)
		return "MSG1 is on";
	if (wav500_dc_flow_sta_left(priv) != dc->pae_sta_left &&
	    !dc_keep_mix(dc))
		return "a station has left since PAE entry: queued frames may carry its sid";
	if (wav500_dc_flow_test_subif(priv))
		return "a session got a test subif in this boot";
	/*
	 * Step 0.5; that the frames arrived is for the procedure to see. With
	 * direct returns the CPU sees no pointer: PAE entry has required that
	 * the port counted every frame back.
	 */
	/* dc_auto: a trial step's proof, made on this hardware before */
	if (!dc->by_auto &&
	    (!s->off_sent ||
	     (!dc->direct && s->off_ret_desc + s->off_ret_data != s->off_sent)))
		return "no CPU frames at offset 194 sent and all returned in this boot";
	/* a later run would hide what the failed pause saw */
	if (s->pae_pause_fail && dc->card)
		return "frames that a pause waited for in vain are still out";
	return NULL;
}

static u32 dc_pae_budget(const struct wav500_dc *dc)
{
	if (dc->mix)		/* the dead-man ends the boot */
		return U32_MAX;
	return dc->direct ? DC_PAE_BUDGET_DIRECT : DC_PAE_BUDGET;
}

/* most frames at the card: the ring's size, or what "card" raised it to */
static u32 dc_card_limit(const struct wav500_dc *dc)
{
	return dc->direct ? dc->card_limit : dc->ret_n;
}

/*
 * The one place that tells the card of the packet engine's frames: of those
 * waiting in the port window @want, or with @upto as many as there are, at most
 * @want. The card reads the window in order and only as many as told. *@done:
 * how many were written to TX in. NULL, or why nothing can be. Under tx_lock.
 */
static const char *dc_pae_announce(struct wav500_dc *dc, u32 want, bool upto,
				   u32 *done)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_dc_stats *s = &dc->st;
	const char *why = dc_pae_refusal(dc);
	u32 dqpc, waiting, left, room, txin;

	*done = 0;
	if (why)
		return why;
	/* a good dev2soc entry: the firmware runs in DC mode, big endian */
	if (!READ_ONCE(dc->learned))
		return NULL;
	dqpc = dc_r(dc, DQM_DQPC);
	waiting = dqpc - dc->dqpc_done;
	if (waiting > DC_PORT_DESCS) {
		dc_break(dc, "the port dequeue counter jumped");
		return "more in the window than it has slots";
	}
	left = dc_keep_mix(dc) ? U32_MAX : dc_pae_budget(dc) - s->pae_ann;
	if (!left)
		return "this boot's budget of frames is used up";
	/*
	 * Never more at the card than the return ring holds. With direct returns
	 * that is the port's 32 registers, the card then cannot come round to a
	 * register the port has not counted, unless "card" raised the limit.
	 */
	room = dc_card_limit(dc) > dc->card ? dc_card_limit(dc) - dc->card : 0;
	dc->card_short = waiting > room;
	if (upto)
		want = min(min3(want, waiting, left), room);
	else if (want > left)
		return "that would pass this boot's budget";
	else if (want > waiting)
		return "fewer frames wait in the port window";
	else if (want > room)
		return "more would be out than the return ring holds";
	if (!want)
		return NULL;

	/* for the record; a read over PCIe: not on the path being measured */
	if (!dc->mix) {
		txin = wav500_r32(priv, DC_HIA_TXIN_CNT);
		if (txin > s->pae_txin_max)
			s->pae_txin_max = txin;
	}
	dc->dqpc_done += want;
	dc->card += want;
	if (dc->card > s->card_max)
		s->card_max = dc->card;
	if (dc->card > s->pae_card_max)
		s->pae_card_max = dc->card;
	s->pae_ann += want;
	s->pae_writes++;
	if (want > s->pae_wmax)
		s->pae_wmax = want;
	dc->pae_ann_at = ktime_get();
	/*
	 * The driver's power saving drops antennas below a packet rate, and the
	 * packet engine's frames are seen nowhere else.
	 */
	if (dc->mix)
		priv->tx_data_count += want;
	wmb();
	wav500_w32(priv, priv->tx_ring.doorbell_off, want);
	*done = want;
	return NULL;
}

/* "ann <n>": by hand, exactly @n. Process context, arm_lock held. */
static int dc_pae_ann(struct wav500_dc *dc, u32 n)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_dc_stats *s = &dc->st;
	const char *why;
	unsigned long flags;
	u32 done = 0;

	if (!n || n > DC_PAE_ANN_MAX) {
		dc_plog(dc, "PAE: ann %u refused: not 1..%u", n, DC_PAE_ANN_MAX);
		return -EINVAL;
	}
	dc_step(dc, "PAE: TX doorbell %u: the card will read the port %u window",
		n, dc->hw->port);

	if (dc->hw->slot != 1 || dc_peer_in_pae(dc)) {
		dc_plog(dc, "PAE: ann refused: a test for slot 1 alone");
		return -EPERM;
	}
	spin_lock_irqsave(&priv->tx_lock, flags);
	if (dc->pae_run_on || dc->mix) {
		why = "a run is going on, or mixed mode was given";
	} else {
		if (dc->direct)
			dc_tx_direct(dc);	/* what has come back by now */
		why = dc_pae_announce(dc, n, false, &done);
	}
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (why) {
		dc_plog(dc, "PAE: ann %u refused: %s (%u of %u announced)",
			n, why, s->pae_ann, dc_pae_budget(dc));
		return -EPERM;
	}
	dc_plog(dc, "PAE: announced %u, %u of %u in this boot",
		done, s->pae_ann, dc_pae_budget(dc));
	return 0;
}

/*
 * Buffers gone since entry that neither queue 32 nor the port window nor the
 * card explains. With direct returns: 0, but for what other traffic holds.
 * Above 0: not freed; below: freed more than once. (DRAM ring: nothing is freed,
 * so it is the number announced.)
 */
static int dc_pae_unaccounted(struct wav500_dc *dc, int now)
{
	struct dc_pae_mark *m = &dc->pae_mark;
	struct wav500_pae_eqm q;

	wav500_pae_eqm_read(&dc->paehw, &q);
	return m->free - now - (int)((q.pocc & 0x3fff) - m->pocc) -
	       (int)(dc_r(dc, DQM_DQPC) - dc->dqpc_done) - (int)dc->card;
}

/*
 * Frames in queue 32, of both kinds (the enqueue port's counter sees only the
 * packet engine's). Under the kernel's traffic manager lock. Negative: the
 * table did not answer.
 */
static int dc_q32_occ(struct wav500_dc *dc)
{
	u32 oct[3];

	if (dc_tmu_xfer(dc, &dc_t_qoct, dc_t_qoct.rcmd | dc->hw->qid, NULL, oct))
		return -EIO;
	return oct[1] & TMU_QOCT1_QOCC_MASK;
}


/* frames that only wait: queue 32, the port window, the card */
static int dc_queued_frames(struct wav500_dc *dc)
{
	int q = dc_q32_occ(dc);

	return max(q, 0) + (int)(dc_r(dc, DQM_DQPC) - dc->dqpc_done) +
	       (int)dc->card;
}

/*
 * ---- probe78, two slots ----
 * Both use the buffer pool, the packet MAC tables and the counter RAM. The
 * ledger of the pool counts what both hold, and a pause that compares it with
 * the pool has both stop announcing: a return the card has made and the other
 * radio's CPU has not counted yet would otherwise read as a buffer freed twice.
 * Of the other slot only counters are read and the words hold_req and peer_ask
 * written, under dc_peer_lock; its tx_lock is never taken. Order: own tx_lock,
 * then dc_peer_lock, then the traffic manager's lock. With one slot
 * dc_slot_dev[1] stays NULL and nothing here does anything.
 */
static struct wav500_dc *dc_slot_dev[DC_SLOTS];
static DEFINE_SPINLOCK(dc_peer_lock);

/* from "port ready" to the radio stop */
static void dc_peer_register(struct wav500_dc *dc, bool on)
{
	unsigned long flags;

	spin_lock_irqsave(&dc_peer_lock, flags);
	if (on)
		dc_slot_dev[dc->hw->slot - 1] = dc;
	else if (dc_slot_dev[dc->hw->slot - 1] == dc)
		dc_slot_dev[dc->hw->slot - 1] = NULL;
	spin_unlock_irqrestore(&dc_peer_lock, flags);
}

static bool dc_has_peer(const struct wav500_dc *dc)
{
	return READ_ONCE(dc_slot_dev[DC_SLOTS - dc->hw->slot]) != NULL;
}

/* dc_peer_lock held; NULL with one slot */
static struct wav500_dc *dc_peer(const struct wav500_dc *dc)
{
	return dc_slot_dev[DC_SLOTS - dc->hw->slot];
}

/*
 * Pool buffers a slot holds: what waits in its queue and window and, with
 * @with_card, what the card was told of and has not given back. None of its
 * locks is taken: the counts may be a few frames off each other.
 */
static int dc_held(struct wav500_dc *dc, bool with_card)
{
	u32 done;
	int q, win;

	if (!READ_ONCE(dc->ready))
		return 0;
	/* CPU transmit only: its entries say it all */
	if (READ_ONCE(dc->pae) == DC_PAE_NEVER) {
		u32 seen;
		int late = 0;

		if (!with_card)
			return max((int)READ_ONCE(dc->out) -
				   (int)READ_ONCE(dc->card), 0);
		/*
		 * A direct return is in the pool at once but leaves "out" only
		 * when the CPU next counts it, up to 1 ms later: take those off
		 * by the port's count. The CPU's mark is read first and "out"
		 * last, so that a race reads as fewer held, not more.
		 */
		if (dc->direct) {
			seen = READ_ONCE(dc->ret_seen);
			late = (int)(dc_r(dc, DQM_BPRC) - dc->bprc_base - seen);
		}
		return max((int)READ_ONCE(dc->out) - max(late, 0), 0);
	}
	q = dc_q32_occ(dc);
	done = READ_ONCE(dc->dqpc_done);	/* first: never ahead of dqpc */
	win = (int)(dc_r(dc, DQM_DQPC) - done);
	return max(q, 0) + max(win, 0) +
	       (with_card ? (int)READ_ONCE(dc->card) : 0);
}

/* the same of the other slot, 0 with one */
static int dc_peer_held(struct wav500_dc *dc, bool with_card)
{
	struct wav500_dc *p;
	unsigned long flags;
	int held = 0;

	if (!dc_has_peer(dc))
		return 0;
	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	if (p)
		held = dc_held(p, with_card);
	spin_unlock_irqrestore(&dc_peer_lock, flags);
	return held;
}

/*
 * Mixed mode, a buffer freed twice: how many more are free than the pool had at
 * entry. What the other slot queues held buffers then or holds some now; read
 * on both sides of the free count, so that a burst between two reads cannot
 * look like it.
 */
static int dc_extra_free(struct wav500_dc *dc)
{
	int h1, h2, now;

	if (!dc_has_peer(dc))
		return dc->free_now - dc->pae_mark.free;
	h1 = dc_peer_held(dc, false);
	now = xrx500_cbm_free_count();
	h2 = dc_peer_held(dc, false);
	return now - dc->pae_mark.free + min(h1, h2);
}

/* the other slot's returns are as suspect as this one's: stop it too */
static void dc_peer_break(struct wav500_dc *dc, const char *why)
{
	struct wav500_dc *p;
	unsigned long flags;

	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	if (p) {
		WRITE_ONCE(p->hold_req, 0);
		dc_rtn_break(p, why);
		wav500_dc_quiesce(p->priv);
	}
	spin_unlock_irqrestore(&dc_peer_lock, flags);
}

/* ---- the joint pause ---- */

#define DC_PEER_HOLD_MS	4000	/* longer than any pause: the leader is gone */

/* the run timer of mixed mode announces for this slot */
static bool dc_announcing(const struct wav500_dc *dc)
{
	return READ_ONCE(dc->mix) && READ_ONCE(dc->pae_run_on) &&
	       READ_ONCE(dc->pae) == DC_PAE_ON;
}

/* ... and it is not on its way out: it may time the pauses */
static bool dc_can_lead(const struct wav500_dc *dc)
{
	return dc_announcing(dc) && !READ_ONCE(dc->mix_drain);
}

/*
 * Who times the pauses: slot 1 whenever it can, slot 2 only when slot 1 cannot.
 * The other one announces what it has until it is held back.
 */
static bool dc_leads(const struct wav500_dc *dc)
{
	struct wav500_dc *p;
	unsigned long flags;
	bool lead;

	if (!dc_can_lead(dc))
		return false;
	if (dc->hw->slot == 1 || !dc_has_peer(dc))
		return true;
	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	lead = !p || !dc_can_lead(p);
	spin_unlock_irqrestore(&dc_peer_lock, flags);
	return lead;
}

/* leader: the other one announces nothing until this is called with 0 */
static void dc_peer_hold(struct wav500_dc *dc, u32 gen)
{
	struct wav500_dc *p;
	unsigned long flags;

	if (!dc_has_peer(dc))
		return;
	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	if (p)
		WRITE_ONCE(p->hold_req, gen);
	spin_unlock_irqrestore(&dc_peer_lock, flags);
}

/* leader: has the other one stopped, with nothing left at its card? */
static bool dc_peer_busy(struct wav500_dc *dc)
{
	struct wav500_dc *p;
	unsigned long flags;
	bool busy = false;

	if (!dc_has_peer(dc))
		return false;
	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	if (p && dc_announcing(p))
		busy = READ_ONCE(p->hold_ack) != dc->pause_gen ||
		       READ_ONCE(p->card) ||
		       (READ_ONCE(p->priv->fw_ready) &&
			wav500_r32(p->priv, DC_HIA_TXIN_CNT));
	spin_unlock_irqrestore(&dc_peer_lock, flags);
	return busy;
}

/*
 * How long until the next pause. Each one holds back every station for 20 ms and
 * more, so they get rare once enough of them have passed, and rarer while a
 * station that sleeps or has left keeps frames at the card: that can last for
 * minutes and says nothing about the ledger. What must not wait is looked at
 * every tick, dc_pae_watch().
 */
static u32 dc_pause_every(const struct wav500_dc *dc)
{
	u32 ms = dc->st.pae_pauses < DC_MIX_PAUSES_OFTEN ?
		 DC_MIX_PAUSE_EVERY_MS : DC_MIX_PAUSE_RARE_MS;

	return min_t(u32, ms << min_t(u32, dc->skip_run, 5),
		     DC_MIX_PAUSE_MAX_MS);
}

/* A pause ran out and this card still held frames. Any lock: words, no more. */
static void dc_card_kept(struct wav500_dc *dc)
{
	if (!READ_ONCE(dc->card) && !READ_ONCE(dc_test_busy))
		return;
	WRITE_ONCE(dc->card_kept_at, jiffies);
	WRITE_ONCE(dc->card_kept, true);
}

/*
 * Leader: the other one did not stop, or its card did not give everything back
 * in time. Without dc_leave that is a verdict about that one; else that one
 * counts the skipped pause and this one tries again later. Under own tx_lock.
 */
static void dc_peer_stuck(struct wav500_dc *dc, ktime_t now, bool keep)
{
	struct wav500_dc *p;
	unsigned long flags;

	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	if (p) {
		if (READ_ONCE(p->hold_ack) == dc->pause_gen)
			dc_card_kept(p);
		WRITE_ONCE(p->hold_req, 0);
		if (!keep) {
			p->st.pae_pause_fail++;
			WRITE_ONCE(p->peer_ask, "a joint pause: its card did not give everything back in time");
		} else {
			p->st.pause_skip++;
		}
	}
	spin_unlock_irqrestore(&dc_peer_lock, flags);
	dc->pae_pausing = false;
	dc->skip_run++;
	dc->pae_pause_due = ktime_add_ms(now, dc_pause_every(dc));
}

/* leader: the joint ledger was taken. It counts for the other one too */
static void dc_peer_passed(struct wav500_dc *dc, int unacc)
{
	struct wav500_dc *p;
	unsigned long flags;

	if (!dc_has_peer(dc))
		return;
	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	if (p) {
		if (dc_announcing(p)) {
			struct wav500_dc_stats *s = &p->st;

			s->pae_unacc_last = unacc;
			if (!s->pae_pauses || unacc < s->pae_unacc_min)
				s->pae_unacc_min = unacc;
			if (!s->pae_pauses || unacc > s->pae_unacc_max)
				s->pae_unacc_max = unacc;
			s->pae_pauses++;
		}
		WRITE_ONCE(p->hold_req, 0);
	}
	spin_unlock_irqrestore(&dc_peer_lock, flags);
}

/*
 * The other one, under its own tx_lock: true while it is held back. It lets go
 * by itself if the leader does not come back for it.
 */
static bool dc_held_back(struct wav500_dc *dc, ktime_t now)
{
	u32 req = READ_ONCE(dc->hold_req);

	if (!req)
		return false;
	if (req != dc->hold_ack) {
		dc->hold_since = now;
		WRITE_ONCE(dc->hold_ack, req);
	} else if (ktime_ms_delta(now, dc->hold_since) > DC_PEER_HOLD_MS) {
		WRITE_ONCE(dc->hold_req, 0);
		return false;
	}
	return true;
}

/* "ann" and "run", stage 2 and 3, have no part in the joint ledger */
static bool dc_peer_in_pae(struct wav500_dc *dc)
{
	struct wav500_dc *p;
	unsigned long flags;
	bool in;

	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	in = p && READ_ONCE(p->pae) != DC_PAE_NEVER;
	spin_unlock_irqrestore(&dc_peer_lock, flags);
	return in;
}

/* queue 32's discards, all colours, both kinds of frames */
static u32 dc_q32_drops(struct wav500_dc *dc)
{
	u32 qdc[4];

	if (dc_tmu_xfer(dc, &dc_t_qdct, dc_t_qdct.rcmd | dc->hw->qid, NULL, qdc))
		return 0;
	return qdc[0] + qdc[1] + qdc[2] + qdc[3];
}

/*
 * Mixed mode's "unaccounted": buffers gone since entry that neither queue 32
 * (@q frames) nor the port window nor the card explains. @now: the pool's free
 * count, read before @q.
 */
static int dc_mix_unaccounted(struct wav500_dc *dc, int now, int q)
{
	return dc->pae_mark.free - now - q -
	       (int)(dc_r(dc, DQM_DQPC) - dc->dqpc_done) - (int)dc->card -
	       dc_peer_held(dc, true);
}

/* under tx_lock */
static void dc_pae_run_over(struct wav500_dc *dc, const char *why)
{
	dc->pae_run_on = false;
	dc->pae_pausing = false;
	dc->pae_run_left = 0;
	dc->pae_run_end = why;
	dc->hold_req = 0;
	dc_peer_hold(dc, 0);
	wav500_dc_l2_kick(dc->priv);
}

/* after that, without the lock: the console is slow */
static void dc_pae_run_log(struct wav500_dc *dc)
{
	dc_plog(dc, "PAE: run over: %s; %u of %u announced in this boot, %u at the card, %u pauses passed",
		dc->pae_run_end, dc->st.pae_ann, dc_pae_budget(dc), dc->card,
		dc->st.pae_pauses);
}

/*
 * dc_leave: a pause that the card did not sit out is no verdict (a station that
 * sleeps or has just gone keeps frames there). Under tx_lock.
 */
static void dc_pause_skip(struct wav500_dc *dc, ktime_t now)
{
	struct wav500_dc *p;
	unsigned long flags;

	dc_card_kept(dc);
	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	if (p && dc_announcing(p) && READ_ONCE(p->hold_ack) == dc->pause_gen)
		dc_card_kept(p);
	spin_unlock_irqrestore(&dc_peer_lock, flags);
	dc_peer_hold(dc, 0);
	dc->st.pause_skip++;
	dc->pae_pausing = false;
	dc->skip_run++;
	dc->pae_pause_due = ktime_add_ms(now, dc_pause_every(dc));
}

/*
 * The card holds all it may and gives nothing back: this radio sends nothing,
 * and the CPU's frames would stand in the same queue. dc_work() tells it. True
 * when that has lasted so long that only a restart helps. After dc_tx_direct(),
 * under tx_lock.
 */
static bool dc_note_full(struct wav500_dc *dc, ktime_t now)
{
	if (dc->card < dc->card_limit) {
		dc->full_at = 0;
		return false;
	}
	if (!dc->full_at) {
		dc->full_at = now;
		dc->full_told = false;
	} else if (!dc->full_told &&
		   ktime_ms_delta(now, dc->full_at) > DC_CARD_FULL_MS) {
		dc->full_told = true;
		dc->st.card_full++;
	}
	return ktime_ms_delta(now, dc->full_at) > DC_CARD_DEAD_MS;
}

/*
 * One queue serves all stations of the radio, and the card is told of its
 * frames in their order. So what the card keeps for a station that does not
 * take its frames is taken from all others: once it is dc_auto_card frames,
 * nobody gets any. The vendor's system has no limit here; there the firmware
 * throws the oldest frames away when it runs out of room. So does this: when
 * the card is full and hardly gives any back, the limit goes up beyond the
 * number from which the firmware does that (dc_card_age); only if the firmware
 * took that number. It goes back once the card has got rid of most, or when a
 * pause that kept new ones from it has brought it below the usual limit: then
 * they were sent, not thrown away. After dc_pae_announce(), under tx_lock.
 */
static void dc_card_widen(struct wav500_dc *dc, ktime_t now)
{
	s64 gap = ktime_ms_delta(now, dc->clog_ran);
	u32 ret = dc->st.pae_ret;
	u32 got = ret - dc->clog_ret;
	u32 wide = min_t(u32, READ_ONCE(dc_card_wide), DC_CARD_MAX);

	dc->clog_ran = now;
	dc->clog_ret = ret;
	if (dc->wide) {
		if (dc->card < dc->card_norm / 2 ||
		    (dc->card <= dc->card_norm && gap >= DC_CLOG_PAUSE_MS &&
		     got >= DC_CLOG_FRAMES)) {
			dc->card_limit = dc->card_norm;
			dc->slow_at = 0;
			WRITE_ONCE(dc->wide, false);
		}
		return;
	}
	if (!dc->aged || wide < dc_card_age + DC_AGE_SLACK ||
	    wide <= dc->card_limit || !dc->card_short) {
		dc->slow_at = 0;
		return;
	}
	if (dc->slow_at) {
		if (ktime_ms_delta(now, dc->slow_at) < dc_card_clog)
			return;
		if (ret - dc->slow_ret < DC_CLOG_FRAMES) {
			dc->card_limit = wide;
			dc->st.card_wide++;
			WRITE_ONCE(dc->wide_since, jiffies);
			WRITE_ONCE(dc->wide, true);
			return;
		}
	}
	dc->slow_at = now;
	dc->slow_ret = ret;
}

/*
 * Whose frames the card holds, by the firmware's own count. Process context.
 * False: not now, the radio is being changed. Not asked for then, as with the
 * temperature.
 */
static bool dc_log_holder(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	u32 n, all = 0, most = 0;
	u8 mac[ETH_ALEN] = { };
	unsigned long flags;
	int i, k, sid = -1, len = WAV500_MAX_SID * 8 * sizeof(__le16), got;
	__le16 *q;	/* the statistics start with it: [station][TID] */

	q = kmalloc(len, GFP_KERNEL);
	if (!q)
		return true;
	if (!mutex_trylock(&priv->wiphy->mtx)) {
		kfree(q);
		return false;
	}
	got = wav500_cfg_radio_settled(priv) ?
	      wav500_umi_get_stats(priv, false, q, len) : -EAGAIN;
	mutex_unlock(&priv->wiphy->mtx);
	if (got == len) {
		for (i = 0; i < WAV500_MAX_SID; i++) {
			for (n = 0, k = 0; k < 8; k++)
				n += le16_to_cpu(q[i * 8 + k]);
			all += n;
			if (n > most) {
				most = n;
				sid = i;
			}
		}
	}
	kfree(q);
	if (got == -EAGAIN)
		return false;
	if (sid < 0)
		return true;
	spin_lock_irqsave(&priv->sta_lock, flags);
	for (i = 0; i < WAV500_MAX_STAS; i++)
		if (priv->stas[i].used && priv->stas[i].sid == sid)
			ether_addr_copy(mac, priv->stas[i].mac);
	spin_unlock_irqrestore(&priv->sta_lock, flags);
	dc_plog(dc, "PAE: the card gives frames back slowly (seen %u times): it holds %u, %u of them for %pM",
		READ_ONCE(dc->st.card_wide), all, most, mac);
	return true;
}

/*
 * Stage 3. Direct returns show only as the port's count, and one too many hides
 * while the card holds frames. So now and then nothing is announced until the
 * card holds none, and for a moment more: the count then has to be exactly what
 * was announced. Fewer: the pause runs out. More: dc_tx_direct() stops
 * everything. True when the pause is over. Under tx_lock.
 */
static bool dc_pae_pause(struct wav500_dc *dc, ktime_t now)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_dc_stats *s = &dc->st;
	bool keep = dc_keep_mix(dc);
	u32 limit = keep ? DC_LEAVE_PAUSE_LIMIT_MS :
		    dc->mix ? DC_MIX_PAUSE_LIMIT_MS : DC_PAE_PAUSE_LIMIT_MS;
	int unacc, q, free;
	bool own;
	s64 us;

	if (!dc->pae_pausing) {
		dc->pae_pausing = true;
		dc->pae_empty = false;
		dc->pae_pause_at = now;
		if (dc->mix) {
			if (!++dc->pause_gen)
				dc->pause_gen = 1;
			dc_peer_hold(dc, dc->pause_gen);
		}
	}
	us = ktime_us_delta(now, dc->pae_pause_at);
	own = dc->card || wav500_r32(priv, DC_HIA_TXIN_CNT) ||
	      READ_ONCE(dc_test_busy);
	if (own || (dc->mix && dc_peer_busy(dc))) {
		dc->pae_empty = false;
		if (us > limit * 1000) {
			if (!own) {
				dc_peer_stuck(dc, now, keep);
				return false;
			}
			if (keep) {
				dc_pause_skip(dc, now);
				return false;
			}
			dc_peer_hold(dc, 0);
			s->pae_pause_fail++;
			dc_pae_run_over(dc, "a pause: the card did not give everything back in time");
		}
		return false;
	}
	if (!dc->pae_empty) {
		dc->pae_empty = true;
		dc->pae_empty_at = now;
	}
	if (ktime_ms_delta(now, dc->pae_empty_at) < DC_PAE_SETTLE_MS)
		return false;

	if (dc->mix) {
		/* CPU frames are still enqueued: they need tx_lock, held */
		free = xrx500_cbm_free_count();
		q = dc_q32_occ(dc);
		if (q < 0) {
			if (keep) {
				dc_fallback_locked(dc, "its queue could not be read");
				dc_pause_skip(dc, now);
				return false;
			}
			s->pae_pause_fail++;
			dc_pae_run_over(dc, "a pause: its queue could not be read");
			return false;
		}
		unacc = dc_mix_unaccounted(dc, free, q);
	} else {
		unacc = dc_pae_unaccounted(dc, xrx500_cbm_free_count());
	}
	s->pae_unacc_last = unacc;
	if (!s->pae_pauses || unacc < s->pae_unacc_min)
		s->pae_unacc_min = unacc;
	if (!s->pae_pauses || unacc > s->pae_unacc_max)
		s->pae_unacc_max = unacc;
	s->pae_pauses++;
	dc->skip_run = 0;
	if (us > s->pae_pause_max_us)
		s->pae_pause_max_us = us;
	dc->pae_pausing = false;
	dc->pae_pause_due = ktime_add_ms(now, dc->mix ? dc_pause_every(dc) :
					 DC_PAE_PAUSE_EVERY_MS);
	/* the card holds nothing: the free list is all that can be saved */
	if (dc->mix && unacc < -DC_MIX_UNACC_LOW) {
		s->pae_pause_fail++;
		dc_plog(dc, "PAE: %d buffers unaccounted at a pause", unacc);
		dc_pae_run_over(dc, "a pause: more buffers are free than were given back");
		dc_rtn_break(dc, "the buffer pool does not balance");
		wav500_dc_quiesce(dc->priv);
		dc_peer_break(dc, "the buffer pool does not balance (joint pause)");
		return false;
	}
	if (dc->mix)
		dc_peer_passed(dc, unacc);
	return true;
}

/* One tick of a run. Under tx_lock. */
static void dc_pae_step(struct wav500_dc *dc)
{
	ktime_t now = ktime_get();
	bool late, last;
	const char *why;
	u32 n;

	if (dc->direct)
		dc_tx_direct(dc);	/* what has come back by now */
	why = dc_pae_refusal(dc);
	if (why) {
		dc_pae_run_over(dc, why);
		return;
	}
	/* mixed mode: the one announcer of both kinds, until "off" or "stop" */
	if (dc->mix) {
		const char *ask = READ_ONCE(dc->peer_ask);
		bool lead;

		if (dc_note_full(dc, now)) {
			dc_pae_run_over(dc, "the card has been full for 3 minutes and returned nothing");
			return;
		}

		/* probe78: the leader found this one's card stuck */
		if (ask) {
			WRITE_ONCE(dc->peer_ask, NULL);
			if (!dc_keep_mix(dc)) {
				dc_pae_run_over(dc, ask);
				return;
			}
			dc_fallback_locked(dc, ask);
		}
		lead = dc_leads(dc);	/* one slot: !dc->mix_drain */
		if (READ_ONCE(dc->look)) {
			WRITE_ONCE(dc->look, false);
			if (lead)
				dc->pae_pause_due = now;
		}
		if (lead) {
			WRITE_ONCE(dc->hold_req, 0);
		} else {
			if (dc->pae_pausing) {
				dc->pae_pausing = false;
				dc_peer_hold(dc, 0);
			}
			if (dc_held_back(dc, now))
				return;
		}
		if (dc->hold) {
			if (dc->pae_pausing) {
				dc->pae_pausing = false;
				dc_peer_hold(dc, 0);
			}
			return;
		}
		if (lead && (dc->pae_pausing ||
			     !ktime_before(now, dc->pae_pause_due))) {
			dc_pae_pause(dc, now);
			return;
		}
		why = dc_pae_announce(dc, U32_MAX, true, &n);
		if (n)
			dc->pae_run_wrote = dc->pae_ann_at;
		if (why)
			dc_pae_run_over(dc, why);
		else
			dc_card_widen(dc, now);
		return;
	}
	late = ktime_ms_delta(now, dc->pae_run_at) > DC_PAE_RUN_S * 1000;
	last = !dc->pae_run_left || late;

	/* direct: a run ends with a passed pause, not with its last frame */
	if (dc->direct &&
	    (last || dc->pae_pausing || !ktime_before(now, dc->pae_pause_due))) {
		if (dc_pae_pause(dc, now) && last)
			dc_pae_run_over(dc, dc->pae_run_left ? "time is up" :
				"its frames are announced and back");
		return;
	}
	if (!last) {
		why = dc_pae_announce(dc, dc->pae_run_left, true, &n);
		if (n) {
			dc->pae_run_left -= n;
			dc->pae_run_wrote = dc->pae_ann_at;
		}
		if (why) {
			dc_pae_run_over(dc, why);
			return;
		}
	}
	if (!dc->direct && (!dc->pae_run_left || late))
		dc_pae_run_over(dc, dc->pae_run_left ? "time is up" :
				"its frames are announced");
}

/* Stage 2: the CPU's timer mode MSG1, for the packet engine's frames. */
static enum hrtimer_restart dc_pae_tick(struct hrtimer *t)
{
	struct wav500_dc *dc = container_of(t, struct wav500_dc, pae_timer);
	struct wav500_priv *priv = dc->priv;
	unsigned long flags;
	bool more, over = false;

	spin_lock_irqsave(&priv->tx_lock, flags);
	if (dc->pae_run_on) {
		dc_pae_step(dc);
		if (!dc->card && !READ_ONCE(dc_test_busy)) {
			WRITE_ONCE(dc->card_empty_at, jiffies);
			WRITE_ONCE(dc->card_kept, false);
		}
		over = !dc->pae_run_on;
	}
	more = dc->pae_run_on;
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (over)
		dc_pae_run_log(dc);
	if (!more)
		return HRTIMER_NORESTART;
	hrtimer_forward_now(t, dc_ann_period());
	return HRTIMER_RESTART;
}

/*
 * "run <n>": the timer tells the card of the packet engine's frames as they are
 * in the port window, until @n are told or the boot's budget is used.
 * Process context, arm_lock held.
 */
static int dc_pae_run(struct wav500_dc *dc, u32 n)
{
	struct wav500_priv *priv = dc->priv;
	u32 budget = dc_pae_budget(dc);
	const char *why;
	unsigned long flags;

	if (!n || n > budget) {
		dc_plog(dc, "PAE: run %u refused: not 1..%u", n, budget);
		return -EINVAL;
	}
	dc_step(dc, "PAE: run %u: the card will read the port %u window", n,
		dc->hw->port);

	if (dc->hw->slot != 1 || dc_peer_in_pae(dc)) {
		dc_plog(dc, "PAE: run refused: a test for slot 1 alone");
		return -EPERM;
	}
	spin_lock_irqsave(&priv->tx_lock, flags);
	why = dc->pae_run_on || dc->mix ?
		"a run is going on, or mixed mode was given" :
		dc_pae_refusal(dc);
	if (!why && dc->st.pae_ann >= budget)
		why = "this boot's budget of frames is used up";
	if (!why) {
		n = min_t(u32, n, budget - dc->st.pae_ann);
		dc->pae_run_on = true;
		dc->pae_run_left = n;
		dc->pae_run_end = NULL;
		dc->pae_run_at = ktime_get();
		dc->pae_run_wrote = dc->pae_run_at;
		dc->pae_pausing = false;
		dc->pae_pause_due = ktime_add_ms(dc->pae_run_at,
						 DC_PAE_PAUSE_EVERY_MS);
	}
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (why) {
		dc_plog(dc, "PAE: run %u refused: %s (%u of %u announced)",
			n, why, dc->st.pae_ann, budget);
		return -EPERM;
	}
	dc_plog(dc, "PAE: run of %u starts", n);
	hrtimer_start(&dc->pae_timer, dc_ann_period(), HRTIMER_MODE_REL_SOFT);
	return 0;
}

/* process context */
static void dc_pae_run_stop(struct wav500_dc *dc, const char *why)
{
	unsigned long flags;
	bool over;

	spin_lock_irqsave(&dc->priv->tx_lock, flags);
	over = dc->pae_run_on;
	if (over)
		dc_pae_run_over(dc, why);
	spin_unlock_irqrestore(&dc->priv->tx_lock, flags);
	hrtimer_cancel(&dc->pae_timer);
	if (over)
		dc_pae_run_log(dc);
}

/*
 * "mix": CPU transmit comes back, and the run's timer announces whatever is in
 * the port window, the packet engine's frames and the CPU's, until "off".
 * Once per boot. Process context, arm_lock held.
 */
static int dc_mix_on(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	const char *why;
	unsigned long flags;
	u32 drops = dc_q32_drops(dc);

	spin_lock_irqsave(&priv->tx_lock, flags);
	if (!dc->direct)
		why = "mixed mode needs dc_ret_direct";
	else if (dc->mix)
		why = "given before in this boot";
	else if (dc->pae_run_on)
		why = "a run is going on";
	else
		why = dc_pae_refusal(dc);
	if (!why) {
		dc_tx_direct(dc);
		if (dc->card)
			why = "frames are still at the card";
	}
	if (!why) {
		dc->mix_qdrop = drops;
		/* dc_auto: no ramp by hand */
		dc->card_limit = dc->by_auto ?
			clamp_t(u32, dc_auto_card, DC_PORT_DESCS, DC_CARD_MAX) :
			DC_PORT_DESCS;
		dc->card_norm = dc->card_limit;
		dc->wide = false;
		dc->slow_at = 0;
		dc->card_mark_pauses = dc->st.pae_pauses;
		dc->st.pae_card_max = 0;
		dc->pae_run_left = 0;
		dc->pae_run_end = NULL;
		dc->pae_run_at = ktime_get();
		dc->pae_run_wrote = dc->pae_run_at;
		dc->pae_pausing = false;
		dc->skip_run = 0;
		dc->full_at = 0;
		WRITE_ONCE(dc->card_empty_at, jiffies);
		WRITE_ONCE(dc->card_kept, false);
		WRITE_ONCE(dc->look, false);
		dc->pae_pause_due = ktime_add_ms(dc->pae_run_at,
						 DC_MIX_PAUSE_EVERY_MS);
		dc->pae_run_on = true;
		WRITE_ONCE(dc->mix, true);
	}
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (why) {
		dc_plog(dc, "PAE: mix refused: %s", why);
		return -EPERM;
	}
	dc_plog(dc, "PAE: mix on: CPU transmit and the packet engine's frames, at most %u at the card",
		dc->card_limit);
	hrtimer_start(&dc->pae_timer, dc_ann_period(), HRTIMER_MODE_REL_SOFT);
	return 0;
}

/*
 * "card <n>": most frames at the card. Lower: at any time. Higher: only after a
 * pause has passed at the present limit and nothing is wrong.
 */
static int dc_mix_card(struct wav500_dc *dc, u32 n)
{
	struct wav500_priv *priv = dc->priv;
	struct wav500_dc_stats *s = &dc->st;
	const char *why = NULL;
	unsigned long flags;

	if (!n || n > DC_CARD_MAX) {
		dc_plog(dc, "PAE: card %u refused: not 1..%u", n, DC_CARD_MAX);
		return -EINVAL;
	}
	spin_lock_irqsave(&priv->tx_lock, flags);
	if (!dc->mix || !dc->pae_run_on)
		why = "mixed mode is not running";
	else if (n <= dc->card_norm)
		;
	else if (s->pae_pause_fail || s->ret_stray || s->ret_extra)
		why = "a pause or a return did not check out";
	else if (s->pae_pauses == dc->card_mark_pauses)
		why = "no pause has passed since the limit was set";
	else if (s->pae_unacc_last < -DC_CHECK_SLACK ||
		 s->pae_unacc_last > DC_MIX_UNACC_HIGH)
		why = "the last pause found buffers unaccounted";
	if (!why) {
		dc->card_limit = n;
		dc->card_norm = n;
		dc->wide = false;
		dc->slow_at = 0;
		dc->card_mark_pauses = s->pae_pauses;
		s->pae_card_max = dc->card;
	}
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (why) {
		dc_plog(dc, "PAE: card %u refused: %s", n, why);
		return -EPERM;
	}
	dc_plog(dc, "PAE: at most %u frames at the card", n);
	return 0;
}

/*
 * "off" in mixed mode: no more CPU frames, port 8 back to the CPU's ring, the
 * timer goes on until queue 32, the port window and the card are empty, then
 * the mode is left as usual. Process context, arm_lock held.
 */
static void dc_mix_off(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	bool empty = false;
	unsigned long flags;
	int restored, q;
	u32 i;

	spin_lock_irqsave(&priv->tx_lock, flags);
	WRITE_ONCE(dc->mix_drain, true);
	dc_peer_hold(dc, 0);
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	/*
	 * Bridged frames stop coming before port 8 changes its ring, and after
	 * mix_drain dc_l2 cannot be turned on again.
	 */
	wav500_dc_l2_off(priv, "mixed mode off");
	spin_lock_irqsave(&dc->ep_lock, flags);
	restored = dc_pae_unredirect(dc);
	spin_unlock_irqrestore(&dc->ep_lock, flags);
	dc_plog(dc, "PAE: egress port %u %s", dc->hw->ep, restored > 0 ?
		"back to the CPU's ring (64 entries read back)" :
		restored ? "NOT RESTORED, reboot" : "was not redirected");
	msleep(20);

	for (i = 0; i < DC_MIX_DRAIN_MS / 10 && READ_ONCE(dc->pae_run_on); i++) {
		q = dc_q32_occ(dc);
		spin_lock_irqsave(&priv->tx_lock, flags);
		empty = !q && dc_r(dc, DQM_DQPC) == dc->dqpc_done && !dc->card;
		spin_unlock_irqrestore(&priv->tx_lock, flags);
		if (empty && !wav500_r32(priv, DC_HIA_TXIN_CNT))
			break;
		empty = false;
		msleep(10);
	}
	dc->mix_drained = empty;
	dc_pae_run_stop(dc, "mixed mode off");
	dc_plog(dc, "PAE: mix: queue, window and card %s",
		empty ? "are empty" : "did NOT run empty");
	dc_pae_off(dc, "asked");
}

/*
 * ---- probe77, dc_leave: a station goes while mixed mode runs ----
 * Order (cfg.c): not authorized, its entries and sessions gone, queue 32 run to
 * the card, STOP_TRAFFIC, queue 32 again, then the firmware forgets it.
 */

/* before anything of the station is taken down; true: drain and absorb */
bool wav500_dc_leave_begin(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;

	if (!dc || !dc_keep_mix(dc) || !READ_ONCE(dc->pae_run_on))
		return false;
	dc->st.leaves++;
	return true;
}

/*
 * Waits until the frames that are in queue 32 now have been told to the card: a
 * station's frames must not be there any more when the firmware gives its sid
 * away. Its entries and sessions are gone, so no new ones come. Process
 * context.
 */
void wav500_dc_leave_drain(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;
	ktime_t start = ktime_get();
	unsigned long flags;
	u32 target, us;
	int q;

	spin_lock_irqsave(&priv->tx_lock, flags);
	q = dc_q32_occ(dc);
	/* read after q: too far rather than not far enough */
	target = dc_r(dc, DQM_DQPC) + max(q, 0);
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	while (READ_ONCE(dc->pae_run_on) &&
	       (s32)(READ_ONCE(dc->dqpc_done) - target) < 0) {
		/* all told and nothing left to come: also the end */
		if (!dc_q32_occ(dc) &&
		    dc_r(dc, DQM_DQPC) == READ_ONCE(dc->dqpc_done))
			break;
		if (ktime_us_delta(ktime_get(), start) >
		    DC_LEAVE_DRAIN_MS * 1000) {
			dc->st.leave_timeouts++;
			break;
		}
		usleep_range(500, 1000);
	}
	us = ktime_us_delta(ktime_get(), start);
	if (us > dc->st.leave_max_us)
		dc->st.leave_max_us = us;
}

/*
 * The station is gone, or no longer authorized: with dc_leave the departures so
 * far are dealt with.
 */
void wav500_dc_leave_end(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;
	unsigned long flags;

	if (!dc || !dc_keep_mix(dc))
		return;
	spin_lock_irqsave(&priv->tx_lock, flags);
	dc->pae_sta_left = wav500_dc_flow_sta_left(priv);
	spin_unlock_irqrestore(&priv->tx_lock, flags);
}

/*
 * For the link watchdog. The card has not been without a frame for longer than
 * @since, and at a pause in that time it did not give them all back: some
 * station does not take its frames, or not soon: it is slow, dozes or is gone.
 */
bool wav500_dc_card_stuck(struct wav500_priv *priv, unsigned long since)
{
	struct wav500_dc *dc = priv->dc;

	return dc && dc_keep_mix(dc) && READ_ONCE(dc->pae_run_on) &&
	       READ_ONCE(dc->card_kept) &&
	       time_after(jiffies, READ_ONCE(dc->card_empty_at) + since);
}

/* was such a pause later than @after? */
bool wav500_dc_card_kept(struct wav500_priv *priv, unsigned long after)
{
	struct wav500_dc *dc = priv->dc;

	return dc && READ_ONCE(dc->card_kept) &&
	       time_after(READ_ONCE(dc->card_kept_at), after);
}

/*
 * Have a pause now if the card has not been without a frame for longer than
 * @since. Which of the two radios leads the pauses is not known here.
 */
bool wav500_dc_card_look(struct wav500_priv *priv, unsigned long since)
{
	struct wav500_dc *dc = priv->dc, *p;
	unsigned long flags;

	if (!dc || !dc_keep_mix(dc) || !READ_ONCE(dc->pae_run_on) ||
	    !time_after(jiffies, READ_ONCE(dc->card_empty_at) + since))
		return false;
	WRITE_ONCE(dc->look, true);
	spin_lock_irqsave(&dc_peer_lock, flags);
	p = dc_peer(dc);
	if (p)
		WRITE_ONCE(p->look, true);
	spin_unlock_irqrestore(&dc_peer_lock, flags);
	return true;
}

/* before the last access point switches the radio off: nothing left queued */
void wav500_dc_leave_idle(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;
	u32 i;

	if (!dc || !dc_keep_mix(dc))
		return;
	for (i = 0; i < 300 && READ_ONCE(dc->pae_run_on); i++) {
		if (!dc_queued_frames(dc))
			return;
		usleep_range(1000, 2000);
	}
	if (READ_ONCE(dc->pae_run_on))
		dc_plog(dc, "PAE: %d frames still queued when the radio goes off",
			dc_queued_frames(dc));
}

/* "q32tail": queue 32 drops at the tail (1), or as it was set up (0, WRED) */
static int dc_q32_tail(struct wav500_dc *dc, u32 tail)
{
	u32 qtht[5];

	if (tail > 1)
		return -EINVAL;
	if (dc_tmu_xfer(dc, &dc_t_qtht, dc_t_qtht.rcmd | dc->hw->qid, NULL, qtht))
		return -EIO;
	if (!(qtht[0] & TMU_QTHT0_QE_EN))
		return -ENODEV;
	if (tail)
		qtht[0] &= ~DC_QTHT0_DMOD;
	else
		qtht[0] |= DC_QTHT0_DMOD;
	if (dc_tmu_write(dc, &dc_t_qtht, dc->hw->qid, qtht))
		return -EIO;
	dc_plog(dc, "queue %u: %s, QTHT0 %08x", dc->hw->qid,
		tail ? "tail drop" : "WRED, as set up", qtht[0]);
	return 0;
}

/*
 * "hold 1": the timer tells the card of nothing, so that what the packet engine
 * sends can be looked at while it waits in queue 32 and the port window; CPU
 * frames wait with it. "hold 0" goes on, and the card then takes all of it: do
 * not give it if a descriptor was wrong, reboot.
 */
static int dc_mix_hold(struct wav500_dc *dc, u32 on)
{
	struct wav500_priv *priv = dc->priv;
	unsigned long flags;
	int err = 0;

	if (on > 1)
		return -EINVAL;
	spin_lock_irqsave(&priv->tx_lock, flags);
	if (dc->mix && dc->pae_run_on && !dc->mix_drain)
		dc->hold = on;
	else
		err = -EPERM;
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	if (!err)
		dc_plog(dc, "PAE: announcing %s", on ? "held" : "again");
	return err;
}

static int dc_pae_format(struct wav500_dc *dc, char *buf)
{
	struct wav500_dc_stats *s = &dc->st;
	struct dc_pae_mark *m = &dc->pae_mark;
	u8 state = READ_ONCE(dc->pae);
	struct wav500_pae_eqm q;
	u32 dqpc, bprc, txin = 0, d0[4], d1[4];
	struct wav500_pae_eg eg;
	int n, now;

	n = sysfs_emit(buf, "pae state=%s why=%s redirected=%d tx_dropped_pae=%u pool_limit=%u\n",
		       dc_pae_name[state], dc->pae_why ?: "-", dc->pae_redir,
		       s->tx_pae_drop, READ_ONCE(dc_pae_pool_limit));
	if (!dc->ready || !dc->running || dc->stopping || dc->halted)
		return n;
	if (wav500_pae_hw_map(&dc->paehw))
		return n + sysfs_emit_at(buf, n, "pae hardware not mapped\n");

	wav500_pae_eg_count(&dc->paehw, &eg);
	wav500_pae_eqm_read(&dc->paehw, &q);
	wav500_pae_sdesc_read(&dc->paehw, 0, d0);
	wav500_pae_sdesc_read(&dc->paehw, 1, d1);
	dqpc = dc_r(dc, DQM_DQPC);
	bprc = dc_r(dc, DQM_BPRC) - dc->bprc_base;
	if (READ_ONCE(dc->priv->fw_ready))
		txin = wav500_r32(dc->priv, DC_HIA_TXIN_CNT);
	now = xrx500_cbm_free_count();

	n += sysfs_emit_at(buf, n, "pae egress port%u ch5=%u ch0=%u other=%u\n",
			   dc->hw->ep, eg.ch5, eg.ch0, eg.other);
	/* the value registers of one entry, if any is not at the boot value */
	if (eg.same)
		n += sysfs_emit_at(buf, n,
			"pae egress not_boot addr=0x%03x raw=%04x %04x %04x %04x %04x same_w012=%u\n",
			eg.addr, eg.raw[0], eg.raw[1], eg.raw[2], eg.raw[3],
			eg.raw[4], eg.same);
	/* "since" counts from entry; 0 while the mode was never entered */
	n += sysfs_emit_at(buf, n,
		"pae eqm8 cfg=%08x wm=%08x pocc=%u eqpc=%u dicc=%u since_entry eqpc=+%u dicc=+%u disc_reason=%u\n",
		q.cfg, q.wm, q.pocc, q.eqpc, q.dicc,
		state ? q.eqpc - m->eqpc : 0, state ? q.dicc - m->dicc : 0,
		(q.cfg >> 16) & 0xf);
	n += sysfs_emit_at(buf, n,
		"pae disc_desc dw0=%08x dw1=%08x dw2=%08x dw3=%08x\n",
		q.disc[0], q.disc[1], q.disc[2], q.disc[3]);
	n += sysfs_emit_at(buf, n,
		"pae sdesc0 dw0=%08x dw1=%08x dw2=%08x dw3=%08x\n",
		d0[0], d0[1], d0[2], d0[3]);
	n += sysfs_emit_at(buf, n,
		"pae sdesc1 dw0=%08x dw1=%08x dw2=%08x dw3=%08x\n",
		d1[0], d1[1], d1[2], d1[3]);
	n += sysfs_emit_at(buf, n,
		"pae port dqpc=%u since_entry=+%u port_returns=%u txin=%u announced=%u returned=%u\n",
		dqpc, state ? dqpc - m->dqpc : 0, bprc, txin, s->tx_announced,
		s->tx_done);
	n += sysfs_emit_at(buf, n,
		"pae ann total=%u budget=%u returned=%u card=%u waiting=%u ptr_c0=%u ptr_c2=%u ptr_other=%u bad=%u sta_left=+%u test_subif=%d\n",
		s->pae_ann, dc_pae_budget(dc), s->pae_ret, state ? dc->card : 0,
		state ? dqpc - dc->dqpc_done : 0, s->pae_c0, s->pae_c2,
		s->pae_other, s->pae_bad_ret,
		state ? wav500_dc_flow_sta_left(dc->priv) - dc->pae_sta_left : 0,
		wav500_dc_flow_test_subif(dc->priv));
	/* the two times: from the start of the last run; 0: nothing since */
	n += sysfs_emit_at(buf, n,
		"pae run on=%d left=%u writes=%u wmax=%u card_max=%u txin_max=%u announce_us=%lld returns_us=%lld end=%s\n",
		dc->pae_run_on, dc->pae_run_left, s->pae_writes, s->pae_wmax, s->pae_card_max,
		s->pae_txin_max,
		dc->pae_run_at ?
			ktime_us_delta(dc->pae_run_wrote, dc->pae_run_at) : 0,
		dc->pae_run_at && ktime_after(dc->pae_ret_at, dc->pae_run_at) ?
			ktime_us_delta(dc->pae_ret_at, dc->pae_run_at) : 0,
		dc->pae_run_end ?: "-");
	/* freed: what the port has counted back since entry */
	n += sysfs_emit_at(buf, n,
		"pae direct=%d card_limit=%u freed=%u pauses=%u pause_fail=%u pause_max_us=%u unacc_at_pauses last=%d min=%d max=%d\n",
		dc->direct, dc_card_limit(dc), state ? bprc - m->bprc : 0,
		s->pae_pauses, s->pae_pause_fail, s->pae_pause_max_us,
		s->pae_unacc_last, s->pae_unacc_min, s->pae_unacc_max);
	n += sysfs_emit_at(buf, n,
		"pae leave on=%d leaves=%u drain_max_us=%u drain_timeouts=%u pause_skip=%u in_a_row=%u card_full=%u cpu_only=%d hold=%d why=%s\n",
		READ_ONCE(dc_leave), s->leaves, s->leave_max_us,
		s->leave_timeouts, s->pause_skip, dc->skip_run, s->card_full,
		dc->cpu_only, dc->hold,
		dc->cpu_why ?: "-");
	/* mixed mode: CPU frames are in queue 32 too */
	/* gone: with a second slot, less what that one holds */
	n += sysfs_emit_at(buf, n,
		"pae pool free=%d entry=%d gone=%d unaccounted=%d\n",
		now, state ? m->free : 0,
		state ? m->free - now - dc_peer_held(dc, true) : 0,
		!state ? 0 : !dc->mix && !dc_has_peer(dc) ?
		dc_pae_unaccounted(dc, now) :
		dc_mix_unaccounted(dc, now, max(dc_q32_occ(dc), 0)));
	n += dc_format_tmu(dc, buf + n, PAGE_SIZE - n);
	return n;
}

static ssize_t dc_pae_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc *dc = priv->dc;
	int n;

	if (mutex_lock_interruptible(&dc->arm_lock))
		return -ERESTARTSYS;
	n = dc_pae_format(dc, buf);
	mutex_unlock(&dc->arm_lock);
	return n;
}

/*
 * "on": enter the mode, once per boot. "off": leave it (CPU transmit stays off).
 * "ann <n>": in the mode, have the card take n of the packet engine's frames.
 * "run <n>": the timer does that until n are taken; "stop" ends a run.
 * "mix": CPU transmit beside them; "card <n>": most frames at the card.
 * probe77: "q32tail 0|1", "hold 0|1", "fallback" (needs dc_leave).
 * "off" in mixed mode lets the queue run empty first.
 */
static ssize_t dc_pae_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc *dc = priv->dc;
	bool on = sysfs_streq(buf, "on");
	bool stop = sysfs_streq(buf, "stop");
	bool mix = sysfs_streq(buf, "mix");
	unsigned int num = 0, frames = 0, limit = 0;
	bool ann = sscanf(buf, "ann %u", &num) == 1;
	bool run = sscanf(buf, "run %u", &frames) == 1;
	bool card = sscanf(buf, "card %u", &limit) == 1;
	unsigned int tail = 0;
	bool q32tail = sscanf(buf, "q32tail %u", &tail) == 1;
	bool fallback = sysfs_streq(buf, "fallback");
	unsigned int held = 0;
	bool hold = sscanf(buf, "hold %u", &held) == 1;
	unsigned long flags;
	int err = 0;

	if (!on && !ann && !run && !stop && !mix && !card && !q32tail &&
	    !fallback && !hold && !sysfs_streq(buf, "off"))
		return -EINVAL;
	if (mutex_lock_interruptible(&dc->arm_lock))
		return -ERESTARTSYS;
	if (!dc->ready || !dc->running || dc->stopping || dc->halted)
		err = -ENODEV;
	else if (on)
		err = dc_pae_on(dc);
	else if (ann)
		err = dc_pae_ann(dc, num);
	else if (run)
		err = dc_pae_run(dc, frames);
	else if (mix)
		err = dc_mix_on(dc);
	else if (card)
		err = dc_mix_card(dc, limit);
	else if (q32tail)
		err = dc_q32_tail(dc, tail);
	else if (hold)
		err = dc_mix_hold(dc, held);
	else if (fallback) {
		/* the test of the fallback path */
		spin_lock_irqsave(&priv->tx_lock, flags);
		if (dc_keep_mix(dc))
			dc_fallback_locked(dc, "asked");
		if (!dc->cpu_only)
			err = -EPERM;
		spin_unlock_irqrestore(&priv->tx_lock, flags);
	}
	else if (stop)
		dc_pae_run_stop(dc, "stopped by hand");
	else if (dc->pae == DC_PAE_ON && dc->mix)
		dc_mix_off(dc);
	else if (dc->pae == DC_PAE_ON)
		dc_pae_stop(dc);
	else
		err = -EPERM;
	mutex_unlock(&dc->arm_lock);
	return err ? err : count;
}
static DEVICE_ATTR_RW(dc_pae);

#define DC_PAE_SEEN	12

/*
 * The staging descriptors of enqueue port 8 for 20 ms: every different
 * (dw0, dw1, dw3) and how often. A dw3 with bit 31 (OWN) clear is a frame as
 * the DMA engine wrote it.
 */
static ssize_t dc_pae_desc_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc *dc = priv->dc;
	struct {
		u32 dw[4], count;
	} seen[DC_PAE_SEEN];
	u32 d[4], reads = 0, more = 0, i, k, num = 0;
	ktime_t end;
	int n = 0;

	if (mutex_lock_interruptible(&dc->arm_lock))
		return -ERESTARTSYS;
	if (!dc->ready || !dc->running || dc->stopping ||
	    wav500_pae_hw_map(&dc->paehw)) {
		n = sysfs_emit(buf, "not available\n");
		goto out;
	}
	end = ktime_add_ms(ktime_get(), 20);
	while (ktime_before(ktime_get(), end)) {
		for (i = 0; i < 2; i++, reads++) {
			wav500_pae_sdesc_read(&dc->paehw, i, d);
			for (k = 0; k < num; k++)
				if (seen[k].dw[0] == d[0] &&
				    seen[k].dw[1] == d[1] &&
				    seen[k].dw[3] == d[3])
					break;
			if (k < num) {
				seen[k].count++;
			} else if (num < DC_PAE_SEEN) {
				memcpy(seen[num].dw, d, sizeof(d));
				seen[num++].count = 1;
			} else {
				more++;
			}
		}
		udelay(1);
		cond_resched();
	}
	n = sysfs_emit(buf, "reads=%u different=%u%s\n", reads, num,
		       more ? " and more" : "");
	for (k = 0; k < num; k++)
		n += sysfs_emit_at(buf, n,
				   "dw0=%08x dw1=%08x dw2=%08x dw3=%08x seen=%u\n",
				   seen[k].dw[0], seen[k].dw[1], seen[k].dw[2],
				   seen[k].dw[3], seen[k].count);
out:
	mutex_unlock(&dc->arm_lock);
	return n;
}
static DEVICE_ATTR_RO(dc_pae_desc);

/* 6-5: hardware routing of what the stations send: 0, 1 or 2 */
static ssize_t dc_route_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));

	return wav500_dc_rxe_route_format(priv->dc->rxe, buf, PAGE_SIZE);
}

/* dc_l2: without a receive path a radio has no upload rule */
bool wav500_dc_has_rxe(struct wav500_priv *priv)
{
	return priv->dc && READ_ONCE(priv->dc->rxe);
}

/* dc_l2: the domain the upload rules answer in; 0: as the switch has it */
int wav500_dc_route_fid(struct wav500_priv *priv, u8 fid)
{
	return wav500_dc_rxe_route_fid(priv->dc->rxe, fid);
}

static ssize_t dc_route_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	unsigned int mode;
	int err;

	if (kstrtouint(buf, 0, &mode))
		return -EINVAL;
	err = wav500_dc_rxe_route(priv->dc->rxe, mode);
	return err ? err : count;
}
static DEVICE_ATTR_RW(dc_route);

/*
 * The verdict of dc_check in PAE mode: the CPU's side has not moved since
 * entry, the card took and returned exactly what "ann" told it of, and nothing
 * was released.
 */
static int dc_mix_check(struct wav500_dc *dc, char *buf)
{
	struct wav500_dc_stats *s = &dc->st;
	struct dc_pae_mark *m = &dc->pae_mark;
	u32 dqpc, bprc, txin, bad, told, ann, ret, card, drops;
	struct wav500_pae_eqm eq;
	const char *fail = NULL;
	unsigned long flags;
	int q, now, unacc;

	if (dc->pae == DC_PAE_ON || dc->pae == DC_PAE_ENTERING)
		return sysfs_emit(buf,
			"NOT CHECKED: mixed mode is on (flow 0, then off to dc_pae)\n");
	msleep(100);	/* for a late write or a late count */
	now = xrx500_cbm_free_count();
	q = dc_q32_occ(dc);
	drops = dc_q32_drops(dc) - dc->mix_qdrop;
	wav500_pae_eqm_read(&dc->paehw, &eq);

	spin_lock_irqsave(&dc->priv->tx_lock, flags);
	dc_ret_stray(dc, true);
	dc_tx_direct(dc);
	dqpc = dc_r(dc, DQM_DQPC);
	told = dc->dqpc_done;
	ann = s->pae_ann;
	ret = s->pae_ret;
	card = dc->card;
	bprc = dc_r(dc, DQM_BPRC) - dc->bprc_base;
	bad = s->ret_unknown + s->ret_near + s->ret_dup + s->ret_early +
	      s->leaked + s->hole_perm + s->hole_jump + s->ret_late +
	      s->pae_bad_ret;
	unacc = dc_mix_unaccounted(dc, now, max(q, 0));
	spin_unlock_irqrestore(&dc->priv->tx_lock, flags);
	txin = wav500_r32(dc->priv, DC_HIA_TXIN_CNT);

	if (READ_ONCE(dc->tx_off))
		fail = "transmit is stopped";
	else if (s->guard_bad)
		fail = "a guard is corrupted";
	else if (bad || s->ret_stray || s->ret_extra)
		fail = "a return did not check out";
	else if (s->pae_pause_fail)
		fail = "a pause failed";
	else if (!dc->mix_drained)
		fail = "the queue, the window and the card did not run empty";
	else if (told - m->dqpc != ann || card != ann - ret)
		fail = "the counts of announced and returned frames do not add up";
	else if (card || txin)
		fail = "not every announced frame has come back";
	else if (dqpc != told)
		fail = "frames left the queue that were never announced";
	else if (q)
		fail = "its queue is not empty or cannot be read";
	else if (bprc - m->bprc != ann)
		fail = "the port's count of returns is not what was announced";
	else if (dc->pae_redir)
		fail = "the egress port is not restored";
	else if (unacc < -DC_CHECK_SLACK || unacc > DC_CHECK_SLACK)
		fail = "the pool does not balance";

	return sysfs_emit(buf,
			  "CHECK MIX state=%s dqpc=+%u announced=%u returned=%u port_returns=+%u card=%u waiting=%u q32=%d txin=%u cpu_sent=%u pae_in=+%u pae_dicc=+%u q32_drop=+%u unaccounted=%d card_limit=%u card_max=%u pauses=%u pause_fail=%u zero=%u stray=%u bad=%u: %s%s\n",
			  dc_pae_name[dc->pae], dqpc - m->dqpc, ann, ret,
			  bprc - m->bprc, card, dqpc - told, q, txin,
			  s->mix_sent, eq.eqpc - m->eqpc, eq.dicc - m->dicc,
			  drops, unacc, dc->card_limit, s->pae_card_max,
			  s->pae_pauses, s->pae_pause_fail, s->ret_zero,
			  s->ret_stray, bad,
			  fail ? "FAIL: " : "PASS", fail ?: "");
}

static int dc_pae_check(struct wav500_dc *dc, char *buf)
{
	struct wav500_dc_stats *s = &dc->st;
	struct dc_pae_mark *m = &dc->pae_mark;
	u32 dqpc, bprc, txin, bad, told, ann, ret, card;
	const char *fail = NULL;
	unsigned long flags;

	if (dc->mix)
		return dc_mix_check(dc, buf);
	spin_lock_irqsave(&dc->priv->tx_lock, flags);
	dc_ret_stray(dc, true);
	if (dc->direct)
		dc_tx_direct(dc);
	dqpc = dc_r(dc, DQM_DQPC);
	told = dc->dqpc_done;
	ann = s->pae_ann;
	ret = s->pae_ret;
	card = dc->card;
	bprc = dc_r(dc, DQM_BPRC) - dc->bprc_base;
	bad = s->ret_unknown + s->ret_near + s->ret_dup + s->ret_early +
	      s->leaked + s->hole_perm + s->hole_jump + s->ret_late +
	      s->pae_bad_ret;
	spin_unlock_irqrestore(&dc->priv->tx_lock, flags);
	txin = wav500_r32(dc->priv, DC_HIA_TXIN_CNT);

	if (READ_ONCE(dc->tx_off))
		fail = "transmit is stopped";
	else if (s->guard_bad)
		fail = "a guard is corrupted";
	else if (bad || s->ret_stray || s->ret_extra)
		fail = "a return did not check out";
	else if (dc->out || dc->taken != m->taken ||
		 s->tx_announced != m->announced || s->tx_done != m->done)
		fail = "the CPU's transmit counts moved";
	else if (told - m->dqpc != ann || card != ann - ret)
		fail = "the counts of the packet engine's frames do not add up";
	else if (!dc->direct && bprc != m->bprc)
		fail = "a buffer was released at the port";
	else if (dqpc - told > DC_PORT_DESCS)
		fail = "more left the queue than was announced plus the port's slots: something reads the window";
	else if (txin)
		fail = "the card has not taken every announced frame (TX in is not 0)";
	else if (card)
		fail = "not every announced frame has come back";
	else if (dc->direct && bprc - m->bprc != ret)
		fail = "the port's count of returns is not what was recorded";
	else if (dc->pae_redir && dc->pae != DC_PAE_ON)
		fail = "the egress port is not restored";

	return sysfs_emit(buf,
			  "CHECK PAE state=%s frames_before=%u dqpc=+%u waiting=%u(window %u) cpu_announced=+%u cpu_returned=+%u pae_announced=%u pae_returned=%u card=%u card_max=%u port_returns=+%u txin=%u zero=%u stray=%u bad=%u: %s%s\n",
			  dc_pae_name[dc->pae], m->taken, dqpc - m->dqpc,
			  dqpc - told, DC_PORT_DESCS,
			  s->tx_announced - m->announced,
			  s->tx_done - m->done, ann, ret, card, s->pae_card_max,
			  bprc - m->bprc,
			  txin, s->ret_zero, s->ret_stray, bad,
			  fail ? "FAIL: " : "PASS", fail ?: "");
}

/* ---- probe79, dc_auto: up by itself once the radio runs ---- */

/*
 * What the trial scripts did by hand: "pae on", "pae mix", "flow all",
 * "route 1", "leave 1", dc_l2 "auto 1". No station is needed. Nothing is
 * brought back once lost: the file says so, and whoever watches it reboots
 * into the normal driver.
 */
#define DC_AUTO_PERIOD		HZ
#define DC_AUTO_WAIT_MAX	90	/* periods for the preconditions */
#define DC_AUTO_CALM		3	/* checks in a row with the pool idle */
#define DC_AUTO_BUSY		128	/* pool buffers held: then it waits */
#define DC_AUTO_ROUTE_TRIES	30	/* periods after "up" */

enum { DC_AUTO_OFF, DC_AUTO_WAIT, DC_AUTO_UP, DC_AUTO_FAILED, DC_AUTO_LOST };
static const char *const dc_auto_name[] = {
	"off", "wait", "up", "failed", "lost"
};

/* one slot enters at a time: the pool is measured for both */
static DEFINE_MUTEX(dc_auto_mutex);

static u32 dc_auto_stations(struct wav500_priv *priv)
{
	unsigned long flags;
	u32 n = 0;
	int i;

	spin_lock_irqsave(&priv->sta_lock, flags);
	for (i = 0; i < WAV500_MAX_STAS; i++)
		n += priv->stas[i].used;
	spin_unlock_irqrestore(&priv->sta_lock, flags);
	return n;
}

static bool dc_auto_ap_started(struct wav500_priv *priv)
{
	int v;

	for (v = 0; v < WAV500_MAX_VAPS; v++) {
		struct wav500_vif *vif = READ_ONCE(priv->vifs[v]);

		/* or a client that is connected: it sends through DC too */
		if (vif && (READ_ONCE(vif->ap_started) || wav500_sta_is_up(vif)))
			return true;
	}
	return false;
}

/* ends when the upload does, so it is no reason to give up */
static const char dc_auto_uploads[] = "uploads wait in the buffer pool";

/* what has to hold before the mode is entered; NULL: go on */
static const char *dc_auto_blocked(struct wav500_dc *dc)
{
	struct wav500_priv *priv = dc->priv;
	int held;

	if (!dc->handed || !dc->running || !dc->ready || dc->halted ||
	    !READ_ONCE(priv->fw_ready) || !priv->tx_ring.doorbell_off ||
	    !dc_auto_ap_started(priv)) {
		dc->auto_calm = 0;
		return "the radio or its access point is not up";
	}
	/*
	 * The pool watch counts from the free buffers at entry: if the wired
	 * side holds many just then, their return would look like buffers
	 * freed twice.
	 */
	held = dc->free_base - xrx500_cbm_free_count() - dc_peer_held(dc, true);
	if (held > DC_AUTO_BUSY) {
		dc->auto_calm = 0;
		held -= max(gswip_xrx500_cbm_wan_waiting(), 0);
		return held > DC_AUTO_BUSY ? "the buffer pool is busy" :
					     dc_auto_uploads;
	}
	if (++dc->auto_calm < DC_AUTO_CALM)
		return "the buffer pool has to stay idle";
	return NULL;
}

static const char *dc_auto_enter(struct wav500_dc *dc)
{
	const char *why = NULL;

	mutex_lock(&dc->arm_lock);
	if (dc->stopping) {
		why = "the radio stops";
	} else {
		dc->auto_entering = true;
		if (dc_pae_on(dc)) {
			why = "pae on refused (dmesg)";
		} else {
			dc->by_auto = true;
			if (dc_mix_on(dc))
				why = "pae mix refused (dmesg)";
		}
		dc->auto_entering = false;
	}
	mutex_unlock(&dc->arm_lock);
	return why;
}

/* NULL: mixed mode still announces and nothing has stopped it */
static const char *dc_auto_lost(struct wav500_dc *dc)
{
	const char *why = READ_ONCE(dc->tx_off);

	if (why)
		return why;
	if (dc->rtn_off)
		return "no more buffer releases";
	if (dc->halted || !READ_ONCE(dc->priv->fw_ready))
		return "the firmware of the card is gone";
	if (READ_ONCE(dc->pae) != DC_PAE_ON)
		return dc->pae_why ?: "PAE mode is off";
	if (READ_ONCE(dc->mix_drain))
		return "mixed mode was turned off";
	if (!READ_ONCE(dc->pae_run_on))
		return dc->pae_run_end ?: "the announce timer stopped";
	return NULL;
}

/*
 * Of short frames the card fills the rest with parts of others, and only the
 * processor cuts that off. 0: the switch has no rule for them.
 *
 * The switch counts the IP packet alone, and the card fills it up to 50 bytes.
 * TCP acknowledgements with timestamps have 52 and stay in hardware, those
 * without (40) do not.
 */
#define DC_SHORT_MAX		49
#define DC_SHORT_TRIES		3

static ushort dc_short = DC_SHORT_MAX;
module_param(dc_short, ushort, 0644);
MODULE_PARM_DESC(dc_short,
		 "received frames of up to so many bytes, as the switch counts them, go to the processor (0: none, taken over within a second)");

/* a few tries for every value: a refusal is no failure of DirectConnect */
static void dc_auto_short(struct wav500_dc *dc)
{
	u16 max = READ_ONCE(dc_short);

	if (max != dc->auto_short) {
		dc->auto_short = max;
		dc->short_tries = DC_SHORT_TRIES;
	}
	if (!dc->short_tries)
		return;
	dc->short_tries--;
	if (!wav500_dc_rxe_short(dc->rxe, max))
		dc->short_tries = 0;
}

/* the uploads' rules: refused while port 2's are not there yet */
static void dc_auto_try_route(struct wav500_dc *dc)
{
	if (!dc->auto_route && !dc->net_why &&
	    !wav500_dc_rxe_route(dc->rxe, 1))
		dc->auto_route = true;
}

/*
 * VLANs or another network on a cable port came or went. The uploads' rules and the routed
 * downloads are taken out or allowed again here; dc_flow_add and the table
 * entries of dc_l2 check by themselves.
 */
static void dc_auto_net(struct wav500_dc *dc)
{
	const char *why = wav500_dc_net_why();

	if (why && dc->auto_route && !wav500_dc_rxe_route(dc->rxe, 0))
		dc->auto_route = false;
	if (why == dc->net_why)
		return;
	dc->net_why = why;
	if (why) {
		wav500_dc_flow_flush_all(dc->priv);
		dc_plog(dc, "auto: hardware forwarding off: %s", why);
	} else {
		/* the uploads' rules are tried again */
		dc->auto_tries = 0;
		dc_plog(dc, "auto: hardware forwarding allowed again");
	}
}

static void dc_auto_work(struct work_struct *w)
{
	struct wav500_dc *dc = container_of(to_delayed_work(w),
					    struct wav500_dc, auto_work);
	const char *why;

	if (dc->stopping)
		return;
	switch (dc->auto_state) {
	case DC_AUTO_WAIT:
		why = READ_ONCE(dc->tx_off) ?: dc_auto_blocked(dc);
		if (why) {
			dc->auto_why = why;
			if (why == dc_auto_uploads)
				dc->auto_tries = 0;
			/*
			 * Without an access point it just waits: a scan alone
			 * also starts the radio.
			 */
			if (!dc->tx_off &&
			    (!dc_auto_ap_started(dc->priv) ||
			     ++dc->auto_tries < DC_AUTO_WAIT_MAX))
				break;
			goto failed;
		}
		if (dc_card_age && !dc->age_asked) {
			int err = wav500_umi_set_held_max(dc->priv, dc_card_age,
							  DC_AGE_SLACK);

			/* then the pool is looked at once more */
			if (err == -EAGAIN && ++dc->auto_tries < DC_AUTO_WAIT_MAX)
				break;
			dc->age_asked = true;
			dc->auto_tries = 0;
			dc->aged = !err;
			if (err)
				dc_plog(dc, "auto: the firmware keeps its own limit of frames: %d",
					err);
			break;
		}
		mutex_lock(&dc_auto_mutex);
		why = dc_auto_enter(dc);
		mutex_unlock(&dc_auto_mutex);
		if (why) {
			dc->auto_why = why;
			goto failed;
		}
		/* without these two the CPU carries the traffic: no failure */
		dc->auto_flow = !wav500_dc_flow_all(dc->priv);
		dc_auto_net(dc);
		dc_auto_try_route(dc);
		dc_auto_short(dc);
		wav500_dc_l2_auto(dc->priv);
		dc->auto_why = NULL;
		dc->auto_tries = 0;
		dc->auto_up_at = jiffies;
		dc->auto_sta_at_up = dc_auto_stations(dc->priv);
		WRITE_ONCE(dc->auto_state, DC_AUTO_UP);
		dc_plog(dc, "auto: up after %u ms, %u station(s), flow %d, route %d",
			jiffies_to_msecs(dc->auto_up_at - dc->auto_since),
			dc->auto_sta_at_up, dc->auto_flow, dc->auto_route);
		break;
	case DC_AUTO_UP:
		why = dc_auto_lost(dc);
		if (why) {
			dc->auto_why = why;
			WRITE_ONCE(dc->auto_state, DC_AUTO_LOST);
			dc_plog(dc, "auto: lost: %s", why);
			return;
		}
		dc_auto_net(dc);
		if (dc->auto_tries < DC_AUTO_ROUTE_TRIES) {
			dc->auto_tries++;
			dc_auto_try_route(dc);
		}
		dc_auto_short(dc);
		break;
	default:
		return;
	}
	schedule_delayed_work(&dc->auto_work, DC_AUTO_PERIOD);
	return;
failed:
	WRITE_ONCE(dc->auto_state, DC_AUTO_FAILED);
	dc_plog(dc, "auto: failed: %s", dc->auto_why);
}

static ssize_t dc_auto_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	struct wav500_dc *dc = priv->dc;
	u8 state = READ_ONCE(dc->auto_state);
	const char *why = READ_ONCE(dc->auto_why);

	/* one word a value: a script splits this at spaces; why is last */
	return sysfs_emit(buf,
			  "auto state=%s flow=%d route=%d sta_at_up=%u up_after_ms=%u cpu_only=%d learned=%d card_limit=%u card_full=%u skipped=%u aged=%d wide=%d wides=%u why=%s\n",
			  dc_auto_name[state], dc->auto_flow, dc->auto_route,
			  dc->auto_sta_at_up,
			  dc->auto_up_at ?
				jiffies_to_msecs(dc->auto_up_at - dc->auto_since) : 0,
			  dc->cpu_only, READ_ONCE(dc->learned), dc->card_limit,
			  dc->st.card_full, READ_ONCE(dc->skip_run), dc->aged,
			  READ_ONCE(dc->wide), READ_ONCE(dc->st.card_wide),
			  why ?: "-");
}
static DEVICE_ATTR_RO(dc_auto);

/* ---- setup and teardown ---- */

/* Called instead of unmasking the data ring interrupts. */
void wav500_dc_start(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;

	wav500_irq_mask_set(priv, wav500_dc_irq_mask(priv));
	if (dc->running || dc->stopping || !dc->handed)
		return;
	dc->running = true;
	hrtimer_start(&dc->timer, ms_to_ktime(1), HRTIMER_MODE_REL_SOFT);
	schedule_delayed_work(&dc->work, HZ);
	dc_log(dc);
	if (dc_auto && dc->auto_state == DC_AUTO_OFF) {
		dc->auto_since = jiffies;
		dc->auto_state = DC_AUTO_WAIT;
		schedule_delayed_work(&dc->auto_work, DC_AUTO_PERIOD);
	}
}

/* The radio goes away (unbind, failed start). Nothing is reclaimed: segments
 * still out stay allocated until the SoC is reset. May be called more than once.
 */
void wav500_dc_stop(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;
	unsigned long flags;

	/* the other slot counts this one's frames no more, nor waits for it */
	dc_peer_hold(dc, 0);
	dc_peer_register(dc, false);
	/* also when the ring never reached the card and nothing else is done */
	wav500_dc_umt_kill(dc->hw->slot, "radio stopped");
	mutex_lock(&dc->arm_lock);
	if (dc->stopping || (!dc->handed && !dc->running)) {
		mutex_unlock(&dc->arm_lock);
		return;
	}
	dc->stopping = true;
	mutex_unlock(&dc->arm_lock);
	/* it sees "stopping"; after this it brings nothing up any more */
	cancel_delayed_work_sync(&dc->auto_work);
	/* no bridged entry may outlive the path they lead into */
	wav500_dc_l2_destroy(priv);
	/* no more flows for this radio; its session goes now */
	wav500_dc_flow_stop(priv);
	cancel_work_sync(&dc->cpu_work);

	if (dc->running) {
		hrtimer_cancel(&dc->timer);
		hrtimer_cancel(&dc->ann_timer);
		hrtimer_cancel(&dc->pae_timer);	/* "stopping": it has no more to do */
		dc->pae_run_on = false;
		cancel_delayed_work_sync(&dc->work);
		dc->running = false;
	}
	spin_lock_irqsave(&priv->tx_lock, flags);
	WRITE_ONCE(dc->arm_left, 0);
	dc_break(dc, "radio stopped");
	dc_port_stop(dc);
	spin_unlock_irqrestore(&priv->tx_lock, flags);
	wav500_dc_rxe_stop(dc->rxe);
	if (dc->handed) {
		pci_clear_master(priv->pdev);
		dev_warn(&priv->pdev->dev,
			 "DC6: stopped; %u segments stay allocated until reboot (free %d, at start %d)\n",
			 dc->out, xrx500_cbm_free_count(), dc->free_base);
	}
}

static void dc_free(struct wav500_dc *dc)
{
	struct device *dev = &dc->priv->pdev->dev;
	int i;

	if (dc->block && !dc->ring_stuck)
		dma_free_coherent(dev, DC_BLOCK_BYTES, dc->block, dc->block_dma);
	dc->block = NULL;
	for (i = 0; i < dc->tail_cnt; i++)
		dma_unmap_page(dev, dc->tail_dma[i], DC_TAIL_BYTES,
			       DMA_BIDIRECTIONAL);
	dc->tail_cnt = 0;
}

/* Setup's register accesses, each logged before it is made */
static u32 dc_port_rd(struct wav500_dc *dc, void __iomem *regs, u32 off,
		      const char *name)
{
	u32 v;

	dc_step(dc, "read port%u %s (+0x%03x)", dc->hw->port, name, off);
	v = __raw_readl(regs + off);
	dc_plog(dc, "   = 0x%08x", v);
	return v;
}

static void dc_port_wr(struct wav500_dc *dc, u32 off, u32 val, const char *name)
{
	dc_step(dc, "write port%u %s (+0x%03x) = 0x%08x", dc->hw->port, name,
		off, val);
	dc_w(dc, off, val);
	wmb();
}

/* The standard pool: a buffer's number in it is what the free list holds */
static int dc_find_pool(struct wav500_dc *dc, struct device_node *np)
{
	struct device_node *rnp = NULL;
	struct reserved_mem *rmem = NULL;
	int idx = of_property_match_string(np, "memory-region-names",
					   "std-pool");

	if (idx >= 0)
		rnp = of_parse_phandle(np, "memory-region", idx);
	if (rnp)
		rmem = of_reserved_mem_lookup(rnp);
	of_node_put(rnp);
	if (!rmem || !rmem->size || !g_cbm_fsqm_base[0]) {
		dc_plog(dc, "buffer pool or its free list not found");
		return -ENODEV;
	}
	dc->fsqm = g_cbm_fsqm_base[0];
	dc->pool = rmem->base;
	dc->pool_size = rmem->size;
	dc->seg_map = devm_kcalloc(&dc->priv->pdev->dev,
				   DIV_ROUND_UP(rmem->size, DC_SEG_BYTES),
				   sizeof(*dc->seg_map), GFP_KERNEL);
	if (!dc->seg_map)
		return -ENOMEM;
	return 0;
}

/*
 * Claim the slot's dequeue port, queue and endpoint and wire port and queue. The
 * endpoint stays on the drop queue until dc_port_arm is written. Nothing is
 * written before every check has passed.
 */
static int dc_port_setup(struct wav500_dc *dc)
{
	struct wav500_dp_ring *ring = &dc->priv->rx_ring;
	struct device *dev = &dc->priv->pdev->dev;
	u32 qtht[5], cfg, irnen, dqpc, dptr, bprc, brptr, i;
	struct device_node *np;
	struct resource res;
	void __iomem *regs;
	phys_addr_t window;
	int idx, ret, free;

	/* the port number sits in bits 22:16 */
	BUILD_BUG_ON(DC_PORT_CFG(0) & DQM_CFG_DQBPEN);

	if (dc_port_used[dc->hw->slot - 1]) {
		dc_plog(dc, "port %u was set up once since boot, reboot first",
			dc->hw->port);
		return -EBUSY;
	}
	if (!g_cbm_dqm_base || !g_cbm_qidt_base || !g_cbm_tmu_base) {
		dc_plog(dc, "buffer manager not ready");
		return -ENODEV;
	}
	/* The card is given physical addresses inside the buffer pool, which
	 * has no struct page to map. Require that for this device a physical
	 * address is the bus address.
	 */
	if ((u64)ring->rx_dmas[0] != (u64)page_to_phys(ring->rx_pages[0])) {
		dc_plog(dc, "bus address %pad of an RX page is not its physical address",
			&ring->rx_dmas[0]);
		return -EINVAL;
	}

	np = of_find_compatible_node(NULL, NULL, "lantiq,xrx500-cbm");
	if (!np)
		return -ENODEV;
	idx = of_property_match_string(np, "reg-names", "dqm");
	ret = idx < 0 ? idx : of_address_to_resource(np, idx, &res);
	if (!ret)
		ret = dc_find_pool(dc, np);
	of_node_put(np);
	if (ret)
		return ret;
	if (resource_size(&res) < DQM_WINDOW_BYTES)
		return -EINVAL;
	window = res.start + DQM_PORT_OFF(dc->hw->port) + DQM_DESC(0, 0);

	regs = g_cbm_dqm_base + DQM_PORT_OFF(dc->hw->port);
	cfg = dc_port_rd(dc, regs, DQM_CFG, "cfg");
	irnen = dc_port_rd(dc, regs, DQM_IRNEN, "irnen");
	if (cfg || irnen) {
		dc_plog(dc, "port %u is in use", dc->hw->port);
		return -EBUSY;
	}
	dc_step(dc, "read QIDT endpoint %u, 256 words", dc->hw->ep);
	if (!dc_qidt_all(dc, DC_QIDT_DROP)) {
		dc_plog(dc, "endpoint %u is in use", dc->hw->ep);
		return -EBUSY;
	}
	ret = dc_tmu_queue_read(dc, qtht);
	if (ret)
		return ret;
	if (qtht[0] & TMU_QTHT0_QE_EN) {
		dc_plog(dc, "queue %u is in use", dc->hw->qid);
		return -EBUSY;
	}
	/*
	 * probe78, a port never touched: nothing may be queued for it and the
	 * queue has to hold what the manager leaves in one at boot
	 */
	if (dc->hw->slot != 1 &&
	    (qtht[0] & ~TMU_QTHT0_QE_EN) != DC_QTHT0_BOOT) {
		dc_plog(dc, "queue %u threshold word %08x, at boot %08x expected: not used",
			dc->hw->qid, qtht[0], DC_QTHT0_BOOT);
		return -EIO;
	}
	dc_step(dc, "xrx500_cbm_free_count");
	free = xrx500_cbm_free_count();
	dc_plog(dc, "   = %d free segments", free);
	if (free <= 0)
		return -ENODEV;

	/* the card reads the descriptor window over PCIe */
	dc->soc2dev_dma = dma_map_resource(dev, window, DQM_DESC_BYTES,
					   DMA_BIDIRECTIONAL, 0);
	if (dma_mapping_error(dev, dc->soc2dev_dma))
		return -EIO;
	if ((u64)dc->soc2dev_dma != (u64)window) {
		dc_plog(dc, "bus address %pad of the window is not its physical address",
			&dc->soc2dev_dma);
		return -EINVAL;
	}

	if (dc->direct) {
		/* the card writes the return registers over PCIe */
		window = res.start + DQM_PORT_OFF(dc->hw->port) + DQM_PTR_RTN(0);
		dc->rtn_dma = dma_map_resource(dev, window, DC_PORT_DESCS * 4,
					       DMA_BIDIRECTIONAL, 0);
		if (dma_mapping_error(dev, dc->rtn_dma))
			return -EIO;
		if ((u64)dc->rtn_dma != (u64)window) {
			dc_plog(dc, "bus address %pad of the return registers is not their physical address",
				&dc->rtn_dma);
			return -EINVAL;
		}
	}

	/* From here on the port is ours, and there is no second try. */
	dc_port_used[dc->hw->slot - 1] = true;
	dc->port = regs;
	dc_port_wr(dc, DQM_CFG, 0, "cfg");
	dc_port_wr(dc, DQM_IRNEN, 0, "irnen");
	dc_port_wr(dc, DQM_DPTR, DC_PORT_DESCS - 1, "dptr"); /* descriptors - 1 */
	dc_port_wr(dc, DQM_BRPTR, 0, "brptr");
	dc_port_wr(dc, DQM_DQPC, 0, "dqpc");
	dc_port_wr(dc, DQM_BPRC, 0, "bprc");
	/* the only access to the descriptor window: zeros, with the port off */
	dc_step(dc, "write port%u descriptor window, 128 words of 0, cfg 0",
		dc->hw->port);
	for (i = 0; i < DC_PORT_DESCS * 4; i++)
		__raw_writel(0, regs + DQM_DESC(0, i));
	wmb();
	dc_port_wr(dc, DQM_CFG, DC_PORT_CFG(dc->hw->port), "cfg");

	ret = dc_path_add(dc);
	if (ret) {
		dc_break(dc, "the queue could not be wired to its port");
		dc_port_stop(dc);
		return ret;
	}

	cfg = dc_port_rd(dc, regs, DQM_CFG, "cfg");
	dqpc = dc_port_rd(dc, regs, DQM_DQPC, "dqpc");
	dptr = dc_port_rd(dc, regs, DQM_DPTR, "dptr");
	bprc = dc_port_rd(dc, regs, DQM_BPRC, "bprc");
	brptr = dc_port_rd(dc, regs, DQM_BRPTR, "brptr");
	/* dptr: 31 descriptors enabled, next one to fill is slot 0 */
	if (cfg != DC_PORT_CFG(dc->hw->port) || dptr != DC_PORT_DESCS - 1 ||
	    dqpc || bprc ||
	    (brptr & DQM_BRPTR_MASK)) {
		dc_break(dc, "the port is not in the expected state after setup");
		dc_port_stop(dc);
		return -EIO;
	}
	dc->dqpc_done = dqpc;
	dc->bprc_base = bprc;
	dc->brptr_base = brptr;
	dc->free_base = xrx500_cbm_free_count() + dc_peer_held(dc, true);
	dc->free_now = dc->free_base;
	dc->free_min = dc->free_base;
	WRITE_ONCE(dc->ready, true);
	dc_peer_register(dc, true);
	dc_plog(dc, "port %u ready, queue %u, endpoint %u closed, cfg 0x%08x, window %pad, free segments %d",
		dc->hw->port, dc->hw->qid, dc->hw->ep, cfg, &dc->soc2dev_dma,
		dc->free_base);
	dc_plog(dc, "pool 0x%08x + 0x%x, free list OFSQ 0x%08x", dc->pool,
		dc->pool_size, __raw_readl(dc->fsqm + DC_FSQM_OFSQ));
	return 0;
}

/* Allocate the rings and guards and claim the port. Runs after the RD pool has
 * its buffers and before DATA_PATH_INIT, so the port is configured before the
 * card learns where its window is.
 */
int wav500_dc_setup(struct wav500_priv *priv)
{
	struct wav500_dc *dc = priv->dc;
	struct wav500_dp_ring *ring = &priv->rx_ring;
	struct device *dev = &priv->pdev->dev;
	u32 rds = wav500_r32(priv, 0xc0), i;
	int ret = -ENOMEM;

	/* a second start would hand out new rings while the old ones are live */
	if (dc->handed || dc->stopping) {
		dev_err(dev, "DC6: started once already, reboot first\n");
		return -EBUSY;
	}

	/* A dev2soc entry needs a free RD, so RDs <= entries cannot overrun. */
	if (!rds || rds > DC_ENTRIES || !ring->rx_paged || ring->buf_count != rds) {
		dev_err(dev, "DC6: unexpected RD pool (fw %u, ours %u), not starting\n",
			rds, ring->buf_count);
		return -EINVAL;
	}

	dc->block = dma_alloc_coherent(dev, DC_BLOCK_BYTES, &dc->block_dma, GFP_KERNEL);
	if (!dc->block)
		return -ENOMEM;

	/* The firmware reaches soc2dev_ret through a 64 KiB page window. */
	if ((lower_32_bits(dc->block_dma + DC_TXOUT_OFF) & 0xffff) +
	    DC_TXOUT_BYTES > 0x10000 || (dc->block_dma & 0xfff)) {
		dev_err(dev, "DC6: ring block %pad badly aligned\n", &dc->block_dma);
		ret = -EINVAL;
		goto fail;
	}

	for (i = 0; i < DC_BLOCK_BYTES / 4; i++)
		((u32 *)dc->block)[i] = DC_GUARD_WORD;
	dc->txout = (u32 *)(dc->block + DC_TXOUT_OFF);
	dc->rxout = (u32 *)(dc->block + DC_RXOUT_OFF);
	/* direct returns: the whole area stays a guard */
	if (!dc->direct)
		memset32(dc->txout, DC_RET_EMPTY, dc->ret_n);
	memset(dc->rxout, 0, DC_RXOUT_BYTES);

	for (i = 0; i < ring->buf_count; i++) {
		memset32(page_address(ring->rx_pages[i]) + WAV500_RX_BUF_SIZE,
			 DC_TAIL_WORD, DC_TAIL_BYTES / 4);
		dc->tail_dma[i] = dma_map_page(dev, ring->rx_pages[i],
					       WAV500_RX_BUF_SIZE, DC_TAIL_BYTES,
					       DMA_BIDIRECTIONAL);
		if (dma_mapping_error(dev, dc->tail_dma[i])) {
			ret = -ENOMEM;
			goto fail;
		}
		dc->tail_cnt = i + 1;
	}

	ret = dc_port_setup(dc);
	if (ret)
		goto fail;
	/* The DMA channel is on before the card learns the ring. */
	ret = wav500_dc_rxe_setup(priv, dc->rxout,
				  dc->block_dma + DC_RXOUT_OFF, DC_ENTRIES,
				  &dc->rxe, &dc->ring_stuck);
	if (ret) {
		dc_break(dc, "receive path not set up");
		dc_port_stop(dc);
		dc_peer_register(dc, false);
		goto fail;
	}
	return 0;

fail:
	dc_free(dc);
	return ret;
}

/* Turn the SW mode message into the stock HW_MODE0 one. The management rings
 * (0x20..0x2f) are common to all modes and stay as they are.
 */
void wav500_dc_init_msg(struct wav500_priv *priv, u8 *req)
{
	struct wav500_dc *dc = priv->dc;
	dma_addr_t txout = dc->direct ? dc->rtn_dma :
					dc->block_dma + DC_TXOUT_OFF;
	dma_addr_t rxout = dc->block_dma + DC_RXOUT_OFF;

	put_unaligned_le32(lower_32_bits(dc->soc2dev_dma), &req[0x00]);
	put_unaligned_le32(DQM_DESC_BYTES, &req[0x04]);
	put_unaligned_le32(lower_32_bits(txout), &req[0x08]);
	put_unaligned_le32(dc->ret_n * 4, &req[0x0c]);
	put_unaligned_le32(0, &req[0x10]);
	put_unaligned_le32(0, &req[0x14]);
	put_unaligned_le32(lower_32_bits(rxout), &req[0x18]);
	put_unaligned_le32(DC_RXOUT_BYTES, &req[0x1c]);
	req[0x40] = 1;		/* DATA_PATH_MODE_DC_MODE_0 */

	/* From here on the card owns these addresses. */
	dc->handed = true;
	dc->handed_at = jiffies;
	__module_get(THIS_MODULE);

	dev_info(&priv->pdev->dev,
		 "DC6: rings soc2dev=%pad ret=%pad dev2soc=%pad in block %pad+0x%x; doorbells tx=0x%x/0x%x/0x%x rx=0x%x/0x%x/0x%x\n",
		 &dc->soc2dev_dma, &txout, &rxout, &dc->block_dma, DC_BLOCK_BYTES,
		 priv->tx_ring.doorbell_off, priv->tx_ring.int_clear_off,
		 priv->tx_ring.get_hds_off, priv->rx_ring.doorbell_off,
		 priv->rx_ring.int_clear_off, priv->rx_ring.get_hds_off);
	dev_info(&priv->pdev->dev,
		 "DC6: returns go to %s, %pad, %u entries (slot %u: port %u, queue %u)\n",
		 dc->direct ? "the port's return registers (CPU does not check)" :
			      "a DRAM ring the CPU checks",
		 &txout, dc->ret_n, dc->hw->slot, dc->hw->port, dc->hw->qid);
	dev_info(&priv->pdev->dev,
		 "DC6: module pinned, rmmod is refused until reboot\n");
}

int wav500_dc_create(struct wav500_priv *priv, int slot)
{
	struct device *dev = &priv->pdev->dev;
	struct wav500_dc *dc;
	u32 i;

	dc = devm_kzalloc(dev, sizeof(*dc), GFP_KERNEL);
	if (!dc)
		return -ENOMEM;
	dc->hw = &wav500_dc_hws[slot];
	if (wav500_dc_flow_create(priv, dc->hw->ep) ||
	    wav500_dc_l2_create(priv, dc->hw->ep))
		return -ENOMEM;
	INIT_WORK(&dc->cpu_work, dc_cpu_work);
	INIT_DELAYED_WORK(&dc->auto_work, dc_auto_work);
	if (dc_auto) {
		/* what mixed mode and a daily use of it need */
		dc_ret_direct = true;
		dc_leave = true;
		dc_port_any = true;
		dc_rtn_strict = false;
	}
	for (i = 0; i < DC_CAP_MAX; i++)
		dc->free_q[i] = i;
	dc->free_w = DC_CAP_MAX;
	/* fifo indices wrap with the u32 counters; queue 32 holds them all */
	BUILD_BUG_ON(DC_CAP_MAX & (DC_CAP_MAX - 1));
	BUILD_BUG_ON(DC_CAP_MAX > DC_QUEUE_UNITS * 8);
	BUILD_BUG_ON(2 * DC_CAP_MAX > DC_ENTRIES);
	dc->priv = priv;
	dc->budget = dc_budget;
	dc->direct = dc_ret_direct;
	dc->ret_n = dc->direct ? DC_PORT_DESCS :
		    clamp_t(u32, round_down(dc_ret_entries, 2), DC_PORT_DESCS,
			    DC_ENTRIES);
	dc->cap = clamp_t(u32, dc_cap, 1, dc_cap_limit(dc));
	dc->cap_hi = dc->cap;
	hrtimer_setup(&dc->ann_timer, dc_ann_tick, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_SOFT);
	dc->irq_window = jiffies;
	mutex_init(&dc->arm_lock);
	spin_lock_init(&dc->ep_lock);
	dc->paehw.port = dc->hw->ep;
	dc->card_limit = DC_PORT_DESCS;
	dc->card_norm = DC_PORT_DESCS;
	dc->wide_log_at = jiffies;
	hrtimer_setup(&dc->timer, dc_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);
	hrtimer_setup(&dc->pae_timer, dc_pae_tick, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_SOFT);
	INIT_DELAYED_WORK(&dc->work, dc_work);
	priv->dc = dc;
	dev_info(dev, "DC6: stage 6 DirectConnect trial on this radio, slot %u, cap %u, budget %u, returns %s\n",
		 dc->hw->slot, dc->cap, dc->budget,
		 dc->direct ? "direct" : "checked");
	return 0;
}

/*
 * probe78, dc_look2 (the first slot of a two slot boot): what the second slot
 * will use, before anything of it is. Read only: queue 38 and port 24 in the
 * traffic manager, endpoint 9 in the queue index table, and the switch side.
 * Nothing of the buffer manager's port 24, of UMT unit 1 or of DMA channel 8
 * is touched.
 */
static ssize_t dc_look2_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	const struct wav500_dc_hw *o = &wav500_dc_hws[1];
	struct wav500_dc *dc = priv->dc;
	u32 oct[3], qdc[4], ept[2], epd[4], qtht[5];
	u32 sel, cls, first = 0, other = 0, val;
	int n = 0;

	mutex_lock(&dc->arm_lock);
	if (!READ_ONCE(dc->ready) || dc->halted || dc->stopping) {
		n = sysfs_emit(buf, "look2: this radio is not running\n");
		goto out;
	}
	if (dc_tmu_xfer(dc, &dc_t_qtht, dc_t_qtht.rcmd | o->qid, NULL, qtht) ||
	    dc_tmu_xfer(dc, &dc_t_qoct, dc_t_qoct.rcmd | o->qid, NULL, oct) ||
	    dc_tmu_xfer(dc, &dc_t_qdct, dc_t_qdct.rcmd | o->qid, NULL, qdc) ||
	    dc_tmu_xfer(dc, &dc_t_eptt, dc_t_eptt.rcmd | o->port, NULL, ept) ||
	    dc_tmu_xfer(dc, &dc_t_epdt, dc_t_epdt.rcmd | o->port, NULL, epd)) {
		n = sysfs_emit(buf, "look2: a traffic manager read timed out\n");
		goto out;
	}
	n += sysfs_emit_at(buf, n,
			   "look2 queue%u QTHT=%08x %08x %08x %08x %08x occ=%u drop=%u/%u/%u/%u\n",
			   o->qid, qtht[0], qtht[1], qtht[2], qtht[3], qtht[4],
			   oct[1] & TMU_QOCT1_QOCC_MASK, qdc[0], qdc[1],
			   qdc[2], qdc[3]);
	n += sysfs_emit_at(buf, n,
			   "look2 port%u EPTT=%08x %08x EPDT=%08x %08x %08x %08x\n",
			   o->port, ept[0], ept[1], epd[0], epd[1], epd[2],
			   epd[3]);
	for (sel = 0; sel < DC_QIDT_SELS; sel++) {
		for (cls = 0; cls < 4; cls++) {
			val = __raw_readl(g_cbm_qidt_base +
					  (sel << 8 | o->ep << 4) + cls * 4);
			if (!sel && !cls)
				first = val;
			if (val != DC_QIDT_DROP)
				other++;
		}
	}
	n += sysfs_emit_at(buf, n,
			   "look2 qidt ep%u first=%08x not_drop=%u of %u\n",
			   o->ep, first, other, DC_QIDT_SELS * 4);
	n += wav500_dc_rxe_look2(dc->rxe, buf + n, PAGE_SIZE - n);
out:
	mutex_unlock(&dc->arm_lock);
	return n;
}
static DEVICE_ATTR_RO(dc_look2);

/* set by the probe of a two slot boot */
bool wav500_dc_two;

static bool dc_has_look2(const struct wav500_dc *dc)
{
	return wav500_dc_two && dc->hw->slot == 1;
}

void wav500_dc_register_sysfs(struct wav500_priv *priv)
{
	if (!priv->dc)
		return;
	if (dc_has_look2(priv->dc) &&
	    device_create_file(&priv->pdev->dev, &dev_attr_dc_look2))
		dev_warn(&priv->pdev->dev, "DC6: dc_look2 file missing\n");
	if (device_create_file(&priv->pdev->dev, &dev_attr_dc_stats) ||
	    device_create_file(&priv->pdev->dev, &dev_attr_dc_port_arm) ||
	    device_create_file(&priv->pdev->dev, &dev_attr_dc_check) ||
	    (priv->dc->hw->umt &&
	     device_create_file(&priv->pdev->dev, &dev_attr_dc_umt)) ||
	    device_create_file(&priv->pdev->dev, &dev_attr_dc_pae) ||
	    device_create_file(&priv->pdev->dev, &dev_attr_dc_pae_desc) ||
	    device_create_file(&priv->pdev->dev, &dev_attr_dc_route))
		dev_warn(&priv->pdev->dev, "DC6: sysfs files missing\n");
	if (dc_auto && device_create_file(&priv->pdev->dev, &dev_attr_dc_auto))
		dev_warn(&priv->pdev->dev, "DC6: dc_auto file missing\n");
	wav500_dc_flow_register_sysfs(priv);
	wav500_dc_l2_register_sysfs(priv);
}

void wav500_dc_unregister_sysfs(struct wav500_priv *priv)
{
	if (!priv->dc)
		return;
	wav500_dc_l2_unregister_sysfs(priv);
	wav500_dc_flow_unregister_sysfs(priv);
	if (dc_has_look2(priv->dc))
		device_remove_file(&priv->pdev->dev, &dev_attr_dc_look2);
	if (dc_auto)
		device_remove_file(&priv->pdev->dev, &dev_attr_dc_auto);
	device_remove_file(&priv->pdev->dev, &dev_attr_dc_route);
	device_remove_file(&priv->pdev->dev, &dev_attr_dc_pae_desc);
	device_remove_file(&priv->pdev->dev, &dev_attr_dc_pae);
	if (priv->dc->hw->umt)
		device_remove_file(&priv->pdev->dev, &dev_attr_dc_umt);
	device_remove_file(&priv->pdev->dev, &dev_attr_dc_check);
	device_remove_file(&priv->pdev->dev, &dev_attr_dc_port_arm);
	device_remove_file(&priv->pdev->dev, &dev_attr_dc_stats);
}
