#!/usr/bin/ucode
// SPDX-License-Identifier: GPL-2.0-only
//
// K3C: the netifd wireless handler for the radios of the wav500 driver. The
// OpenWrt handler (wifi-scripts, mac80211.sh) hands over to this file when the
// driver of a phy is wav500, so /etc/config/wireless and the LuCI wireless page
// work for these radios.
//
// Unlike the mac80211 handler it keeps the netdevs the driver made (wlan0,
// wlan1): one hostapd per radio runs on them directly. Further access points of
// a radio (up to four in all) are netdevs hostapd adds and removes itself,
// named wlan0-1 and so on.
//
// One wifi-iface in station mode (one for the router) is the wireless uplink:
// this radio gets a netdev wlan0-up, the access points go to the channel of the
// network it joins, and uplink.uc looks after the connection.
//
// Called as: wireless.uc setup|teardown <device> <json> <phy>
'use strict';

import * as fs from 'fs';
import { log } from 'wifi.common';
import * as netifd from 'wifi.netifd';
import { cursor } from 'uci';
import { parse_scan, pick_main, follow_config, check_want, own_macs } from 'k3c.uplink';

const RUN = getenv('WAV500_RUN') ?? '/var/run/wav500';
const SYS = getenv('WAV500_SYS') ?? '/sys';
const HOSTAPD = getenv('WAV500_HOSTAPD') ?? '/usr/sbin/hostapd';
const UPLINK = getenv('WAV500_UPLINK') ?? '/usr/lib/k3c-wifi/uplink.uc';
const PROCSYS = getenv('WAV500_PROCSYS') ?? '/proc/sys';
const UCODE = '/usr/bin/ucode';
// ms to look for the main router before the access points start without it
const FIND_MS = +(getenv('WAV500_FIND_MS') ?? 8000);
// one look at all channels of a band takes 2 to 3 s
const SCAN_MS = +(getenv('WAV500_SCAN_MS') ?? 3500);
// netifd kills a handler after 30 s: nothing of the uplink waits past this,
// counted from the start of the setup
const START_MS = +(getenv('WAV500_START_MS') ?? 18000);
// A supervisor that ends by itself within QUICK_DEATH s ended too soon. After
// MAX_DEATHS of those it is not started any more, until a new apply.
const QUICK_DEATH = 300;
const MAX_DEATHS = 3;

// the driver's interface combination: access points per radio
const MAX_BSS = 4;

// 20 MHz channels in use. 52-144 need radar handling the driver does not have.
const CH5 = [ 36, 40, 44, 48, 149, 153, 157, 161, 165 ];
const CH5_PLUS = [ 36, 44, 149, 157 ];	// HT40: the second half is above
const CH5_MINUS = [ 40, 48, 153, 161 ];

const op = ARGV[0];
global.radio = ARGV[1];
const data = json(ARGV[2]);
const phy = ARGV[3];

function sh(cmd) {
	return system(cmd);
}

function read(path) {
	return trim(fs.readfile(path) ?? '');
}

function output(cmd) {
	let p = fs.popen(cmd, 'r');
	if (!p)
		return '';
	let out = p.read('all') ?? '';
	p.close();
	return out;
}

function flag(value, def) {
	if (value == null)
		return def;
	if (type(value) == 'bool')
		return value;
	return !!+value;
}

// the netdev the driver made for this phy
function primary_netdev() {
	let names = sort(fs.lsdir(`${SYS}/class/ieee80211/${phy}/device/net`) ?? []);
	for (let name in names)
		if (read(`${SYS}/class/net/${name}/phy80211/name`) == phy)
			return name;
	return null;
}

function dc_loaded() {
	return !!fs.access(`${SYS}/module/wav500/parameters/dc_auto`);
}

// DirectConnect already runs for this radio
function dc_up() {
	return index(read(`${SYS}/class/ieee80211/${phy}/device/dc_auto`), 'state=up') >= 0;
}

function hostapd_alive(ifname) {
	let pid = +read(`${RUN}/${ifname}.pid`);
	if (!pid)
		return 0;
	// the command line names the configuration: not some other process
	let cmdline = fs.readfile(`/proc/${pid}/cmdline`) ?? '';
	return index(cmdline, `${RUN}/${ifname}.conf`) >= 0 ? pid : 0;
}

/*
 * Stops hostapd of one radio. Taking the interface down while the start-up scan
 * still runs can crash the driver (use-after-free in ndo_stop, known and not
 * fixed there), so wait until the access point is up, then stop.
 */
function stop_hostapd(ifname) {
	let pid = hostapd_alive(ifname);
	if (!pid)
		return;
	for (let i = 0; i < 120 && hostapd_alive(ifname); i++) {
		if (index(output(`iw dev ${ifname} info 2>/dev/null`), '\n\tssid ') >= 0)
			break;
		sleep(100);
	}
	sh([ 'kill', '' + pid ]);
	for (let i = 0; i < 50 && hostapd_alive(ifname); i++)
		sleep(100);
	if (hostapd_alive(ifname))
		sh([ 'kill', '-9', '' + pid ]);
}

// the netdev names of a radio's access points: the driver's, then hostapd's
function bss_name(ifname, k) {
	return k ? `${ifname}-${k}` : ifname;
}

function remove_files(ifname) {
	for (let k = 0; k < MAX_BSS; k++)
		for (let ext in [ 'conf', 'pid', 'maclist' ])
			fs.unlink(`${RUN}/${bss_name(ifname, k)}.${ext}`);
}

// hostapd removes the netdevs it added; one left behind (it was killed hard)
// is removed here
function remove_extra_netdevs(ifname) {
	for (let k = 1; k < MAX_BSS; k++)
		if (fs.access(`${SYS}/class/net/${bss_name(ifname, k)}`))
			sh([ 'iw', 'dev', bss_name(ifname, k), 'del' ]);
}

function stop_radio(ifname, keep_want) {
	stop_hostapd(ifname);
	remove_extra_netdevs(ifname);
	remove_files(ifname);
	sh([ 'ip', 'link', 'set', ifname, 'down' ]);
	// "want": the watch of DirectConnect expects this radio to come up
	if (!keep_want)
		fs.unlink(`${RUN}/${ifname}.want`);
}

// the country lets an access point run there. Not listed at all: nothing is known
function channel_allowed(info, ch) {
	let line = match(info, regexp(`\\[${ch}\\][^\n]*`));
	return !line || !match(line[0], /disabled|no IR/);
}

// follow: the channel is that of the main router, not ours to change
function pick_channel(band, channel, follow) {
	let ch = +channel;
	if (band == '5g') {
		if (!(ch in CH5)) {
			log(`wav500: channel ${channel} not usable (no automatic choice, no DFS channels 52-144), using 149`);
			ch = 149;
		}
		// Japan, for one, has no 149-165
		let info = follow ? '' : output(`iw phy ${phy} info 2>/dev/null`);
		if (!channel_allowed(info, ch))
			for (let other in [ 149, 36 ])
				if (channel_allowed(info, other)) {
					log(`wav500: channel ${ch} is not allowed in this country, using ${other}`);
					return other;
				}
		return ch;
	}
	if (ch >= 1 && ch <= 13)
		return ch;
	log(`wav500: channel ${channel} not usable (no automatic choice), using 6`);
	return 6;
}

// { n, ac, width, sec } from the band, channel and htmode
function pick_mode(band, channel, htmode) {
	htmode ??= band == '5g' ? 'VHT80' : 'HT20';
	if (htmode == 'NOHT' || htmode == 'NONE')
		return { n: false, ac: false, width: 20, sec: '' };

	let digits = match(htmode, /([0-9]+)/);
	let width = digits ? +digits[1] : 20;
	let ac = !match(htmode, /^HT/);
	let sec = '';

	if (band == '5g') {
		if (width > 80)
			width = 80;
		if (channel == 165)
			width = 20;
		if (width >= 40)
			sec = channel in CH5_PLUS ? '+' : channel in CH5_MINUS ? '-' : '';
		if (width >= 40 && !sec)
			width = 20;
	} else {
		if (width > 40)
			width = 40;
		if (width == 40) {
			sec = channel <= 7 ? '+' : '-';
			if (htmode == 'HT40-' && channel >= 5)
				sec = '-';
			if (htmode == 'HT40+' && channel <= 9)
				sec = '+';
		}
	}
	return { n: true, ac, width, sec };
}

// hostapd takes one value a line: nothing may start a second one
function clean(value) {
	return type(value) == 'string' && !match(value, /[[:cntrl:]]/);
}

function as_list(value) {
	if (value == null)
		return [];
	return type(value) == 'array' ? value : [ value ];
}

// the first of these options that is set
function option(cfg, names) {
	for (let name in names)
		if (cfg[name] != null && cfg[name] !== '')
			return cfg[name];
	return null;
}

// { lines } or { error }: the RADIUS settings of a WPA-Enterprise network,
// under the names of /etc/config/wireless (and the older ones)
function radius(cfg) {
	let lines = [];

	for (let kind in [
		{ pre: 'auth', port: 1812,
		  servers: [ 'auth_server_addr', 'auth_server', 'server' ],
		  ports: [ 'auth_server_port', 'auth_port', 'port' ],
		  secrets: [ 'auth_server_shared_secret', 'auth_secret', 'key' ] },
		{ pre: 'acct', port: 1813,
		  servers: [ 'acct_server_addr', 'acct_server' ],
		  ports: [ 'acct_server_port', 'acct_port' ],
		  secrets: [ 'acct_server_shared_secret', 'acct_secret' ] },
	]) {
		let servers = as_list(option(cfg, kind.servers));
		if (!length(servers)) {
			if (kind.pre == 'auth')
				return { error: 'WPA-Enterprise needs a RADIUS server (auth_server)' };
			continue;
		}
		let secret = option(cfg, kind.secrets);
		if (!clean(secret) || !length(secret))
			return { error: `no RADIUS secret (${kind.pre}_secret)` };
		let port = +(option(cfg, kind.ports) ?? kind.port);
		if (!(port > 0 && port < 65536))
			return { error: `bad RADIUS port (${kind.pre}_port)` };
		for (let server in servers) {
			// hostapd takes addresses, not names
			if (!clean(server) || !match(server, /^[0-9a-fA-F.:]+$/))
				return { error: 'the RADIUS server must be given as an IP address' };
			push(lines, `${kind.pre}_server_addr=${server}`,
			     `${kind.pre}_server_port=${port}`,
			     `${kind.pre}_server_shared_secret=${secret}`);
		}
	}

	let nasid = option(cfg, [ 'nas_identifier', 'nasid' ]);
	if (nasid != null) {
		if (!clean(nasid))
			return { error: 'bad nasid' };
		push(lines, `nas_identifier=${nasid}`);
	}
	let ownip = option(cfg, [ 'own_ip_addr', 'ownip' ]);
	if (ownip != null) {
		if (!clean(ownip) || !match(ownip, /^[0-9a-fA-F.:]+$/))
			return { error: 'bad ownip' };
		push(lines, `own_ip_addr=${ownip}`);
	}
	// disconnect requests from the RADIUS server, only when both are set
	let das = option(cfg, [ 'radius_das_client', 'dae_client' ]);
	let das_secret = option(cfg, [ 'radius_das_secret', 'dae_secret' ]);
	if (das != null && das_secret != null) {
		if (!clean(das) || !match(das, /^[0-9a-fA-F.:]+$/) || !clean(das_secret))
			return { error: 'bad dae_client or dae_secret' };
		push(lines, `radius_das_client=${das} ${das_secret}`,
		     `radius_das_port=${+(option(cfg, [ 'radius_das_port', 'dae_port' ]) ?? 3799)}`);
	}
	return { lines };
}

// WPA2/WPA3 Enterprise: hostapd passes the authentication on to RADIUS
function enterprise(cfg, base) {
	// ignoring it would put clients into a network they are not meant for
	if (+(cfg.dynamic_vlan ?? 0))
		return { error: 'dynamic VLAN is not supported' };

	let server = radius(cfg);
	if (server.error)
		return server;

	let mfp = +(cfg.ieee80211w ?? 0);
	let akm = mfp ? 'WPA-EAP WPA-EAP-SHA256' : 'WPA-EAP';
	if (base == 'wpa3') {
		akm = 'WPA-EAP-SHA256';
		mfp = 2;
	} else if (base == 'wpa3-mixed') {
		akm = 'WPA-EAP WPA-EAP-SHA256';
		mfp = mfp == 2 ? 2 : 1;
	}

	let lines = [ 'wpa=2', `wpa_key_mgmt=${akm}`, 'rsn_pairwise=CCMP', 'ieee8021x=1' ];
	if (mfp)
		push(lines, `ieee80211w=${mfp}`);
	if (cfg.wpa_group_rekey != null)
		push(lines, `wpa_group_rekey=${+cfg.wpa_group_rekey}`);
	push(lines, ...server.lines);
	return { lines };
}

// { lines } or { error }. Never an open network unless "none" was asked for.
function security(cfg) {
	let encryption = cfg.encryption ?? 'none';
	let base = split(encryption, '+')[0];
	let key = cfg.key;

	if (base == 'none') {
		if (length(key ?? ''))
			return { error: 'a key is set but the encryption is "none": not starting an open network' };
		return { lines: [] };
	}
	if (match(encryption, /tkip/) && !match(encryption, /ccmp|aes/))
		return { error: 'TKIP is not offered' };
	if (base == 'psk-mixed') {
		log('wav500: WPA/WPA2 mixed mode is not offered, using WPA2 only');
		base = 'psk2';
	}
	if (base == 'wpa-mixed') {
		log('wav500: WPA/WPA2 mixed mode is not offered, using WPA2 only');
		base = 'wpa2';
	}
	if (base in [ 'wpa2', 'wpa3', 'wpa3-mixed' ])
		return enterprise(cfg, base);
	if (!(base in [ 'psk2', 'sae', 'sae-mixed' ]))
		return { error: `encryption "${encryption}" is not supported (psk2, sae, sae-mixed, wpa2, wpa3, wpa3-mixed, none)` };
	if (!clean(key))
		return { error: 'no key' };

	let hex = length(key) == 64 && match(key, /^[0-9a-fA-F]+$/);
	if (!hex && (length(key) < 8 || length(key) > 63))
		return { error: 'the key must be 8 to 63 characters' };
	if (hex && base != 'psk2')
		return { error: 'WPA3 needs a passphrase, not a 64 digit key' };

	let mfp = +(cfg.ieee80211w ?? 0);
	let akm = 'WPA-PSK';
	if (base == 'sae') {
		akm = 'SAE';
		mfp = 2;
	} else if (base == 'sae-mixed') {
		akm = 'WPA-PSK SAE';
		mfp = mfp == 2 ? 2 : 1;
	}

	let lines = [
		'wpa=2',
		`wpa_key_mgmt=${akm}`,
		'rsn_pairwise=CCMP',
		hex ? `wpa_psk=${key}` : `wpa_passphrase=${key}`,
	];
	if (mfp)
		push(lines, `ieee80211w=${mfp}`);
	if (base != 'psk2')
		push(lines, 'sae_require_mfp=1', 'sae_pwe=2');
	if (cfg.wpa_group_rekey != null)
		push(lines, `wpa_group_rekey=${+cfg.wpa_group_rekey}`);
	return { lines };
}

// the LAN address + 1 (5 GHz) or + 3 (2.4 GHz), as the stock firmware does
function mac_add(mac, off) {
	let b = map(split(mac, ':'), (v) => hex(v));
	if (length(b) != 6)
		return null;
	let carry = off;
	for (let i = 5; i >= 0 && carry; i--) {
		let v = b[i] + carry;
		b[i] = v & 0xff;
		carry = v >> 8;
	}
	return join(':', map(b, (v) => sprintf('%02x', v)));
}

function mac_address(cfg, bridge, band) {
	let mac = lc(cfg.macaddr ?? '');
	if (!flag(cfg.default_macaddr, false) &&
	    match(mac, /^[0-9a-f][02468ace](:[0-9a-f]{2}){5}$/))
		return mac;
	for (let dev in [ 'br-lan', bridge, 'eth0' ]) {
		let base = dev ? read(`${SYS}/class/net/${dev}/address`) : '';
		if (length(base))
			return mac_add(base, band == '5g' ? 1 : 3);
	}
	return null;
}

// further access points: the radio's address with the "locally administered"
// bit and its number in the first byte
function bss_mac(cfg, primary, k) {
	let mac = lc(cfg.macaddr ?? '');
	if (!flag(cfg.default_macaddr, false) &&
	    match(mac, /^[0-9a-f][02468ace](:[0-9a-f]{2}){5}$/))
		return mac;
	let b = map(split(primary, ':'), (v) => hex(v));
	if (length(b) != 6)
		return null;
	b[0] = ((b[0] | 0x02) ^ (k << 2)) & 0xff;
	return join(':', map(b, (v) => sprintf('%02x', v)));
}

function capabilities(dev, mode, band, ifname) {
	let ldpc = flag(dev.ldpc, true);
	let tx_stbc = flag(dev.tx_stbc, true);
	let rx_stbc = flag(dev.rx_stbc, true);
	let ht = '', vht = '';

	if (mode.sec)
		ht += `[HT40${mode.sec}]`;
	ht += '[SHORT-GI-20]';
	if (mode.sec)
		ht += '[SHORT-GI-40]';
	if (ldpc)
		ht += '[LDPC]';
	if (tx_stbc)
		ht += '[TX-STBC]';
	if (rx_stbc)
		ht += '[RX-STBC1]';

	vht = '[SHORT-GI-80][MAX-A-MPDU-LEN-EXP7]';
	if (ldpc)
		vht += '[RXLDPC]';
	if (tx_stbc)
		vht += '[TX-STBC-2BY1]';
	if (rx_stbc)
		vht += '[RX-STBC-1]';

	// single user beamforming, 5 GHz; only if the driver offers it
	if (band == '5g' && flag(dev.beamforming, true)) {
		if (index(output(`iw phy ${phy} info 2>/dev/null`), 'SU Beamformer') >= 0)
			vht += '[SU-BEAMFORMER][SU-BEAMFORMEE][SOUNDING-DIMENSION-3][BF-ANTENNA-4]';
		else
			log(`wav500: ${ifname}: the driver does not offer beamforming, left off`);
	}
	return { ht, vht };
}

function country_of(dev) {
	let country = dev.country ?? '';
	return match(country, /^[A-Z][A-Z]$/) ? country : 'KR';
}

// what a channel allows is known only once the kernel has the country's rules
function set_country(country) {
	sh([ 'iw', 'reg', 'set', country ]);
	for (let i = 0; i < 20; i++) {
		if (index(output('iw reg get 2>/dev/null'), `country ${country}:`) >= 0)
			return;
		sleep(50);
	}
	log(`wav500: the rules of country ${country} did not come`);
}

// the lines of the radio; they start the file
function radio_conf(dev, ifname, band) {
	let channel = pick_channel(band, dev.channel, dev.k3c_follow);
	let mode = pick_mode(band, channel, dev.htmode);
	let country = country_of(dev);

	let lines = [
		`interface=${ifname}`,
		'driver=nl80211',
		`country_code=${country}`,
		'ieee80211d=1',
		`channel=${channel}`,
		`hw_mode=${band == '5g' ? 'a' : 'g'}`,
	];
	if (dev.beacon_int)
		push(lines, `beacon_int=${+dev.beacon_int}`);

	if (mode.n) {
		let caps = capabilities(dev, mode, band, ifname);
		push(lines, 'ieee80211n=1', `ht_capab=${caps.ht}`);
		// on the main router's channel: hostapd must not swap the two
		// halves after a look at the neighbors
		if (dev.k3c_follow && mode.sec)
			push(lines, 'noscan=1');
		if (band == '5g' && mode.ac) {
			push(lines, 'ieee80211ac=1', `vht_capab=${caps.vht}`);
			if (mode.width == 80)
				push(lines, 'vht_oper_chwidth=1',
				     `vht_oper_centr_freq_seg0_idx=${channel < 100 ? 42 : 155}`);
			else
				push(lines, 'vht_oper_chwidth=0');
		}
	}

	// 256-QAM on 2.4 GHz: a vendor extension, only the DirectConnect build of
	// the module has the switch
	let vht2g = `${SYS}/module/wav500/parameters/vht_2g`;
	if (band == '2g' && fs.access(vht2g)) {
		let qam = mode.n && flag(dev.qam256, true);
		fs.writefile(vht2g, qam ? '1' : '0');
		if (qam)
			push(lines, 'ieee80211ac=1', 'vendor_vht=1',
			     'vht_capab=[MAX-A-MPDU-LEN-EXP7]');
	}

	return { lines };
}

// { sec } or { error }: what one wifi-iface section asks for
function check_iface(cfg) {
	if (!clean(cfg.ssid) || length(cfg.ssid) < 1 || length(cfg.ssid) > 32)
		return { error: 'the network name must be 1 to 32 bytes' };
	let sec = security(cfg);
	return sec.error ? sec : { sec };
}

// the lines of one access point, after "interface=" or "bss="
function bss_conf(entry, name) {
	let cfg = entry.iface.config;
	let lines = [
		'logger_syslog=-1',
		'logger_syslog_level=2',
		'utf8_ssid=1',
		`ssid=${cfg.ssid}`,
		'wmm_enabled=1',
	];
	if (entry.iface.bridge)
		push(lines, `bridge=${entry.iface.bridge}`);
	if (cfg.dtim_period)
		push(lines, `dtim_period=${+cfg.dtim_period}`);
	if (flag(cfg.hidden, false))
		push(lines, 'ignore_broadcast_ssid=1');
	if (flag(cfg.isolate, false))
		push(lines, 'ap_isolate=1');
	if (cfg.maxassoc)
		push(lines, `max_num_sta=${+cfg.maxassoc}`);
	// the driver tells when a station is gone without a word
	push(lines, `disassoc_low_ack=${flag(cfg.disassoc_low_ack, true) ? 1 : 0}`);

	let acl = cfg.macfilter;
	if (acl == 'allow' || acl == 'deny') {
		let list = type(cfg.maclist) == 'array' ? cfg.maclist : split(cfg.maclist ?? '', ' ');
		list = filter(list, (m) => match(m, /^[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}$/));
		fs.writefile(`${RUN}/${name}.maclist`, join('\n', list) + '\n');
		if (acl == 'allow')
			push(lines, 'macaddr_acl=1', `accept_mac_file=${RUN}/${name}.maclist`);
		else
			push(lines, 'macaddr_acl=0', `deny_mac_file=${RUN}/${name}.maclist`);
	}

	push(lines, ...entry.sec.lines);
	return lines;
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

// writes the configuration of the radio's access points and starts hostapd.
// true: it runs and every netdev is there
function launch(dev, ifname, band, entries, primary) {
	set_country(country_of(dev));
	let radio = radio_conf(dev, ifname, band);
	let lines = [ ...radio.lines ];

	for (let k = 0; k < length(entries); k++) {
		let name = bss_name(ifname, k);
		if (k)
			push(lines, `bss=${name}`,
			     `bssid=${bss_mac(entries[k].iface.config, primary, k)}`);
		push(lines, ...bss_conf(entries[k], name));
	}

	// only ever lowers: the driver keeps the regulatory limit above it, and
	// what it takes off for heat comes on top
	let txpower = +(dev.txpower ?? 0);
	if (txpower > 0)
		sh([ 'iw', 'phy', phy, 'set', 'txpower', 'limit', '' + int(txpower * 100) ]);
	else
		sh([ 'iw', 'phy', phy, 'set', 'txpower', 'auto' ]);

	if (!write_private(`${RUN}/${ifname}.conf`, join('\n', lines) + '\n'))
		return false;
	if (sh([ HOSTAPD, '-B', '-s', '-P', `${RUN}/${ifname}.pid`, `${RUN}/${ifname}.conf` ])) {
		log(`wav500: ${ifname}: hostapd did not start`);
		return false;
	}
	for (let i = 0; i < 20 && !hostapd_alive(ifname); i++)
		sleep(100);
	// further netdevs may come after hostapd has gone to the background
	for (let k = 1; k < length(entries); k++)
		for (let i = 0; i < 150 && hostapd_alive(ifname) &&
		     !fs.access(`${SYS}/class/net/${bss_name(ifname, k)}`); i++)
			sleep(100);
	if (!hostapd_alive(ifname)) {
		log(`wav500: ${ifname}: hostapd did not stay`);
		return false;
	}
	for (let k = 1; k < length(entries); k++)
		if (!fs.access(`${SYS}/class/net/${bss_name(ifname, k)}`)) {
			log(`wav500: ${ifname}: the interface ${bss_name(ifname, k)} did not appear`);
			return false;
		}
	return true;
}

// the access points of a radio: 'up' or 'start' (it did not start)
function start_aps(dev, ifname, band, entries) {
	let first = entries[0];
	let mac = mac_address(first.iface.config, first.iface.bridge, band);

	sh([ 'ip', 'link', 'set', ifname, 'down' ]);
	if (mac)
		sh([ 'ip', 'link', 'set', ifname, 'address', mac ]);
	mac ??= read(`${SYS}/class/net/${ifname}/address`);
	fs.writefile(`${RUN}/${ifname}.want`, '');

	if (!launch(dev, ifname, band, entries, mac)) {
		if (length(entries) == 1)
			return 'start';
		// the first network must not be lost to a further one
		log(`wav500: ${ifname}: trying again with the first network only`);
		stop_radio(ifname, true);
		for (let k = 1; k < length(entries); k++) {
			netifd.bss_failed(entries[k].key, '', 'the radio did not start with this network');
		}
		entries = [ first ];
		sh([ 'ip', 'link', 'set', ifname, 'down' ]);
		if (mac)
			sh([ 'ip', 'link', 'set', ifname, 'address', mac ]);
		if (!launch(dev, ifname, band, entries, mac))
			return 'start';
	}

	netifd.add_process(HOSTAPD, hostapd_alive(ifname), true, false);
	for (let k = 0; k < length(entries); k++)
		netifd.set_vif(entries[k].key, bss_name(ifname, k));
	return 'up';
}

/* ---- the wireless uplink ---- */

function uplink_name(ifname) {
	return `${ifname}-up`;
}

// the one station-mode section that counts: ours, else the first enabled one
function chosen_uplink(uci) {
	if (uci.get('wireless', 'k3c_uplink') == 'wifi-iface' &&
	    uci.get('wireless', 'k3c_uplink', 'mode') == 'sta' &&
	    !flag(uci.get('wireless', 'k3c_uplink', 'disabled'), false))
		return 'k3c_uplink';
	let found = null;
	uci.foreach('wireless', 'wifi-iface', (s) => {
		if (!found && s.mode == 'sta' && !flag(s.disabled, false))
			found = s['.name'];
	});
	return found;
}

// { uplink } or { why, error }: what a station-mode section asks for
function check_uplink(uci, key, iface) {
	let cfg = iface.config;

	if (iface.name != chosen_uplink(uci))
		return { error: 'only one wireless uplink' };
	if (read(`${SYS}/module/wav500/parameters/client`) != 'Y')
		return { why: 'no_driver', error: 'the driver is loaded without the uplink' };
	if (iface.bridge)
		return { error: 'the uplink needs a network of its own, not a bridge (wwan)' };
	// k3c_key: the page's password. netifd does not know the option, so it
	// is on no command line (netifd hands its handlers what it knows there)
	let want = check_want({ ...cfg, key: cfg.key ?? uci.get('wireless', iface.name, 'k3c_key') });
	if (want.error)
		return want;
	let network = type(cfg.network) == 'array' ? cfg.network[0] : split(cfg.network ?? '', ' ')[0];
	return { uplink: { key, iface, want, network: network || 'wwan' } };
}

// for the status page, when there is no supervisor to say it
function uplink_status(ifname, why) {
	write_private(`${RUN}/uplink.json`, sprintf('%J\n', { state: 'off', why }));
	fs.writefile(`${RUN}/${ifname}.uplink.refused`, '');
}

// a process of ours: its command line has @mark
function ours(pidfile, mark) {
	let pid = +read(pidfile);
	if (!pid)
		return 0;
	return index(fs.readfile(`/proc/${pid}/cmdline`) ?? '', mark) >= 0 ? pid : 0;
}

function ms_since(start) {
	let t = clock(true);
	return (t[0] - start[0]) * 1000 + int((t[1] - start[1]) / 1000000);
}

// how many supervisors in a row have ended too soon
function deaths(ifname) {
	return +(read(`${RUN}/${ifname}.uplink.deaths`) || 0);
}

// Before the supervisor is stopped: is it gone already? Then netifd is setting
// the radio up again for that, at once and as often as it happens.
function count_death(ifname) {
	let run = `${RUN}/${ifname}`;
	let text = fs.readfile(`${run}.uplink.cfg`);
	if (!text)
		return;
	let started = null;
	try {
		started = json(text).started;
	}
	catch (e) {}
	let soon = started != null && clock(true)[0] - started < QUICK_DEATH;
	if (ours(`${run}.uplink.pid`, `${run}.uplink.cfg`)) {
		if (!soon)
			fs.unlink(`${run}.uplink.deaths`);
		return;
	}
	let n = soon ? deaths(ifname) + 1 : 1;
	write_private(`${run}.uplink.deaths`, `${n}\n`);
	log(`wav500: ${ifname}: the uplink's supervisor had ended by itself (${n})`);
}

// the supervisor with what it started, and the netdev
function stop_uplink(ifname) {
	let up = uplink_name(ifname);
	let run = `${RUN}/${ifname}`;

	if (fs.unlink(`${run}.uplink.refused`))
		fs.unlink(`${RUN}/uplink.json`);
	if (!fs.access(`${run}.uplink.cfg`) && !fs.access(`${SYS}/class/net/${up}`))
		return;
	count_death(ifname);
	// the supervisor first: it ends the other two itself
	for (let p in [ [ `${run}.uplink.pid`, `${run}.uplink.cfg` ],
			[ `${run}.wpa.pid`, `${run}.wpa.conf` ],
			[ `${run}.relayd.pid`, up ] ]) {
		let pid = ours(p[0], p[1]);
		if (!pid)
			continue;
		sh([ 'kill', `${pid}` ]);
		for (let i = 0; i < 30 && ours(p[0], p[1]); i++)
			sleep(100);
		if (ours(p[0], p[1]))
			sh([ 'kill', '-9', `${pid}` ]);
	}
	if (fs.access(`${SYS}/class/net/${up}`))
		sh([ 'iw', 'dev', up, 'del' ]);
	for (let ext in [ 'uplink.cfg', 'uplink.pid', 'wpa.conf', 'wpa.pid', 'wpa.log', 'relayd.pid', 'scan' ])
		fs.unlink(`${run}.${ext}`);
	fs.unlink(`${RUN}/uplink.json`);
}

// the station netdev of this radio, with an address made as for a further name
function make_client(ifname, cfg, primary) {
	let up = uplink_name(ifname);
	let mac = bss_mac(cfg, primary, 3);

	if (!mac || sh([ 'iw', 'phy', phy, 'interface', 'add', up, 'type', 'managed' ]))
		return false;
	// K3C is not to answer for its LAN address in the main router's network,
	// where that may be somebody else's: set before it can be heard there
	if (!fs.writefile(`${PROCSYS}/net/ipv4/conf/${up}/arp_ignore`, '1') ||
	    sh([ 'ip', 'link', 'set', up, 'address', mac ]) || sh([ 'ip', 'link', 'set', up, 'up' ])) {
		sh([ 'iw', 'dev', up, 'del' ]);
		return false;
	}
	return true;
}

// every address a network of K3C's own may be on air with
function own_addresses(uci) {
	let own = own_macs(read(`${SYS}/class/net/br-lan/address`));
	for (let kind in [ 'wifi-device', 'wifi-iface' ])
		uci.foreach('wireless', kind, (s) => {
			if (s.macaddr && s.mode != 'sta')
				push(own, lc(s.macaddr));
		});
	for (let name in fs.lsdir(`${SYS}/class/net`) ?? [])
		if (fs.access(`${SYS}/class/net/${name}/phy80211`))
			push(own, lc(read(`${SYS}/class/net/${name}/address`)));
	return uniq(filter(own, (m) => length(m)));
}

// { main, seen }: the main router if it is there within @budget ms, and the
// networks of its name that were seen last
function find_main(up, want, own, budget) {
	let start = clock(true), seen = [];

	// No scan is begun that may not get done in time, and one that has to be
	// cut short is ended in the driver too: hostapd cannot start an access
	// point while the radio is scanning.
	while (budget - ms_since(start) >= SCAN_MS) {
		let list = parse_scan(output(`timeout 5 iw dev ${up} scan flush 2>/dev/null || iw dev ${up} scan abort >/dev/null 2>&1`));
		let now = filter(list, (b) => b.ssid == want.ssid);
		if (length(now))
			seen = now;
		let main = pick_main(now, want, own);
		if (main)
			return { main, seen };
		if (budget - ms_since(start) >= SCAN_MS + 1000)
			sleep(1000);
		else
			break;
	}
	return { main: null, seen };
}

function start_supervisor(dev, ifname, band, uplink, entries, found, began) {
	let cfg_path = `${RUN}/${ifname}.uplink.cfg`;
	let pid_path = `${RUN}/${ifname}.uplink.pid`;
	let mode = pick_mode(band, pick_channel(band, dev.channel), dev.htmode);
	// the configured width, not what the configured channel allows
	let digits = match(dev.htmode ?? (band == '5g' ? 'VHT80' : 'HT20'), /([0-9]+)/);
	let cfg = {
		radio: global.radio, ifname, client: uplink_name(ifname), network: uplink.network,
		ap: length(entries) > 0, width: mode.n && digits ? +digits[1] : 20,
		vht: band == '5g' && mode.ac,
		want: uplink.want, own: found.own, seen: found.seen,
		started: clock(true)[0],
	};

	// hostapd has to be done: it sets the radio's channel
	for (let i = 0; i < 30 && length(entries) && ms_since(began) < START_MS; i++) {
		if (index(output(`iw dev ${ifname} info 2>/dev/null`), '\n\tssid ') >= 0)
			break;
		sleep(100);
	}
	if (!write_private(cfg_path, sprintf('%J\n', cfg)))
		return false;
	sh([ 'sh', '-c', 'ucode "$1" run "$2" </dev/null >/dev/null 2>&1 & echo $! >"$3"',
	     'sh', UPLINK, cfg_path, pid_path ]);
	let pid = +read(pid_path);
	if (!pid)
		return false;
	netifd.add_process(UCODE, pid, true, false);
	return true;
}

function setup() {
	let began = clock(true), asked = false;

	// first: the teardown is told where to go by this
	netifd.set_data({ phy, wav500: true });

	if (!fs.access(`${RUN}/ready`)) {
		// the service k3c-wifi runs "wifi up" once the driver is ready
		log('wav500: not ready yet');
		netifd.set_retry(false);
		return 1;
	}

	let ifname = primary_netdev();
	if (!ifname) {
		log(`wav500: ${phy} has no interface`);
		netifd.set_retry(false);
		return 1;
	}

	// how long it took with the uplink, to be read on the router
	let took = () => {
		if (asked)
			log(`wav500: ${ifname}: set up with the wireless uplink in ${ms_since(began)} ms`);
	};

	let dev = data.config;
	let band = dev.band ?? (+dev.channel > 14 ? '5g' : '2g');
	if (band != '5g')
		band = '2g';

	// whatever an earlier run left behind
	stop_uplink(ifname);
	stop_radio(ifname, false);
	fs.unlink(`${RUN}/${ifname}.failed`);
	fs.writefile(`${RUN}/${global.radio}.ifname`, ifname);

	// the uplink first: it takes one of the radio's interfaces
	let uci = null, uplink = null;
	for (let key in sort(keys(data.interfaces ?? {}))) {
		let iface = data.interfaces[key];
		if (iface.config.mode != 'sta')
			continue;
		uci ??= cursor();
		asked = true;
		let res = uplink ? { error: 'only one wireless uplink' } : check_uplink(uci, key, iface);
		if (!res.error && deaths(ifname) >= MAX_DEATHS)
			res = { why: 'crashed', error: 'the uplink is off: its supervisor kept ending' };
		if (res.error) {
			log(`wav500: ${iface.name}: ${res.error}`);
			netifd.bss_failed(key, '', res.error);
			if (res.why)
				uplink_status(ifname, res.why);
			continue;
		}
		uplink = res.uplink;
	}
	let max_bss = uplink ? MAX_BSS - 1 : MAX_BSS;

	let entries = [];
	for (let key in sort(keys(data.interfaces ?? {}))) {
		let iface = data.interfaces[key];
		let mode = iface.config.mode ?? 'ap';
		let why = null;

		if (mode == 'sta')
			continue;
		if (mode != 'ap')
			why = `mode "${mode}" is not supported`;
		else if (length(entries) >= max_bss)
			why = `no more than ${max_bss} access points per radio`;
		let res = why ? { error: why } : check_iface(iface.config);
		if (res.error) {
			log(`wav500: ${iface.name}: ${res.error}`);
			netifd.bss_failed(key, '', res.error);
			continue;
		}
		push(entries, { key, iface, sec: res.sec });
	}

	if (!length(entries) && !uplink) {
		// refused here: nothing to try again, nothing for the watch
		if (length(data.interfaces ?? {})) {
			netifd.set_retry(false);
			return 1;
		}
		netifd.set_up();
		return 0;
	}

	// the uplink's netdev, and where the main router is
	let found = null;
	if (uplink) {
		let first = entries[0]?.iface;
		let primary = mac_address(first?.config ?? {}, first?.bridge, band) ??
			      read(`${SYS}/class/net/${ifname}/address`);
		if (make_client(ifname, uplink.iface.config, primary)) {
			// as launch() does, which may not run for this radio
			sh([ 'iw', 'reg', 'set', country_of(dev) ]);
			let own = own_addresses(uci);
			found = find_main(uplink_name(ifname), uplink.want, own,
					  min(FIND_MS, START_MS - ms_since(began)));
			found.own = own;
			log(`wav500: ${ifname}: the main router ${found.main ? `is on ${found.main.freq} MHz` : 'was not found yet'}`);
			if (!flag(uci.get('k3c', 'uplink', 'keep_ap'), true)) {
				for (let entry in entries)
					netifd.bss_failed(entry.key, '', 'turned off while this radio is the uplink');
				entries = [];
			}
		} else {
			log(`wav500: ${ifname}: the uplink interface could not be made`);
			netifd.bss_failed(uplink.key, '', 'the interface could not be made');
			uplink = null;
		}
	}

	if (length(entries)) {
		// on the main router's channel if it is known
		let follow = found?.main ? { ...dev, ...follow_config(dev, found.main), k3c_follow: true } : null;
		let result = start_aps(follow ?? dev, ifname, band, entries);
		if (result == 'start' && follow) {
			// K3C's Wi-Fi comes first: the channel as configured, and the
			// supervisor is not to restart the radio for that other one
			log(`wav500: ${ifname}: not on the main router's channel then`);
			write_private(`${RUN}/uplink.moved`, `${found.main.freq} ${clock(true)[0]}\n`);
			stop_radio(ifname, true);
			result = start_aps(dev, ifname, band, entries);
		}
		if (result == 'start') {
			stop_uplink(ifname);
			/*
			 * A driver that cannot start the access point under
			 * DirectConnect has to end in the normal one: "want" stays for
			 * the watch. Once DirectConnect ran for this radio, a failure
			 * is the configuration's. netifd tries a few times.
			 */
			if (!dc_loaded() || dc_up())
				fs.unlink(`${RUN}/${ifname}.want`);
			else
				fs.writefile(`${RUN}/${ifname}.failed`, '');
			took();
			return 1;
		}
	}

	if (uplink) {
		if (start_supervisor(dev, ifname, band, uplink, entries, found, began))
			netifd.set_vif(uplink.key, uplink_name(ifname));
		else
			log(`wav500: ${ifname}: the uplink's supervisor did not start`);
	}
	took();
	netifd.set_up();
	return 0;
}

function teardown() {
	let ifname = read(`${RUN}/${global.radio}.ifname`);
	if (!length(ifname))
		ifname = primary_netdev();
	if (!ifname)
		return 0;
	stop_uplink(ifname);
	stop_radio(ifname, !!fs.access(`${RUN}/${ifname}.failed`));
	return 0;
}

fs.mkdir(RUN, 0o700);
exit(op == 'teardown' ? teardown() : setup());
