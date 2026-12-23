'use strict';
'require baseclass';
'require fs';

function fmtRate(bps) {
	bps = Number(bps || 0);
	if (bps >= 1e9) return (bps / 1e9).toFixed(2) + ' Gbps';
	if (bps >= 1e6) return (bps / 1e6).toFixed(2) + ' Mbps';
	if (bps >= 1e3) return (bps / 1e3).toFixed(1) + ' Kbps';
	return bps + ' bps';
}

function fmtBytes(b) {
	b = Number(b || 0);
	if (b >= 1073741824) return (b / 1073741824).toFixed(2) + ' GiB';
	if (b >= 1048576) return (b / 1048576).toFixed(1) + ' MiB';
	if (b >= 1024) return (b / 1024).toFixed(1) + ' KiB';
	return b + ' B';
}

var lastWebBeatMs = 0;
function touchWebActive() {
	var now = Date.now();
	if (now - lastWebBeatMs < 6000) return;
	lastWebBeatMs = now;
	fs.write('/tmp/u60-web.active', String(Math.floor(now / 1000)) + '\n').catch(function() {});
}

return baseclass.extend({
	title: _('蜂窝基带 · Wi-Fi 7 · 电源与温控'),

	load: function() {
		touchWebActive();
		return L.resolveDefault(fs.read('/tmp/u60-state.json'), '{}').then(function(raw) {
			try { return JSON.parse(raw || '{}'); }
			catch (e) { return {}; }
		});
	},

	render: function(st) {
		var m = st.modem || {};
		var w = st.wan || {};
		var p = st.power || {};
		var wf = st.wifi || {};
		var prx = st.proxy || {};

		var rsrp = (m.rsrp != null) ? m.rsrp : '--';
		var sinr = (m.sinr != null) ? m.sinr : '--';
		var rsrq = (m.rsrq != null) ? m.rsrq : '--';
		var sigColor = (rsrp >= -85) ? '#10b981' : ((rsrp >= -100) ? '#3b82f6' : ((rsrp >= -110) ? '#f59e0b' : '#ef4444'));

		var qciTxt = m.qci ? ('5QI / QCI ' + m.qci) : '待获取';
		var ambrTxt = (m.ambr_dl_mbps || m.ambr_ul_mbps)
			? ('下行 ' + m.ambr_dl_mbps + ' Mbps / 上行 ' + m.ambr_ul_mbps + ' Mbps' + (m.dnn ? ' (' + m.dnn + ')' : ''))
			: '--';

		var r2 = (wf.radios && wf.radios['2g']) || {};
		var r5 = (wf.radios && wf.radios['5g']) || {};
		var r6 = (wf.radios && wf.radios['6g']) || {};
		var wifiBadges = [];
		if (r2.active) wifiBadges.push('2.4G CH' + (r2.live ? r2.live.channel : r2.channel));
		if (r5.active) wifiBadges.push('5G CH' + (r5.live ? r5.live.channel : r5.channel) + ' (' + (r5.live ? r5.live.width_mhz : 80) + ' MHz)');
		if (r6.active) wifiBadges.push('6G CH' + (r6.live ? r6.live.channel : r6.channel) + ' (' + (r6.live ? r6.live.width_mhz : 320) + ' MHz)');

		var rcm = Number((p.rev_chg_mode != null ? p.rev_chg_mode : p.reverse_charge_mode) || 0);
		var cpol = Number((p.chg_policy != null ? p.chg_policy : p.charge_policy) || 0);
		var directShort = (cpol === 2)
			? '旁路直供 (USB 直供)'
			: ((cpol === 1 || Number(p.zte_customer_mode || 1) === 2)
				? '旁路直供 (80% 保护)'
				: ((p.battery_pct != null && p.battery_pct >= 100) ? '已充满 (USB 直供)' : '旁路直供'));
		var pModeStr = p.mode === 'otg'
			? (rcm === 2 ? '18W 快充供电' : '反向供电 (OTG)')
			: (p.mode === 'direct' ? directShort : (p.charging ? '正在充电' : '电池供电'));

		var container = E('div', { 'style': 'display:flex;flex-direction:column;gap:12px;' });

		var actionBar = E('div', {
			'style': 'display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:10px;padding:10px 14px;border-radius:10px;background:rgba(99,102,241,0.09);border:1px solid rgba(99,102,241,0.22);'
		}, [
			E('div', { 'style': 'display:flex;align-items:center;gap:10px;flex-wrap:wrap;' }, [
				E('span', {
					'style': 'display:inline-block;padding:3px 10px;border-radius:999px;font-weight:700;font-size:12px;color:#fff;background:' + sigColor
				}, [ st.airplane_mode ? '飞行模式' : ((m.operator_zh || '搜索网络中') + ' · ' + (m.rat || '5G')) ]),
				(!st.airplane_mode && m.hst_mode) ? E('span', {
					'style': 'display:inline-block;padding:3px 10px;border-radius:999px;font-weight:700;font-size:12px;color:#0ea5e9;background:rgba(14,165,233,0.16);border:1px solid rgba(56,189,248,0.48);'
				}, [ '高铁模式' ]) : '',
				E('span', { 'style': 'font-weight:600;' }, [
					'频段 ' + (st.airplane_mode ? '--' : (m.band || '--')) + (!st.airplane_mode && m.bandwidth_mhz ? ' (' + m.bandwidth_mhz + ' MHz)' : '') +
					' · PCI ' + (!st.airplane_mode && m.pci != null ? m.pci : '--')
				]),
				E('span', { 'style': 'opacity:0.85;font-size:12px;' }, [
					'↓ ' + fmtRate(w.rx_bps) + '  ↑ ' + fmtRate(w.tx_bps)
				])
			]),
			E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
				E('a', {
					'class': 'cbi-button cbi-button-action',
					'href': '/u60/?ui=mobile',
					'target': '_blank',
					'style': 'text-decoration:none;font-weight:600;'
				}, [ '移动端控制台' ]),
				E('a', {
					'class': 'cbi-button',
					'href': L.url('admin/modem/neighbors'),
					'style': 'text-decoration:none;'
				}, [ '邻区信号与信令' ]),
				E('a', {
					'class': 'cbi-button',
					'href': L.url('admin/network/u60wifi'),
					'style': 'text-decoration:none;'
				}, [ 'Wi-Fi 7 设置' ])
			])
		]);
		container.appendChild(actionBar);

		var rows = [
			[ '射频信号指标', st.airplane_mode ? '飞行模式（蜂窝射频已关闭）' : ('RSRP ' + rsrp + ' dBm · SINR ' + sinr + ' dB · RSRQ ' + rsrq + ' dB') ],
			[ '承载优先级与协商速率', qciTxt + ' · ' + ambrTxt ],
			[ '广域网数据通路 (IPA)', (w.ipv4 || '--') + (w.ipv6 ? ' / ' + w.ipv6 : '') + ' · 累计 ↓ ' + fmtBytes(w.rx_bytes) + ' / ↑ ' + fmtBytes(w.tx_bytes) ],
			[ 'Wi-Fi 7 无线网络', (wifiBadges.length ? wifiBadges.join(' + ') : '未启用') + ' · 国家码 ' + (wf.country_code || 'US') + ' · 接入终端 ' + ((wf.clients || []).length) + ' 台' ],
			[ 'IPA 硬件直通加速', ((st.system && st.system.ipa_accel && st.system.ipa_accel.active) ? 'IPAv5.5 + WCN7850 WDI3 零拷贝卸载运行中' : '标准转发模式') + ' · 管理域名 mwrt.me' ],
			[ '电源 · 功耗 · 温度', (p.battery_pct != null ? p.battery_pct + '%' : '--') +
				' (' + pModeStr + ' · ' + (p.voltage_mv || 0) + ' mV / ' + (p.power_w || 0) + ' W' +
				(p.soh_pct != null ? ' · 健康度 ' + p.soh_pct + '%' : '') +
				(p.cycle_count != null ? ' / 循环 ' + p.cycle_count + ' 次' : '') + ') · ' +
				'CPU ' + (p.temp_cpu_c || '--') + ' °C / 基带 ' + (p.temp_mdm_c || '--') + ' °C / 电池 ' + (p.temp_bat_c || '--') + ' °C' ]
		];

		var table = E('table', { 'class': 'table' });
		for (var i = 0; i < rows.length; i++) {
			table.appendChild(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left', 'width': '33%' }, [ rows[i][0] ]),
				E('td', { 'class': 'td left' }, [ rows[i][1] ])
			]));
		}
		container.appendChild(table);
		return container;
	}
});
