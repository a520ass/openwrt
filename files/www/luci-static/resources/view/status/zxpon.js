'use strict';
'require view';
'require fs';
'require poll';

var DDM_BASE = '/sys/devices/platform/soc/9a102000.i2c/i2c-0/0-0050';
var GPON_BASE = '/sys/devices/platform/soc/920c0000.gpon-rx';
var PON_NET = '/sys/devices/platform/soc/920c0000.gpon-rx/net/pon0';
var OMCI_NET = '/sys/devices/platform/soc/920c0000.gpon-rx/net/omci0';

function safeRead(path) {
	return fs.read(path).then(function(v) {
		return (v || '').trim();
	}).catch(function() {
		return null;
	});
}

function parseKV(text) {
	var map = {};
	if (!text)
		return map;
	text.split(/\s+/).forEach(function(tok) {
		var i = tok.indexOf('=');
		if (i > 0)
			map[tok.slice(0, i)] = tok.slice(i + 1);
	});
	return map;
}

function formatDbm(raw100nW) {
	var n = parseInt(raw100nW, 10);
	if (isNaN(n) || n <= 0)
		return '无信号 (0.0 µW)';
	var uW = n * 0.1;
	var dbm = 10 * Math.log10(uW / 1000.0);
	return uW.toFixed(1) + ' µW (' + dbm.toFixed(2) + ' dBm)';
}

function badge(ok, okText, badText) {
	return E('span', {
		'style': 'display:inline-block;padding:2px 8px;border-radius:10px;font-size:12px;font-weight:600;color:#fff;background:' +
			(ok ? '#2b8a3e' : '#c92a2a') + ';'
	}, ok ? okText : badText);
}

function kvTable(rows) {
	return E('table', { 'class': 'table' }, rows.map(function(r) {
		return E('tr', { 'class': 'tr' }, [
			E('td', { 'class': 'td left', 'style': 'width:34%;font-weight:600;' }, r[0]),
			E('td', { 'class': 'td left' }, r[1])
		]);
	}));
}

function fetchAll() {
	return Promise.all([
		safeRead(DDM_BASE + '/ddm_summary'),
		safeRead(DDM_BASE + '/cal_loaded'),
		safeRead(GPON_BASE + '/summary'),
		safeRead(GPON_BASE + '/tx_kill'),
		safeRead(GPON_BASE + '/serdes'),
		safeRead(GPON_BASE + '/stage3c_regs'),
		safeRead(GPON_BASE + '/ploam_log'),
		safeRead(PON_NET + '/ifindex'),
		safeRead(OMCI_NET + '/iflink'),
		safeRead(PON_NET + '/xpon/data_path'),
		safeRead(PON_NET + '/xpon/service_ready'),
		safeRead(PON_NET + '/xpon/active_serial_number'),
		safeRead('/sys/kernel/debug/gpio')
	]);
}

function renderContent(container, res) {
	var ddm = parseKV(res[0]);
	var calLoaded = res[1] === '1';
	var sum = parseKV(res[2]);
	var kill = parseKV(res[3]);
	var sds = parseKV(res[4]);
	var s3c = parseKV(res[5]);
	var ploamRaw = res[6] || '';
	var ponIdx = res[7] || '-';
	var omciLink = res[8] || '-';
	var dataPath = res[9] || '-';
	var svcReady = res[10] === '1';
	var activeSn = res[11] || 'none';
	var gpioTxt = res[12] || '';

	var gpioLine = (gpioTxt.split('\n').filter(function(l) {
		return l.indexOf('op-txpower-off') >= 0;
	})[0] || '').trim();
	var gpioLocked = gpioLine.indexOf('out lo') >= 0;
	var statusHex = parseInt(ddm.status || '0', 16);
	var softTxDis = !isNaN(statusHex) && !!(statusHex & 0x40);
	var macOptOff = sum.opt_pwr_off === '1';
	var macTxClose = sum.tx_force_close === '1';
	var allLocked = gpioLocked && softTxDis && macOptOff && macTxClose && kill.allow_lab_tx === '0';

	var tempC = ddm.temp_mC !== undefined ? (parseInt(ddm.temp_mC, 10) / 1000).toFixed(2) + ' °C' : '-';
	var vccV = ddm.vcc_mV !== undefined ? (parseInt(ddm.vcc_mV, 10) / 1000).toFixed(3) + ' V' : '-';
	var biasMa = ddm.bias_uA !== undefined ? (parseInt(ddm.bias_uA, 10) / 1000).toFixed(3) + ' mA' : '-';

	var ploamLines = ploamRaw.split('\n').filter(Boolean);
	var ploamHdr = ploamLines[0] || 'captured=0 buffered=0 dropped=0';
	var ploamBody = ploamLines.slice(1).join('\n') || '当前未接入下行光纤，暂无捕获到的下行 PLOAM 消息。';

	while (container.firstChild)
		container.removeChild(container.firstChild);

	container.appendChild(E('div', {
		'class': 'alert-message ' + (allLocked ? 'notice' : 'warning'),
		'style': 'display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-bottom:14px;'
	}, [
		E('strong', {}, allLocked ? '安全锁定中（仅接收 / 零发射）：' : '警告：光发射安全锁存在未确认项：'),
		badge(gpioLocked, 'gpio3.2 LOW', gpioLine || 'gpio3.2 未知'),
		badge(softTxDis, 'GN25L95 TX_DISABLE=1', 'TX_DISABLE 未置位'),
		badge(macOptOff, '0x92040068 bit3=1', 'OPT_PWR_OFF 未置位'),
		badge(macTxClose, '0x920d8000 bit1=1', 'LASER_CLOSE 未置位'),
		badge(kill.allow_lab_tx === '0', 'allow_lab_tx=0', 'allow_lab_tx 开启')
	]));

	container.appendChild(E('div', { 'class': 'cbi-section' }, [
		E('h3', {}, '光模块 DDM（Semtech GN25L95）'),
		kvTable([
			['校准 / 芯片', [
				badge(calLoaded, '已从 /tagparam 加载', '未加载'),
				E('span', { 'style': 'margin-left:8px;' }, 'chip_id=' + (ddm.chip_id || '-') + '  ready=' + (ddm.ready || '-'))
			]],
			['温度 / 供电电压', tempC + '  /  ' + vccV],
			['偏置电流', biasMa],
			['发射功率 (TX)', formatDbm(ddm.tx_100nW)],
			['接收功率 (RX)', formatDbm(ddm.rx_100nW)],
			['A2h[0x6e] 状态字节', (ddm.status || '-') + '  (los=' + (ddm.los || '-') + ')']
		])
	]));

	container.appendChild(E('div', { 'class': 'cbi-section' }, [
		E('h3', {}, 'GPON 线路与 SerDes 状态'),
		kvTable([
			['ONU 状态 / ONU-ID', (sum.onu_state || '-') + '  /  ' + (sum.onu_id || '-')],
			['SerDes 锁相 / 就绪', [
				badge(sds.pll_lock === '1', 'PLL 锁定', 'PLL 未锁'),
				E('span', { 'style': 'margin-left:6px;' }, ''),
				badge(sds.rx_ready === '1', 'RX 就绪', 'RX 未就绪'),
				E('span', { 'style': 'margin-left:8px;' }, 'err_cnt=' + (sds.err_cnt || '0'))
			]],
			['RX 告警与中断', 'alarm=' + (sum.alarm || '-') + '  irq=' + (sum.irq || '-') + '  irq_cnt=' + (sum.irq_cnt || '0') +
				'  (a0=' + (sum.a0 || '0') + ', a1=' + (sum.a1 || '0') + ', e8=' + (sum.e8 || '0') + ')'],
			['下行帧 / 同步计数', 'gtc=' + (sum.gtc || '0') + '  psyn=' + (sum.psyn || '0') +
				'  fp8k=' + (sum.fp8k || '0') + '  dsyn=' + (sum.dsyn || '0') + '  sf=' + (sum.sf || '0')],
			['BIP / FEC / GEM', 'bip_err=' + (sum.bip_err || '0') + '  fec_cw=' + (sum.fec_cw || '0') +
				'  fec_ucw=' + (sum.fec_ucw || '0') + '  gem_valid=' + (sum.gem_valid || '0') + '  gem_idle=' + (sum.gem_idle || '0')],
			['下行 PLOAM 计数', 'dn=' + (sum.ploam_dn || '0') + '  bcast=' + (sum.ploam_bcast || '0') +
				'  onuid=' + (sum.ploam_onuid || '0') + '  idle=' + (sum.ploam_idle || '0') +
				'  full=' + (sum.ploam_full || '0') + '  crc=' + (sum.ploam_crc || '0')]
		])
	]));

	container.appendChild(E('div', { 'class': 'cbi-section' }, [
		E('h3', {}, 'PonWrt 接口骨架与 Stage 3C 寄存器（只读）'),
		kvTable([
			['pon0 / omci0 绑定', 'pon0 ifindex=' + ponIdx + '  /  omci0 iflink=' + omciLink +
				'  (data_path: ' + dataPath + ', service_ready=' + (svcReady ? '1' : '0') + ')'],
			['当前激活 SN', activeSn],
			['响应时间 / EqD / Pre-EqD', 'rsp_time=' + (s3c.rsp_time || '-') + '  eqd=' + (s3c.eqd || '-') + '  pre_eqd=' + (s3c.pre_eqd || '-')],
			['前导码 / 定界符', 'preamble=' + (s3c.tx_preamble || '-') + '  delim=' + (s3c.tx_delim || '-')],
			['OMCC / 静态 T-CONT', 'omci_port_id=' + (s3c.omci_port_id || '-') + '  gem_eth=' + (s3c.gem_eth_len || '-') +
				'  gem_omci=' + (s3c.gem_omci_len || '-') + '  static_tcont=' + (s3c.static_tcont || '-')],
			['BWmap / 上行突发计数', 'alloc_rcv=' + (s3c.alloc_rcv || '0') + '  alloc_crc_err=' + (s3c.alloc_crc_err || '0') +
				'  tx_burst=' + (s3c.tx_burst || '0') + '  tx_gem=' + (s3c.tx_gem || '0')]
		])
	]));

	container.appendChild(E('div', { 'class': 'cbi-section' }, [
		E('h3', {}, '下行 PLOAM 抓包日志（' + ploamHdr + '）'),
		E('pre', {
			'style': 'margin:0;padding:10px;max-height:260px;overflow:auto;font-family:monospace;font-size:12px;' +
				'background:var(--background-color-low,#f5f5f5);border:1px solid var(--border-color-medium,#ddd);border-radius:4px;'
		}, ploamBody)
	]));
}

return view.extend({
	load: function() {
		return fetchAll();
	},

	render: function(initial) {
		var container = E('div', { 'id': 'zxpon-container' });
		renderContent(container, initial);

		poll.add(function() {
			return fetchAll().then(function(res) {
				renderContent(container, res);
			});
		}, 3);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, 'GPON 光猫状态（只读监测）'),
			E('div', { 'class': 'cbi-map-descr', 'style': 'margin-bottom:10px;' },
				'实时显示 ZX279128S GPON MAC / SerDes、GN25L95 光模块 DDM、四重发射安全锁及下行 PLOAM 日志（每 3 秒自动刷新）。'),
			container,
			E('div', { 'style': 'margin-top:10px;text-align:right;' }, [
				E('button', {
					'class': 'cbi-button cbi-button-action',
					'click': function() {
						return fetchAll().then(function(res) {
							renderContent(container, res);
						});
					}
				}, '立即刷新')
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
