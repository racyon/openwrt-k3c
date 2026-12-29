'use strict';
'require view';
'require dom';
'require fs';
'require poll';
'require rpc';
'require ui';
'require uci';

/*
 * K3C: the wireless uplink, K3C joining another router's Wi-Fi (the main
 * router). The page puts the settings into /etc/config/k3c (uplink) and
 * /usr/libexec/k3c-uplink applies them.
 *
 * Network names come from the air. They only ever become text: E() takes a
 * string alone for HTML, so whatever is not fixed text goes in an array. A name
 * is put into a translated sentence by format() only, never into the sentence
 * that format() reads.
 */

var commit = rpc.declare({ object: 'uci', method: 'commit', params: [ 'config' ], reject: true });

var encText = { none: _('no password'), psk2: 'WPA2', sae: 'WPA3', 'sae-mixed': 'WPA2/WPA3', other: _('not supported') };
var bandText = { '2g': '2.4GHz', '5g': '5GHz' };

var whyText = {
	not_found: _('Not seen. A main router on channels 52 to 144 of 5 GHz is not supported'),
	wrong_key: _('Wrong password'),
	unsupported_enc: _('Unsupported kind of encryption'),
	refused: _('The main router did not let K3C in. Trying again in a moment'),
	loop: _('The main router is connected by cable too, so relaying has stopped'),
	overlap: _('The address ranges overlap, so K3C is not joining the main router'),
	crashed: _('The program that manages the connection kept stopping, so the wireless extension was turned off. Save and apply tries again'),
	no_driver: _('The driver was loaded without the wireless extension (uplink_driver in /etc/config/k3c)'),
	bad_config: _('The saved settings are not valid. Choose the main Wi-Fi again')
};

/* the messages of k3c-uplink; anything else is shown as it is */
var errorTexts = {
	'bad network name': _('bad network name'),
	'bad radio': _('bad radio'),
	'this encryption is not supported': _('this encryption is not supported'),
	'bad password': _('bad password'),
	'the password is too short': _('the password is too short'),
	'bad address': _('bad address'),
	'cannot store the password': _('cannot store the password'),
	'cannot lock': _('cannot lock'),
	'no network chosen': _('no network chosen')
};

var errorPatterns = [
	[ /^no such radio: (.*)$/, _('no such radio: %s') ],
	[ /^no room in (.*)$/, _('no room in %s') ],
	[ /^cannot set (.*)$/, _('cannot set %s') ],
	[ /^cannot write (.*)$/, _('cannot write %s') ]
];

function errorLine(line) {
	if (errorTexts.hasOwnProperty(line))
		return errorTexts[line];
	for (var i = 0; i < errorPatterns.length; i++) {
		var m = line.match(errorPatterns[i][0]);
		if (m)
			return errorPatterns[i][1].format(m[1]);
	}
	return line;
}

function errorText(text) {
	return String(text).trim().split('\n').map(errorLine).join(' ');
}

function helper(what) {
	return fs.exec('/usr/libexec/k3c-uplink', [ what ]);
}

function readJson(what) {
	return helper(what).then(function(res) {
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

function channel(freq) {
	return freq == 2484 ? 14 : freq < 5000 ? (freq - 2407) / 5 : (freq - 5000) / 5;
}

/* 192.168.1.1 -> 192.168.1.x */
function lanNet(st) {
	var m = ((st && st.lan_ip) || '').match(/^(\d+\.\d+\.\d+)\./);
	return (m ? m[1] : '192.168.1') + '.x';
}

function statusLine(st) {
	if (!st)
		return _('The status could not be read');
	var ssid = st.ssid || (st.set && st.set.ssid) || '';
	switch (st.state) {
	case 'connected':
		var part = [];
		if (st.freq)
			part.push(_('channel %s').format(channel(st.freq)));
		if (st.signal != null)
			part.push(_('signal %s dBm').format(st.signal));
		part.push(st.ip ? _('address %s').format(st.ip) : _('waiting for an address'));
		return _('Connected: %s (%s)').format(ssid, part.join(', '));
	case 'connecting':
		return _('Connecting: %s').format(ssid);
	case 'searching':
		return whyText[st.why] || _('Looking for the main router');
	case 'held':
		return whyText[st.why] || _('Not joining');
	}
	if (!st.enabled)
		return _('Turned off', 'k3c');
	return whyText[st.why] || _('Starting, or stopped (check that the K3C Wi-Fi of that band is on)');
}

function renderStatus(st) {
	var out = [ E('div', {}, [ statusLine(st) ]) ];
	if (st && st.why == 'loop' && st.state == 'connected')
		out.push(E('div', { 'class': 'alert-message warning' }, [ whyText.loop ]));
	if (st && st.overlap)
		out.push(E('div', { 'class': 'alert-message warning' },
			[ _('The main router and K3C use the same address range (%s). Change the LAN address of K3C. It joins again after the change').format(lanNet(st)) ]));
	return out;
}

function field(title, content, note) {
	return E('div', { 'class': 'cbi-value' }, [
		E('label', { 'class': 'cbi-value-title' }, [ title ]),
		E('div', { 'class': 'cbi-value-field' }, content.concat(note ? [
			E('div', { 'class': 'cbi-value-description' }, [ note ])
		] : []))
	]);
}

return view.extend({
	handleSaveApply: null,
	handleSave: null,
	handleReset: null,

	load: function() {
		return readJson('status');
	},

	/* the network chosen in the list: { ssid, device, encryption } */
	chosen: function() {
		var v = this.list.value;
		return v === '' ? null : this.entries[+v];
	},

	/* the saved network first if the scan has not seen it */
	fillList: function(networks) {
		var saved = this.saved, entries = [], options = [], selected = null;

		(networks || []).forEach(function(n) {
			var usable = n.ok && n.device;
			if (usable && selected == null && n.ssid === saved.ssid && n.device === saved.device)
				selected = entries.length;
			options.push(E('option', { 'value': String(entries.length), 'disabled': usable ? null : '' }, [ [
				n.ssid != null ? n.ssid : _('(unreadable name)'), bandText[n.band] || n.band,
				n.signal + ' dBm', encText[n.enc] || n.enc ].join('   ') ]));
			entries.push({ ssid: n.ssid, device: n.device, encryption: n.enc });
		});
		if (saved.ssid && selected == null) {
			selected = entries.length;
			options.unshift(E('option', { 'value': String(entries.length) },
				[ saved.ssid + '   ' + (networks ? _('(saved, not seen now)') : _('(saved)')) ]));
			entries.push({ ssid: saved.ssid, device: saved.device, encryption: saved.encryption });
		}
		options.unshift(E('option', { 'value': '' }, [ !networks ? _('(press Scan for the list)') :
			!networks.length ? _('(no networks seen)') : _('(choose)') ]));
		this.entries = entries;
		dom.content(this.list, options);
		this.list.value = selected == null ? '' : String(selected);
		this.choiceChanged();
	},

	choiceChanged: function() {
		var pick = this.chosen(), saved = this.saved;
		this.password.disabled = !!pick && pick.encryption == 'none';
		this.password.placeholder = pick && saved.has_key && pick.ssid === saved.ssid ? _('the saved password is used') : '';
	},

	handleScan: function() {
		var view = this;
		dom.content(this.list, E('option', { 'value': '' }, [ _('Scanning...', 'k3c') ]));
		dom.content(this.scanNote, []);
		return readJson('scan').then(function(res) {
			view.fillList(res ? res.networks : null);
			if (!res)
				dom.content(view.scanNote, [ _('The scan failed. Press the button again in a moment.') ]);
			else if (res.off && res.off.length)
				dom.content(view.scanNote, [ _('One band could not be scanned. The K3C Wi-Fi of that band has to be on.') ]);
		});
	},

	checkedStyle: function() {
		return this.sameStyle.checked ? 'same' : 'routed';
	},

	styleChanged: function() {
		this.styleNote.style.display = this.checkedStyle() == 'same' ? '' : 'none';
	},

	/* what is wrong with the form, or null */
	wrong: function(enabled, pick, key) {
		if (enabled && !pick)
			return _('Choose the main Wi-Fi.');
		if (!pick || pick.encryption == 'none')
			return null;
		if (key) {
			var bytes = new TextEncoder().encode(key).length;
			if (pick.encryption == 'psk2' && /^[0-9a-fA-F]{64}$/.test(key))
				return null;
			return bytes < 8 || bytes > 63 || /[\x00-\x1f\x7f]/.test(key) ? _('The password must be 8 to 63 characters.') : null;
		}
		return enabled && !(this.saved.has_key && pick.ssid === this.saved.ssid) ? _('Enter the password.') : null;
	},

	handleApply: function() {
		var view = this;
		var enabled = this.enable.checked, pick = this.chosen();
		var key = pick && pick.encryption != 'none' ? this.password.value : '';
		var error = this.wrong(enabled, pick, key);

		if (error) {
			ui.addNotification(null, E('p', {}, [ error ]), 'warning');
			return Promise.resolve();
		}
		var style = this.checkedStyle(), keep = this.keepAp.checked;
		/* other addresses for what is connected to K3C from now on */
		var same = enabled && style == 'same', moved = same != this.same;

		/* apply changes the file behind the page: read it anew */
		uci.unload('k3c');
		return uci.load('k3c').then(function() {
			if (uci.get('k3c', 'uplink') == null)
				uci.add('k3c', 'uplink', 'uplink');
			uci.set('k3c', 'uplink', 'enabled', enabled ? '1' : '0');
			uci.set('k3c', 'uplink', 'style', style);
			uci.set('k3c', 'uplink', 'keep_ap', keep ? '1' : '0');
			[ 'ssid', 'device', 'encryption' ].forEach(function(o) {
				if (pick)
					uci.set('k3c', 'uplink', o, pick[o]);
				else
					uci.unset('k3c', 'uplink', o);
			});
			/* the password goes this way only, never on a command line */
			if (key)
				uci.set('k3c', 'uplink', 'key', key);
			else
				uci.unset('k3c', 'uplink', 'key');
			uci.unset('k3c', 'uplink', 'bssid');
			return uci.save();
		}).then(function() {
			return commit('k3c');
		}).then(function() {
			return helper('apply');
		}).then(function(res) {
			if (res.code != 0) {
				ui.addNotification(null, E('p', {}, [ _('Not applied: %s').format(res.stderr ? errorText(res.stderr) : res.code) ]), 'danger');
				return;
			}
			view.password.value = '';
			if (pick)
				view.saved = { ssid: pick.ssid, device: pick.device, encryption: pick.encryption,
					has_key: !!key || (view.saved.has_key && view.saved.ssid === pick.ssid) };
			view.choiceChanged();
			view.same = same;
			ui.addNotification(null, E('p', {}, [ _('Applying. It can take about 30 seconds for the status to change.') ]));
			if (moved)
				ui.addNotification(null, E('p', {}, [ _('The addresses the devices get change. Unplug the cable of wired devices on K3C and plug it in again, and turn Wi-Fi off and on on wireless devices. Left alone, they can take a long time to get a new address.') ]), 'warning');
		}).catch(function(e) {
			ui.addNotification(null, E('p', {}, [ _('Not applied: %s').format(e.message) ]), 'danger');
		});
	},

	render: function(st) {
		var view = this;
		var status = E('div', {}, renderStatus(st));

		poll.add(function() {
			return readJson('status').then(function(now) {
				dom.content(status, renderStatus(now));
			});
		}, 5);

		this.saved = (st && st.set) || {};
		var same = st && st.style == 'same';
		this.same = !!(same && st.enabled);

		this.enable = E('input', { 'type': 'checkbox', 'checked': st && st.enabled ? '' : null });
		this.list = E('select', { 'class': 'cbi-input-select', 'style': 'width:auto; max-width:100%', 'change': function() { view.choiceChanged(); } });
		this.scanNote = E('div', { 'class': 'cbi-value-description' });
		this.password = E('input', { 'type': 'password', 'class': 'cbi-input-password', 'autocomplete': 'new-password' });
		this.routedStyle = E('input', { 'type': 'radio', 'name': 'k3c-style', 'checked': same ? null : '',
			'change': function() { view.styleChanged(); } });
		this.sameStyle = E('input', { 'type': 'radio', 'name': 'k3c-style', 'checked': same ? '' : null,
			'change': function() { view.styleChanged(); } });
		this.keepAp = E('input', { 'type': 'checkbox', 'checked': !st || st.keep_ap !== false ? '' : null });
		this.styleNote = E('div', { 'class': 'alert-message notice' }, [
			_('While the main router is off, new devices get no address. Give a device an address in %s by hand to reach this page.').format(lanNet(st)) ]);
		this.styleChanged();

		/* no scan by itself: it stops that band's devices for a moment */
		this.fillList(null);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, [ _('Wireless Extension') ]),
			E('div', { 'class': 'cbi-map-descr' },
				[ _('Joins the Wi-Fi of another router (the main router) so that the devices behind K3C get to the internet. The channel of the K3C Wi-Fi follows the main router.') ]),
			E('div', { 'class': 'cbi-section' }, [
				field(_('Status', 'k3c'), [ status ]),
				field(_('Use', 'k3c'), [ this.enable ]),
				field(_('Main Wi-Fi'), [ this.list, ' ',
					E('button', { 'class': 'btn cbi-button cbi-button-neutral',
						'click': ui.createHandlerFn(this, 'handleScan') }, [ _('Scan', 'k3c') ]),
					this.scanNote ], _('The K3C Wi-Fi can pause for 2 to 3 seconds during a scan.')),
				field(_('Password', 'k3c'), [ this.password ]),
				field(_('Devices behind K3C'), [
					E('label', {}, [ this.routedStyle, ' ', _('A network of their own (default, the most stable)') ]), E('br'),
					E('label', {}, [ this.sameStyle, ' ', _('The same network as the main router') ]),
					this.styleNote ]),
				field(_('Keep the K3C Wi-Fi on too in the band used for joining'), [ this.keepAp ])
			]),
			E('div', { 'class': 'cbi-page-actions' }, [
				E('span', {}, [ _('The K3C Wi-Fi drops for a moment while this is applied.'), ' ' ]),
				E('button', { 'class': 'btn cbi-button cbi-button-apply important',
					'click': ui.createHandlerFn(this, 'handleApply') }, [ _('Save and apply', 'k3c') ])
			])
		]);
	}
});
