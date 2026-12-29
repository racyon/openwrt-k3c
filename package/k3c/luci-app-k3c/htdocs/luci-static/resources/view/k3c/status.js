'use strict';
'require view';
'require dom';
'require form';
'require fs';
'require poll';
'require ui';
'require uci';

/*
 * K3C: what the hardware paths are doing, the temperatures, and their switches.
 *
 * The scripts give fixed English texts; the lists here turn them into the
 * reader's language. Translated texts and values go into E() in an array, so
 * that they stay text.
 */

function readStatus() {
	return fs.exec('/usr/libexec/k3c-status').then(function(res) {
		try {
			return JSON.parse(res.stdout);
		}
		catch (e) {
			return null;
		}
	}).catch(function() {
		return null;
	});
}

/* the messages of k3c-action; anything else is shown as it is */
var errorTexts = {
	'not running from flash': _('not running from flash'),
	'DirectConnect is loaded': _('DirectConnect is loaded'),
	'expected OpenWrt in bank A only': _('expected OpenWrt in bank A only'),
	"could not write the boot loader's environment": _("could not write the boot loader's environment"),
	'update_chk did not read back as 0': _('update_chk did not read back as 0')
};

function errorText(text) {
	var line = String(text).trim();
	var m = line.match(/^update_chk is '(.*)', not the trial state 2: not touched$/);
	if (m)
		return _("update_chk is '%s', not the trial state 2: not touched").format(m[1]);
	return errorTexts.hasOwnProperty(line) ? errorTexts[line] : line;
}

function action(what, ask) {
	return function() {
		if (ask && !window.confirm(ask))
			return;
		return fs.exec('/usr/libexec/k3c-action', [ what ]).then(function(res) {
			if (res.code != 0)
				ui.addNotification(null, E('p', {}, [ _('Failed: %s').format(res.stderr ? errorText(res.stderr) : res.code) ]), 'danger');
			else if (what == 'dcskip')
				ui.addNotification(null, E('p', {}, [ _('Rebooting. Connect again in 2 to 3 minutes and upload the firmware.') ]));
			else if (what == 'confirm')
				ui.addNotification(null, E('p', {}, [ _('Confirmed. The next boot uses this firmware too. DirectConnect and the crypto engine can come up from the next boot on.') ]));
			else
				ui.addNotification(null, E('p', {}, [ _('Done.') ]));
		});
	};
}

function row(name, value) {
	return E('tr', { 'class': 'tr' }, [
		E('td', { 'class': 'td left', 'width': '33%' }, [ name ]),
		E('td', { 'class': 'td left' }, [ value ])
	]);
}

function tempName(name) {
	var m = name.match(/^SoC sensor (\d+)$/);
	return m ? _('SoC sensor %s').format(m[1]) : name;
}

function degrees(list) {
	if (!list || !list.length)
		return _('cannot be read (the radio is off)');
	return list.map(function(v) { return (v / 1000).toFixed(1); }).join(' / ') + ' °C';
}

function whyText(why) {
	if (/^the boot is not confirmed/.test(why))
		return _('off until the boot is confirmed: it comes up after that and a reboot (%s)').format(why);
	if (why == 'turned off')
		return _('turned off in the settings');
	return why;
}

function dcText(dc) {
	if (dc.loaded)
		return dc.proven ? _('driver with DirectConnect (passed the 10 minute check)') :
			_('driver with DirectConnect (being checked)');
	if (!dc.driver)
		return _('the Wi-Fi driver is not loaded');
	return dc.why ? _('normal driver: %s').format(whyText(dc.why)) : _('normal driver');
}

function cryptoText(st) {
	if (st.crypto_engine)
		return _('in use (speeds up IPsec and OpenVPN DCO)');
	var why = whyText(st.crypto_why || '');
	return why ? _('not in use (encryption in software): %s').format(why) : _('not in use (encryption in software)');
}

var kinds = { ipv6: 'IPv6', pppoe: 'PPPoE', vlan: 'WAN VLAN', dslite: 'DS-Lite' };

/* the kinds of connection the switch takes besides plain IPv4 */
function kindsText(o) {
	return Object.keys(kinds).map(function(k) {
		return (o[k] == 'Y' ? _('%s on') : o[k] == 'N' ? _('%s off') : _('%s not available')).format(kinds[k]);
	}).join(' / ');
}

function qosText(st) {
	var q = st.qos || {}, state = q.state || '';
	if (/^error/.test(state))
		return _('failed (%s)').format(state);
	if (!state || state == 'off')
		return !q.wanted ? _('off', 'k3c') : st.sqm ? _('off: SQM is on and the two cannot be used together') :
			_('off (it did not start; see k3c-qos in the system log)');
	var rate = function(kbit) { return +kbit ? (kbit / 1000) + ' Mbit/s' : _('no limit'); };
	var v = state.split(' '), n = (q.classes || '0 0 0').split(' ');
	return _('running · send %s, receive %s · accelerated connections: urgent %s / normal %s / bulk %s')
		.format(rate(v[0]), rate(v[1]), n[0], n[1], n[2]);
}

var endText = {
	'kernel panic': _('kernel panic'),
	'watchdog': _('watchdog reboot'),
	'DirectConnect gave up': _('DirectConnect found a fault and rebooted'),
	'it ended without a reboot': _('ended without a proper reboot (a hang and then the watchdog, for instance)')
};

var fwWhy = {
	'there is no bank B': _('there is no bank B, where the vendor firmware was'),
	'bank B holds no vendor firmware that can be read': _('the vendor firmware in bank B cannot be read'),
	'bank B holds no Wi-Fi firmware': _('the firmware in bank B has no Wi-Fi files'),
	'the vendor firmware in bank B is another version': _('the vendor firmware in bank B is not the version that was tried'),
	'it could not be copied from bank B (is the flash full?)': _('it could not be copied from bank B (the storage may be full)')
};

var dcState = {
	off: _('off', 'k3c'), wait: _('starting', 'k3c'), up: _('running', 'k3c'),
	failed: _('failed', 'k3c'), lost: _('stopped', 'k3c')
};

/* one radio's "auto state=up flow=1 route=1 ... why=..." */
function radioText(line, st) {
	var get = function(key) {
		var m = line.match(new RegExp('(?:^| )' + key + '=([^ ]+)'));
		return m ? m[1] : '';
	};
	var state = get('state');
	if (!state)
		return line;
	var why = (line.match(/ why=(.*)$/) || [])[1];
	var text = dcState[state] || state;
	if (state != 'up')
		return text + (why && why != '-' ? ': ' + why : '');

	// what the hardware really forwards right now, not only what is allowed
	var net = !st.dc.net || st.dc.net == 'ok';
	var hw = st.offload.hw && st.offload.flowtable_hw;
	var onOff = function(on) { return on ? _('on', 'k3c') : _('off', 'k3c'); };
	return _('%s / routing acceleration: upload %s, download %s')
		.format(text, onOff(get('route') == '1' && net), onOff(get('flow') == '1' && net && hw));
}

var netWhy = {
	'there is no bridge br-lan': _('there is no bridge br-lan'),
	'br-lan filters VLANs': _('VLAN filtering is on for br-lan'),
	'a VLAN interface on the LAN or the Wi-Fi': _('there is a VLAN interface on the LAN or the Wi-Fi'),
	'a Wi-Fi network is not in br-lan': _('a Wi-Fi network is outside br-lan (a guest SSID, for instance)'),
	'a LAN port is not in br-lan': _('a wired port is outside br-lan (a guest port, for instance)')
};

var chkText = {
	'0': _('confirmed (the next boot uses this firmware too)'),
	'2': _('not confirmed: the next boot is the vendor firmware (bank B)'),
	'3': _('the next boot tries the new firmware once'),
	'1': _('the next boot tries bank B once')
};

function renderStatus(st) {
	if (!st)
		return E('p', {}, [ _('The status could not be read.') ]);

	var chk = st.boot.update_chk;
	var rows = [
		row(_('Boot confirmation (update_chk %s)').format(chk || '?'), chkText[chk] || _('cannot be read')),
		row(_('CPU clock'), _('%s MHz (fixed)').format(st.cpu_mhz))
	];
	st.temps.forEach(function(t) {
		rows.push(row(_('Temperature: %s').format(tempName(t.name)), degrees(t.mc)));
	});

	rows.push(row('DirectConnect', dcText(st.dc)));
	if (st.dc.loaded && st.dc.net && st.dc.net != 'ok')
		rows.push(row(_('Wi-Fi hardware forwarding'),
			_('off, the processor does it: %s').format(netWhy[st.dc.net] || st.dc.net)));
	(st.dc.radios || []).forEach(function(r) {
		rows.push(row('  ' + r.ifname, radioText(r.state || '', st)));
	});
	if (st.dc.fails)
		rows.push(row(_('DirectConnect failures'), _('%s (turned off by itself at 3)').format(st.dc.fails)));

	var o = st.offload;
	rows.push(row(_('NAT offload'),
		!o.sw ? _('off', 'k3c') : (o.hw && o.flowtable_hw ? _('hardware', 'k3c') : _('software', 'k3c'))));
	rows.push(row(_('Hardware acceleration beyond IPv4'), kindsText(o)));
	rows.push(row(_('Hardware QoS'), qosText(st)));
	rows.push(row(_('LAN receive relay / upload offload'), (o.lan_relay || '-') + ' / ' + (o.upload || '-')));
	rows.push(row(_('Crypto engine (EIP97)', 'table row'), cryptoText(st)));
	if (st.crypto_fails)
		rows.push(row(_('Crypto engine load failures'), _('%s (turned off by itself at 2)').format(st.crypto_fails)));
	if (st.prev_boot)
		rows.push(row(_('Last shutdown'), _('abnormal: %s (log in %s)')
			.format(endText[st.prev_boot] || st.prev_boot, '/etc/k3c-log/crash-1.log.gz')));
	else if (st.crash_logs)
		rows.push(row(_('Logs of bad shutdowns'), _('%s (in %s)').format(st.crash_logs, '/etc/k3c-log/')));

	if (st.dc.timer)
		rows.push(row(_('DirectConnect trial timer'),
			_('on (%s s). Unless it is removed, DirectConnect is turned off and the router reboots').format(st.dc.timer)));

	var out = [ E('table', { 'class': 'table' }, rows) ];
	if (chk == '2' && st.boot.flash && !st.dc.loaded)
		out.push(E('div', { 'class': 'alert-message warning' }, [
			E('p', {}, [ _('This is still a trial boot. A reboot now goes back to the vendor firmware.') ]),
			E('button', { 'class': 'btn cbi-button-action', 'click': ui.createHandlerFn(this,
				action('confirm', _('After confirming, the next boot uses this firmware too and nothing goes back to the vendor firmware by itself. Have you checked the LAN, this web page, the internet and Wi-Fi?'))) },
				[ _('Confirm this firmware') ])
		]));
	if (st.sqm && (st.offload.hw || st.dc.loaded)) {
		var on = [ st.offload.hw ? _('hardware flow offloading') : null, st.dc.loaded ? 'DirectConnect' : null ]
			.filter(Boolean);
		out.push(E('div', { 'class': 'alert-message warning' }, [
			E('p', {}, [ _('SQM (speed limiting) is on, but %s is on too, so the speed limits have no effect. Turn both off; DirectConnect needs a reboot.')
				.format(on.length > 1 ? _('%s and %s', 'k3c').format(on[0], on[1]) : on[0]) ])
		]));
	}
	if (st.fw_why)
		out.push(E('div', { 'class': 'alert-message warning' }, [
			E('p', {}, [ _('Wi-Fi was not turned on, because no firmware for the Wi-Fi chips was found: %s. The wired ports work as usual.')
				.format(fwWhy[st.fw_why] || st.fw_why) ]),
			E('p', {}, [ _('Take the 11 files listed in /usr/lib/k3c-wifi/firmware.sha256 out of /opt/lantiq/wave/images of the vendor firmware (33.1.33.197), put them into /lib/firmware/wav500 and reboot.') ])
		]));
	if (st.guard)
		out.push(E('div', { 'class': 'alert-message warning' }, [
			E('p', {}, [ _('Twice in a row a boot did not last 2 minutes, so Wi-Fi was not started.') ]),
			E('button', { 'class': 'btn cbi-button-action', 'click': ui.createHandlerFn(this, action('wifiguard')) },
				[ _('Turn Wi-Fi on again') ])
		]));

	var buttons = [];
	if (st.dc.timer)
		buttons.push(E('button', { 'class': 'btn cbi-button-neutral', 'click': ui.createHandlerFn(this, action('timerstop')) },
			[ _('Cancel the trial timer') ]));
	if (st.dc.loaded)
		buttons.push(E('button', { 'class': 'btn cbi-button-action', 'click': ui.createHandlerFn(this,
			action('dcskip', _('The router reboots once without DirectConnect. Continue?'))) },
			[ _('Prepare a firmware upgrade (reboot without DirectConnect)') ]));
	if (st.dc.fails)
		buttons.push(E('button', { 'class': 'btn cbi-button-neutral', 'click': ui.createHandlerFn(this, action('dcretry')) },
			[ _('Clear the DirectConnect failure count') ]));
	if (st.crypto_fails)
		buttons.push(E('button', { 'class': 'btn cbi-button-neutral', 'click': ui.createHandlerFn(this, action('cryptoretry')) },
			[ _('Clear the crypto engine failure count') ]));
	if (buttons.length)
		out.push(E('div', { 'class': 'cbi-section' }, buttons));
	return out;
}

return view.extend({
	/*
	 * One form after the other. All at once, as by default, each sends what any
	 * of them has changed: an option is then deleted four times, and the second
	 * time is an error that stops the save.
	 */
	handleSave: function(ev) {
		var maps = document.getElementById('maincontent').querySelectorAll('.cbi-map');
		return Array.prototype.reduce.call(maps, function(done, map) {
			return done.then(function() { return dom.callClassMethod(map, 'save'); });
		}, Promise.resolve());
	},

	load: function() {
		return Promise.all([ readStatus(), uci.load('wireless'), uci.load('k3c-qos') ]);
	},

	render: function(data) {
		var box = E('div', { 'class': 'cbi-section' }, renderStatus(data[0]));

		poll.add(function() {
			return readStatus().then(function(st) {
				dom.content(box, renderStatus(st));
			});
		}, 5);

		var m1, m2, m3, m4, s, o;

		m1 = new form.Map('k3c');
		s = m1.section(form.NamedSection, 'global', 'global', _('Wi-Fi hardware path (DirectConnect)'));
		o = s.option(form.Flag, 'directconnect', _('Use DirectConnect'),
			_('A change takes effect after a reboot. A firmware upgrade is refused while it is on. After a fault the router reboots into the normal driver by itself.'));
		o.default = '1';
		o.rmempty = false;

		s = m1.section(form.NamedSection, 'global', 'global', _('Crypto engine (EIP97)'));
		o = s.option(form.Flag, 'crypto_engine', _('Use the crypto engine'),
			_('The hardware does the encryption of IPsec and OpenVPN (DCO). WireGuard is not affected. A change takes effect after a reboot.'));
		o.default = '1';
		o.rmempty = false;

		s = m1.section(form.NamedSection, 'global', 'global', _('Hardware acceleration beyond IPv4'),
			_('With hardware flow offloading on, the switch handles these connections too. If the internet misbehaves, turn them off one by one; the processor handles them then.'));
		Object.keys(kinds).forEach(function(k) {
			o = s.option(form.Flag, 'offload_' + k, kinds[k]);
			o.default = '1';
			o.rmempty = false;
		});

		m2 = new form.Map('firewall');
		s = m2.section(form.TypedSection, 'defaults', _('NAT offload'));
		s.anonymous = true;
		s.addremove = false;
		o = s.option(form.Flag, 'flow_offloading', _('Software flow offloading', 'k3c'));
		o = s.option(form.Flag, 'flow_offloading_hw', _('Hardware flow offloading', 'k3c'));
		o.depends('flow_offloading', '1');

		// saved in kbit/s, shown in Mbit/s
		var mbit = function(name, title, text) {
			var o = s.option(form.Value, name, title, text);
			o.datatype = 'and(ufloat,max(1000))';
			o.placeholder = '0';
			o.rmempty = false;
			o.default = '0';
			o.cfgvalue = function(section) {
				return String((+uci.get('k3c-qos', section, name) || 0) / 1000);
			};
			o.write = function(section, value) {
				uci.set('k3c-qos', section, name, String(Math.round(value * 1000)));
			};
			o.validate = function(section, value) {
				return +value == 0 || +value >= 1 || _('Must be 0 (no limit) or at least 1');
			};
			o.depends('enabled', '1');
			o.retain = true;	// switched off: the speeds stay
			return o;
		};

		m4 = new form.Map('k3c-qos');
		s = m4.section(form.NamedSection, 'global', 'qos', _('Hardware QoS'),
			_('Sends urgent connections first when the line is full. It works with hardware acceleration on. Connections marked as urgent, such as DNS, ping and calls, go first; connections that have received much are bulk; the rest are normal. It cannot be used together with SQM.'));
		o = s.option(form.Flag, 'enabled', _('Use hardware QoS'));
		o.rmempty = false;
		mbit('upload', _('Send speed (Mbit/s)'), _('Enter about 90% of the speed the line really gives. 0: no limit.'));
		mbit('download', _('Receive speed (Mbit/s)'), _('Applies only to the connections the hardware handles.'));
		o = s.option(form.Value, 'bulk_mb', _('Size from which a connection is bulk (MB)'),
			_('A connection that has sent or received this much is moved down to bulk. 0: never.'));
		o.datatype = 'range(0,1000000)';
		o.default = '10';
		o.rmempty = false;
		o.depends('enabled', '1');
		o.retain = true;

		m3 = new form.Map('wireless');
		s = m3.section(form.TypedSection, 'wifi-device', _('Wi-Fi options'));
		s.addremove = false;
		o = s.option(form.DummyValue, 'band', _('Band', 'k3c'));
		o = s.option(form.Flag, 'beamforming', _('5 GHz beamforming'));
		o.default = '1';
		o.rmempty = false;
		o.depends('band', '5g');
		o = s.option(form.Flag, 'qam256', '2.4 GHz 256-QAM',
			_('Only with the DirectConnect driver.'));
		o.default = '1';
		o.rmempty = false;
		o.depends('band', '2g');

		return Promise.all([ m1.render(), m2.render(), m4.render(), m3.render() ]).then(function(nodes) {
			return E([], [
				E('h2', {}, [ _('K3C: acceleration and temperatures') ]),
				box
			].concat(nodes));
		});
	}
});
