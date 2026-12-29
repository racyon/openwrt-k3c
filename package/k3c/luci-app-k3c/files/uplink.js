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
 * string alone for HTML, so whatever is not fixed text goes in an array.
 */

var commit = rpc.declare({ object: 'uci', method: 'commit', params: [ 'config' ], reject: true });

var encText = { none: '암호 없음', psk2: 'WPA2', sae: 'WPA3', 'sae-mixed': 'WPA2/WPA3', other: '지원하지 않음' };
var bandText = { '2g': '2.4GHz', '5g': '5GHz' };

var whyText = {
	not_found: '안 보임. 메인의 5GHz가 52~144번 채널이면 지원하지 않습니다',
	wrong_key: '비밀번호가 틀림',
	unsupported_enc: '지원하지 않는 암호 방식',
	refused: '메인이 접속을 받지 않았습니다. 잠시 뒤 다시 시도합니다',
	loop: '메인이 유선으로도 연결되어 있어 중계를 멈췄습니다',
	overlap: '주소 대역이 겹쳐 메인에 접속하지 않고 있습니다',
	crashed: '접속 관리 프로그램이 자꾸 멈춰서 무선 확장을 껐습니다. 저장하고 적용을 누르면 다시 시도합니다',
	no_driver: '무선 확장 기능 없이 올라온 드라이버입니다 (/etc/config/k3c의 uplink_driver)',
	bad_config: '저장된 설정이 올바르지 않습니다. 메인 Wi-Fi를 다시 고르세요'
};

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
		return '상태를 읽지 못했습니다';
	var ssid = st.ssid || (st.set && st.set.ssid) || '';
	switch (st.state) {
	case 'connected':
		var part = [];
		if (st.freq)
			part.push('채널 ' + channel(st.freq));
		if (st.signal != null)
			part.push('신호 ' + st.signal + ' dBm');
		part.push(st.ip ? '받은 주소 ' + st.ip : '주소를 받는 중');
		return '연결됨: ' + ssid + ' (' + part.join(', ') + ')';
	case 'connecting':
		return '연결하는 중: ' + ssid;
	case 'searching':
		return whyText[st.why] || '메인을 찾는 중';
	case 'held':
		return whyText[st.why] || '접속을 멈춤';
	}
	if (!st.enabled)
		return '사용 안 함';
	return whyText[st.why] || '시작하는 중이거나 멈춰 있음 (그 대역의 K3C Wi-Fi가 켜져 있는지 확인하세요)';
}

function renderStatus(st) {
	var out = [ E('div', {}, [ statusLine(st) ]) ];
	if (st && st.why == 'loop' && st.state == 'connected')
		out.push(E('div', { 'class': 'alert-message warning' }, [ whyText.loop ]));
	if (st && st.overlap)
		out.push(E('div', { 'class': 'alert-message warning' },
			[ '메인과 K3C의 주소 대역이 같습니다(' + lanNet(st) + '). K3C의 LAN 주소를 바꿔 주세요. 바꾸면 다시 접속합니다' ]));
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
				n.ssid != null ? n.ssid : '(읽을 수 없는 이름)', bandText[n.band] || n.band,
				n.signal + ' dBm', encText[n.enc] || n.enc ].join('   ') ]));
			entries.push({ ssid: n.ssid, device: n.device, encryption: n.enc });
		});
		if (saved.ssid && selected == null) {
			selected = entries.length;
			options.unshift(E('option', { 'value': String(entries.length) },
				[ saved.ssid + '   (저장됨' + (networks ? ', 지금 안 보임' : '') + ')' ]));
			entries.push({ ssid: saved.ssid, device: saved.device, encryption: saved.encryption });
		}
		options.unshift(E('option', { 'value': '' }, [ !networks ? '(검색을 누르면 목록이 나옵니다)' :
			!networks.length ? '(보이는 네트워크 없음)' : '(고르세요)' ]));
		this.entries = entries;
		dom.content(this.list, options);
		this.list.value = selected == null ? '' : String(selected);
		this.choiceChanged();
	},

	choiceChanged: function() {
		var pick = this.chosen(), saved = this.saved;
		this.password.disabled = !!pick && pick.encryption == 'none';
		this.password.placeholder = pick && saved.has_key && pick.ssid === saved.ssid ? '저장된 비밀번호를 씀' : '';
	},

	handleScan: function() {
		var view = this;
		dom.content(this.list, E('option', { 'value': '' }, [ '검색하는 중...' ]));
		dom.content(this.scanNote, []);
		return readJson('scan').then(function(res) {
			view.fillList(res ? res.networks : null);
			if (!res)
				dom.content(view.scanNote, [ '검색하지 못했습니다. 잠시 뒤 다시 눌러 주세요.' ]);
			else if (res.off && res.off.length)
				dom.content(view.scanNote, [ '검색하지 못한 대역이 있습니다. 그 대역의 K3C Wi-Fi가 켜져 있어야 합니다.' ]);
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
			return '메인 Wi-Fi를 고르세요.';
		if (!pick || pick.encryption == 'none')
			return null;
		if (key) {
			var bytes = new TextEncoder().encode(key).length;
			if (pick.encryption == 'psk2' && /^[0-9a-fA-F]{64}$/.test(key))
				return null;
			return bytes < 8 || bytes > 63 || /[\x00-\x1f\x7f]/.test(key) ? '비밀번호는 8~63자여야 합니다.' : null;
		}
		return enabled && !(this.saved.has_key && pick.ssid === this.saved.ssid) ? '비밀번호를 넣으세요.' : null;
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
				ui.addNotification(null, E('p', {}, [ '적용하지 못했습니다: ' + (res.stderr || res.code) ]), 'danger');
				return;
			}
			view.password.value = '';
			if (pick)
				view.saved = { ssid: pick.ssid, device: pick.device, encryption: pick.encryption,
					has_key: !!key || (view.saved.has_key && view.saved.ssid === pick.ssid) };
			view.choiceChanged();
			view.same = same;
			ui.addNotification(null, E('p', {}, [ '적용합니다. 상태가 바뀌기까지 30초쯤 걸릴 수 있습니다.' ]));
			if (moved)
				ui.addNotification(null, E('p', {}, [ '기기가 받는 주소가 바뀝니다. K3C에 유선으로 연결한 기기는 ' +
					'랜선을 뽑았다 다시 꽂고, Wi-Fi 기기는 Wi-Fi를 껐다 켜 주세요. 그대로 두면 새 주소를 받기까지 ' +
					'한참 걸릴 수 있습니다.' ]), 'warning');
		}).catch(function(e) {
			ui.addNotification(null, E('p', {}, [ '적용하지 못했습니다: ' + e.message ]), 'danger');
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
		this.list = E('select', { 'class': 'cbi-input-select', 'change': function() { view.choiceChanged(); } });
		this.scanNote = E('div', { 'class': 'cbi-value-description' });
		this.password = E('input', { 'type': 'password', 'class': 'cbi-input-password', 'autocomplete': 'new-password' });
		this.routedStyle = E('input', { 'type': 'radio', 'name': 'k3c-style', 'checked': same ? null : '',
			'change': function() { view.styleChanged(); } });
		this.sameStyle = E('input', { 'type': 'radio', 'name': 'k3c-style', 'checked': same ? '' : null,
			'change': function() { view.styleChanged(); } });
		this.keepAp = E('input', { 'type': 'checkbox', 'checked': !st || st.keep_ap !== false ? '' : null });
		this.styleNote = E('div', { 'class': 'alert-message notice' }, [
			'메인이 꺼져 있으면 새 기기는 주소를 받지 못합니다. 기기에 ' + lanNet(st) +
			'를 직접 넣으면 이 화면에 들어올 수 있습니다.' ]);
		this.styleChanged();

		/* no scan by itself: it stops that band's devices for a moment */
		this.fillList(null);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, '무선 확장'),
			E('div', { 'class': 'cbi-map-descr' },
				'다른 공유기(메인)의 Wi-Fi에 접속해 K3C 아래 기기들이 인터넷을 쓰게 합니다. ' +
				'K3C Wi-Fi의 채널은 메인을 따라갑니다.'),
			E('div', { 'class': 'cbi-section' }, [
				field('상태', [ status ]),
				field('사용', [ this.enable ]),
				field('메인 Wi-Fi', [ this.list, ' ',
					E('button', { 'class': 'btn cbi-button cbi-button-neutral',
						'click': ui.createHandlerFn(this, 'handleScan') }, [ '검색' ]),
					this.scanNote ], '검색하는 동안 K3C Wi-Fi가 2~3초 멈출 수 있습니다.'),
				field('비밀번호', [ this.password ]),
				field('K3C 아래 기기', [
					E('label', {}, [ this.routedStyle, ' 따로 둔 네트워크 (기본, 가장 안정적)' ]), E('br'),
					E('label', {}, [ this.sameStyle, ' 메인과 같은 네트워크' ]),
					this.styleNote ]),
				field('접속에 쓰는 대역에서 K3C Wi-Fi도 켜기', [ this.keepAp ])
			]),
			E('div', { 'class': 'cbi-page-actions' }, [
				E('span', {}, [ '적용하는 동안 K3C Wi-Fi가 잠깐 끊깁니다. ' ]),
				E('button', { 'class': 'btn cbi-button cbi-button-apply important',
					'click': ui.createHandlerFn(this, 'handleApply') }, [ '저장하고 적용' ])
			])
		]);
	}
});
