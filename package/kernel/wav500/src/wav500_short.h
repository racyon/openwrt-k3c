/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __WAV500_SHORT_H
#define __WAV500_SHORT_H

/* No kernel headers here: scripts/router-tests/shortframes/short_test.c */

/*
 * The card fills every received frame up to this length (without FCS), with
 * whatever its buffer held before: parts of other frames.
 */
#define WAV500_SHORT_FILL	64

/*
 * How much of the frame of @len bytes at @eth is the frame. @len where that
 * cannot be told, or is more than there is; never less than the header's 14.
 */
static inline unsigned int wav500_short_len(const u8 *eth, unsigned int len)
{
	const u8 *p = eth + 14;
	unsigned int type, n;

	if (len > WAV500_SHORT_FILL || len < 14 + 20)
		return len;
	type = eth[12] << 8 | eth[13];
	switch (type) {
	case 0x0800:
		n = p[2] << 8 | p[3];
		if (p[0] >> 4 != 4 || (p[0] & 15) < 5 || n < (p[0] & 15) * 4)
			return len;
		break;
	case 0x86dd:
		if (p[0] >> 4 != 6)
			return len;
		n = 40 + (p[4] << 8 | p[5]);
		break;
	case 0x0806:
		n = 8 + 2 * (p[4] + p[5]);
		break;
	default:
		/* 802.3: a length and not a type */
		if (!type || type > 1500)
			return len;
		n = type;
	}
	return 14 + n < len ? 14 + n : len;
}

#endif
