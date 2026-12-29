/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What becomes of a routed flow that goes by way of the client interface: to
 * the access point joined, or from it. No kernel dependencies:
 * scripts/router-tests/uplink/flow_test.c runs it on a PC.
 *
 * Every radio that takes flows is asked, so the ends are named as seen by the
 * one that is asked: of its own or of the other radio.
 */
#ifndef _WAV500_UPLINK_FLOW_H_
#define _WAV500_UPLINK_FLOW_H_

#ifndef __KERNEL__
#include <stdbool.h>
#endif

enum wav500_end {
	WAV500_END_OTHER,	/* a bridge, a tunnel, unknown */
	WAV500_END_WIRED,	/* a LAN port */
	WAV500_END_WAN,		/* the cable WAN port */
	WAV500_END_AP_SAME,	/* a station of our own access points */
	WAV500_END_AP_OTHER,
	WAV500_END_UPLINK_SAME,	/* the client interface */
	WAV500_END_UPLINK_OTHER,
};

enum wav500_uplink_do {
	WAV500_UPLINK_NOT,	/* the client has no part: as ever */
	WAV500_UPLINK_CPU,	/* refused, the processor carries it */
	WAV500_UPLINK_PASS,	/* not for this radio to take */
	WAV500_UPLINK_SEND,	/* a session of ours to the access point */
	WAV500_UPLINK_DOWN,	/* to a station of ours, from the access point */
};

/*
 * @on: the switch dc_uplink_hw. @up: the client is connected and authorized.
 * @ready: the packet engine's frames reach the card of the radio asked.
 * @snat, @dnat: an IPv4 flow that rewrites its source or its destination.
 * @plain: an IPv4 flow that rewrites neither, as with one network over the LAN
 * and the access point's (relayd).
 *
 * Out goes what hides behind the client's address or is plain, in comes the
 * other half of that. Nothing goes out of the radio it came in on.
 */
static inline enum wav500_uplink_do
wav500_uplink_verdict(enum wav500_end in, enum wav500_end out, bool on,
		      bool up, bool ready, bool snat, bool dnat, bool plain)
{
	bool from = in == WAV500_END_UPLINK_SAME ||
		    in == WAV500_END_UPLINK_OTHER;
	bool to = out == WAV500_END_UPLINK_SAME ||
		  out == WAV500_END_UPLINK_OTHER;

	if (!from && !to)
		return WAV500_UPLINK_NOT;
	if (!on || !up || (from && to))
		return WAV500_UPLINK_CPU;

	if (to) {
		if (!snat && !plain)
			return WAV500_UPLINK_CPU;
		/* the radio of the client judges */
		if (out == WAV500_END_UPLINK_OTHER)
			return WAV500_UPLINK_PASS;
		if (ready && (in == WAV500_END_WIRED ||
			      in == WAV500_END_AP_OTHER))
			return WAV500_UPLINK_SEND;
		return WAV500_UPLINK_CPU;
	}

	if (!dnat && !plain)
		return WAV500_UPLINK_CPU;
	switch (out) {
	case WAV500_END_WIRED:		/* the conduit installs it itself */
	case WAV500_END_AP_OTHER:	/* the station's radio judges */
		return WAV500_UPLINK_PASS;
	case WAV500_END_AP_SAME:
		return in == WAV500_END_UPLINK_OTHER ? WAV500_UPLINK_DOWN :
						       WAV500_UPLINK_CPU;
	default:
		return WAV500_UPLINK_CPU;
	}
}

#endif /* _WAV500_UPLINK_FLOW_H_ */
