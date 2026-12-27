// SPDX-License-Identifier: GPL-2.0-only
/*
 * DirectConnect, stage 5-4: UMT unit 0 of the copy engine (MCPY) tells the
 * card how many dev2soc entries DMA1TX channel 7 has finished ("MSG0"),
 * where stage 5-3 had the CPU write the RX doorbell.
 *
 * Register offsets, bit numbers and the order of the writes are those of the
 * vendor drivers/dma/ltq_umt_expand.c (UGW 8.1.1), as stage 5-2 ran them
 * (probe52/src/dc5_umt.h).
 *
 * Stage 5-2 on this router, DEST in DRAM: every period the unit writes 8
 * bytes, DEST and DEST+4, with message mode 1 too and also when the count is
 * 0. DEST gets the number of descriptors finished since the last write.
 * At the card DEST is "RX in" and DEST+4 is "TX in". So DEST+4 has to stay 0
 * whatever the traffic, and the word and byte order on PCIe have to be what
 * they were in DRAM. Neither is assumed; the dc_umt file of the DC radio has
 * steps that look first (NOTES.md):
 *
 *   shadow idle, shadow   DEST in DRAM, the values added up
 *   zero                  DEST at the DC card, source a channel nothing uses,
 *                         the CPU still rings the RX doorbell
 *   order                 real counts to two words of plain RAM (SHRAM) of
 *                         the other radio, whose MAC CPUs are held in reset
 *                         first, added up there; the DC card is served by the
 *                         CPU as before
 *   off                   unit off, MCPY back to its reset values
 *
 * Only dc_msg0_umt=1 at load sends real counts to the DC card.
 *
 * Stage 5-5 adds "MSG1", how many frames dequeue port 4 took, which the CPU
 * tells the card with its TX doorbell. Unit 1 counts it, and unit 2 counts it
 * a second time as a witness (dc_msg1_witness). With dc_msg0_umt=1 and unit 0
 * running, "tx shadow" sends both into DRAM; "tx live" sends unit 1 to the
 * card's DEST pair, so its MSG1 lands on TX in. Both need the field of CBM_CTRL
 * that names the endpoint behind port 4, which none of our code has written yet.
 * The policy (what to compare, when to stop) is in wav500_dc.c.
 *
 * Unit 3 does for the second radio what unit 0 does for the first: MSG0, of
 * DMA1TX channel 8, to its RX doorbell (dc_msg0_umt2). Tried on this router next
 * to a running unit 0: 32139 entries done, 32139 counted, nothing at DEST+4.
 * The engine is reset and set up by the unit that comes first and put back by
 * the one that goes last; each changes only its own bits while the other runs.
 */

#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/panic_notifier.h>
#include <linux/pci.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/xrx500_dc.h>

#include "dc5_hw.h"
#include "wav500.h"
#include "wav500_dc_umt.h"

#define MCPY_PHYS		0xa2800000
#define MCPY_MAP_SIZE		0x1000

#define MCPY_GCTRL		0x200
#define  MCPY_GCTRL_EN		BIT(0)
#define  MCPY_GCTRL_UMT0_MODE	BIT(1)	/* 0: self counting */
#define  MCPY_GCTRL_UMT0_EN	BIT(2)
#define  MCPY_GCTRL_SWRST	BIT(4)	/* clears itself */
#define  MCPY_GCTRL_PORTMAP	GENMASK(15, 8)
#define  MCPY_GCTRL_UMT123_EN	(BIT(17) | BIT(20) | BIT(23))
#define  MCPY_GCTRL_BYTE_SWP	BIT(28)
#define  MCPY_GCTRL_DW_SWP	BIT(29)
#define  MCPY_GCTRL_EXPAND	BIT(31)
#define MCPY_UMT_MSG_MODE	0x94
#define MCPY_UMT_PERD		0xdc
#define MCPY_UMT_TRG_MUX	0xe0
#define MCPY_UMT_CNT_CTRL	0xe4	/* bit n: suspend unit n */
#define MCPY_UMT_MSG(x)		(0x220 + (x) * 4)
#define MCPY_UMT_DEST		0x230
#define MCPY_UMTX(x, off)	(0x400 + ((x) - 1) * 0x100 + (off))
#define  UMTX_DEST		0x30
#define  UMTX_MSG_MODE		0x34

#define UMT_MSG0_ONLY		1
#define UMT_MSG1_ONLY		2
#define UMT_MSG_RESET		3	/* reads so on every unit after boot */
#define UMT_CNT_PER_US		303	/* measured in 5-2: 198..203 us at 200 */
#define UMT_CH_RX		7	/* DMA1TX: the dev2soc ring */
#define UMT_CH_IDLE		10	/* DMA1TX: nothing here uses it */
#define UMT_MUX_FIELDS		0x000f000f	/* unit 0 */
#define UMT_SHADOW_US		100000
#define UMT_LOG			8

#define UMT_MEM_BYTES		SZ_8K
#define UMT_DST_OFF		SZ_4K
#define UMT_DST_IDX		(UMT_DST_OFF / 4)
#define UMT_SENT		0xa5a5a5a5u
#define UMT_NEAR		4

/*
 * 5-5, MSG1: units 1 and 2, started without the soft reset (it would take
 * unit 0 with it). Their MSG0 source is UMT_CH_IDLE: not sent in mode 2.
 */
#define MCPY_GCTRL_UMTX_MODE(u)	BIT(16 + 3 * ((u) - 1))
#define MCPY_GCTRL_UMTX_EN(u)	BIT(17 + 3 * ((u) - 1))
#define UMTX_MSG(x)		((x) * 4)
#define UMTX_PERD		0x20
#define UMT_TX_UNIT		1	/* to DRAM, then to the card */
#define UMT_WIT_UNIT		2	/* to DRAM, always */
#define UMT_TX_CBM_PID		0	/* CBM dequeue port 4 */
#define UMT_WIT_OFF		(UMT_DST_OFF + SZ_2K)
/* the second radio's MSG0 */
#define UMT_RX2_UNIT		3
#define UMT_CH_RX2		8	/* DMA1TX: its dev2soc ring */
#define UMT2_SHADOW_US		20000
#define UMT2_MEM_BYTES		SZ_4K
#define UMT2_DST_IDX		(SZ_2K / 4)

#define CBM_CTRL		0x210
#define CBM_CTRL_WLAN_EP0	GENMASK(23, 20)	/* the endpoint of port 4 */

/*
 * "order": DEST in the other radio's SHRAM, in the CHI area the driver clears
 * at every boot with the CPUs halted. It uses its own copy of those words
 * afterwards (priv->chi_base[]). LO..HI is the window that is watched.
 */
#define UMT_ORDER_OFF		0x10
#define UMT_ORDER_LO		0x08
#define UMT_ORDER_HI		0x1c

static bool dc_msg0_umt;
module_param(dc_msg0_umt, bool, 0444);
MODULE_PARM_DESC(dc_msg0_umt,
		 "DC trial 5-4b: the UMT, not the CPU, tells the card what it may use again (only after the zero and order steps passed)");

static bool dc_msg0_umt2;
module_param(dc_msg0_umt2, bool, 0444);
MODULE_PARM_DESC(dc_msg0_umt2,
		 "the same for the second radio, by unit 3 (N: the CPU tells it)");

static uint dc_umt_period_us = 200;
module_param(dc_umt_period_us, uint, 0444);
MODULE_PARM_DESC(dc_umt_period_us, "UMT message period at a card, 20..1000 us");

static uint dc_umt_cbm_pid = 3;
module_param(dc_umt_cbm_pid, uint, 0444);
MODULE_PARM_DESC(dc_umt_cbm_pid,
		 "UMT MSG1 source 0..3 (not sent in message mode 1; 0 is our TX port, 3 an unused one)");

static bool dc_umt_dw_swp = true;
module_param(dc_umt_dw_swp, bool, 0444);
MODULE_PARM_DESC(dc_umt_dw_swp, "MCPY GCTRL bit 29 (vendor, big endian: 1)");

static bool dc_umt_byte_swp;
module_param(dc_umt_byte_swp, bool, 0444);
MODULE_PARM_DESC(dc_umt_byte_swp, "MCPY GCTRL bit 28 (vendor, big endian: 0)");

static bool dc_msg1_witness = true;
module_param(dc_msg1_witness, bool, 0444);
MODULE_PARM_DESC(dc_msg1_witness,
		 "5-5: a second UMT unit counts MSG1 into DRAM too (default Y)");

enum umt_mode { UMT_OFF, UMT_SHADOW, UMT_ZERO, UMT_ORDER, UMT_REAL };

static const char * const umt_mode_name[] = {
	"off", "shadow", "zero", "order", "real"
};

struct umt_word {
	u32 sum, nonzero, zero;
};

static DEFINE_SPINLOCK(umt_lock);	/* mode, dead and the MCPY writes */
static DEFINE_MUTEX(umt_cmd_lock);	/* one command at a time */
static DEFINE_MUTEX(umt_map_lock);	/* base, dev; before umt_lock */

static struct {
	struct wav500_priv *priv;	/* the DC radio */
	struct wav500_priv *peer;	/* the other one */
	struct device *dev;		/* for messages: a radio that uses this */
	struct device *dev1;		/* the DC radio's */
	void __iomem *base;
	u32 *mem;			/* never freed */
	dma_addr_t mem_dma;
	u32 card_dest;

	bool ready;			/* mapped, originals saved */
	bool dirty;			/* MCPY is not at its originals */
	bool dead;			/* killed: no start until reboot */
	enum umt_mode mode;
	u32 gctrl_orig, mode_orig, perd_orig, dest_orig, mux_orig, cnt_orig;

	/* since the last start */
	unsigned int src;
	struct umt_word w[2];		/* DEST, DEST+4 */
	u32 first;
	bool guard_bad;
	u32 rx0, tx0;

	bool idle_passed;		/* "shadow idle" came out clean */
	bool peer_halted;

	/* 5-5 */
	bool msg1_dirty;		/* units 1, 2 or CBM_CTRL not as found */
	u32 cbm_orig;
	u32 xdest_orig[2], xperd_orig[2], xmode_orig[2];
	struct wav500_msg1_counts msg1;	/* since the last MSG1 start */

	/* unit 3 */
	struct {
		struct device *dev;	/* the second radio's */
		u32 *mem;		/* never freed */
		dma_addr_t mem_dma;
		u32 card_dest;
		u32 dest_orig, perd_orig, mode_orig;
		bool ready;
		bool dirty;		/* not at its originals */
		bool dead;		/* killed: no start until reboot */
		bool real;		/* it rings */
	} u2;

	struct notifier_block panic_nb;
} umt;

#define umt_err(fmt, ...)						\
	dev_err(umt.dev, "DC6: UMT: " fmt "\n", ##__VA_ARGS__)

bool wav500_dc_umt_is_real(u8 slot)
{
	return slot == 1 ? dc_msg0_umt : dc_msg0_umt2;
}

static u32 umt_rd(u32 reg)
{
	return readl(umt.base + reg);
}

static void umt_wr(u32 reg, u32 val)
{
	writel(val, umt.base + reg);
}

static int umt_wr_check(u32 reg, u32 val)
{
	u32 v;

	umt_wr(reg, val);
	v = umt_rd(reg);
	if (v != val) {
		umt_err("MCPY 0x%x: wrote %08x, reads %08x", reg, val, v);
		return -EIO;
	}
	return 0;
}

/* ---- 5-5: units 1 and 2 (MSG1), all under umt_lock ---- */

static unsigned int msg1_unit(unsigned int i)
{
	return i ? UMT_WIT_UNIT : UMT_TX_UNIT;
}

static u32 msg1_dram_off(unsigned int i)
{
	return i ? UMT_WIT_OFF : UMT_DST_OFF;
}

static u32 cbm_rd(void)
{
	return __raw_readl(g_cbm_base + CBM_CTRL);
}

/* only the port 4 field; true if it reads back */
static bool cbm_ep_write(u32 ep)
{
	__raw_writel((cbm_rd() & ~CBM_CTRL_WLAN_EP0) |
		     FIELD_PREP(CBM_CTRL_WLAN_EP0, ep), g_cbm_base + CBM_CTRL);
	wmb();
	return FIELD_GET(CBM_CTRL_WLAN_EP0, cbm_rd()) == ep;
}

/* enable bits of both first: the one that writes to the card is one of them */
static void msg1_disable(void)
{
	umt_wr(MCPY_GCTRL, umt_rd(MCPY_GCTRL) &
	       ~(MCPY_GCTRL_UMTX_EN(UMT_TX_UNIT) |
		 MCPY_GCTRL_UMTX_EN(UMT_WIT_UNIT)));
}

/*
 * Units off and back to what they were, then the CBM_CTRL field. Unit 0 and
 * the engine are not touched: umt_off_locked() calls this before its own work.
 */
static bool msg1_off_locked(void)
{
	u32 mux_f = 0, cnt_f = 0, g;
	unsigned int i, u;
	bool ok;

	if (!umt.msg1_dirty)
		return true;
	msg1_disable();
	for (i = 0; i < 2; i++) {
		u = msg1_unit(i);
		umt_wr(MCPY_UMTX(u, UMTX_MSG_MODE), 0);
		/* drops a count not yet sent */
		g = umt_rd(MCPY_GCTRL);
		umt_wr(MCPY_GCTRL, g | MCPY_GCTRL_UMTX_MODE(u));
		umt_wr(MCPY_GCTRL, g & ~MCPY_GCTRL_UMTX_MODE(u));
		mux_f |= 0x000f000f << (4 * u);
		cnt_f |= BIT(u);
	}
	ok = !(umt_rd(MCPY_GCTRL) & (MCPY_GCTRL_UMTX_EN(UMT_TX_UNIT) |
				     MCPY_GCTRL_UMTX_EN(UMT_WIT_UNIT)));
	udelay(500);	/* a write already on its way still has the old DEST */
	for (i = 0; i < 2; i++) {
		u = msg1_unit(i);
		umt_wr(MCPY_UMTX(u, UMTX_DEST), umt.xdest_orig[i]);
		umt_wr(MCPY_UMTX(u, UMTX_PERD), umt.xperd_orig[i]);
		umt_wr(MCPY_UMTX(u, UMTX_MSG_MODE), umt.xmode_orig[i]);
		ok &= umt_rd(MCPY_UMTX(u, UMTX_DEST)) == umt.xdest_orig[i] &&
		      umt_rd(MCPY_UMTX(u, UMTX_PERD)) == umt.xperd_orig[i] &&
		      umt_rd(MCPY_UMTX(u, UMTX_MSG_MODE)) == umt.xmode_orig[i];
	}
	umt_wr(MCPY_UMT_TRG_MUX,
	       (umt_rd(MCPY_UMT_TRG_MUX) & ~mux_f) | (umt.mux_orig & mux_f));
	umt_wr(MCPY_UMT_CNT_CTRL,
	       (umt_rd(MCPY_UMT_CNT_CTRL) & ~cnt_f) | (umt.cnt_orig & cnt_f));
	ok &= !((umt_rd(MCPY_UMT_TRG_MUX) ^ umt.mux_orig) & mux_f) &&
	      !((umt_rd(MCPY_UMT_CNT_CTRL) ^ umt.cnt_orig) & cnt_f);
	ok &= cbm_ep_write(FIELD_GET(CBM_CTRL_WLAN_EP0, umt.cbm_orig));
	if (ok)
		umt.msg1_dirty = false;
	return ok;
}

static void msg1_off_report(const char *why, bool ok)
{
	umt_err("MSG1 off (%s): %s, CBM_CTRL %08x (was %08x)", why,
		ok ? "units 1, 2 and the CBM field as before (read back)" :
		     "NOT RESTORED, reboot", cbm_rd(), umt.cbm_orig);
}

/*
 * A unit that only just counted into DRAM, off again: "tx live" does that first.
 * Under umt_lock.
 */
static void msg1_unit_stop(unsigned int u)
{
	umt_wr(MCPY_GCTRL, umt_rd(MCPY_GCTRL) & ~MCPY_GCTRL_UMTX_EN(u));
	umt_wr(MCPY_UMTX(u, UMTX_MSG_MODE), 0);
	udelay(500);
}

/* One unit, from off to counting. Unit 0 runs meanwhile: no soft reset. */
static int umtx_start(unsigned int u, u32 dest, unsigned int chan,
		      unsigned int cbm_pid, u32 msg_mode, u32 period_us)
{
	u32 g, mux;
	int err;

	g = umt_rd(MCPY_GCTRL);
	if (g & MCPY_GCTRL_UMTX_EN(u))
		return -EIO;
	umt_wr(MCPY_UMTX(u, UMTX_MSG_MODE), 0);
	/* the mode toggle clears the unit's counters; 0 is self counting */
	umt_wr(MCPY_GCTRL, g | MCPY_GCTRL_UMTX_MODE(u));
	err = umt_wr_check(MCPY_GCTRL, g & ~MCPY_GCTRL_UMTX_MODE(u));
	mux = umt_rd(MCPY_UMT_TRG_MUX) & ~(0x000f000f << (4 * u));
	mux |= (chan << (4 * u)) | (cbm_pid << (16 + 4 * u));
	if (!err)
		err = umt_wr_check(MCPY_UMT_TRG_MUX, mux);
	if (!err)
		err = umt_wr_check(MCPY_UMTX(u, UMTX_DEST), dest);
	if (!err)
		err = umt_wr_check(MCPY_UMTX(u, UMTX_PERD),
				   period_us * UMT_CNT_PER_US);
	if (!err)
		err = umt_wr_check(MCPY_UMT_CNT_CTRL,
				   umt_rd(MCPY_UMT_CNT_CTRL) & ~BIT(u));
	if (!err)
		err = umt_wr_check(MCPY_UMTX(u, UMTX_MSG_MODE), msg_mode);
	if (err)
		return err;
	g = umt_rd(MCPY_GCTRL);
	return umt_wr_check(MCPY_GCTRL, g | MCPY_GCTRL_UMTX_EN(u));
}

static int msg1_unit_start(unsigned int u, u32 dest, unsigned int chan,
			   u32 period_us)
{
	return umtx_start(u, dest, chan, UMT_TX_CBM_PID, UMT_MSG1_ONLY,
			  period_us);
}

/* one word of a unit's DRAM pair: if it was written, count it */
static void msg1_take(unsigned int i, unsigned int word)
{
	u32 idx = msg1_dram_off(i) / 4 + word;
	u32 v = READ_ONCE(umt.mem[idx]);

	if (v == UMT_SENT)
		return;
	WRITE_ONCE(umt.mem[idx], UMT_SENT);
	if (!v) {
		umt.msg1.w[i][word].zero++;
		return;
	}
	umt.msg1.w[i][word].sum += v;
	if (++umt.msg1.w[i][word].nonzero <= UMT_LOG / 2)
		umt_err("MSG1 unit %u: DEST%s got %08x", msg1_unit(i),
			word ? "+4" : "", v);
}

/* words first..last of the buffer outside both pairs still hold the pattern */
static void msg1_guard(u32 first, u32 last)
{
	u32 k;

	for (k = first; k <= last && !umt.msg1.guard_bad; k++) {
		if (k - UMT_DST_OFF / 4 < 2 || k - UMT_WIT_OFF / 4 < 2 ||
		    READ_ONCE(umt.mem[k]) == UMT_SENT)
			continue;
		umt_err("MSG1: written outside DEST..DEST+7: buffer+0x%x is %08x",
			k * 4, READ_ONCE(umt.mem[k]));
		umt.msg1.guard_bad = true;
	}
}

static void msg1_collect_locked(void)
{
	unsigned int i;

	for (i = 0; i < 2; i++) {
		msg1_take(i, 0);
		msg1_take(i, 1);
		msg1_guard(msg1_dram_off(i) / 4 - UMT_NEAR,
			   msg1_dram_off(i) / 4 + UMT_NEAR + 1);
	}
}

/* ---- the engine and what the units share, under umt_lock ---- */

static u32 umt_gctrl_on(void)
{
	return MCPY_GCTRL_EN | MCPY_GCTRL_EXPAND |
	       (dc_umt_dw_swp ? MCPY_GCTRL_DW_SWP : 0) |
	       (dc_umt_byte_swp ? MCPY_GCTRL_BYTE_SWP : 0);
}

/* @shared: the other radio's unit runs, so no reset. It must be set up then */
static int umt_engine_up(bool shared)
{
	const u32 cfg = MCPY_GCTRL_EN | MCPY_GCTRL_EXPAND | MCPY_GCTRL_DW_SWP |
			MCPY_GCTRL_BYTE_SWP;
	u32 g;
	int i;

	if (shared) {
		g = umt_rd(MCPY_GCTRL);
		if ((g & cfg) == umt_gctrl_on() && !(g & MCPY_GCTRL_SWRST))
			return 0;
		umt_err("MCPY GCTRL %08x while the other radio's unit runs", g);
		return -EIO;
	}
	umt_wr(MCPY_GCTRL, umt_rd(MCPY_GCTRL) | MCPY_GCTRL_SWRST);
	for (i = 0; i < 100 && (umt_rd(MCPY_GCTRL) & MCPY_GCTRL_SWRST); i++)
		udelay(100);
	g = umt_rd(MCPY_GCTRL);
	if (g & (MCPY_GCTRL_SWRST | MCPY_GCTRL_UMT0_EN |
		 MCPY_GCTRL_UMT123_EN)) {
		umt_err("MCPY GCTRL %08x after reset", g);
		return -EIO;
	}
	return umt_wr_check(MCPY_GCTRL, (g & ~cfg) | umt_gctrl_on());
}

/* one unit's bits of the two registers that all four have in common */
static bool umt_common_back(unsigned int u)
{
	u32 f = UMT_MUX_FIELDS << (4 * u);

	umt_wr(MCPY_UMT_TRG_MUX,
	       (umt_rd(MCPY_UMT_TRG_MUX) & ~f) | (umt.mux_orig & f));
	umt_wr(MCPY_UMT_CNT_CTRL,
	       (umt_rd(MCPY_UMT_CNT_CTRL) & ~BIT(u)) | (umt.cnt_orig & BIT(u)));
	return !((umt_rd(MCPY_UMT_TRG_MUX) ^ umt.mux_orig) & f) &&
	       !((umt_rd(MCPY_UMT_CNT_CTRL) ^ umt.cnt_orig) & BIT(u));
}

/* a unit is off; with the last one the engine goes too */
static bool umt_engine_down(bool shared)
{
	if (shared)
		return true;
	umt_wr(MCPY_GCTRL, umt.gctrl_orig);
	return umt_rd(MCPY_GCTRL) == umt.gctrl_orig;
}

/* ---- unit 0, all under umt_lock ---- */

/*
 * Off, then every register this module writes back to what it was at load:
 * unit disabled, message mode 3, DEST 0, PERD and TRG_MUX of the reset, MCPY
 * itself disabled unless unit 3 runs.
 */
static bool umt_off_locked(void)
{
	bool ok, msg1_ok = true;
	u32 g;

	/* 5-5: what counts MSG1 goes first, whoever turns unit 0 off */
	if (umt.msg1_dirty) {
		msg1_ok = msg1_off_locked();
		msg1_off_report("with unit 0", msg1_ok);
	}
	umt.mode = UMT_OFF;
	if (!umt.dirty)
		return msg1_ok;
	umt_wr(MCPY_GCTRL, umt_rd(MCPY_GCTRL) & ~MCPY_GCTRL_UMT0_EN);
	umt_wr(MCPY_UMT_MSG_MODE, 0);
	/* drops a count not yet sent, as the vendor's umt_reset_umt() does */
	g = umt_rd(MCPY_GCTRL);
	umt_wr(MCPY_GCTRL, g | MCPY_GCTRL_UMT0_MODE);
	umt_wr(MCPY_GCTRL, g & ~MCPY_GCTRL_UMT0_MODE);
	if ((umt_rd(MCPY_GCTRL) & MCPY_GCTRL_UMT0_EN) ||
	    umt_rd(MCPY_UMT_MSG_MODE))
		return false;
	udelay(500);	/* a write already on its way still has the old DEST */

	umt_wr(MCPY_UMT_DEST, umt.dest_orig);
	umt_wr(MCPY_UMT_PERD, umt.perd_orig);
	umt_wr(MCPY_UMT_MSG_MODE, umt.mode_orig);
	ok = umt_common_back(0);
	ok &= umt_rd(MCPY_UMT_DEST) == umt.dest_orig &&
	      umt_rd(MCPY_UMT_PERD) == umt.perd_orig &&
	      umt_rd(MCPY_UMT_MSG_MODE) == umt.mode_orig;
	ok &= umt_engine_down(umt.u2.dirty);
	if (ok)
		umt.dirty = false;
	return ok && msg1_ok;
}

static void umt_off_report(const char *why, bool ok)
{
	umt_err("off (%s): %s", why,
		!ok ? "NOT RESTORED, reboot" : umt.u2.dirty ?
		"unit 0 back to its reset values (read back), unit 3 runs on" :
		"MCPY back to its reset values (read back)");
}

/* From a known state: reset, mode toggle, registers, enable last. */
static int umt_start_locked(u32 dest, unsigned int chan, u32 period_us)
{
	u32 g, mux;
	int err;

	if (umt.dead || !umt.ready)
		return -ENODEV;
	umt.dirty = true;
	err = umt_engine_up(umt.u2.dirty);
	if (err)
		return err;
	g = umt_rd(MCPY_GCTRL);
	if (g & MCPY_GCTRL_UMT0_EN)
		return -EIO;
	g &= ~MCPY_GCTRL_UMT0_MODE;	/* 0 is self counting */
	mux = (umt_rd(MCPY_UMT_TRG_MUX) & ~UMT_MUX_FIELDS) | chan |
	      (dc_umt_cbm_pid << 16);
	err = umt_wr_check(MCPY_UMT_TRG_MUX, mux);
	if (err)
		return err;
	/* the mode toggle clears the unit's counters */
	umt_wr(MCPY_GCTRL, g | MCPY_GCTRL_UMT0_MODE);
	err = umt_wr_check(MCPY_GCTRL, g);
	if (!err)
		err = umt_wr_check(MCPY_UMT_MSG_MODE, 0);
	if (!err)
		err = umt_wr_check(MCPY_UMT_DEST, dest);
	if (!err)
		err = umt_wr_check(MCPY_UMT_PERD, period_us * UMT_CNT_PER_US);
	if (!err)
		err = umt_wr_check(MCPY_UMT_CNT_CTRL,
				   umt_rd(MCPY_UMT_CNT_CTRL) & ~BIT(0));
	if (!err)
		err = umt_wr_check(MCPY_UMT_MSG_MODE, UMT_MSG0_ONLY);
	if (err)
		return err;
	/* from here the engine writes by itself */
	return umt_wr_check(MCPY_GCTRL, g | MCPY_GCTRL_UMT0_EN);
}

/* start and set the mode, or leave MCPY as at load */
static int umt_run_locked(enum umt_mode mode, u32 dest, unsigned int chan,
			  u32 period_us)
{
	int err;

	umt.src = chan;
	memset(umt.w, 0, sizeof(umt.w));
	umt.first = 0;
	umt.guard_bad = false;
	err = umt_start_locked(dest, chan, period_us);
	if (err) {
		if (umt.ready)
			umt_off_report("start failed", umt_off_locked());
		return err;
	}
	umt.mode = mode;
	umt_err("%s: DEST %08x, DMA1TX channel %u, MSG1 source %u, period %u us",
		umt_mode_name[mode], dest, chan, dc_umt_cbm_pid, period_us);
	return 0;
}

/* ---- unit 3, the second radio's, under umt_lock ---- */

static bool umt2_off_locked(void)
{
	const unsigned int u = UMT_RX2_UNIT;
	bool ok;
	u32 g;

	umt.u2.real = false;
	if (!umt.u2.dirty)
		return true;
	umt_wr(MCPY_GCTRL, umt_rd(MCPY_GCTRL) & ~MCPY_GCTRL_UMTX_EN(u));
	umt_wr(MCPY_UMTX(u, UMTX_MSG_MODE), 0);
	/* drops a count not yet sent */
	g = umt_rd(MCPY_GCTRL);
	umt_wr(MCPY_GCTRL, g | MCPY_GCTRL_UMTX_MODE(u));
	umt_wr(MCPY_GCTRL, g & ~MCPY_GCTRL_UMTX_MODE(u));
	if ((umt_rd(MCPY_GCTRL) & MCPY_GCTRL_UMTX_EN(u)) ||
	    umt_rd(MCPY_UMTX(u, UMTX_MSG_MODE)))
		return false;
	udelay(500);	/* a write already on its way still has the old DEST */

	umt_wr(MCPY_UMTX(u, UMTX_DEST), umt.u2.dest_orig);
	umt_wr(MCPY_UMTX(u, UMTX_PERD), umt.u2.perd_orig);
	umt_wr(MCPY_UMTX(u, UMTX_MSG_MODE), umt.u2.mode_orig);
	ok = umt_common_back(u);
	ok &= umt_rd(MCPY_UMTX(u, UMTX_DEST)) == umt.u2.dest_orig &&
	      umt_rd(MCPY_UMTX(u, UMTX_PERD)) == umt.u2.perd_orig &&
	      umt_rd(MCPY_UMTX(u, UMTX_MSG_MODE)) == umt.u2.mode_orig;
	ok &= umt_engine_down(umt.dirty);
	if (ok)
		umt.u2.dirty = false;
	return ok;
}

static void umt2_off_report(const char *why, bool ok)
{
	umt_err("unit 3 off (%s): %s", why,
		ok ? "back to its reset values (read back)" :
		     "NOT RESTORED, reboot");
}

static int umt2_run_locked(u32 dest, u32 period_us)
{
	int err;

	if (umt.u2.dead || !umt.u2.ready)
		return -ENODEV;
	umt.u2.dirty = true;
	err = umt_engine_up(umt.dirty);
	if (!err)
		err = umtx_start(UMT_RX2_UNIT, dest, UMT_CH_RX2, dc_umt_cbm_pid,
				 UMT_MSG0_ONLY, period_us);
	if (err)
		umt2_off_report("start failed", umt2_off_locked());
	return err;
}

/* ---- the values written ---- */

static void umt_count(unsigned int word, u32 v)
{
	if (!v) {
		umt.w[word].zero++;
		return;
	}
	umt.w[word].nonzero++;
	umt.w[word].sum += v;
	if (!word && !umt.first)
		umt.first = v;
	if (umt.w[word].nonzero <= UMT_LOG)
		umt_err("DEST%s got %08x", word ? "+4" : "", v);
}

/* one word in DRAM: if it was written, count it and put the pattern back */
static void umt_take(unsigned int word)
{
	u32 v = READ_ONCE(umt.mem[UMT_DST_IDX + word]);

	if (v == UMT_SENT)
		return;
	WRITE_ONCE(umt.mem[UMT_DST_IDX + word], UMT_SENT);
	umt_count(word, v);
}

/* true if only DEST and DEST+4 were written, in words from..to around them */
static bool umt_guard(int from, int to)
{
	int k;

	for (k = from; k <= to; k++)
		if (k != 0 && k != 1 &&
		    READ_ONCE(umt.mem[UMT_DST_IDX + k]) != UMT_SENT) {
			umt_err("written outside DEST..DEST+7: DEST%+d bytes is %08x",
				k * 4, READ_ONCE(umt.mem[UMT_DST_IDX + k]));
			umt.guard_bad = true;
			return false;
		}
	return true;
}

static void umt_shadow_reset(void)
{
	memset(umt.mem, 0xa5, UMT_MEM_BYTES);
}

/* the same for one word of the other radio's SHRAM, under umt_lock */
static void umt_take_card(struct wav500_priv *peer, unsigned int word)
{
	u32 off = UMT_ORDER_OFF + word * 4;
	u32 v = wav500_r32(peer, off);

	if (v == UMT_SENT)
		return;
	wav500_w32(peer, off, UMT_SENT);
	umt_count(word, v);
}

static bool umt_card_guard(struct wav500_priv *peer)
{
	u32 off, v;

	for (off = UMT_ORDER_LO; off <= UMT_ORDER_HI; off += 4) {
		if (off == UMT_ORDER_OFF || off == UMT_ORDER_OFF + 4)
			continue;
		v = wav500_r32(peer, off);
		if (v != UMT_SENT) {
			umt_err("written outside DEST..DEST+7: SHRAM+0x%02x of the second radio is %08x",
				off, v);
			umt.guard_bad = true;
			return false;
		}
	}
	return true;
}

void wav500_dc_umt_poll(void)
{
	enum umt_mode mode = READ_ONCE(umt.mode);
	struct wav500_priv *peer;
	unsigned long flags;

	if (mode != UMT_SHADOW && mode != UMT_ORDER)
		return;
	spin_lock_irqsave(&umt_lock, flags);
	peer = READ_ONCE(umt.peer);
	if (umt.mode == UMT_SHADOW) {
		umt_take(0);
		umt_take(1);
		if (!umt_guard(-UMT_NEAR, UMT_NEAR + 1))
			umt_off_report("bad DRAM write", umt_off_locked());
	} else if (umt.mode == UMT_ORDER && peer) {
		umt_take_card(peer, 0);
		umt_take_card(peer, 1);
		if (!umt_card_guard(peer))
			umt_off_report("bad SHRAM write", umt_off_locked());
	}
	spin_unlock_irqrestore(&umt_lock, flags);
}

static u32 umt_shadow_dest(void)
{
	return lower_32_bits(umt.mem_dma) + UMT_DST_OFF;
}

/* last values in, unit off, the whole buffer checked */
static void umt_shadow_end(void)
{
	unsigned long flags;

	msleep(UMT_SHADOW_US / 1000 * 5 / 2);	/* the last period goes out */
	wav500_dc_umt_poll();
	spin_lock_irqsave(&umt_lock, flags);
	if (umt.mode == UMT_SHADOW)
		umt_off_report("shadow", umt_off_locked());
	spin_unlock_irqrestore(&umt_lock, flags);
	msleep(10);
	spin_lock_irqsave(&umt_lock, flags);
	umt_take(0);
	umt_take(1);
	umt_guard(-(int)UMT_DST_IDX,
		  (int)(UMT_MEM_BYTES / 4 - UMT_DST_IDX) - 1);
	spin_unlock_irqrestore(&umt_lock, flags);
}

/* ---- setup ---- */

static int umt_panic(struct notifier_block *nb, unsigned long action, void *p)
{
	/* no lock: the other CPUs are stopped, or about to be */
	if (umt.ready && umt.msg1_dirty) {
		msg1_disable();
		cbm_ep_write(FIELD_GET(CBM_CTRL_WLAN_EP0, umt.cbm_orig));
	}
	if (umt.ready && umt.dirty) {
		umt_wr(MCPY_GCTRL, umt_rd(MCPY_GCTRL) & ~MCPY_GCTRL_UMT0_EN);
		umt_wr(MCPY_UMT_MSG_MODE, 0);
	}
	if (umt.u2.ready && umt.u2.dirty) {
		umt_wr(MCPY_GCTRL, umt_rd(MCPY_GCTRL) &
		       ~MCPY_GCTRL_UMTX_EN(UMT_RX2_UNIT));
		umt_wr(MCPY_UMTX(UMT_RX2_UNIT, UMTX_MSG_MODE), 0);
	}
	return NOTIFY_DONE;
}

/* Nothing set up in MCPY or in any of its four units */
static bool umt_unused(void)
{
	u32 g = umt_rd(MCPY_GCTRL), mode, dest;
	unsigned int i;

	if (g == 0xffffffff ||
	    (g & (MCPY_GCTRL_EN | MCPY_GCTRL_PORTMAP | MCPY_GCTRL_UMT0_EN |
		  MCPY_GCTRL_UMT123_EN | MCPY_GCTRL_EXPAND)))
		return false;
	for (i = 0; i < 4; i++) {
		mode = umt_rd(i ? MCPY_UMTX(i, UMTX_MSG_MODE) :
				  MCPY_UMT_MSG_MODE);
		dest = umt_rd(i ? MCPY_UMTX(i, UMTX_DEST) : MCPY_UMT_DEST);
		if (dest || (mode && mode != UMT_MSG_RESET))
			return false;
	}
	return true;
}

/* Where a radio's counts go: its RX doorbell */
static int umt_card_dest(struct wav500_priv *priv, u32 *dest)
{
	u32 db = priv->rx_ring.doorbell_off;
	phys_addr_t card;

	if (dc_umt_period_us < 20 || dc_umt_period_us > 1000 ||
	    dc_umt_cbm_pid > 3) {
		umt_err("dc_umt_period_us 20..1000, dc_umt_cbm_pid 0..3");
		return -EINVAL;
	}
	/* DEST+4 has to be the TX doorbell and nothing else */
	if (!db || (db & 7) || priv->tx_ring.doorbell_off != db + 4 ||
	    db + 8 > priv->bar0_len) {
		umt_err("doorbells rx 0x%x tx 0x%x are not one aligned 8-byte pair",
			db, priv->tx_ring.doorbell_off);
		return -EINVAL;
	}
	card = pci_resource_start(priv->pdev, 0) + db;
	if (upper_32_bits(card))
		return -EINVAL;
	*dest = lower_32_bits(card);
	return 0;
}

/*
 * The engine found unused, its clock on and what it reads now kept. Under
 * umt_map_lock; for the first radio that wants it.
 */
static int umt_map(void)
{
	struct device_node *np;
	struct resource res;
	struct clk *toe;
	bool on;
	int err;

	if (umt.base)
		return 0;
	np = of_find_compatible_node(NULL, NULL, "lantiq,mcpy-xrx500");
	if (!np)
		return -ENODEV;
	err = of_address_to_resource(np, 0, &res);
	toe = of_clk_get_by_name(np, "toe");
	of_node_put(np);
	if (err || res.start != MCPY_PHYS || IS_ERR(toe)) {
		umt_err("MCPY node: not at 0x%x or no toe clock", MCPY_PHYS);
		if (!IS_ERR(toe))
			clk_put(toe);
		return -ENODEV;
	}
	/* never disabled again: it also clocks DMA3 and was on since boot */
	err = clk_prepare_enable(toe);
	on = !err && clk_hw_is_enabled(__clk_get_hw(toe));
	clk_put(toe);
	if (!on) {
		umt_err("toe gate not on, MCPY not touched");
		return -EIO;
	}
	umt.base = ioremap(MCPY_PHYS, MCPY_MAP_SIZE);
	if (!umt.base)
		return -ENOMEM;
	if (!umt_unused()) {
		umt_err("refused: MCPY or a UMT unit is set up or in use, reboot first");
		iounmap(umt.base);
		umt.base = NULL;
		return -EBUSY;
	}
	umt.gctrl_orig = umt_rd(MCPY_GCTRL);
	umt.mode_orig = umt_rd(MCPY_UMT_MSG_MODE);
	umt.perd_orig = umt_rd(MCPY_UMT_PERD);
	umt.dest_orig = umt_rd(MCPY_UMT_DEST);
	umt.mux_orig = umt_rd(MCPY_UMT_TRG_MUX);
	umt.cnt_orig = umt_rd(MCPY_UMT_CNT_CTRL);
	umt.u2.dest_orig = umt_rd(MCPY_UMTX(UMT_RX2_UNIT, UMTX_DEST));
	umt.u2.perd_orig = umt_rd(MCPY_UMTX(UMT_RX2_UNIT, UMTX_PERD));
	umt.u2.mode_orig = umt_rd(MCPY_UMTX(UMT_RX2_UNIT, UMTX_MSG_MODE));
	umt.panic_nb.notifier_call = umt_panic;
	atomic_notifier_chain_register(&panic_notifier_list, &umt.panic_nb);
	umt_err("MCPY free (GCTRL %08x msg_mode %u PERD %u TRG_MUX %08x)",
		umt.gctrl_orig, umt.mode_orig, umt.perd_orig, umt.mux_orig);
	return 0;
}

/* Under umt_map_lock. Not while the other radio uses it */
static void umt_unmap(void)
{
	if (umt.ready || umt.u2.ready) {
		umt.dev = umt.ready ? umt.dev1 : umt.u2.dev;
		return;
	}
	if (!umt.base)
		return;
	atomic_notifier_chain_unregister(&panic_notifier_list, &umt.panic_nb);
	iounmap(umt.base);
	umt.base = NULL;
}

/* zeroed memory the units can reach, or NULL */
static u32 *umt_alloc(struct device *dev, size_t size, dma_addr_t *dma)
{
	u32 *mem = dma_alloc_coherent(dev, size, dma, GFP_KERNEL);

	if (mem && (*dma < PHYS_OFFSET ||
		    *dma + size > PHYS_OFFSET + SZ_256M)) {
		umt_err("buffer at %pad is outside the low 256 MiB", dma);
		dma_free_coherent(dev, size, mem, *dma);
		mem = NULL;
	}
	return mem;
}

static int umt1_init(struct wav500_priv *priv)
{
	unsigned long flags;
	int err;

	err = umt_card_dest(priv, &umt.card_dest);
	if (err)
		return err;
	err = umt_map();
	if (err)
		return err;
	umt.priv = priv;
	umt.dev1 = &priv->pdev->dev;
	if (!umt.mem)
		umt.mem = umt_alloc(&priv->pdev->dev, UMT_MEM_BYTES,
				    &umt.mem_dma);
	if (!umt.mem)
		return -ENOMEM;
	spin_lock_irqsave(&umt_lock, flags);
	umt.dead = false;
	umt.mode = UMT_OFF;
	umt.ready = true;
	spin_unlock_irqrestore(&umt_lock, flags);
	umt_err("card RX in at %08x", umt.card_dest);
	return 0;
}

static int umt2_init(struct wav500_priv *priv)
{
	unsigned long flags;
	int err;

	err = umt_card_dest(priv, &umt.u2.card_dest);
	if (err)
		return err;
	err = umt_map();
	if (err)
		return err;
	umt.u2.dev = &priv->pdev->dev;
	if (!umt.u2.mem)
		umt.u2.mem = umt_alloc(&priv->pdev->dev, UMT2_MEM_BYTES,
				       &umt.u2.mem_dma);
	if (!umt.u2.mem)
		return -ENOMEM;
	spin_lock_irqsave(&umt_lock, flags);
	umt.u2.dead = false;
	umt.u2.ready = true;
	spin_unlock_irqrestore(&umt_lock, flags);
	umt_err("unit 3: card RX in at %08x", umt.u2.card_dest);
	return 0;
}

int wav500_dc_umt_init(struct wav500_priv *priv, u8 slot)
{
	int err;

	mutex_lock(&umt_map_lock);
	umt.dev = &priv->pdev->dev;
	err = slot == 1 ? umt1_init(priv) : umt2_init(priv);
	if (err)
		umt_unmap();
	mutex_unlock(&umt_map_lock);
	return err;
}

static bool umt2_kill(const char *why)
{
	unsigned long flags;
	bool dirty, ok;

	spin_lock_irqsave(&umt_lock, flags);
	if (!umt.u2.ready) {
		spin_unlock_irqrestore(&umt_lock, flags);
		return true;
	}
	umt.u2.dead = true;
	dirty = umt.u2.dirty;
	ok = umt2_off_locked();
	spin_unlock_irqrestore(&umt_lock, flags);
	if (dirty)
		umt2_off_report(why, ok);
	return ok;
}

bool wav500_dc_umt_kill(u8 slot, const char *why)
{
	unsigned long flags;
	bool dirty, ok;

	if (slot != 1)
		return umt2_kill(why);
	spin_lock_irqsave(&umt_lock, flags);
	if (!umt.ready) {
		spin_unlock_irqrestore(&umt_lock, flags);
		return true;
	}
	umt.dead = true;
	dirty = umt.dirty;
	ok = umt_off_locked();
	spin_unlock_irqrestore(&umt_lock, flags);
	if (dirty)
		umt_off_report(why, ok);
	return ok;
}

void wav500_dc_umt_exit(u8 slot)
{
	unsigned long flags;

	wav500_dc_umt_kill(slot, "teardown");
	mutex_lock(&umt_map_lock);
	spin_lock_irqsave(&umt_lock, flags);
	if (slot == 1)
		umt.ready = false;
	else
		umt.u2.ready = false;
	spin_unlock_irqrestore(&umt_lock, flags);
	umt_unmap();	/* the buffers are not freed */
	mutex_unlock(&umt_map_lock);
}

/* Unit 3 into DRAM first: the channel is off, so only zeros may come */
static int umt2_real_start(void)
{
	u32 *dst = umt.u2.mem + UMT2_DST_IDX;
	unsigned int i, zeros = 0, bad = 0;
	unsigned long flags;
	int err;

	memset(umt.u2.mem, 0xa5, UMT2_MEM_BYTES);
	spin_lock_irqsave(&umt_lock, flags);
	err = umt2_run_locked(lower_32_bits(umt.u2.mem_dma) + UMT2_DST_IDX * 4,
			      UMT2_SHADOW_US);
	spin_unlock_irqrestore(&umt_lock, flags);
	if (err)
		return err;
	for (i = 0; i < 30; i++) {
		msleep(UMT2_SHADOW_US / 4000);
		if (READ_ONCE(dst[0]) == UMT_SENT)
			continue;
		if (READ_ONCE(dst[0]) || READ_ONCE(dst[1]))
			bad++;
		WRITE_ONCE(dst[0], UMT_SENT);
		zeros++;
	}
	spin_lock_irqsave(&umt_lock, flags);
	if (!umt2_off_locked())
		bad++;
	spin_unlock_irqrestore(&umt_lock, flags);
	msleep(UMT2_SHADOW_US / 1000);
	for (i = 0; i < UMT2_MEM_BYTES / 4; i++)
		if (umt.u2.mem[i] != UMT_SENT &&
		    (umt.u2.mem[i] || (i & ~1U) != UMT2_DST_IDX))
			bad++;
	if (bad || zeros < 2) {
		umt_err("unit 3 before the channel ran: %u writes of zeros, %u bad: not going to the card",
			zeros, bad);
		return -EIO;
	}
	spin_lock_irqsave(&umt_lock, flags);
	err = umt2_run_locked(umt.u2.card_dest, dc_umt_period_us);
	umt.u2.real = !err;
	spin_unlock_irqrestore(&umt_lock, flags);
	if (!err)
		umt_err("unit 3: DEST %08x, DMA1TX channel %u, period %u us; the CPU writes no RX doorbell of the second radio",
			umt.u2.card_dest, UMT_CH_RX2, dc_umt_period_us);
	return err;
}

int wav500_dc_umt_real_start(u8 slot)
{
	unsigned long flags;
	unsigned int i;
	int err;

	if (slot != 1)
		return umt2_real_start();
	/* into DRAM first: the channel is off, so only zeros may come */
	umt_shadow_reset();
	spin_lock_irqsave(&umt_lock, flags);
	err = umt_run_locked(UMT_SHADOW, umt_shadow_dest(), UMT_CH_RX,
			     UMT_SHADOW_US);
	spin_unlock_irqrestore(&umt_lock, flags);
	if (err)
		return err;
	for (i = 0; i < 40; i++) {
		msleep(10);
		wav500_dc_umt_poll();
	}
	umt_shadow_end();
	if (umt.guard_bad || umt.w[0].nonzero || umt.w[1].nonzero ||
	    umt.w[0].zero < 2) {
		umt_err("before the channel ran: DEST nonzero %u zero %u, DEST+4 nonzero %u: not going to the card",
			umt.w[0].nonzero, umt.w[0].zero, umt.w[1].nonzero);
		return -EIO;
	}
	spin_lock_irqsave(&umt_lock, flags);
	err = umt_run_locked(UMT_REAL, umt.card_dest, UMT_CH_RX,
			     dc_umt_period_us);
	spin_unlock_irqrestore(&umt_lock, flags);
	if (!err)
		umt_err("MSG0 is the UMT's from the first descriptor on; the CPU writes no RX doorbell");
	return err;
}

/* ---- the commands ---- */

static int umt_idle_channel(unsigned int chan)
{
	u32 cctrl = dc5_chan_rd(XRX500_DMA_CHAN(XRX500_DMA1TX, 0, chan),
				DMA_CCTRL);

	if (cctrl & DMA_CCTRL_ON) {
		umt_err("DMA1TX channel %u is on (CCTRL %08x), it has to be idle",
			chan, cctrl);
		return -EBUSY;
	}
	return 0;
}

static void umt_counts_start(void)
{
	umt.rx0 = wav500_dc_rx_count(umt.priv);
	umt.tx0 = wav500_dc_tx_count(umt.priv);
}

static int umt_cmd_run(enum umt_mode mode, u32 dest, unsigned int chan,
		       u32 period_us)
{
	unsigned long flags;
	int err;

	spin_lock_irqsave(&umt_lock, flags);
	err = umt_run_locked(mode, dest, chan, period_us);
	spin_unlock_irqrestore(&umt_lock, flags);
	if (!err)
		umt_counts_start();
	return err;
}

static int umt_cmd_shadow(unsigned int chan)
{
	int err;

	if (chan == UMT_CH_IDLE) {
		err = umt_idle_channel(chan);
		if (err)
			return err;
		umt.idle_passed = false;
	}
	umt_shadow_reset();
	return umt_cmd_run(UMT_SHADOW, umt_shadow_dest(), chan, UMT_SHADOW_US);
}

static int umt_cmd_zero(void)
{
	int err;

	if (!umt.idle_passed) {
		umt_err("first \"shadow idle\" with a download running, then \"off\"");
		return -EPERM;
	}
	err = umt_idle_channel(UMT_CH_IDLE);
	if (err)
		return err;
	return umt_cmd_run(UMT_ZERO, umt.card_dest, UMT_CH_IDLE,
			   dc_umt_period_us);
}

/*
 * Another radio's SHRAM as a scratch target, not its counters: the
 * host-interface GenRISC that consumes those is not stopped by holding the two
 * MAC CPUs in reset. The CPU's own writel() and readl() are the reference: a
 * count N of the unit has to read back as writel(N) does.
 */
static int umt_cmd_order(void)
{
	struct wav500_priv *peer = READ_ONCE(umt.peer);
	struct wav500_vif *vif;
	u32 off, v0, v1;
	phys_addr_t dest;
	unsigned int i;
	bool sent = true;
	int err;

	if (!peer) {
		umt_err("no second radio");
		return -ENODEV;
	}
	/* its SHRAM is only known to answer after a firmware start */
	if (!peer->bar0 || UMT_ORDER_HI + 4 > peer->bar0_len ||
	    !READ_ONCE(peer->fw_booted_once)) {
		umt_err("second radio: no BAR0 or never started");
		return -ENODEV;
	}
	for (i = 0; i < WAV500_MAX_VAPS; i++) {
		vif = READ_ONCE(peer->vifs[i]);
		if (vif && vif->ndev && netif_running(vif->ndev)) {
			umt_err("stop hostapd and bring %s down first",
				netdev_name(vif->ndev));
			return -EBUSY;
		}
	}
	dest = pci_resource_start(peer->pdev, 0) + UMT_ORDER_OFF;
	if (upper_32_bits(dest))
		return -EINVAL;

	if (!umt.peer_halted) {
		umt_err("stopping the firmware of the second radio (%s), gone until reboot",
			pci_name(peer->pdev));
		umt.peer_halted = true;
		WRITE_ONCE(peer->fw_ready, false);
		peer->dp_irq_enabled = false;
		wav500_irq_kill(peer);
		wav500_put_cpus_to_reset(peer);
	}

	wav500_w32(peer, UMT_ORDER_OFF, 1);
	wav500_w32(peer, UMT_ORDER_OFF + 4, 2);
	v0 = wav500_r32(peer, UMT_ORDER_OFF);
	v1 = wav500_r32(peer, UMT_ORDER_OFF + 4);
	for (off = UMT_ORDER_LO; off <= UMT_ORDER_HI; off += 4)
		wav500_w32(peer, off, UMT_SENT);
	for (off = UMT_ORDER_LO; off <= UMT_ORDER_HI; off += 4)
		if (wav500_r32(peer, off) != UMT_SENT)
			sent = false;
	umt_err("order: CPU wrote 1 and 2 to SHRAM+0x%02x, reads %08x %08x; pattern %s",
		UMT_ORDER_OFF, v0, v1, sent ? "reads back" : "DOES NOT read back");
	if (v0 != 1 || v1 != 2 || !sent) {
		umt_err("order: the second radio's SHRAM cannot be used this way, not started");
		return -EIO;
	}

	err = umt_cmd_run(UMT_ORDER, lower_32_bits(dest), UMT_CH_RX,
			  UMT_SHADOW_US);
	if (!err)
		umt_err("order: now ping from the station, let it finish, then \"off\"");
	return err;
}

/* last values in, unit off, the words looked at once more */
static void umt_order_end(void)
{
	struct wav500_priv *peer;
	unsigned long flags;

	msleep(UMT_SHADOW_US / 1000 * 5 / 2);	/* the last period goes out */
	wav500_dc_umt_poll();
	spin_lock_irqsave(&umt_lock, flags);
	if (umt.mode == UMT_ORDER)
		umt_off_report("order", umt_off_locked());
	spin_unlock_irqrestore(&umt_lock, flags);
	msleep(10);
	spin_lock_irqsave(&umt_lock, flags);
	peer = READ_ONCE(umt.peer);
	if (peer) {
		umt_take_card(peer, 0);
		umt_take_card(peer, 1);
		umt_card_guard(peer);
	}
	spin_unlock_irqrestore(&umt_lock, flags);
}

static void umt_shadow_verdict(void)
{
	u32 rx = wav500_dc_rx_count(umt.priv) - umt.rx0;
	u32 tx = wav500_dc_tx_count(umt.priv) - umt.tx0;
	u32 sum = umt.w[0].sum;
	bool pass;

	if (umt.src == UMT_CH_IDLE) {
		pass = !umt.guard_bad && !umt.w[0].nonzero &&
		       !umt.w[1].nonzero && umt.w[0].zero >= 10 && tx >= 1000;
		umt.idle_passed = pass;
	} else {
		pass = !umt.guard_bad && !umt.w[1].nonzero && rx >= 1000 &&
		       tx >= 1000 && abs((int)(sum - rx)) <= 16;
	}
	umt_err("shadow ch%u: DEST sum %u (writes: %u nonzero, %u zero; first value %u), DEST+4 sum %u (%u nonzero, %u zero), dev2soc done +%u, tx done +%u: %s",
		umt.src, sum, umt.w[0].nonzero, umt.w[0].zero, umt.first,
		umt.w[1].sum, umt.w[1].nonzero, umt.w[1].zero, rx, tx,
		pass ? "PASS" :
		"FAIL (or too little traffic: tx +1000, on ch7 also rx +1000)");
}

static void umt_order_verdict(void)
{
	u32 rx = wav500_dc_rx_count(umt.priv) - umt.rx0;
	u32 sum = umt.w[0].sum;
	const char *v;

	if (umt.guard_bad)
		v = "FAIL: written outside DEST..DEST+7";
	else if (umt.w[1].nonzero)
		v = "FAIL: counts arrived at DEST+4 (word order)";
	else if (rx < 100)
		v = "too little traffic, repeat (dev2soc done +100 at least)";
	else if (sum > rx + 2 || rx > sum + 2)
		v = "FAIL: DEST sum does not match the completions (byte order, or counts lost or extra)";
	else
		v = "PASS";
	umt_err("order: DEST sum %u (writes: %u nonzero, %u zero; first value 0x%08x), DEST+4 sum %u (%u nonzero, %u zero), dev2soc done +%u: %s",
		sum, umt.w[0].nonzero, umt.w[0].zero, umt.first,
		umt.w[1].sum, umt.w[1].nonzero, umt.w[1].zero, rx, v);
}

static int umt_cmd_off(void)
{
	enum umt_mode mode = READ_ONCE(umt.mode);
	unsigned long flags;

	switch (mode) {
	case UMT_OFF:
		return 0;
	case UMT_REAL:
		/* without it nothing returns to the card: stop for good */
		wav500_dc_fail(umt.priv, "the UMT was turned off by hand");
		return 0;
	case UMT_SHADOW:
		umt_shadow_end();
		umt_shadow_verdict();
		return 0;
	case UMT_ORDER:
		umt_order_end();
		umt_order_verdict();
		return 0;
	default:
		break;
	}
	spin_lock_irqsave(&umt_lock, flags);
	if (umt.mode == mode)
		umt_off_report(umt_mode_name[mode], umt_off_locked());
	spin_unlock_irqrestore(&umt_lock, flags);
	umt_err("zero: dev2soc done +%u, tx done +%u while the card got zeros",
		wav500_dc_rx_count(umt.priv) - umt.rx0,
		wav500_dc_tx_count(umt.priv) - umt.tx0);
	return 0;
}

int wav500_dc_umt_command(const char *buf)
{
	int err;

	if (mutex_lock_interruptible(&umt_cmd_lock))
		return -ERESTARTSYS;
	if (!umt.ready)
		err = -ENODEV;
	else if (sysfs_streq(buf, "off"))
		err = umt_cmd_off();
	else if (umt.dead)
		err = -ENODEV;
	else if (READ_ONCE(umt.mode) != UMT_OFF)
		err = -EBUSY;
	else if (sysfs_streq(buf, "shadow"))
		err = umt_cmd_shadow(UMT_CH_RX);
	else if (sysfs_streq(buf, "shadow idle"))
		err = umt_cmd_shadow(UMT_CH_IDLE);
	else if (sysfs_streq(buf, "zero"))
		err = umt_cmd_zero();
	else if (sysfs_streq(buf, "order"))
		err = umt_cmd_order();
	else
		err = -EINVAL;
	mutex_unlock(&umt_cmd_lock);
	return err;
}

/* ---- 5-5: MSG1, called by wav500_dc.c ---- */

/*
 * -EPERM, -EBUSY, -ENODEV: refused, nothing was written. -EIO: something did
 * not take, everything has been put back. Process context.
 */
int wav500_dc_umt_msg1_start(bool live, u32 ep)
{
	struct wav500_msg1_counts *m = &umt.msg1;
	unsigned long flags;
	unsigned int i, u;
	int err;

	if (umt_idle_channel(UMT_CH_IDLE))
		return -EBUSY;
	spin_lock_irqsave(&umt_lock, flags);
	err = -ENODEV;
	if (!umt.ready || umt.dead || !g_cbm_base)
		goto out;
	err = -EPERM;
	if (umt.mode != UMT_REAL) {
		umt_err("MSG1 needs unit 0 at the card (load with dc_msg0_umt=1)");
		goto out;
	}
	err = -EBUSY;
	if (umt.msg1_dirty)
		goto out;
	umt.cbm_orig = cbm_rd();
	if (FIELD_GET(CBM_CTRL_WLAN_EP0, umt.cbm_orig)) {
		umt_err("CBM_CTRL %08x: the port 4 field is already set",
			umt.cbm_orig);
		goto out;
	}
	for (i = 0; i < 2; i++) {
		u = msg1_unit(i);
		umt.xdest_orig[i] = umt_rd(MCPY_UMTX(u, UMTX_DEST));
		umt.xperd_orig[i] = umt_rd(MCPY_UMTX(u, UMTX_PERD));
		umt.xmode_orig[i] = umt_rd(MCPY_UMTX(u, UMTX_MSG_MODE));
	}
	memset(&umt.msg1, 0, sizeof(umt.msg1));
	umt.msg1.witness = dc_msg1_witness;
	/* unit 0 writes to the card: the DRAM buffer is all ours */
	umt_shadow_reset();
	umt.msg1_dirty = true;

	err = cbm_ep_write(ep) ? 0 : -EIO;
	if (!err && dc_msg1_witness)
		err = msg1_unit_start(UMT_WIT_UNIT, lower_32_bits(umt.mem_dma) +
				      UMT_WIT_OFF, UMT_CH_IDLE, UMT_SHADOW_US);
	if (!err)
		err = msg1_unit_start(UMT_TX_UNIT, umt_shadow_dest(),
				      UMT_CH_IDLE, UMT_SHADOW_US);
	if (!err && live) {
		/*
		 * Nothing is armed. Before the unit may write to the card, it
		 * has to report nothing, into DRAM, after this very start.
		 */
		spin_unlock_irqrestore(&umt_lock, flags);
		msleep(UMT_SHADOW_US / 1000 * 5 / 2);
		spin_lock_irqsave(&umt_lock, flags);
		if (umt.dead || !umt.msg1_dirty) {
			err = -EIO;	/* stopped meanwhile, all put back */
			goto out;
		}
		msg1_collect_locked();
		umt_err("MSG1 before the card: unit 1 sum %u+%u (%u zero writes), witness %u+%u",
			m->w[0][0].sum, m->w[0][1].sum, m->w[0][1].zero,
			m->w[1][0].sum, m->w[1][1].sum);
		if (m->guard_bad || m->w[0][0].sum || m->w[0][1].sum ||
		    m->w[1][0].sum || m->w[1][1].sum) {
			err = -EIO;
		} else {
			msg1_unit_stop(UMT_TX_UNIT);
			err = msg1_unit_start(UMT_TX_UNIT, umt.card_dest,
					      UMT_CH_IDLE, dc_umt_period_us);
		}
	}
	if (err) {
		msg1_off_report("start failed", msg1_off_locked());
		err = -EIO;
		goto out;
	}
	umt_err("MSG1 %s: unit 1 DEST %08x period %u us, witness %s, CBM_CTRL %08x, TRG_MUX %08x, GCTRL %08x",
		live ? "to the card" : "shadow",
		umt_rd(MCPY_UMTX(UMT_TX_UNIT, UMTX_DEST)),
		live ? dc_umt_period_us : UMT_SHADOW_US,
		dc_msg1_witness ? "unit 2" : "none", cbm_rd(),
		umt_rd(MCPY_UMT_TRG_MUX), umt_rd(MCPY_GCTRL));
out:
	spin_unlock_irqrestore(&umt_lock, flags);
	return err;
}

/*
 * Takes what the units wrote to DRAM and copies the counts since the last
 * start. False: the units are off (the counts are what was last seen).
 * Any context.
 */
bool wav500_dc_umt_msg1_read(struct wav500_msg1_counts *c)
{
	unsigned long flags;
	bool on;

	spin_lock_irqsave(&umt_lock, flags);
	on = umt.ready && umt.msg1_dirty;
	if (on)
		msg1_collect_locked();
	*c = umt.msg1;
	spin_unlock_irqrestore(&umt_lock, flags);
	return on;
}

/*
 * Units off, last values in, the whole buffer checked. False: something is not
 * as it was. Process context.
 */
bool wav500_dc_umt_msg1_stop(const char *why, struct wav500_msg1_counts *c)
{
	unsigned long flags;
	bool ok = true;

	spin_lock_irqsave(&umt_lock, flags);
	if (umt.ready && umt.msg1_dirty) {
		ok = msg1_off_locked();
		msg1_off_report(why, ok);
	}
	spin_unlock_irqrestore(&umt_lock, flags);
	msleep(10);
	spin_lock_irqsave(&umt_lock, flags);
	if (umt.ready) {
		msg1_collect_locked();
		msg1_guard(0, UMT_MEM_BYTES / 4 - 1);
	}
	*c = umt.msg1;
	spin_unlock_irqrestore(&umt_lock, flags);
	return ok;
}

/* under umt_map_lock */
static int umt_format(u8 slot, char *buf, size_t size)
{
	const unsigned int u3 = UMT_RX2_UNIT;
	enum umt_mode mode;
	unsigned int u;
	int n;

	if (slot != 1) {
		if (!umt.u2.ready)
			return 0;
		return scnprintf(buf, size,
			"umt unit3 real=%d dead=%d GCTRL=%08x msg_mode=%u PERD=%u DEST=%08x TRG_MUX=%08x\n",
			umt.u2.real, umt.u2.dead, umt_rd(MCPY_GCTRL),
			umt_rd(MCPY_UMTX(u3, UMTX_MSG_MODE)),
			umt_rd(MCPY_UMTX(u3, UMTX_PERD)),
			umt_rd(MCPY_UMTX(u3, UMTX_DEST)),
			umt_rd(MCPY_UMT_TRG_MUX));
	}
	if (!umt.ready)
		return scnprintf(buf, size, "umt not set up\n");
	mode = READ_ONCE(umt.mode);
	n = scnprintf(buf, size,
		"umt mode=%s dead=%d msg0=%s idle_passed=%d dest=%u/%u/%u dest4=%u/%u/%u first=%u rx=+%u tx=+%u\n"
		"umt GCTRL=%08x msg_mode=%u PERD=%u DEST=%08x TRG_MUX=%08x MSG0=%08x MSG1=%08x\n",
		umt_mode_name[mode], umt.dead, dc_msg0_umt ? "umt" : "cpu",
		umt.idle_passed,
		umt.w[0].sum, umt.w[0].nonzero, umt.w[0].zero,
		umt.w[1].sum, umt.w[1].nonzero, umt.w[1].zero, umt.first,
		mode == UMT_OFF ? 0 : wav500_dc_rx_count(umt.priv) - umt.rx0,
		mode == UMT_OFF ? 0 : wav500_dc_tx_count(umt.priv) - umt.tx0,
		umt_rd(MCPY_GCTRL), umt_rd(MCPY_UMT_MSG_MODE),
		umt_rd(MCPY_UMT_PERD), umt_rd(MCPY_UMT_DEST),
		umt_rd(MCPY_UMT_TRG_MUX), umt_rd(MCPY_UMT_MSG(0)),
		umt_rd(MCPY_UMT_MSG(1)));
	for (u = UMT_TX_UNIT; u <= UMT_WIT_UNIT; u++)
		n += scnprintf(buf + n, size - n,
			"umt unit%u msg_mode=%u PERD=%u DEST=%08x MSG0=%08x MSG1=%08x\n",
			u, umt_rd(MCPY_UMTX(u, UMTX_MSG_MODE)),
			umt_rd(MCPY_UMTX(u, UMTX_PERD)),
			umt_rd(MCPY_UMTX(u, UMTX_DEST)),
			umt_rd(MCPY_UMTX(u, UMTX_MSG(0))),
			umt_rd(MCPY_UMTX(u, UMTX_MSG(1))));
	if (g_cbm_base)
		n += scnprintf(buf + n, size - n, "umt CBM_CTRL=%08x\n",
			       cbm_rd());
	return n;
}

/* process context */
int wav500_dc_umt_format(u8 slot, char *buf, size_t size)
{
	int n;

	mutex_lock(&umt_map_lock);
	n = umt_format(slot, buf, size);
	mutex_unlock(&umt_map_lock);
	return n;
}

void wav500_dc_umt_peer(struct wav500_priv *priv)
{
	WRITE_ONCE(umt.peer, priv);
}

void wav500_dc_umt_peer_gone(struct wav500_priv *priv)
{
	if (READ_ONCE(umt.peer) != priv)
		return;
	if (READ_ONCE(umt.mode) == UMT_ORDER)
		wav500_dc_umt_kill(1, "second radio removed");
	WRITE_ONCE(umt.peer, NULL);
}
