#!/usr/bin/ucode
// SPDX-License-Identifier: GPL-2.0-only
//
// K3C wireless uplink: looks after the one connection to another router's Wi-Fi
// (the main router).
//
//   uplink.uc run <config.json>	started by wireless.uc (see there)
//   uplink.uc scan			the networks for the LuCI page, as JSON
//   uplink.uc probe <dev> <address>	is the address there? (used by "run")
//
// What to do is next_step() of k3c.uplink. Here it is carried out: the scans,
// wpa_supplicant on one channel, K3C's access point to that channel, relayd for
// the same-network style, and the status file. netifd runs DHCP on the network
// of the uplink (wwan) as soon as the link is up, and ends it when the link
// goes. That network is never taken down or up from here: netifd would set the
// radio up again without the uplink, and with it, and so on.
//
// The password is in the config files only (mode 600): never on a command line,
// in the log or in the status.
'use strict';

import * as fs from 'fs';
import * as uloop from 'uloop';
import * as libubus from 'ubus';
import { cursor } from 'uci';
import { parse_scan, parse_event, parse_channel, must_move, new_state, next_step, ap_channel,
	 supplicant_conf, switch_args, own_macs, page_list, overlaps, fdb_wired_has } from 'k3c.uplink';

const RUN = getenv('WAV500_RUN') ?? '/var/run/wav500';
const SYS = getenv('WAV500_SYS') ?? '/sys';
const ARP = getenv('K3C_ARP') ?? '/proc/net/arp';

const TICK = 500;		// ms
const MOVE_CHECK = 3000;	// ms after switch_chan: is the access point there?
const RESTART_HOLD = 600;	// s between restarts of the radio for one channel
const LOOP_CLEAR = 60;		// s without the gateway on a cable before relaying again
const CHECK = 5;		// s between looks at the link and the networks
const SIGNAL = 10;		// s between readings of the signal

// seconds that no setting of the clock moves; the test brings its own
const now = () => global.test_now ? global.test_now() : clock(true)[0];

function log(msg) {
	system([ 'logger', '-t', 'k3c-uplink', msg ]);
}

function read(path) {
	return trim(fs.readfile(path) ?? '');
}

function write_private(path, content) {
	fs.unlink(path);
	let f = fs.open(path, 'wx', 0o600);
	if (!f)
		return false;
	f.write(content);
	f.close();
	return true;
}

function output(cmd) {
	let p = fs.popen(cmd, 'r');
	if (!p)
		return '';
	let out = p.read('all') ?? '';
	p.close();
	return out;
}

// @base and the address of every wireless netdev there is
function own_addresses(base) {
	let list = [ ...(base ?? []) ];
	for (let name in fs.lsdir(`${SYS}/class/net`) ?? []) {
		if (!fs.access(`${SYS}/class/net/${name}/phy80211`))
			continue;
		let mac = lc(read(`${SYS}/class/net/${name}/address`));
		if (length(mac) && !(mac in list))
			push(list, mac);
	}
	return list;
}

function is_up(name) {
	return !!(+(read(`${SYS}/class/net/${name}/flags`) || 0) & 1);
}

/* ---- the list for the page ---- */

function page_scan() {
	let own = own_addresses(own_macs(read(`${SYS}/class/net/br-lan/address`)));
	let list = [], off = [], todo = [], radios = {};

	// netifd's name of each radio, as wireless.uc noted it
	for (let f in fs.lsdir(RUN) ?? []) {
		let m = match(f, /^([A-Za-z0-9_]+)\.ifname$/);
		if (m)
			radios[read(`${RUN}/${f}`)] = m[1];
	}
	for (let name in sort(fs.lsdir(`${SYS}/class/net`) ?? [])) {
		if (!match(name, /^wlan[0-9]+$/))
			continue;
		let dev = is_up(`${name}-up`) ? `${name}-up` : is_up(name) ? name : null;
		if (dev)
			// an access point scans only when told to
			push(todo, { name, dev, flags: dev == name ? 'ap-force flush' : 'flush' });
		else
			push(off, name);
	}

	// both radios at once, and again for one that was busy (the uplink or
	// hostapd at it): the page does not wait for long
	let dir = trim(output('mktemp -d /tmp/k3c-scan.XXXXXX'));
	for (let i = 0; i < 2 && length(todo) && length(dir); i++) {
		if (i)
			sleep(2000);
		let cmd = join(' ', map(todo, (d) =>
			`(timeout 6 iw dev ${d.dev} scan ${d.flags} >${dir}/${d.name} 2>/dev/null && : >${dir}/${d.name}.ok) &`));
		system([ 'sh', '-c', `${cmd} wait` ]);
		// nothing found is an answer too: the exit status says if it scanned
		todo = filter(todo, (d) => {
			let file = `${dir}/${d.name}`;
			let done = !!fs.access(`${file}.ok`);
			if (done)
				push(list, ...map(parse_scan(fs.readfile(file)), (b) => ({ ...b, device: radios[d.name] ?? null })));
			fs.unlink(file);
			fs.unlink(`${file}.ok`);
			return !done;
		});
	}
	if (length(dir))
		fs.rmdir(dir);
	push(off, ...map(todo, (d) => d.name));
	printf('%J\n', { networks: page_list(list, own), off });
}

/* ---- is the main router there by a cable? ---- */

// An ARP probe (RFC 5227: no sender address) for @ip out of @dev. Whoever has
// the address answers that, whatever its routes say. (A question with the
// LAN's address as its sender, as ping would ask it, is dropped by a router
// that has no way back there.) Ends the program: 10 it is there, 11 asked and
// nothing came, anything else: could not ask.
function probe(dev, ip) {
	let socket;
	try {
		socket = require('socket');
	}
	catch (e) {
		exit(2);
	}
	let mac = split(read(`${SYS}/class/net/${dev}/address`), ':');
	let to = split(ip ?? '', '.');
	if (length(mac) != 6 || length(to) != 4)
		exit(2);
	let tpa = join('', map(to, (v) => chr(+v)));
	// ethernet, IPv4, their lengths, "request"; the sender has no address
	let frame = '\x00\x01\x08\x00\x06\x04\x00\x01' + join('', map(mac, (v) => chr(hex(v)))) +
		    '\x00\x00\x00\x00' + '\x00\x00\x00\x00\x00\x00' + tpa;
	// everybody; bind() wants an address too and takes no notice of it
	let there = { family: socket.AF_PACKET, protocol: 0x0806, interface: dev, address: 'ff:ff:ff:ff:ff:ff' };
	let sock = socket.create(socket.AF_PACKET, socket.SOCK_DGRAM, 0);
	if (!sock || !sock.bind(there))
		exit(2);
	for (let i = 0; i < 2; i++) {
		if (!sock.send(frame, 0, there))
			exit(2);
		let start = clock(true);
		for (let left = 500; left > 0; ) {
			let ready = socket.poll(left, sock);
			if (!(ready?.[0]?.[1] & socket.POLLIN))
				break;
			// anything that has the address as its sender's
			if (substr(sock.recv(64) ?? '', 14, 4) == tpa)
				exit(10);
			let t = clock(true);
			left = 500 - (t[0] - start[0]) * 1000 - int((t[1] - start[1]) / 1000000);
		}
	}
	exit(11);
}

/* ---- the supervisor ---- */

function supervise(path) {
	const cfg = json(fs.readfile(path) ?? '{}');

	// these go into paths, ubus names and commands
	for (let key in [ 'ifname', 'client', 'network', 'radio' ])
		if (!match(cfg[key] ?? '', /^[A-Za-z0-9_-]+$/)) {
			log(`bad config: ${key}`);
			exit(1);
		}

	const STATUS = `${RUN}/uplink.json`;
	const WPA_CONF = `${RUN}/${cfg.ifname}.wpa.conf`;
	const WPA_LOG = `${RUN}/${cfg.ifname}.wpa.log`;
	const WPA_PID = `${RUN}/${cfg.ifname}.wpa.pid`;
	const RELAY_PID = `${RUN}/${cfg.ifname}.relayd.pid`;
	const SCAN = `${RUN}/${cfg.ifname}.scan`;

	uloop.init();

	let ubus = libubus.connect();
	let state = new_state(cfg.want, cfg.own);
	let queue = [], busy = false;
	let wpa = null, relay = null;		// the processes
	let scans = 0;				// numbers them: a late one is dropped
	let moving = null, joining = null;	// the access point is on its way
	let net = {}, signal = null;		// what netifd and the driver say
	let overlap = null;			// the main router's network, if it is the LAN's
	let looped = false, loop_seen = 0, relay_at = null;
	let probing = null;			// the gateway is being asked on the LAN
	let misses = 0, last_step = null, last_check = null, last_signal = null;
	let was = null, since = time(), shown = null;
	let timer;

	// an error in one event must not take the supervisor, and with it the
	// radio, down
	const safe = (fn) => (...args) => {
		try {
			fn(...args);
		}
		catch (e) {
			busy = false;
			log(`error: ${e.message} (${e.stacktrace?.[0]?.line ?? '?'})`);
		}
	};

	const alive = (pid) => {
		let stat = fs.readfile(`/proc/${pid}/stat`);
		return stat != null && !match(stat, /\) Z /);
	};

	const kill_wait = (pid) => {
		system([ 'kill', `${pid}` ]);
		for (let i = 0; i < 40 && alive(pid); i++)
			sleep(50);
		if (alive(pid))
			system([ 'kill', '-9', `${pid}` ]);
	};

	/* ---- the status file ---- */

	const update = () => {
		let searching = state.state == 'searching';
		let status = {
			state: state.state,
			why: looped ? 'loop' : state.why,
			ssid: cfg.want.ssid,
			bssid: searching ? null : state.main?.bssid,
			freq: searching ? null : state.freq,
			signal: searching ? null : signal,
			ip: net.ip ?? null,
			gateway: net.gateway ?? null,
			overlap: !!overlap,
			relay: !!relay,
		};
		let key = `${status.state} ${status.why}`;
		if (key != was) {
			was = key;
			since = time();
		}
		status.since = since;
		let text = sprintf('%J\n', status);
		if (text == shown)
			return;
		if (write_private(`${STATUS}.new`, text) && fs.rename(`${STATUS}.new`, STATUS))
			shown = text;
	};

	/* ---- the uplink's network ---- */

	const stop_relay = () => {
		let run = relay;
		relay = null;
		if (run)
			kill_wait(run.proc.pid());
		fs.unlink(RELAY_PID);
	};

	const start_relay = () => {
		let run = { ip: net.ip, gateway: net.gateway, bridge: net.bridge };

		relay_at = now();
		run.proc = uloop.process('/bin/sh', [ '-c',
			'exec relayd -I "$1" -I "$2" -B -D -L "$3" -G "$4" >/dev/null 2>&1 </dev/null',
			'sh', run.bridge, cfg.client, run.ip, run.gateway ], null, safe(() => {
				if (relay !== run)
					return;
				relay = null;
				log('relayd ended');
				update();
			}));
		if (!run.proc)
			return;
		relay = run;
		fs.writefile(RELAY_PID, `${run.proc.pid()}`);
		log('relaying between the LAN and the main router');
	};

	// the hardware address of the gateway, as the uplink learned it
	const gateway_mac = () => {
		for (let line in split(fs.readfile(ARP) ?? '', '\n')) {
			let f = split(trim(line), /[ \t]+/);
			if (f[0] == net.gateway && f[5] == cfg.client && f[2] != '0x0' && f[3] != '00:00:00:00:00:00')
				return f[3];
		}
		return null;
	};

	const wired_ports = (bridge) => {
		let ports = [];
		for (let name in fs.lsdir(`${SYS}/class/net/${bridge}/brif`) ?? [])
			if (!fs.access(`${SYS}/class/net/${name}/phy80211`))
				push(ports, +read(`${SYS}/class/net/${bridge}/brif/${name}/port_no`));
		return ports;
	};

	const same_style = () => {
		let uci = cursor();
		return uci.get('k3c', 'uplink', 'enabled') == '1' && uci.get('k3c', 'uplink', 'style') == 'same';
	};

	// The gateway has just been asked for on the LAN (@code: how probe()
	// ended). It can only answer there by a cable, and then relaying would
	// make a ring.
	const relay_decide = (asked, code) => {
		if (state.state != 'connected' || overlap || !same_style() ||
		    net.gateway != asked.gateway || net.bridge != asked.bridge)
			return;
		let mac = gateway_mac();
		// or its frames came in there by themselves
		if (code == 10 || (mac && fdb_wired_has(fs.readfile(`${SYS}/class/net/${net.bridge}/brforward`),
							mac, wired_ports(net.bridge)))) {
			if (!looped)
				log('the main router is reachable by cable too: not relaying');
			looped = true;
			loop_seen = now();
			stop_relay();
			return;
		}
		if (relay && (relay.ip != net.ip || relay.gateway != net.gateway || relay.bridge != net.bridge))
			stop_relay();
		// not asked or not known: nothing is started on a guess
		if (code != 11 || !mac)
			return;
		if (looped) {
			if (now() - loop_seen < LOOP_CLEAR)
				return;
			looped = false;
		}
		if (!relay && (relay_at == null || now() - relay_at >= CHECK))
			start_relay();
	};

	// the same-network style: relayd runs, unless the main router is reachable
	// by cable as well
	const relay_step = () => {
		let same = same_style();

		if (!same)
			looped = false;
		if (!same || overlap || !net.ip || !net.gateway) {
			probing = null;
			stop_relay();
			return;
		}
		if (probing && now() - probing.at < 2 * CHECK)
			return;
		let asked = probing = { gateway: net.gateway, bridge: net.bridge, at: now() };
		// First a ping on the uplink if its address there is not known, so
		// that it will be. Then the question on the LAN.
		asked.proc = uloop.process('/bin/sh', [ '-c',
			'exec >/dev/null 2>&1 </dev/null; [ -z "$4" ] || ping -c 1 -W 1 -I "$4" "$3"; ' +
			'exec ucode "$1" probe "$2" "$3"',
			'sh', sourcepath(), net.bridge, net.gateway, gateway_mac() ? '' : cfg.client ], null, safe((code) => {
				if (probing !== asked)
					return;
				probing = null;
				relay_decide(asked, code);
				update();
			}));
		if (!asked.proc)
			probing = null;
	};

	const address_of = (status) => {
		let a = status?.['ipv4-address']?.[0];
		return a ? `${a.address}/${a.mask}` : null;
	};

	let feed;

	// The same addresses on both sides: K3C could not be reached any more. So
	// it leaves that network: without the link netifd ends DHCP.
	const give_way = (cidr) => {
		log(`the main router uses the LAN's addresses (${cidr}): leaving its network`);
		overlap = cidr;
		looped = false;
		feed({ type: 'overlap' });
		// not to depend on netifd for this
		system([ 'ip', '-4', 'addr', 'flush', 'dev', cfg.client ]);
	};

	const check_network = () => {
		let wan = ubus.call(`network.interface.${cfg.network}`, 'status');
		let lan = ubus.call('network.interface.lan', 'status');

		net = { ip: wan?.['ipv4-address']?.[0]?.address, gateway: null, bridge: lan?.l3_device ?? 'br-lan' };
		for (let r in wan?.route ?? [])
			if (r.target == '0.0.0.0' && r.mask == 0)
				net.gateway = r.nexthop;

		if (overlaps(address_of(wan), address_of(lan)))
			give_way(address_of(wan));
	};

	// after that, joining again waits for another address of the LAN
	const check_lan = () => {
		let lan = address_of(ubus.call('network.interface.lan', 'status'));
		if (!lan || overlaps(overlap, lan))
			return;
		log('the LAN has other addresses now: joining again');
		overlap = null;
		feed({ type: 'free' });
	};

	/* ---- wpa_supplicant ---- */

	const stop_supplicant = () => {
		let run = wpa;
		wpa = null;
		if (run)
			kill_wait(run.proc.pid());
		fs.unlink(WPA_CONF);
		fs.unlink(WPA_PID);
	};

	const read_events = () => {
		let run = wpa;
		let f = run ? fs.open(WPA_LOG, 'r') : null;
		if (!f)
			return;
		f.seek(run.pos);
		let data = f.read('all') ?? '';
		f.close();
		if (!length(data))
			return;
		run.pos += length(data);
		// it is in memory, and a connection may last for months
		if (run.pos > 65536) {
			fs.writefile(WPA_LOG, '');
			run.pos = 0;
		}
		let lines = split(run.rest + data, '\n');
		run.rest = pop(lines);
		for (let line in lines) {
			// the rest is from a supplicant that is gone by now
			if (wpa !== run)
				break;
			let ev = parse_event(line);
			if (ev)
				feed(ev);
		}
	};

	const connect = (main) => {
		stop_supplicant();
		let conf = supplicant_conf({ ...cfg.want, bssid: main.bssid }, main.freq);
		if (!conf || !write_private(WPA_CONF, conf)) {
			log('could not write the configuration of wpa_supplicant');
			feed({ type: 'rejected' });
			return;
		}
		fs.unlink(WPA_LOG);
		signal = main.signal;
		let run = { pos: 0, rest: '' };
		run.proc = uloop.process('/bin/sh', [ '-c',
			'exec wpa_supplicant -D nl80211 -i "$1" -c "$2" >>"$3" 2>&1 </dev/null',
			'sh', cfg.client, WPA_CONF, WPA_LOG ], null, safe(() => {
				if (wpa !== run)
					return;
				// what it wrote last says more than that it ended
				read_events();
				if (wpa !== run)
					return;
				wpa = null;
				feed({ type: state.state == 'connected' ? 'lost' : 'rejected' });
			}));
		if (!run.proc) {
			feed({ type: 'rejected' });
			return;
		}
		wpa = run;
		fs.writefile(WPA_PID, `${run.proc.pid()}`);
	};

	/* ---- K3C's access point ---- */

	const ap_now = () => parse_channel(output(`iw dev ${cfg.ifname} info 2>/dev/null`));

	// hostapd did not move it: set the radio up again, wireless.uc then
	// starts on the main router's channel
	const restart_radio = (freq) => {
		let last = split(read(`${RUN}/uplink.moved`), ' ');
		if (+last[0] == freq && now() - +last[1] < RESTART_HOLD)
			return false;
		write_private(`${RUN}/uplink.moved`, `${freq} ${now()}\n`);
		log('the access point did not change its channel, setting the radio up again');
		system([ 'sh', '-c',
			 '(ubus call network.wireless down "$1"; ubus call network.wireless up "$1") </dev/null >/dev/null 2>&1 &',
			 'sh', sprintf('%J', { device: cfg.radio }) ]);
		return true;
	};

	const move_ap = (main) => {
		moving = null;
		if (!cfg.ap)
			return;
		let want = ap_channel(main, { width: cfg.width });
		// one that has no channel (yet) is in nobody's way
		let at = ap_now();
		if (!at || !must_move(at, want))
			return;
		log(`moving K3C's Wi-Fi to ${want.freq} MHz, ${want.width} MHz wide`);
		ubus.call(`hostapd.${cfg.ifname}`, 'switch_chan', switch_args(want, cfg.vht));
		let move = moving = { freq: want.freq };
		uloop.timer(MOVE_CHECK, safe(() => {
			if (moving !== move)
				return;
			moving = null;
			let main = joining;
			joining = null;
			if (ap_now()?.freq == move.freq) {
				if (main)
					connect(main);
			} else if (!restart_radio(move.freq)) {
				feed({ type: 'rejected' });
			}
		}));
	};

	/* ---- carrying out ---- */

	const scan = (freq) => {
		let n = ++scans;

		state.own = own_addresses(cfg.own);
		let run = uloop.process('/bin/sh', [ '-c',
			freq ? 'exec timeout 15 iw dev "$1" scan freq "$3" flush >"$2" 2>/dev/null' :
			       'exec timeout 15 iw dev "$1" scan flush >"$2" 2>/dev/null',
			'sh', cfg.client, SCAN, `${freq}` ], null, safe((code) => {
				if (n != scans)
					return;
				feed(code ? { type: 'scan_failed' } :
					    { type: 'scan', list: parse_scan(fs.readfile(SCAN)) });
			}));
		if (!run)
			feed({ type: 'scan_failed' });
	};

	const act = (a) => {
		if (a.do == 'scan') {
			scan(a.freq);
		} else if (a.do == 'channel') {
			move_ap(a.main);
		} else if (a.do == 'connect') {
			// the radio has one channel: the access point moves first
			if (moving)
				joining = a.main;
			else
				connect(a.main);
		} else if (a.do == 'stop') {
			moving = joining = null;
			stop_supplicant();
			probing = null;
			stop_relay();
			net = {};
			signal = null;
		}
	};

	feed = (ev) => {
		push(queue, ev);
		if (busy)
			return;
		busy = true;
		while (length(queue)) {
			let before = state.state;
			let r = next_step(state, shift(queue), now());
			state = r.state;
			if (state.state == 'connected' && before != 'connected') {
				last_check = last_signal = null;
				misses = 0;
			}
			for (let a in r.actions)
				act(a);
		}
		busy = false;
		update();
	};

	const finish = () => {
		act({ do: 'stop' });
		fs.unlink(STATUS);
		fs.unlink(SCAN);
		uloop.end();
	};

	const tick = () => {
		let t = now();

		if (!fs.access(`${SYS}/class/net/${cfg.client}`)) {
			log('the uplink interface is gone');
			finish();
			return;
		}
		read_events();
		if (last_step == null || t - last_step >= 1) {
			last_step = t;
			feed({ type: 'tick' });
		}

		// no address yet: look sooner
		if (state.state == 'connected' && (last_check == null || t - last_check >= (net.ip ? CHECK : 2))) {
			last_check = t;
			// the driver knows when the link is gone without a word
			let link = fs.readfile(`${SYS}/class/net/${cfg.client}/device/uplink`);
			if (link && index(link, 'state=up ') != 0) {
				if (++misses >= 2)
					feed({ type: 'lost' });
			} else {
				misses = 0;
			}
			if (state.state == 'connected') {
				check_network();
				relay_step();
			}
		}
		if (state.state == 'held' && (last_check == null || t - last_check >= CHECK)) {
			last_check = t;
			check_lan();
		}
		if (state.state == 'connected' && (last_signal == null || t - last_signal >= SIGNAL)) {
			last_signal = t;
			let m = match(output(`iw dev ${cfg.client} link 2>/dev/null`), /signal: (-?[0-9]+)/);
			if (m)
				signal = +m[1];
		}
		update();
	};

	uloop.signal('SIGTERM', finish);
	uloop.signal('SIGINT', finish);

	const beat = safe(tick);
	timer = uloop.timer(TICK, () => {
		timer.set(TICK);
		beat();
	});

	safe(() => feed({ type: 'start', list: cfg.seen ?? [] }))();

	uloop.run();
}

if (ARGV[0] == 'probe' && match(ARGV[1] ?? '', /^[A-Za-z0-9_.-]+$/)) {
	probe(ARGV[1], ARGV[2]);
} else if (ARGV[0] == 'scan') {
	page_scan();
} else if (ARGV[0] == 'run' && ARGV[1]) {
	supervise(ARGV[1]);
} else {
	warn('usage: uplink.uc run <config.json> | scan | probe <dev> <address>\n');
	exit(1);
}
