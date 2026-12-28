'use strict';
'require view';
'require dom';
'require form';
'require fs';
'require poll';
'require ui';
'require uci';

/* K3C: what the hardware paths are doing, the temperatures, and their switches */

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

function action(what, ask) {
	return function() {
		if (ask && !window.confirm(ask))
			return;
		return fs.exec('/usr/libexec/k3c-action', [ what ]).then(function(res) {
			if (res.code != 0)
				ui.addNotification(null, E('p', {}, '실패: ' + (res.stderr || res.code)), 'danger');
			else if (what == 'dcskip')
				ui.addNotification(null, E('p', {}, '재부팅합니다. 2~3분 뒤 다시 접속해 펌웨어를 올리세요.'));
			else if (what == 'confirm')
				ui.addNotification(null, E('p', {}, '확정했습니다. 다음 부팅도 이 펌웨어입니다. DirectConnect와 암호 엔진은 다음 부팅부터 올라갈 수 있습니다.'));
			else
				ui.addNotification(null, E('p', {}, '했습니다.'));
		});
	};
}

function row(name, value) {
	return E('tr', { 'class': 'tr' }, [
		E('td', { 'class': 'td left', 'width': '33%' }, name),
		E('td', { 'class': 'td left' }, value)
	]);
}

function degrees(list) {
	if (!list || !list.length)
		return '읽을 수 없음 (라디오가 꺼져 있음)';
	return list.map(function(v) { return (v / 1000).toFixed(1); }).join(' / ') + ' °C';
}

function whyText(why) {
	if (/^the boot is not confirmed/.test(why))
		return '부팅 확정 전이라 끔. 확정한 뒤 재부팅하면 올라갑니다 (' + why + ')';
	if (why == 'turned off')
		return '설정에서 꺼 둠';
	return why;
}

function dcText(dc) {
	if (dc.loaded)
		return '켜진 드라이버' + (dc.proven ? ' (10분 확인 통과)' : ' (확인 중)');
	if (!dc.driver)
		return 'Wi-Fi 드라이버가 올라와 있지 않음';
	return '일반 드라이버' + (dc.why ? ': ' + whyText(dc.why) : '');
}

function cryptoText(st) {
	if (st.crypto_engine)
		return '사용 중 (IPsec, OpenVPN DCO 가속)';
	var why = st.crypto_why || '';
	if (why == 'turned off')
		why = '설정에서 꺼 둠';
	else if (/^the boot is not confirmed/.test(why))
		why = '부팅 확정 전이라 끔. 확정한 뒤 재부팅하면 올라갑니다 (' + why + ')';
	return '사용 안 함 (소프트웨어 암호)' + (why ? ': ' + why : '');
}

var kinds = { ipv6: 'IPv6', pppoe: 'PPPoE', vlan: 'WAN VLAN', dslite: 'DS-Lite' };

/* the kinds of connection the switch takes besides plain IPv4 */
function kindsText(o) {
	return Object.keys(kinds).map(function(k) {
		return kinds[k] + ' ' + (o[k] == 'Y' ? '켜짐' : o[k] == 'N' ? '꺼짐' : '없음');
	}).join(' / ');
}

function qosText(st) {
	var q = st.qos || {}, state = q.state || '';
	if (/^error/.test(state))
		return '실패 (' + state + ')';
	if (!state || state == 'off')
		return !q.wanted ? '꺼짐' : st.sqm ? '꺼짐: SQM이 켜져 있어 함께 쓸 수 없음' : '꺼짐 (시작하지 못함, 시스템 로그의 k3c-qos 참고)';
	var rate = function(kbit) { return +kbit ? (kbit / 1000) + ' Mbit/s' : '제한 없음'; };
	var v = state.split(' '), n = (q.classes || '0 0 0').split(' ');
	return '동작 중 · 보내기 ' + rate(v[0]) + ', 받기 ' + rate(v[1]) +
		' · 가속 중인 연결: 우선 ' + n[0] + ' / 보통 ' + n[1] + ' / 대량 ' + n[2];
}

var endText = {
	'kernel panic': '커널 패닉',
	'watchdog': 'watchdog 재부팅',
	'DirectConnect gave up': 'DirectConnect가 고장을 감지해 재부팅',
	'it ended without a reboot': '정상 재부팅 없이 끝남 (멈춤 뒤 watchdog 등)'
};

var fwWhy = {
	'there is no bank B': '순정 펌웨어가 있던 B뱅크가 없음',
	'bank B holds no vendor firmware that can be read': 'B뱅크에서 순정 펌웨어를 읽을 수 없음',
	'bank B holds no Wi-Fi firmware': 'B뱅크의 펌웨어에 Wi-Fi 파일이 없음',
	'the vendor firmware in bank B is another version': 'B뱅크의 순정 펌웨어가 시험해 본 버전이 아님',
	'it could not be copied from bank B (is the flash full?)': 'B뱅크에서 복사하지 못함 (저장 공간 부족일 수 있음)'
};

var dcState = { off: '꺼짐', wait: '올리는 중', up: '동작 중', failed: '실패', lost: '멈춤' };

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
	return text + ' / 라우팅 가속: 올리기 ' + (get('route') == '1' && net ? '켜짐' : '꺼짐') +
		', 내려받기 ' + (get('flow') == '1' && net && hw ? '켜짐' : '꺼짐');
}

var netWhy = {
	'there is no bridge br-lan': 'br-lan 브리지가 없음',
	'br-lan filters VLANs': 'br-lan에 VLAN 필터링이 켜져 있음',
	'a VLAN interface on the LAN or the Wi-Fi': 'LAN이나 Wi-Fi에 VLAN 인터페이스가 있음',
	'a Wi-Fi network is not in br-lan': 'br-lan이 아닌 Wi-Fi 네트워크(게스트 SSID 등)가 있음',
	'a LAN port is not in br-lan': 'br-lan에 속하지 않은 유선 포트(게스트 등)가 있음'
};

var chkText = {
	'0': '확정됨 (다음 부팅도 이 펌웨어)',
	'2': '확정 전: 다음 부팅은 순정 펌웨어(B뱅크)',
	'3': '다음 부팅에 새 펌웨어를 한 번 시험',
	'1': '다음 부팅에 B뱅크를 한 번 시험'
};

function renderStatus(st) {
	if (!st)
		return E('p', {}, '상태를 읽지 못했습니다.');

	var chk = st.boot.update_chk;
	var rows = [
		row('부팅 확정 (update_chk ' + (chk || '?') + ')', chkText[chk] || '읽을 수 없음'),
		row('CPU 클럭', st.cpu_mhz + ' MHz (고정)')
	];
	st.temps.forEach(function(t) {
		rows.push(row('온도: ' + t.name, degrees(t.mc)));
	});

	rows.push(row('DirectConnect', dcText(st.dc)));
	if (st.dc.loaded && st.dc.net && st.dc.net != 'ok')
		rows.push(row('Wi-Fi 하드웨어 전달',
			'끔, 프로세서가 처리: ' + (netWhy[st.dc.net] || st.dc.net)));
	(st.dc.radios || []).forEach(function(r) {
		rows.push(row('  ' + r.ifname, radioText(r.state || '', st)));
	});
	if (st.dc.fails)
		rows.push(row('DirectConnect 실패 횟수', String(st.dc.fails) + ' (3이면 자동으로 꺼 둠)'));

	var o = st.offload;
	rows.push(row('NAT 오프로드',
		!o.sw ? '꺼짐' : (o.hw && o.flowtable_hw ? '하드웨어' : '소프트웨어')));
	rows.push(row('IPv4 밖의 하드웨어 가속', kindsText(o)));
	rows.push(row('하드웨어 QoS', qosText(st)));
	rows.push(row('LAN 수신 우회(relay) / 올리기 오프로드', (o.lan_relay || '-') + ' / ' + (o.upload || '-')));
	rows.push(row('암호 엔진(EIP97)', cryptoText(st)));
	if (st.crypto_fails)
		rows.push(row('암호 엔진 적재 실패 횟수', String(st.crypto_fails) + ' (2이면 자동으로 꺼 둠)'));
	if (st.prev_boot)
		rows.push(row('지난번 종료', '비정상: ' + (endText[st.prev_boot] || st.prev_boot) +
			' (기록 /etc/k3c-log/crash-1.log.gz)'));
	else if (st.crash_logs)
		rows.push(row('비정상 종료 기록', st.crash_logs + '개 (/etc/k3c-log/)'));

	if (st.dc.timer)
		rows.push(row('DirectConnect 시험 타이머',
			'켜짐 (' + st.dc.timer + '초). 지우지 않으면 DirectConnect를 끄고 재부팅'));

	var out = [ E('table', { 'class': 'table' }, rows) ];
	if (chk == '2' && st.boot.flash && !st.dc.loaded)
		out.push(E('div', { 'class': 'alert-message warning' }, [
			E('p', {}, '아직 시험 부팅입니다. 지금 재부팅하면 순정 펌웨어로 돌아갑니다.'),
			E('button', { 'class': 'btn cbi-button-action', 'click': ui.createHandlerFn(this,
				action('confirm', '확정하면 다음 부팅도 이 펌웨어로 올라오고, 순정 펌웨어로 자동으로 돌아가지 않습니다. ' +
				'LAN, 웹 화면, 인터넷, Wi-Fi를 확인했나요?')) }, '이 펌웨어로 확정')
		]));
	if (st.sqm && (st.offload.hw || st.dc.loaded))
		out.push(E('div', { 'class': 'alert-message warning' }, [
			E('p', {}, 'SQM(속도 제어)이 켜져 있지만 ' +
				[ st.offload.hw ? '하드웨어 플로 오프로드' : null, st.dc.loaded ? 'DirectConnect' : null ]
					.filter(Boolean).join('와 ') +
				'가 켜져 있어 속도 제한이 듣지 않습니다. 둘 다 끄고 DirectConnect는 재부팅해야 합니다.')
		]));
	if (st.fw_why)
		out.push(E('div', { 'class': 'alert-message warning' }, [
			E('p', {}, 'Wi-Fi 칩에 올릴 펌웨어를 찾지 못해 Wi-Fi를 켜지 않았습니다: ' +
				(fwWhy[st.fw_why] || st.fw_why) + '. 유선은 그대로 쓸 수 있습니다.'),
			E('p', {}, '순정 펌웨어(33.1.33.197)의 /opt/lantiq/wave/images에서 ' +
				'/usr/lib/k3c-wifi/firmware.sha256에 적힌 파일 11개를 꺼내 ' +
				'/lib/firmware/wav500에 넣고 재부팅하세요.')
		]));
	if (st.guard)
		out.push(E('div', { 'class': 'alert-message warning' }, [
			E('p', {}, '두 번 연속으로 부팅이 2분을 못 버텨 Wi-Fi를 올리지 않았습니다.'),
			E('button', { 'class': 'btn cbi-button-action', 'click': ui.createHandlerFn(this, action('wifiguard')) }, 'Wi-Fi 다시 켜기')
		]));

	var buttons = [];
	if (st.dc.timer)
		buttons.push(E('button', { 'class': 'btn cbi-button-neutral', 'click': ui.createHandlerFn(this, action('timerstop')) },
			'시험 타이머 취소'));
	if (st.dc.loaded)
		buttons.push(E('button', { 'class': 'btn cbi-button-action', 'click': ui.createHandlerFn(this,
			action('dcskip', 'DirectConnect 없이 한 번 재부팅합니다. 계속할까요?')) },
			'펌웨어 업그레이드 준비 (DirectConnect 없이 재부팅)'));
	if (st.dc.fails)
		buttons.push(E('button', { 'class': 'btn cbi-button-neutral', 'click': ui.createHandlerFn(this, action('dcretry')) },
			'DirectConnect 실패 기록 지우기'));
	if (st.crypto_fails)
		buttons.push(E('button', { 'class': 'btn cbi-button-neutral', 'click': ui.createHandlerFn(this, action('cryptoretry')) },
			'암호 엔진 실패 기록 지우기'));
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
		s = m1.section(form.NamedSection, 'global', 'global', 'Wi-Fi 하드웨어 경로 (DirectConnect)');
		o = s.option(form.Flag, 'directconnect', 'DirectConnect 켜기',
			'바꾼 뒤에는 재부팅해야 적용됩니다. 켜져 있는 동안에는 펌웨어 업그레이드가 거부됩니다. ' +
			'문제가 생기면 일반 드라이버로 자동 재부팅합니다.');
		o.default = '1';
		o.rmempty = false;

		s = m1.section(form.NamedSection, 'global', 'global', '암호 엔진 (EIP97)');
		o = s.option(form.Flag, 'crypto_engine', '암호 엔진 사용',
			'IPsec과 OpenVPN(DCO)의 암호화를 하드웨어가 합니다. WireGuard는 해당 없습니다. ' +
			'바꾼 뒤에는 재부팅해야 적용됩니다.');
		o.default = '1';
		o.rmempty = false;

		s = m1.section(form.NamedSection, 'global', 'global', 'IPv4 밖의 하드웨어 가속',
			'하드웨어 플로 오프로드가 켜져 있을 때, 이런 연결도 스위치가 처리합니다. 인터넷이 이상하면 하나씩 꺼 보세요. 끄면 프로세서가 처리합니다.');
		Object.keys(kinds).forEach(function(k) {
			o = s.option(form.Flag, 'offload_' + k, kinds[k]);
			o.default = '1';
			o.rmempty = false;
		});

		m2 = new form.Map('firewall');
		s = m2.section(form.TypedSection, 'defaults', 'NAT 오프로드');
		s.anonymous = true;
		s.addremove = false;
		o = s.option(form.Flag, 'flow_offloading', '소프트웨어 플로 오프로드');
		o = s.option(form.Flag, 'flow_offloading_hw', '하드웨어 플로 오프로드');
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
				return +value == 0 || +value >= 1 || '0(제한 없음)이거나 1 이상이어야 합니다';
			};
			o.depends('enabled', '1');
			o.retain = true;	// switched off: the speeds stay
			return o;
		};

		m4 = new form.Map('k3c-qos');
		s = m4.section(form.NamedSection, 'global', 'qos', '하드웨어 QoS',
			'회선이 꽉 찼을 때 급한 연결을 먼저 보냅니다. 하드웨어 가속을 켠 채로 동작합니다. ' +
			'DNS, 핑, 통화처럼 급하다고 표시된 연결은 우선, 많이 받은 연결은 대량, 나머지는 보통입니다. ' +
			'SQM과는 함께 쓸 수 없습니다.');
		o = s.option(form.Flag, 'enabled', '하드웨어 QoS 켜기');
		o.rmempty = false;
		mbit('upload', '보내기 속도 (Mbit/s)', '회선에서 실제로 나오는 속도의 90% 정도를 넣으세요. 0이면 제한하지 않습니다.');
		mbit('download', '받기 속도 (Mbit/s)', '하드웨어가 처리하는 연결에만 걸립니다.');
		o = s.option(form.Value, 'bulk_mb', '대량으로 보는 크기 (MB)', '한 연결이 이만큼 보내거나 받으면 대량으로 내립니다. 0이면 내리지 않습니다.');
		o.datatype = 'range(0,1000000)';
		o.default = '10';
		o.rmempty = false;
		o.depends('enabled', '1');
		o.retain = true;

		m3 = new form.Map('wireless');
		s = m3.section(form.TypedSection, 'wifi-device', 'Wi-Fi 옵션');
		s.addremove = false;
		o = s.option(form.DummyValue, 'band', '대역');
		o = s.option(form.Flag, 'beamforming', '5 GHz 빔포밍');
		o.default = '1';
		o.rmempty = false;
		o.depends('band', '5g');
		o = s.option(form.Flag, 'qam256', '2.4 GHz 256-QAM',
			'DirectConnect 드라이버에서만 됩니다.');
		o.default = '1';
		o.rmempty = false;
		o.depends('band', '2g');

		return Promise.all([ m1.render(), m2.render(), m4.render(), m3.render() ]).then(function(nodes) {
			return E([], [
				E('h2', {}, 'K3C: 가속과 온도'),
				box
			].concat(nodes));
		});
	}
});
