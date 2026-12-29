// SPDX-License-Identifier: GPL-2.0-only
//
// The decisions of the wireless uplink: which main router, which channel, when
// to look again. Nothing here touches the system, uplink.uc does what
// next_step() says and wireless.uc sets the radio up with it. Installed as
// k3c.uplink; tested by scripts/router-tests/uplink/logic_test.uc.

// 20 MHz channels the radios can use; as in wireless.uc
const CH5 = [ 36, 40, 44, 48, 149, 153, 157, 161, 165 ];
const CH5_PLUS = [ 36, 44, 149, 157 ];

export const FULL_SCAN = 60;	// s between scans of all channels: K3C's own Wi-Fi stops for them
const LAST_SCAN = 10;		// s between looks at the channel the main router was on
const SCAN_LIMIT = 20;		// s until a scan without an answer is given up
const JOIN_LIMIT = 25;		// s for one attempt to join
const KEY_HOLD = 60;		// s after a wrong password
const REFUSED_HOLD = 10;	// s after any other refusal
const SCAN_RETRY = 3;		// s after a scan the driver did not take

function channel_of(freq) {
	return freq > 5000 ? (freq - 5000) / 5 : (freq - 2407) / 5;
}

export function usable(freq) {
	let ch = channel_of(+freq);
	return freq > 5000 ? ch in CH5 : (ch >= 1 && ch <= 13 && ch == int(ch));
};

// iw writes every byte but printable ASCII as \xNN, the backslash too
function unescape(s) {
	let out = '';
	for (let i = 0; i < length(s); i++) {
		let h = substr(s, i, 2) == '\\x' ? substr(s, i + 2, 2) : '';
		if (match(h, /^[0-9a-f]{2}$/)) {
			out += chr(hex(h));
			i += 3;
		} else {
			out += substr(s, i, 1);
		}
	}
	return out;
}

// 'none', 'psk2', 'sae', 'sae-mixed', or 'other': nothing this radio can join
function encryption(b) {
	if (!b.rsn)
		return b.wpa || b.privacy ? 'other' : 'none';
	if (!('CCMP' in split(b.rsn.pairwise ?? '', ' ')))
		return 'other';
	let akm = split(b.rsn.akm ?? '', ' ');
	let psk = 'PSK' in akm || 'PSK/SHA-256' in akm;
	let sae = 'SAE' in akm;
	return psk && sae ? 'sae-mixed' : sae ? 'sae' : psk ? 'psk2' : 'other';
}

function finish(b) {
	let width = b.vht_width > 0 ? 80 : b.sec ? 40 : 20;
	return {
		bssid: b.bssid, ssid: b.ssid ?? '', freq: b.freq, signal: b.signal,
		width, sec: b.sec, enc: encryption(b), group: b.rsn?.group
	};
}

// the output of "iw dev X scan"
export function parse_scan(text) {
	let list = [], b = null, part = '';

	for (let line in split(text ?? '', '\n')) {
		let m = match(line, /^BSS ([0-9a-f:]{17})/);
		if (m) {
			if (b?.freq)
				push(list, finish(b));
			b = { bssid: m[1], signal: -100, vht_width: 0, sec: '' };
			part = '';
			continue;
		}
		if (!b)
			continue;
		// one tab: a new element, whose first line may hold its first value
		m = match(line, /^\t([^\t:*][^:]*):(.*)$/);
		if (m) {
			part = m[1];
			if (part == 'freq')
				b.freq = int(+trim(m[2]));
			else if (part == 'signal')
				b.signal = +(match(m[2], /-?[0-9.]+/)?.[0] ?? -100);
			else if (part == 'SSID')
				b.ssid = unescape(substr(m[2], 1));
			else if (part == 'capability')
				// the number: the small iw of the image has no words
				b.privacy = !!(hex(match(m[2], /\(0x([0-9a-fA-F]+)\)/)?.[1] ?? '0') & 0x10);
			else if (part == 'WPA')
				b.wpa = true;
			else if (part == 'RSN')
				b.rsn = {};
		}
		m = match(line, /\* ([^:]+): *(.*)$/);
		if (!m)
			continue;
		if (part == 'RSN' && b.rsn) {
			if (m[1] == 'Group cipher')
				b.rsn.group = m[2];
			else if (m[1] == 'Pairwise ciphers')
				b.rsn.pairwise = m[2];
			else if (m[1] == 'Authentication suites')
				b.rsn.akm = m[2];
		} else if (part == 'HT operation' && m[1] == 'secondary channel offset') {
			b.sec = m[2] == 'above' ? '+' : m[2] == 'below' ? '-' : '';
		} else if (part == 'VHT operation' && m[1] == 'channel width') {
			b.vht_width = int(+(match(m[2], /^[0-9]+/)?.[0] ?? 0));
		}
	}
	if (b?.freq)
		push(list, finish(b));
	return list;
};

const FITS = {
	'none': [ 'none' ],
	'psk2': [ 'psk2', 'sae-mixed' ],
	'sae': [ 'sae', 'sae-mixed' ],
	'sae-mixed': [ 'psk2', 'sae', 'sae-mixed' ]
};

function same_name(list, want, own) {
	return filter(list, (b) => b.ssid == want.ssid && !(b.bssid in (own ?? [])) &&
				   (!want.bssid || b.bssid == lc(want.bssid)));
}

// the strongest one that fits, never one of K3C's own; null: none
export function pick_main(list, want, own) {
	let best = null;
	for (let b in same_name(list, want, own))
		if (usable(b.freq) && b.enc in (FITS[want.enc] ?? []) && (!best || b.signal > best.signal))
			best = b;
	return best;
};

// for the status page, when pick_main() found none
export function why_none(list, want, own) {
	let seen = filter(same_name(list, want, own), (b) => usable(b.freq));
	return length(seen) ? 'unsupported_enc' : 'not_found';
};

// K3C's own Wi-Fi on the main router's channel, not wider than cfg.width
export function ap_channel(main, cfg) {
	let freq = main.freq, ch = channel_of(freq), sec = '';
	let width = min(main.width ?? 20, cfg?.width ?? 20, freq > 5000 ? 80 : 40);

	if (width >= 40)
		sec = freq < 5000 ? main.sec ?? '' : ch == 165 ? '' : ch in CH5_PLUS ? '+' : '-';
	if (!sec)
		width = 20;
	let cf1 = width == 80 ? (ch < 100 ? 5210 : 5775) :
		  width == 40 ? freq + (sec == '+' ? 10 : -10) : freq;
	return { freq, channel: ch, width, cf1, sec };
};

function text_ok(s, from, to) {
	if (type(s) != 'string' || length(s) < from || length(s) > to)
		return false;
	// byte by byte: a pattern stops at a zero
	for (let i = 0; i < length(s); i++)
		if (ord(s, i) < 32 || ord(s, i) == 127)
			return false;
	return true;
}

// the encryption of /etc/config/wireless as it is used here; null: not offered
export function uplink_encryption(value) {
	let base = split(value ?? 'none', '+')[0];
	if (base == 'psk-mixed')
		base = 'psk2';
	return base in [ 'none', 'psk2', 'sae', 'sae-mixed' ] ? base : null;
};

// { ssid, bssid, enc, key } of a wifi-iface in station mode, or { why, error }.
// The values go to wpa_supplicant, uci and the status page.
export function check_want(cfg) {
	let ssid = cfg.ssid, bssid = cfg.bssid ?? '', key = cfg.key ?? '';
	let enc = uplink_encryption(cfg.encryption);

	if (!text_ok(ssid, 1, 32))
		return { why: 'bad_config', error: 'the network name must be 1 to 32 bytes' };
	if (bssid != '' && !(type(bssid) == 'string' && match(bssid, /^[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}$/)))
		return { why: 'bad_config', error: 'bad bssid' };
	if (!enc)
		return { why: 'unsupported_enc', error: 'this encryption is not supported' };
	if (enc == 'none') {
		key = '';
	} else {
		let digits = type(key) == 'string' && length(key) == 64 && match(key, /^[0-9a-fA-F]+$/);
		if (digits ? enc != 'psk2' : !text_ok(key, 8, 63))
			return { why: 'wrong_key', error: 'the password must be 8 to 63 characters' };
	}
	return { ssid, bssid: lc(bssid), enc, key };
};

// The whole configuration, or null for values that must not get into it. One
// channel only: wpa_supplicant is not to look around by itself.
export function supplicant_conf(want, freq) {
	if (type(want.ssid) != 'string' || !length(want.ssid) || length(want.ssid) > 32 || !usable(freq))
		return null;
	if (want.bssid && !match(want.bssid, /^[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}$/))
		return null;
	let lines = [
		'ap_scan=1', 'sae_pwe=2', 'network={',
		`\tssid=${hexenc(want.ssid)}`,
		want.bssid ? `\tbssid=${lc(want.bssid)}` : '\tbssid=any',
		`\tscan_freq=${+freq}`, `\tfreq_list=${+freq}`
	];
	if (want.enc == 'none') {
		push(lines, '\tkey_mgmt=NONE');
	} else if (want.enc in [ 'psk2', 'sae', 'sae-mixed' ]) {
		// 64 digits are the finished key, which WPA3 has no use for
		let digits = length(want.key ?? '') == 64 && match(want.key, /^[0-9a-fA-F]+$/);
		if (digits ? want.enc != 'psk2' : !text_ok(want.key, 8, 63))
			return null;
		push(lines,
		     '\tproto=RSN', '\tpairwise=CCMP', '\tgroup=CCMP TKIP',
		     `\tkey_mgmt=${want.enc == 'sae' ? 'SAE' : 'WPA-PSK WPA-PSK-SHA256' + (want.enc == 'psk2' ? '' : ' SAE')}`,
		     `\tieee80211w=${want.enc == 'sae' ? 2 : 1}`,
		     // up to the last quote of the line, so quotes and # inside are fine
		     digits ? `\tpsk=${want.key}` : `\tpsk="${want.key}"`);
	} else {
		return null;
	}
	return join('\n', lines) + '\n}\n';
};

// A line wpa_supplicant writes. Names of networks are in some of them: only what
// stands in front of the name or at the very end is looked at.
export function parse_event(line) {
	let m = match(line ?? '', /^[^ ]+: CTRL-EVENT-([A-Z-]+) ?(.*)$/);
	if (!m)
		return null;
	let what = m[1], rest = m[2];
	if (what == 'CONNECTED')
		return { type: 'connected' };
	if (what == 'DISCONNECTED')
		return { type: 'lost' };
	if (what == 'SSID-TEMP-DISABLED')
		return match(rest, / reason=WRONG_KEY$/) ? { type: 'wrong_key' } : { type: 'rejected' };
	if (what == 'AUTH-REJECT')
		// SAE answers a wrong password with status 1
		return match(rest, / auth_type=3 .*status_code=1$/) ? { type: 'wrong_key' } : { type: 'rejected' };
	if (what == 'ASSOC-REJECT')
		return { type: 'rejected' };
	if (what == 'CHANNEL-SWITCH' || what == 'STARTED-CHANNEL-SWITCH') {
		m = match(rest, /^freq=([0-9]+)/);
		if (!m)
			return null;
		let ev = { type: 'switch', freq: +m[1] };
		let width = match(rest, / ch_width=([0-9]+) MHz/);
		if (width) {
			let off = match(rest, / ch_offset=(-?[0-9]+) /);
			ev.width = min(+width[1], 80);
			ev.sec = off?.[1] == '1' ? '+' : off?.[1] == '-1' ? '-' : '';
		}
		return ev;
	}
	return null;
};

export function new_state(want, own) {
	return { state: 'off', why: null, want, own: own ?? [], main: null, freq: null, since: 0 };
};

function look(s, freq, now) {
	s.scan = { freq, at: now };
	s.last_look = now;
	if (!freq)
		s.last_full = now;
	return { do: 'scan', freq };
}

// the channel it was on costs K3C's Wi-Fi nothing; all of them once a minute
function look_again(s, now) {
	if (now < (s.hold ?? 0))
		return [];
	if (s.freq && now - (s.last_look ?? -LAST_SCAN) >= LAST_SCAN && !s.missed)
		return [ look(s, s.freq, now) ];
	if (now - (s.last_full ?? -FULL_SCAN) >= FULL_SCAN)
		return [ look(s, null, now) ];
	if (s.freq && now - s.last_look >= LAST_SCAN)
		return [ look(s, s.freq, now) ];
	return [];
}

function give_up(s, why, hold, now) {
	s.state = 'searching';
	s.why = why;
	s.since = now;
	s.hold = now + hold;
	s.missed = false;
	return [ { do: 'stop' } ];
}

// Event: { type } of parse_event() or 'start' (with list: what was seen just
// before), 'end', 'tick', 'scan' (with list), 'scan_failed', 'overlap' (the
// main router's network is the LAN's), 'free' (it is not any more). Actions in
// order: { do: 'scan', freq (null: all) }, { do: 'channel', main } for K3C's
// own Wi-Fi, { do: 'connect', main }, { do: 'stop' } the supplicant and
// whatever goes out by the uplink.
export function next_step(state, event, now) {
	let s = { ...state }, actions = [], t = event?.type;

	if (t == 'end') {
		s.state = 'off';
		s.why = s.scan = null;
		return { state: s, actions: [ { do: 'stop' } ] };
	}

	// held: no link and so no address, until the LAN's address changes
	if (t == 'overlap' && s.state != 'off') {
		s.state = 'held';
		s.why = 'overlap';
		s.scan = null;
		s.since = now;
		return { state: s, actions: [ { do: 'stop' } ] };
	}
	if (s.state == 'held') {
		if (t == 'free') {
			s.state = 'searching';
			s.why = null;
			s.since = now;
			s.hold = now;
			s.missed = false;
			actions = [ look(s, s.freq, now) ];
		}
		return { state: s, actions };
	}

	if (s.state == 'off') {
		if (t == 'start') {
			s.state = 'searching';
			s.since = now;
			if (event.list) {
				s.scan = { freq: null, at: now };
				s.last_look = s.last_full = now;
				return next_step(s, { type: 'scan', list: event.list }, now);
			}
			actions = look_again(s, now);
		}
		return { state: s, actions };
	}

	if (s.state == 'searching') {
		if (t == 'scan' && s.scan) {
			let freq = s.scan.freq, main = pick_main(event.list ?? [], s.want, s.own);
			s.scan = null;
			if (main) {
				// every time: the access point may not be where it was
				push(actions, { do: 'channel', main }, { do: 'connect', main });
				s.state = 'connecting';
				s.main = main;
				s.freq = main.freq;
				s.since = now;
				s.missed = false;
			} else {
				// a wrong password stays on the page until something else is known
				if (!freq || !s.why)
					s.why = why_none(event.list ?? [], s.want, s.own);
				s.missed = !!freq;
				actions = freq ? look_again(s, now) : [];
			}
		} else if (t == 'scan_failed' && s.scan) {
			// soon again, not only after the usual pause
			if (s.scan.freq)
				s.last_look = now - LAST_SCAN + SCAN_RETRY;
			else
				s.last_full = now - FULL_SCAN + SCAN_RETRY;
			s.scan = null;
		} else if (t == 'tick' && (!s.scan || now - s.scan.at >= SCAN_LIMIT)) {
			s.scan = null;
			actions = look_again(s, now);
		}
		return { state: s, actions };
	}

	if (t == 'switch' && (event.freq != s.freq || (event.width && event.width != s.main?.width))) {
		if (!usable(event.freq)) {
			s.freq = null;
			return { state: s, actions: give_up(s, 'not_found', 0, now) };
		}
		s.freq = event.freq;
		s.main = { ...s.main, freq: event.freq };
		if (event.width)
			s.main = { ...s.main, width: event.width, sec: event.sec };
		return { state: s, actions: [ { do: 'channel', main: s.main } ] };
	}

	if (s.state == 'connecting') {
		if (t == 'connected') {
			s.state = 'connected';
			s.why = null;
			s.since = now;
		} else if (t == 'wrong_key') {
			actions = give_up(s, 'wrong_key', KEY_HOLD, now);
		} else if (t == 'rejected' || (t == 'tick' && now - s.since >= JOIN_LIMIT)) {
			actions = give_up(s, 'refused', REFUSED_HOLD, now);
		}
	} else if (t == 'lost') {
		// back at once if it was only a hiccup
		actions = give_up(s, null, 0, now);
		push(actions, look(s, s.freq, now));
	}
	return { state: s, actions };
};

/* ---- K3C's own radios ---- */

// { channel, htmode } of a wifi-device (dev) that follows the main router:
// never wider than configured
export function follow_config(dev, main) {
	let htmode = dev.htmode ?? (main.freq > 5000 ? 'VHT80' : 'HT20');
	let none = htmode == 'NOHT' || htmode == 'NONE';
	let digits = match(htmode, /([0-9]+)/);
	let ap = ap_channel(main, { width: none || !digits ? 20 : +digits[1] });
	let prefix = main.freq > 5000 && substr(htmode, 0, 1) == 'V' ? 'VHT' : 'HT';

	if (!none)
		htmode = ap.width == 20 ? `${prefix}20` :
			 main.freq < 5000 ? `HT40${ap.sec}` : `${prefix}${ap.width}`;
	return { channel: ap.channel, htmode };
};

// the channel in "iw dev X info"; null: the interface has none
export function parse_channel(text) {
	let m = match(text ?? '', /\n\tchannel [0-9]+ \(([0-9]+) MHz\), width: ([0-9]+) MHz(, center1: ([0-9]+) MHz)?/);
	return m ? { freq: +m[1], width: +m[2], cf1: +(m[4] ?? m[1]) } : null;
};

// does the access point (parse_channel) have to move for ap_channel()'s result
export function must_move(now, ap) {
	return !now || now.freq != ap.freq || now.width != ap.width ||
	       (ap.width > 20 && now.cf1 != ap.cf1);
};

// the arguments of hostapd's switch_chan; vht: the 5 GHz radio runs with it
export function switch_args(ap, vht) {
	return {
		freq: ap.freq, bcn_count: 5, bandwidth: ap.width, center_freq1: ap.cf1,
		sec_channel_offset: ap.sec == '+' ? 1 : ap.sec == '-' ? -1 : 0,
		ht: true, vht: !!vht && ap.freq > 5000
	};
};

// The addresses K3C's own access points and uplink have or may get, from the
// LAN address: +1 and +3 for the two radios, further ones as wireless.uc
// makes them
export function own_macs(lan_mac) {
	let base = map(split(lc(lan_mac ?? ''), ':'), (v) => hex(v));
	if (length(base) != 6)
		return [];
	let text = (b) => join(':', map(b, (v) => sprintf('%02x', v)));
	let out = [ text(base) ];
	for (let off in [ 1, 3 ]) {
		let b = [ ...base ], carry = off;
		for (let i = 5; i >= 0 && carry; i--) {
			let v = b[i] + carry;
			b[i] = v & 0xff;
			carry = v >> 8;
		}
		push(out, text(b));
		for (let k = 1; k < 4; k++) {
			let c = [ ...b ];
			c[0] = ((c[0] | 0x02) ^ (k << 2)) & 0xff;
			push(out, text(c));
		}
	}
	return out;
};

/* ---- the list of the status page ---- */

export function utf8_ok(s) {
	for (let i = 0; i < length(s); i++) {
		let c = ord(s, i);
		if (c < 0x80)
			continue;
		let n = c >= 0xc2 && c <= 0xdf ? 1 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : 0;
		if (!n)
			return false;
		let first = ord(s, i + 1);
		if ((c == 0xe0 && first < 0xa0) || (c == 0xed && first > 0x9f) ||
		    (c == 0xf0 && first < 0x90) || (c == 0xf4 && first > 0x8f))
			return false;
		for (let k = 1; k <= n; k++) {
			let d = ord(s, i + k);
			if (d == null || d < 0x80 || d > 0xbf)
				return false;
		}
		i += n;
	}
	return true;
};

// One entry per name and band, the strongest, without K3C's own and hidden
// ones. ok false: cannot be chosen.
export function page_list(list, own) {
	let best = {};

	for (let b in list) {
		let named = false;
		for (let i = 0; i < length(b.ssid); i++)
			named ||= ord(b.ssid, i) != 0;
		if (!named || b.bssid in (own ?? []))
			continue;
		let band = b.freq > 5000 ? '5g' : '2g';
		let key = band + hexenc(b.ssid);
		if (best[key] && best[key].signal >= b.signal)
			continue;
		let readable = utf8_ok(b.ssid) && text_ok(b.ssid, 1, 32);
		best[key] = {
			ssid: readable ? b.ssid : null, band, freq: b.freq, signal: b.signal,
			enc: b.enc, ok: readable && usable(b.freq) && b.enc != 'other',
			device: b.device ?? null
		};
	}
	return sort(values(best), (a, b) => b.signal - a.signal);
};

/* ---- the networks under the uplink ---- */

// "a.b.c.d/n" -> [ number, n ], null: not an address
function cidr(s) {
	let m = match(s ?? '', /^([0-9]+)\.([0-9]+)\.([0-9]+)\.([0-9]+)\/([0-9]+)$/);
	if (!m || +m[5] > 32)
		return null;
	let v = 0;
	for (let i = 1; i <= 4; i++) {
		if (+m[i] > 255)
			return null;
		v = v * 256 + +m[i];
	}
	return [ v, +m[5] ];
}

// do two networks share addresses
export function overlaps(a, b) {
	let x = cidr(a), y = cidr(b);
	if (!x || !y)
		return false;
	let shift = 32 - min(x[1], y[1]);
	return (x[0] >> shift) == (y[0] >> shift);
};

// Has the bridge learned @mac on one of the @wired ports (port numbers)?
// @bytes: /sys/class/net/<bridge>/brforward, records of 16 bytes (struct
// __fdb_entry: address, port low byte, is_local, ageing, port high byte)
export function fdb_wired_has(bytes, mac, wired) {
	let want = lc(mac ?? '');

	for (let at = 0; at + 16 <= length(bytes ?? ''); at += 16) {
		if (ord(bytes, at + 7) || !((ord(bytes, at + 6) | (ord(bytes, at + 12) << 8)) in wired))
			continue;
		let m = [];
		for (let i = 0; i < 6; i++)
			push(m, sprintf('%02x', ord(bytes, at + i)));
		if (join(':', m) == want)
			return true;
	}
	return false;
};
