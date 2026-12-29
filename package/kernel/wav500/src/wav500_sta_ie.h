/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the client role reads out of received frames. No kernel dependencies:
 * scripts/router-tests/uplink/ie_test.c runs it on a PC. All of it comes from
 * the air: a length is checked before a byte is read.
 *
 * Widths are 0: 20, 1: 40, 2: 80 MHz, as the firmware takes them; "cf1" is the
 * channel number at the centre.
 */
#ifndef _WAV500_STA_IE_H_
#define _WAV500_STA_IE_H_

#ifdef __KERNEL__
#include <linux/string.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#endif

#define WAV500_IE_HDR		24	/* header of a management frame */
#define WAV500_IE_ASSOC_RESP	30	/* ... then capability, status, AID */
#define WAV500_IE_CCMP_HDR	8

/* what an association answer or a beacon says about the access point */
struct wav500_assoc_info {
	uint16_t status, aid;
	const uint8_t *ht, *vht;	/* capabilities: 26 and 12 bytes */
	uint8_t rates[16], n_rates;	/* as sent, with the basic bit */
	uint8_t wmm;
};

struct wav500_csa_info {
	uint8_t chan, count, mode, width, cf1;
};

struct wav500_op_info {
	uint8_t width, cf1;
};

/* The element at @*pos: 1, 0 at the end, -1 if it does not fit in what is left */
static inline int wav500_ie_next(const uint8_t *ies, size_t len, size_t *pos,
				 uint8_t *id, uint8_t *n, const uint8_t **data)
{
	size_t i = *pos;

	if (i >= len)
		return 0;
	if (len - i < 2 || ies[i + 1] > len - i - 2)
		return -1;
	*id = ies[i];
	*n = ies[i + 1];
	*data = ies + i + 2;
	*pos = i + 2 + *n;
	return 1;
}

/* 0, or -1 for elements that do not end where the buffer does */
static inline int wav500_ies_parse(const uint8_t *ies, size_t len,
				   struct wav500_assoc_info *out)
{
	const uint8_t *d;
	size_t pos = 0, k;
	uint8_t id, n;
	int r;

	memset(out, 0, sizeof(*out));
	while ((r = wav500_ie_next(ies, len, &pos, &id, &n, &d)) > 0) {
		switch (id) {
		case 1:		/* supported rates */
		case 50:	/* and the further ones */
			for (k = 0; k < n && out->n_rates < sizeof(out->rates);
			     k++)
				out->rates[out->n_rates++] = d[k];
			break;
		case 45:	/* HT capabilities */
			if (n >= 26)
				out->ht = d;
			break;
		case 191:	/* VHT capabilities */
			if (n >= 12)
				out->vht = d;
			break;
		case 221:	/* WMM, information or parameters */
			if (n >= 6 && !d[0] && d[1] == 0x50 && d[2] == 0xf2 &&
			    d[3] == 2 && d[4] <= 1)
				out->wmm = 1;
			break;
		}
	}
	return r;
}

/* A whole (re)association answer. 0, or -1 if too short or malformed */
static inline int wav500_assoc_resp_parse(const uint8_t *f, size_t len,
					  struct wav500_assoc_info *out)
{
	if (len < WAV500_IE_ASSOC_RESP ||
	    wav500_ies_parse(f + WAV500_IE_ASSOC_RESP,
			     len - WAV500_IE_ASSOC_RESP, out))
		return -1;
	out->status = f[26] | f[27] << 8;
	out->aid = (f[28] | f[29] << 8) & 0x3fff;
	return 0;
}

static inline int wav500_near(uint8_t a, uint8_t b, int d)
{
	return (int)a - b <= d && (int)b - a <= d;
}

/*
 * The announcement of a channel change, in the elements of a beacon or of the
 * action frame. 1: found, 0: none, -1: malformed
 */
static inline int wav500_csa_parse(const uint8_t *ies, size_t len,
				   struct wav500_csa_info *out)
{
	uint8_t id, n, iid, in, second = 0, wide = 0, seg0 = 0;
	const uint8_t *d, *in_d;
	size_t pos = 0, in_pos;
	int r, found = 0;

	memset(out, 0, sizeof(*out));
	while ((r = wav500_ie_next(ies, len, &pos, &id, &n, &d)) > 0) {
		if (id == 37 && n >= 3) {
			out->mode = d[0];
			out->chan = d[1];
			out->count = d[2];
			found = 1;
		} else if (id == 60 && n >= 4 && !found) {
			/* the extended one has the operating class second */
			out->mode = d[0];
			out->chan = d[2];
			out->count = d[3];
			found = 1;
		} else if (id == 62 && n >= 1) {
			second = d[0];
		} else if (id == 194 && n >= 3) {
			wide = d[0];
			seg0 = d[1];
		} else if (id == 196) {
			/* the wrapper: the same element inside it */
			in_pos = 0;
			while (wav500_ie_next(d, n, &in_pos, &iid, &in,
					      &in_d) > 0) {
				if (iid == 194 && in >= 3) {
					wide = in_d[0];
					seg0 = in_d[1];
				}
			}
		}
	}
	if (r < 0)
		return -1;
	if (!found || !out->chan)
		return 0;
	if (wide && seg0) {
		if (!wav500_near(out->chan, seg0, 6))	/* 160 MHz: its half */
			seg0 = out->chan < seg0 ? seg0 - 8 : seg0 + 8;
		if (wav500_near(out->chan, seg0, 6)) {
			out->width = 2;
			out->cf1 = seg0;
			return 1;
		}
	}
	if (second == 1) {
		out->width = 1;
		out->cf1 = out->chan + 2;
	} else if (second == 3 && out->chan > 2) {
		out->width = 1;
		out->cf1 = out->chan - 2;
	}
	return 1;
}

/*
 * How wide the access point of channel number @primary works now, from the HT
 * and VHT operation elements. 0, or -1 for malformed elements
 */
static inline int wav500_op_parse(const uint8_t *ies, size_t len,
				  uint8_t primary, struct wav500_op_info *out)
{
	const uint8_t *d, *vht = NULL;
	size_t pos = 0;
	uint8_t id, n, seg0;
	int r;

	out->width = 0;
	out->cf1 = primary;
	while ((r = wav500_ie_next(ies, len, &pos, &id, &n, &d)) > 0) {
		if (id == 61 && n >= 22 && d[0] == primary && (d[1] & 4)) {
			/* "any width": the second channel, above or below */
			if ((d[1] & 3) == 1) {
				out->width = 1;
				out->cf1 = primary + 2;
			} else if ((d[1] & 3) == 3 && primary > 2) {
				out->width = 1;
				out->cf1 = primary - 2;
			}
		} else if (id == 192 && n >= 5) {
			vht = d;
		}
	}
	if (r < 0)
		return -1;
	if (out->width == 1 && vht && vht[0] >= 1) {
		seg0 = vht[1];
		if (vht[0] == 2)	/* old form of 160 MHz */
			seg0 = primary < seg0 ? seg0 - 8 : seg0 + 8;
		if (wav500_near(primary, seg0, 6)) {
			out->width = 2;
			out->cf1 = seg0;
		}
	}
	return 0;
}

/* the centre of the 40 MHz that hold @primary */
static inline uint8_t wav500_cf40(uint8_t primary, uint8_t width, uint8_t cf1)
{
	if (width < 2)
		return cf1;
	return primary < cf1 ? cf1 - 4 : cf1 + 4;
}

/* the width two users of one primary channel have in common */
static inline uint8_t wav500_common_width(uint8_t primary, uint8_t w1,
					  uint8_t cf1, uint8_t w2, uint8_t cf2)
{
	uint8_t w = w1 < w2 ? w1 : w2;

	if (w == 2 && cf1 == cf2)
		return 2;
	if (w && wav500_cf40(primary, w1, cf1) == wav500_cf40(primary, w2, cf2))
		return 1;
	return 0;
}

/*
 * A protected unicast management frame comes up decrypted but with its CCMP
 * header still there. Takes it out: the new length, or 0 if there is none.
 */
static inline size_t wav500_strip_ccmp(uint8_t *f, size_t len)
{
	const size_t body = WAV500_IE_HDR + WAV500_IE_CCMP_HDR;

	/* byte 2 of the header is reserved, byte 3 has the "extended IV" bit */
	if (len < body || f[WAV500_IE_HDR + 2] || !(f[WAV500_IE_HDR + 3] & 0x20))
		return 0;
	memmove(f + WAV500_IE_HDR, f + body, len - body);
	return len - WAV500_IE_CCMP_HDR;
}

#endif /* _WAV500_STA_IE_H_ */
