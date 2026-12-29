/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the client role decides about the access point it has joined: whether it
 * has gone, and whether the client can go along to another channel. No kernel
 * dependencies: scripts/router-tests/uplink/watch_test.c runs it on a PC.
 *
 * Channels are numbers; widths are 0: 20, 1: 40, 2: 80 MHz, and "cf1" is the
 * channel at the centre, as in wav500_sta_ie.h.
 */
#ifndef _WAV500_STA_WATCH_H_
#define _WAV500_STA_WATCH_H_

#ifndef __KERNEL__
#include <stdbool.h>
#endif

#include "wav500_sta_ie.h"

/* nothing heard of it for this long: ask */
#define WAV500_WATCH_QUIET_MS	3000
#define WAV500_WATCH_ASKS	3
/* between two looks, and so between two questions */
#define WAV500_WATCH_TICK_MS	1000

enum wav500_watch_do {
	WAV500_WATCH_WAIT,
	WAV500_WATCH_ASK,
	WAV500_WATCH_LOST,
};

/*
 * At every look: @quiet_ms since the access point was heard last, @asked counts
 * the questions since it fell silent.
 */
static inline enum wav500_watch_do wav500_watch_step(uint32_t quiet_ms,
						     uint8_t *asked)
{
	if (quiet_ms < WAV500_WATCH_QUIET_MS) {
		*asked = 0;
		return WAV500_WATCH_WAIT;
	}
	if (*asked >= WAV500_WATCH_ASKS)
		return WAV500_WATCH_LOST;
	(*asked)++;
	return WAV500_WATCH_ASK;
}

/* no longer than this: until then silence does not count */
#define WAV500_CSA_DELAY_MAX_MS	10000

/* until an announced switch: @count beacon intervals of @bi time units */
static inline uint32_t wav500_csa_delay_ms(uint8_t count, uint16_t bi)
{
	uint32_t tu = !bi || bi > 1000 ? 100 : bi;
	uint32_t ms = (count ? count : 1) * tu * 1024 / 1000;

	return ms < WAV500_CSA_DELAY_MAX_MS ? ms : WAV500_CSA_DELAY_MAX_MS;
}

/*
 * May a client of channel @chan, @width around @cf1, stay with a radio that
 * works on @r_chan, @r_width around @r_cf1? Not on another channel, not
 * narrower, and with VHT not wider either.
 */
static inline bool wav500_sta_fits(uint8_t chan, uint8_t width, uint8_t cf1,
				   bool vht, uint8_t r_chan, uint8_t r_width,
				   uint8_t r_cf1)
{
	return chan == r_chan &&
	       wav500_common_width(chan, width, cf1, r_width, r_cf1) == width &&
	       !(vht && r_width > width);
}

/*
 * The access point goes to channel @chan, @n_width around @n_cf1. A client that
 * joined at @width keeps that width, and @cf1 says where. False: it cannot, and
 * has to join anew.
 */
static inline bool wav500_csa_follow(uint8_t chan, uint8_t width, bool vht,
				     uint8_t n_width, uint8_t n_cf1,
				     uint8_t *cf1)
{
	if (n_width < width || (vht && n_width > width))
		return false;
	if (!width)
		*cf1 = chan;
	else if (width == n_width)
		*cf1 = n_cf1;
	else
		*cf1 = wav500_cf40(chan, n_width, n_cf1);
	return true;
}

/* the centre of the @width that holds @chan, for a test's announcement */
static inline uint8_t wav500_block_center(uint8_t chan, uint8_t width)
{
	uint8_t base, size;

	if (!width)
		return chan;
	if (chan < 36)		/* 2.4 GHz */
		return chan <= 6 ? chan + 2 : chan - 2;
	base = chan >= 149 ? 149 : 36;
	size = 4 << width;	/* in channel numbers */
	return base + (chan - base) / size * size + size / 2 - 2;
}

#endif /* _WAV500_STA_WATCH_H_ */
