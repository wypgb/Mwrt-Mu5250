'use strict';
'require view';
'require dom';
'require fs';
'require poll';
'require ui';
'require uqr';

var COUNTRIES = [
	[ 'US', 'US · 美国（支持 6 GHz 5925–7125 MHz @ 320 MHz）' ],
	[ 'HK', 'HK · 中国香港（支持 6 GHz U-NII-5 + 5 GHz 全信道）' ],
	[ 'JP', 'JP · 日本（支持 6 GHz 320 MHz + 2.4 GHz 1–13 信道）' ],
	[ 'TW', 'TW · 中国台湾（支持 6 GHz + 5 GHz 高功率）' ],
	[ 'SG', 'SG · 新加坡（支持 6 GHz + 标准功率）' ],
	[ 'DE', 'DE · 德国 / 欧盟（ETSI 6 GHz LPI）' ],
	[ 'GB', 'GB · 英国（支持 6 GHz 320 MHz）' ],
	[ 'AU', 'AU · 澳大利亚（支持 6 GHz 320 MHz）' ],
	[ 'CN', 'CN · 中国大陆（支持 2.4 GHz + 5 GHz，不开放 6 GHz）' ]
];

var CHANNELS_2G = [ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 ];
var CHANNELS_5G = [
	[ 36,  '信道 36 (5180 MHz · 非 DFS · 支持 80/160 MHz)' ],
	[ 40,  '信道 40 (5200 MHz · 非 DFS)' ],
	[ 44,  '信道 44 (5220 MHz · 非 DFS)' ],
	[ 48,  '信道 48 (5240 MHz · 非 DFS)' ],
	[ 52,  '信道 52 (5260 MHz · DFS 雷达检测 60s)' ],
	[ 56,  '信道 56 (5280 MHz · DFS 雷达检测 60s)' ],
	[ 60,  '信道 60 (5300 MHz · DFS 雷达检测 60s)' ],
	[ 64,  '信道 64 (5320 MHz · DFS 雷达检测 60s)' ],
	[ 100, '信道 100 (5500 MHz · DFS 雷达检测 60s)' ],
	[ 104, '信道 104 (5520 MHz · DFS 雷达检测 60s)' ],
	[ 108, '信道 108 (5540 MHz · DFS 雷达检测 60s)' ],
	[ 112, '信道 112 (5560 MHz · DFS 雷达检测 60s)' ],
	[ 149, '信道 149 (5745 MHz · 高频非 DFS · 最高 80 MHz)' ],
	[ 153, '信道 153 (5765 MHz · 高频非 DFS · 最高 80 MHz)' ],
	[ 157, '信道 157 (5785 MHz · 高频非 DFS · 最高 80 MHz)' ],
	[ 161, '信道 161 (5805 MHz · 高频非 DFS · 最高 80 MHz)' ],
	[ 165, '信道 165 (5825 MHz · 高频非 DFS)' ]
];
var CHANNELS_6G = [
	[ 37,  '信道 37 (6135 MHz · PSC · 320 MHz 中心信道 31)' ],
	[ 5,   '信道 5 (5975 MHz · PSC)' ],
	[ 21,  '信道 21 (6055 MHz · PSC)' ],
	[ 53,  '信道 53 (6215 MHz · PSC)' ],
	[ 69,  '信道 69 (6295 MHz · PSC · 320 MHz 中心信道 63)' ],
	[ 85,  '信道 85 (6375 MHz · PSC)' ],
	[ 101, '信道 101 (6455 MHz · PSC · 320 MHz 中心信道 95)' ],
	[ 133, '信道 133 (6615 MHz · PSC · 320 MHz 中心信道 127)' ],
	[ 165, '信道 165 (6775 MHz · PSC · 320 MHz 中心信道 159)' ],
	[ 197, '信道 197 (6935 MHz · PSC · 320 MHz 中心信道 191)' ]
];

function toastInfo(msg) {
	try {
		var note = ui.addNotification(null, E('p', msg), 'info');
		window.setTimeout(function() {
			if (note && note.parentNode) note.parentNode.removeChild(note);
		}, 2000);
		return note;
	} catch (e) {
		return null;
	}
}

function makeQrPayload(r) {
	var enc = (r.encryption === 'none') ? 'nopass' : (r.encryption === 'sae' ? 'SAE' : 'WPA');
	var esc = function(s) { return String(s || '').replace(/([\\;,:"])/g, '\\$1'); };
	if (enc === 'nopass') return 'WIFI:T:nopass;S:' + esc(r.ssid) + ';;';
	return 'WIFI:T:' + enc + ';S:' + esc(r.ssid) + ';P:' + esc(r.key) + ';' + (r.hidden ? 'H:true;' : '') + ';';
}

function bandShortName(bandKey) {
	if (bandKey === '2g') return '2.4G';
	if (bandKey === '6g') return '6G';
	return '5G';
}

function formatBandBadge(bandKey, r, applying, idleSleeping) {
	if (idleSleeping && r.enabled) return { text: '省电休眠中', bg: '#f59e0b', fg: '#fff' };
	if (applying && r.enabled && !r.active) return { text: '正在启动…', bg: '#3b82f6', fg: '#fff' };
	if (applying && !r.enabled && r.active) return { text: '正在关闭…', bg: '#64748b', fg: '#fff' };
	if (r.active && r.live && r.live.hapd_state === 'DFS') {
		var left = r.live.dfs_cac_left_sec != null ? (' ' + r.live.dfs_cac_left_sec + 's') : '';
		return { text: 'DFS 雷达检测' + left, bg: '#f59e0b', fg: '#fff' };
	}
	if (r.active) {
		if (bandKey === '6g' && r.live && r.live.width_mhz)
			return { text: r.live.width_mhz + ' MHz 运行中', bg: '#10b981', fg: '#fff' };
		return { text: '已激活', bg: '#10b981', fg: '#fff' };
	}
	if (r.enabled) return { text: '启动中…', bg: '#3b82f6', fg: '#fff' };
	return { text: bandKey === '6g' ? '按需开启' : '已关闭', bg: 'rgba(148,163,184,0.25)', fg: 'inherit' };
}

function formatBandLiveText(r, applying, idleSleeping) {
	if (idleSleeping && r.enabled) return '无无线连接自动休眠中（点亮机身小屏幕或点击上方唤醒立即恢复）';
	if (r.active && r.live) {
		if (r.live.hapd_state === 'DFS') {
			return '接口 ' + r.live.iface + ' · 信道 ' + r.live.channel + ' (' + r.live.width_mhz + ' MHz) · 法规雷达静默检测完成后自动广播';
		}
		return '运行中 · 接口 ' + r.live.iface + ' · 信道 ' + r.live.channel + ' (' + r.live.freq_mhz + ' MHz / ' + r.live.width_mhz + ' MHz)' + (r.live.txpower_dbm ? ' · ' + r.live.txpower_dbm + ' dBm' : '');
	}
	if (applying) return r.enabled ? '正在后台重配 WCN7851 射频并拉起热点…' : '正在后台关闭该频段射频…';
	return r.enabled ? '等待射频接口就绪…' : '当前已关闭';
}

return view.extend({
	dirtyToggleUntil: 0,

	load: function() {
		return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'status' ]).then(function(res) {
			try { return JSON.parse((res && res.stdout) || '{}'); }
			catch (e) { return {}; }
		});
	},

	buildClientsTable: function(clients) {
		clients = clients || [];
		var wrap = E('div', {}, [
			E('h3', { 'style': 'margin-top:0;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ '当前已连接有线与无线终端 (' + clients.length + ' 台)' ])
		]);
		var cliTbl = E('table', { 'class': 'table' }, [
			E('tr', { 'class': 'tr table-titles' }, [
				E('th', { 'class': 'th' }, [ '主机名' ]),
				E('th', { 'class': 'th' }, [ 'IP 地址' ]),
				E('th', { 'class': 'th' }, [ 'MAC 地址' ]),
				E('th', { 'class': 'th' }, [ '连接方式' ]),
				E('th', { 'class': 'th' }, [ '信号强度' ]),
				E('th', { 'class': 'th' }, [ '协商速率' ])
			])
		]);
		if (clients.length === 0) {
			cliTbl.appendChild(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td', 'colspan': '6' }, [ '当前暂无已连接终端' ])
			]));
		} else {
			clients.forEach(function(c) {
				var sigStr = c.wired ? '有线直连' : (c.signal_dbm + ' dBm');
				var rateStr = c.wired
					? (c.rate_mbps >= 1000 ? ('USB ' + (c.rate_mbps / 1000) + ' Gbps') : ('USB ' + c.rate_mbps + ' Mbps'))
					: (c.tx_mbps + ' / ' + c.rx_mbps + ' Mbps');
				var usbLbl = (c.band && c.band !== '有线') ? c.band : (c.usb_proto || 'USB-CDC-NCM');
				cliTbl.appendChild(E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td', 'style': 'font-weight:600;' }, [ c.hostname || (c.wired ? (usbLbl + ' 终端') : '无线终端') ]),
					E('td', { 'class': 'td' }, [ c.ip || '--' ]),
					E('td', { 'class': 'td', 'style': 'font-family:monospace;' }, [ c.mac || '--' ]),
					E('td', { 'class': 'td' }, [ (c.wired ? usbLbl : c.band) + ' (' + c.iface + ')' ]),
					E('td', { 'class': 'td' }, [ sigStr ]),
					E('td', { 'class': 'td' }, [ rateStr ])
				]));
			});
		}
		wrap.appendChild(cliTbl);
		return wrap;
	},

	syncPillStyle: function(bandKey, en) {
		var pill = document.getElementById('u60-wf-pill-' + bandKey);
		var txt  = document.getElementById('u60-wf-en-txt-' + bandKey);
		var sName = bandShortName(bandKey);
		if (pill) {
			pill.style.border = '1px solid ' + (en ? 'rgba(16,185,129,0.55)' : 'rgba(148,163,184,0.35)');
			pill.style.background = en ? 'rgba(16,185,129,0.12)' : 'rgba(148,163,184,0.10)';
		}
		if (txt) {
			txt.textContent = en ? ('已启用 ' + sName + ' (点击关闭)') : ('启用 ' + sName + ' 频段');
		}
	},

	refreshLiveUi: function(wf) {
		if (!wf || !wf.radios) return;
		var self = this;
		var applying = !!wf.applying;
		var idleSleeping = !!wf.idle_sleeping;
		this.idleSleeping = idleSleeping;
		var canSyncChecks = (Date.now() > this.dirtyToggleUntil);

		var idleMin = (wf.idle_off_min != null) ? Number(wf.idle_off_min) : 10;
		var idleCard = document.getElementById('u60-wf-idle-card');
		var idleTitle = document.getElementById('u60-wf-idle-title');
		var wakeBtn = document.getElementById('u60-wf-wake-btn');
		var idleSel = document.getElementById('u60-wf-idle-min');
		if (idleCard) {
			idleCard.style.border = '1px solid ' + (idleSleeping ? 'rgba(245,158,11,0.55)' : 'rgba(148,163,184,0.22)');
		}
		if (idleTitle) {
			idleTitle.textContent = idleSleeping
				? '空闲休眠中：无线热点已暂停广播（点亮机身屏幕或点击右侧按钮即可唤醒）'
				: ('空闲自动休眠：' + (idleMin > 0 ? ('已启用（' + idleMin + ' 分钟无无线终端接入自动休眠）') : '已关闭（保持常开）'));
		}
		if (wakeBtn) {
			wakeBtn.style.display = idleSleeping ? '' : 'none';
			if (!idleSleeping) wakeBtn.disabled = false;
		}
		if (idleSel && document.activeElement !== idleSel && wf.idle_off_min != null) {
			idleSel.value = String(idleMin);
		}

		[ '2g', '5g', '6g' ].forEach(function(b) {
			var r = wf.radios[b] || {};
			var card  = document.getElementById('u60-wf-card-' + b);
			var badge = document.getElementById('u60-wf-badge-' + b);
			var live  = document.getElementById('u60-wf-live-' + b);
			var cb    = document.getElementById('u60-wf-en-' + b);
			var bInfo = formatBandBadge(b, r, applying, idleSleeping);

			if (card) card.style.border = '1px solid ' + (r.active ? 'rgba(16,185,129,0.35)' : 'rgba(148,163,184,0.22)');
			if (badge) {
				badge.textContent = bInfo.text;
				badge.style.background = bInfo.bg;
				badge.style.color = bInfo.fg;
			}
			if (live) live.textContent = formatBandLiveText(r, applying, idleSleeping);
			if (cb && canSyncChecks && !cb.disabled) {
				cb.checked = !!r.enabled;
				self.syncPillStyle(b, !!r.enabled);
			}
		});

		var ccLbl = document.getElementById('u60-wf-cc-lbl');
		if (ccLbl) {
			ccLbl.textContent = '无线电法规国家/地区代码 (Country Code · 当前生效: ' + (wf.live_reg_country || wf.country_code || 'US') + ')';
		}

		var r2 = wf.radios['2g'] || {}, r5 = wf.radios['5g'] || {}, r6 = wf.radios['6g'] || {};
		var primaryRadio = r5.enabled ? r5 : (r6.enabled ? r6 : r2);
		var qrBox = document.getElementById('u60-wf-qr-box');
		var qrSsid = document.getElementById('u60-wf-qr-ssid');
		if (qrBox && primaryRadio && primaryRadio.ssid) {
			try {
				qrBox.innerHTML = uqr.renderSVG(makeQrPayload(primaryRadio), { pixelSize: 4, whiteColor: '#ffffff', blackColor: '#0f172a' });
			} catch (e) {}
		}
		if (qrSsid) qrSsid.textContent = 'SSID: ' + ((primaryRadio && primaryRadio.ssid) || '');

		var cliSec = document.getElementById('u60-wf-clients-sec');
		if (cliSec) dom.content(cliSec, this.buildClientsTable(wf.clients || []));
	},

	buildBandCard: function(bandKey, title, r, chOptions, bwOptions, encOptions, repOn, applying, idleSleeping) {
		var self = this;
		var is6g = (bandKey === '6g');
		var sName = bandShortName(bandKey);
		var bInfo = formatBandBadge(bandKey, r, applying, idleSleeping);
		var liveTxt = formatBandLiveText(r, applying, idleSleeping);

		return E('div', {
			'id': 'u60-wf-card-' + bandKey,
			'class': 'cbi-section',
			'style': 'padding:18px;border-radius:12px;border:1px solid ' + (r.active ? 'rgba(16,185,129,0.35)' : 'rgba(148,163,184,0.22)') + ';'
		}, [
			E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;margin-bottom:14px;' }, [
				E('div', { 'style': 'display:flex;align-items:center;gap:10px;flex-wrap:wrap;' }, [
					E('h3', { 'style': 'margin:0;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ title ]),
					E('span', {
						'id': 'u60-wf-badge-' + bandKey,
						'style': 'padding:2px 9px;border-radius:999px;font-size:12px;font-weight:700;background:' + bInfo.bg + ';color:' + bInfo.fg + ';'
					}, [ bInfo.text ]),
					E('span', { 'id': 'u60-wf-live-' + bandKey, 'style': 'font-size:12px;opacity:0.78;' }, [ liveTxt ])
				]),
				E('label', {
					'id': 'u60-wf-pill-' + bandKey,
					'style': 'display:inline-flex;align-items:center;gap:8px;font-weight:700;cursor:pointer;user-select:none;padding:6px 14px;border-radius:999px;border:1px solid ' + (r.enabled ? 'rgba(16,185,129,0.55)' : 'rgba(148,163,184,0.35)') + ';background:' + (r.enabled ? 'rgba(16,185,129,0.12)' : 'rgba(148,163,184,0.10)') + ';'
				}, [
					E('input', {
						'type': 'checkbox',
						'id': 'u60-wf-en-' + bandKey,
						'style': 'width:16px;height:16px;min-height:0;margin:0;padding:0;position:static;top:auto;right:auto;',
						'checked': r.enabled ? '' : null,
						'change': function(ev) {
							var cb = ev.target;
							var en = cb.checked;
							self.dirtyToggleUntil = Date.now() + 3500;
							if (repOn && en) {
								[ '2g', '5g', '6g' ].forEach(function(ob) {
									if (ob !== bandKey) {
										var ocb = document.getElementById('u60-wf-en-' + ob);
										if (ocb) ocb.checked = false;
										self.syncPillStyle(ob, false);
									}
								});
							} else if (en) {
								// Enforce max 2 active radios in Dual-MAC AP mode
								var e2 = document.getElementById('u60-wf-en-2g').checked;
								var e5 = document.getElementById('u60-wf-en-5g').checked;
								var e6 = document.getElementById('u60-wf-en-6g').checked;
								if (e2 && e5 && e6) {
									var drop = (bandKey === '6g') ? '5g' : '6g';
									var dcb = document.getElementById('u60-wf-en-' + drop);
									if (dcb) dcb.checked = false;
									self.syncPillStyle(drop, false);
								}
							}
							if (bandKey === '6g' && en) {
								var ccSel = document.getElementById('u60-wf-country');
								if (ccSel && ccSel.value === 'CN') ccSel.value = 'US';
							}
							self.syncPillStyle(bandKey, en);
							cb.disabled = true;
							var bLabel = title.split(' ')[0] + ' GHz';
							return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'toggle', bandKey, en ? '1' : '0', '--bg' ]).then(function(res) {
								var j = {};
								try { j = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
								if (j && j.ok) {
									self.dirtyToggleUntil = 0;
									self.refreshLiveUi(j);
									toastInfo(bLabel + ' 频段已设为' + (en ? '开启' : '关闭') + '，正在后台同步射频…');
								} else {
									ui.addNotification(null, E('p', '切换失败：' + ((j && j.error) || (res && res.stdout) || '')), 'warning');
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', '切换请求异常：' + (err && err.message ? err.message : err)), 'warning');
							}).finally(function() {
								cb.disabled = false;
							});
						}
					}),
					E('span', { 'id': 'u60-wf-en-txt-' + bandKey }, [ r.enabled ? ('已启用 ' + sName + ' (点击关闭)') : ('启用 ' + sName + ' 频段') ])
				])
			]),
			E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(185px, 1fr));gap:12px;' }, [
				E('div', {}, [
					E('label', { 'style': 'display:block;font-size:12px;margin-bottom:4px;font-weight:600;' }, [ 'Wi-Fi 名称 (SSID)' ]),
					E('input', { 'id': 'u60-wf-ssid-' + bandKey, 'type': 'text', 'class': 'cbi-input-text', 'style': 'width:100%;', 'value': r.ssid || '' })
				]),
				E('div', {}, [
					E('label', { 'style': 'display:block;font-size:12px;margin-bottom:4px;font-weight:600;' }, [ '无线密码 (至少 8 位)' ]),
					E('input', { 'id': 'u60-wf-key-' + bandKey, 'type': 'text', 'class': 'cbi-input-text', 'style': 'width:100%;font-family:monospace;', 'value': r.key || '' })
				]),
				E('div', {}, [
					E('label', { 'style': 'display:block;font-size:12px;margin-bottom:4px;font-weight:600;' }, [ '加密方式' ]),
					E('select', { 'id': 'u60-wf-enc-' + bandKey, 'class': 'cbi-input-select', 'style': 'width:100%;', 'disabled': is6g ? '' : null },
						encOptions.map(function(o) {
							return E('option', { 'value': o[0], 'selected': r.encryption === o[0] ? '' : null }, [ o[1] ]);
						})
					)
				]),
				E('div', {}, [
					E('label', { 'style': 'display:block;font-size:12px;margin-bottom:4px;font-weight:600;' }, [ '工作信道' ]),
					E('select', { 'id': 'u60-wf-ch-' + bandKey, 'class': 'cbi-input-select', 'style': 'width:100%;' },
						chOptions.map(function(ch) {
							var val = Array.isArray(ch) ? ch[0] : ch;
							var lbl = Array.isArray(ch) ? ch[1] : ('信道 ' + ch);
							return E('option', { 'value': String(val), 'selected': Number(r.channel) === Number(val) ? '' : null }, [ lbl ]);
						})
					)
				]),
				E('div', {}, [
					E('label', { 'style': 'display:block;font-size:12px;margin-bottom:4px;font-weight:600;' }, [ '频宽模式 (Wi-Fi 7 EHT)' ]),
					E('select', {
						'id': 'u60-wf-bw-' + bandKey,
						'class': 'cbi-input-select',
						'style': 'width:100%;',
						'change': function(ev) {
							if (bandKey === '5g' && (ev.target.value === 'EHT160' || ev.target.value === 'HE160')) {
								var chSel = document.getElementById('u60-wf-ch-5g');
								if (chSel && Number(chSel.value) >= 132) {
									chSel.value = '36';
									toastInfo('5 GHz 160 MHz 连续频宽需使用 36–64 或 100–128 信道段，已自动切至 36 信道。');
								}
							}
						}
					},
						bwOptions.map(function(bw) {
							return E('option', { 'value': bw[0], 'selected': r.htmode === bw[0] ? '' : null }, [ bw[1] ]);
						})
					)
				]),
				E('div', {}, [
					E('label', { 'style': 'display:block;font-size:12px;margin-bottom:4px;font-weight:600;' }, [ '发射功率档位' ]),
					(function() {
						var curTxp = Number(r.txpower || 30);
						if (!Number.isFinite(curTxp) || curTxp < 8 || curTxp > 30)
							curTxp = 30;
						var txpOptions = [
							[ 14, '节能 (14 dBm)' ],
							[ 18, '标准 (18 dBm)' ],
							[ 21, '均衡 (21 dBm)' ],
							[ 24, '增强 (24 dBm)' ],
							[ 27, '强劲 (27 dBm)' ],
							[ 30, '高功率 (30 dBm)' ]
						];
						if (!txpOptions.some(function(o) { return o[0] === curTxp; })) {
							txpOptions.push([ curTxp, '自定义 (' + curTxp + ' dBm)' ]);
							txpOptions.sort(function(a, b) { return a[0] - b[0]; });
						}
						return E('select', {
							'id': 'u60-wf-txp-' + bandKey,
							'class': 'cbi-input-select',
							'style': 'width:100%;'
						},
							txpOptions.map(function(tp) {
								return E('option', { 'value': String(tp[0]), 'selected': curTxp === tp[0] ? '' : null }, [ tp[1] ]);
							})
						);
					})()
				])
			])
		]);
	},

	render: function(wf) {
		var self = this;
		var r2 = (wf.radios && wf.radios['2g']) || {};
		var r5 = (wf.radios && wf.radios['5g']) || {};
		var r6 = (wf.radios && wf.radios['6g']) || {};
		var clients = wf.clients || [];
		var applying = !!wf.applying;

		var primaryRadio = r5.enabled ? r5 : (r6.enabled ? r6 : r2);
		var qrSvgHtml = '';
		try {
			qrSvgHtml = uqr.renderSVG(makeQrPayload(primaryRadio), { pixelSize: 4, whiteColor: '#ffffff', blackColor: '#0f172a' });
		} catch (e) {}

		var root = E('div', { 'class': 'cbi-map', 'style': 'display:flex;flex-direction:column;gap:16px;' }, [
			E('h2', {}, [ 'Wi-Fi 7 无线网络设置' ])
		]);

		// Top Global Country + QR Card
		var qrBox = E('div', { 'id': 'u60-wf-qr-box', 'style': 'padding:8px;background:#fff;border-radius:10px;line-height:0;box-shadow:0 2px 8px rgba(0,0,0,0.08);' });
		if (qrSvgHtml) qrBox.innerHTML = qrSvgHtml;

		root.appendChild(E('div', {
			'class': 'cbi-section',
			'style': 'padding:18px;display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;gap:18px;'
		}, [
			E('div', { 'style': 'flex:1;min-width:280px;display:flex;flex-direction:column;gap:10px;' }, [
				E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;' }, [
					E('span', { 'style': 'padding:3px 10px;border-radius:999px;background:#4f46e5;color:#fff;font-size:12px;font-weight:700;' }, [
						'Qualcomm FastConnect 7800 (WCN7851)'
					]),
					E('span', {
						'style': 'padding:3px 10px;border-radius:999px;font-size:12px;font-weight:700;background:' + (wf.hw_6g_320mhz_supported ? '#10b981' : '#f59e0b') + ';color:#fff;'
					}, [ wf.hw_6g_320mhz_supported ? '支持 6 GHz · 320 MHz EHT' : '6 GHz 未就绪' ])
				]),
				E('div', { 'style': 'font-size:13px;opacity:0.8;' }, [
					'支持双路 2×2 DBS/SBS 并发运行：可选 ',
					E('b', {}, [ '2.4 GHz + 5 GHz' ]), '、',
					E('b', {}, [ '2.4 GHz + 6 GHz (160 MHz + RNR)' ]), '、',
					E('b', {}, [ '5 GHz + 6 GHz (160 MHz + RNR)' ]),
					'，或单独启用 6 GHz 运行 ', E('b', {}, [ '320 MHz' ]), ' 频宽；无线中继开启期间本机热点以单频段运行。'
				]),
				E('div', { 'style': 'max-width:460px;margin-top:4px;' }, [
					E('label', { 'id': 'u60-wf-cc-lbl', 'style': 'display:block;font-size:12px;margin-bottom:4px;font-weight:700;' }, [ '无线电法规国家/地区代码 (Country Code · 当前生效: ' + (wf.live_reg_country || wf.country_code || 'US') + ')' ]),
					E('select', { 'id': 'u60-wf-country', 'class': 'cbi-input-select', 'style': 'width:100%;' },
						COUNTRIES.map(function(c) {
							return E('option', { 'value': c[0], 'selected': (wf.country_code || 'US') === c[0] ? '' : null }, [ c[1] ]);
						})
					)
				])
			]),
			E('div', { 'style': 'display:flex;align-items:center;gap:12px;' }, [
				qrBox,
				E('div', { 'style': 'font-size:12px;max-width:140px;opacity:0.8;' }, [
					E('b', {}, [ '扫码连接无线网络' ]),
					E('div', { 'id': 'u60-wf-qr-ssid', 'style': 'margin-top:4px;' }, [ 'SSID: ' + (primaryRadio.ssid || '') ])
				])
			])
		]));

		// Onboard NFC Tap-to-Connect Banner
		var nfcOn = !!wf.nfc_enabled;
		root.appendChild(E('div', {
			'id': 'u60-wf-nfc-card',
			'class': 'cbi-section',
			'style': 'padding:14px 18px;border-radius:12px;display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;border:1px solid ' + (nfcOn ? 'rgba(16,185,129,0.45)' : 'rgba(148,163,184,0.22)') + ';'
		}, [
			E('div', {}, [
				E('b', { 'id': 'u60-wf-nfc-title', 'style': 'font-size:14px;' }, [
					'NFC 触碰连接：' + (nfcOn ? '已启用（支持 Android 终端贴近机身 NFC 感应区快速接入）' : '已关闭')
				]),
				E('div', { 'style': 'font-size:12px;opacity:0.75;margin-top:3px;' }, [
					'修改无线名称或密码后将自动更新板载 NFC 标签 NDEF 记录；关闭后自动清除凭证并停止响应。'
				])
			]),
			E('label', { 'style': 'display:inline-flex;align-items:center;gap:8px;font-weight:700;cursor:pointer;' }, [
				E('input', {
					'type': 'checkbox',
					'checked': nfcOn ? '' : null,
					'change': function(ev) {
						var en = ev.target.checked;
						return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'nfc-toggle', en ? '1' : '0' ]).then(function() {
							var tEl = document.getElementById('u60-wf-nfc-title');
							var cEl = document.getElementById('u60-wf-nfc-card');
							if (tEl) tEl.textContent = 'NFC 触碰连接：' + (en ? '已启用（支持 Android 终端贴近机身 NFC 感应区快速接入）' : '已关闭');
							if (cEl) cEl.style.border = '1px solid ' + (en ? 'rgba(16,185,129,0.45)' : 'rgba(148,163,184,0.22)');
							toastInfo(en ? '已启用 NFC 触碰连接' : '已关闭 NFC 触碰连接');
						});
					}
				}),
				'启用 NFC 触碰连接'
			])
		]));

		// Idle Auto-Off Hotspot & Deep Sleep Banner (Default 10 min, wake on Screen-On / USB)
		var idleMin = (wf.idle_off_min != null) ? Number(wf.idle_off_min) : 10;
		var idleSleeping = !!wf.idle_sleeping;
		this.idleSleeping = idleSleeping;
		var idleOpts = [
			[ '0',  '关闭（保持无线热点常开）' ],
			[ '5',  '5 分钟无连接进入深度休眠' ],
			[ '10', '10 分钟无连接进入深度休眠（默认）' ],
			[ '15', '15 分钟无连接进入深度休眠' ],
			[ '30', '30 分钟无连接进入深度休眠' ],
			[ '60', '60 分钟无连接进入深度休眠' ]
		];
		root.appendChild(E('div', {
			'id': 'u60-wf-idle-card',
			'class': 'cbi-section',
			'style': 'padding:14px 18px;border-radius:12px;display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:12px;border:1px solid ' + (idleSleeping ? 'rgba(245,158,11,0.55)' : 'rgba(148,163,184,0.22)') + ';'
		}, [
			E('div', { 'style': 'flex:1;min-width:240px;' }, [
				E('b', { 'id': 'u60-wf-idle-title', 'style': 'font-size:14px;' }, [
					idleSleeping
						? '空闲休眠中：无线热点已暂停广播（点亮机身屏幕或点击右侧按钮即可唤醒）'
						: ('空闲自动休眠：' + (idleMin > 0 ? ('已启用（' + idleMin + ' 分钟无无线终端接入自动休眠）') : '已关闭（保持常开）'))
				]),
				E('div', { 'style': 'font-size:12px;opacity:0.75;margin-top:3px;' }, [
					'无线热点进入空闲休眠后，点亮机身屏幕即可自动恢复无线广播。'
				])
			]),
			E('div', { 'style': 'display:flex;align-items:center;gap:10px;flex-wrap:wrap;' }, [
				E('button', {
					'id': 'u60-wf-wake-btn',
					'class': 'btn cbi-button cbi-button-apply',
					'style': idleSleeping ? '' : 'display:none;',
					'click': function(ev) {
						var btn = ev.currentTarget;
						btn.disabled = true;
						return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'idle-wake', '--bg' ]).then(function(res) {
							var j = {};
							try { j = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
							toastInfo('正在唤醒并恢复无线热点…');
							if (btn && btn.parentNode) btn.style.display = 'none';
							self.refreshLiveUi(j);
						});
					}
				}, [ '唤醒无线热点' ]),
				E('select', {
					'id': 'u60-wf-idle-min',
					'class': 'cbi-input-select',
					'style': 'min-width:230px;',
					'change': function(ev) {
						var v = ev.target.value;
						return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'set-idle', v, '--bg' ]).then(function(res) {
							var j = {};
							try { j = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
							var n = Number(v);
							var tEl = document.getElementById('u60-wf-idle-title');
							if (tEl && (!self.idleSleeping || n === 0)) {
								tEl.textContent = '空闲自动休眠：' + (n > 0 ? ('已启用（' + n + ' 分钟无无线终端接入自动休眠）') : '已关闭（保持常开）');
							}
							toastInfo(n > 0 ? ('已设置 ' + n + ' 分钟空闲自动休眠') : '已关闭无线热点空闲自动休眠');
							if (j && j.radios) self.refreshLiveUi(j);
						});
					}
				}, idleOpts.map(function(o) {
					return E('option', { 'value': o[0], 'selected': String(idleMin) === o[0] ? '' : null }, [ o[1] ]);
				}))
			])
		]));

		// Wi-Fi Repeater (WISP) Quick-Jump Banner
		var rep = (wf && wf.repeater) || {};
		root.appendChild(E('div', {
			'class': 'cbi-section',
			'style': 'padding:14px 18px;border-radius:12px;display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;border:1px solid ' + (rep.enabled ? 'rgba(59,130,246,0.45)' : 'rgba(148,163,184,0.22)') + ';'
		}, [
			E('div', {}, [
				E('b', { 'style': 'font-size:14px;' }, [
					rep.enabled
						? ('无线中继运行中：wlan0 已关联上游网络「' + (rep.ssid || '') + '」' + (rep.ipv4 ? (' (' + rep.ipv4 + ')') : ''))
						: '无线中继 (WISP)：支持连接上游无线网络作为广域网出口并优先转发流量'
				]),
				E('div', { 'style': 'font-size:12px;opacity:0.75;margin-top:3px;' }, [
					rep.enabled ? '无线中继启用期间，wlan0 作为客户端连接上游网络，wlan2 提供本机无线热点。' : '当前未启用无线中继，wlan0 与 wlan2 均用于本机双频热点并发。'
				])
			]),
			E('a', {
				'class': 'btn cbi-button cbi-button-action',
				'href': L.url('admin/network/u60repeater')
			}, [ rep.enabled ? '管理无线中继' : '配置无线中继 ›' ])
		]));

		var repOn = !!(rep.enabled && rep.ssid);

		// 3 Independent Band Cards
		root.appendChild(this.buildBandCard(
			'2g', '2.4 GHz 频段（广域覆盖）', r2,
			CHANNELS_2G,
			[ [ 'EHT40', '40 MHz (EHT40)' ], [ 'EHT20', '20 MHz (EHT20)' ] ],
			[ [ 'sae-mixed', 'WPA2-PSK / WPA3-SAE 混合' ], [ 'psk2', '仅 WPA2-PSK' ], [ 'sae', '仅 WPA3-SAE' ], [ 'none', '不加密 (开放网络)' ] ],
			repOn, applying, idleSleeping
		));

		root.appendChild(this.buildBandCard(
			'5g', '5 GHz 频段（高速传输）', r5,
			CHANNELS_5G,
			[ [ 'EHT160', '160 MHz (EHT160)' ], [ 'EHT80', '80 MHz (EHT80)' ], [ 'EHT40', '40 MHz (EHT40)' ] ],
			[ [ 'sae-mixed', 'WPA2-PSK / WPA3-SAE 混合' ], [ 'sae', '仅 WPA3-SAE' ], [ 'psk2', '仅 WPA2-PSK' ], [ 'none', '不加密 (开放网络)' ] ],
			repOn, applying, idleSleeping
		));

		root.appendChild(this.buildBandCard(
			'6g', '6 GHz 频段（Wi-Fi 7 高频宽）', r6,
			CHANNELS_6G,
			[ [ 'EHT320', '320 MHz（单频 320 MHz / 双频并发 160 MHz）' ], [ 'EHT160', '160 MHz (EHT160)' ], [ 'EHT80', '80 MHz (EHT80)' ] ],
			[ [ 'sae', 'WPA3-SAE + PMF（6 GHz 标准强制加密）' ] ],
			repOn, applying, idleSleeping
		));

		// Save & Apply Action Bar
		root.appendChild(E('div', { 'style': 'display:flex;justify-content:flex-end;gap:10px;' }, [
			E('button', {
				'class': 'cbi-button cbi-button-save',
				'style': 'padding:8px 22px;font-size:14px;font-weight:700;',
				'click': function(ev) {
					var btn = ev.currentTarget;
					var e2 = document.getElementById('u60-wf-en-2g').checked;
					var e5 = document.getElementById('u60-wf-en-5g').checked;
					var e6 = document.getElementById('u60-wf-en-6g').checked;
					var prefer = (e5 && e6) ? '5g_6g' : ((e2 && e6) ? '2g_6g' : '2g_5g');

					var ccEl = document.getElementById('u60-wf-country');
					if (e6 && ccEl && ccEl.value === 'CN') ccEl.value = 'US';
					var payload = {
						country_code: ccEl ? ccEl.value : 'US',
						prefer_pair: prefer,
						idle_off_min: Number(document.getElementById('u60-wf-idle-min').value),
						radios: {}
					};
					for (var bi = 0; bi < 3; bi++) {
						var b = [ '2g', '5g', '6g' ][bi];
						var ssid = document.getElementById('u60-wf-ssid-' + b).value.trim();
						var key  = document.getElementById('u60-wf-key-' + b).value;
						var enc  = document.getElementById('u60-wf-enc-' + b).value;
						var ssidBytes = (typeof TextEncoder === 'function')
							? new TextEncoder().encode(ssid).length
							: unescape(encodeURIComponent(ssid)).length;
						if (!ssid || ssidBytes > 32) {
							ui.addNotification(null, E('p', bandShortName(b) + ' 频段 SSID 长度需为 1–32 UTF-8 字节'), 'warning');
							return;
						}
						if (enc !== 'none' && key.length < 8) {
							ui.addNotification(null, E('p', bandShortName(b) + ' 频段无线密码长度至少为 8 位字符'), 'warning');
							return;
						}
						var txpVal = Number(document.getElementById('u60-wf-txp-' + b).value);
						if (!Number.isFinite(txpVal) || txpVal < 8 || txpVal > 30) {
							ui.addNotification(null, E('p', bandShortName(b) + ' 频段发射功率需在 8–30 dBm 之间'), 'warning');
							return;
						}
						payload.radios[b] = {
							enabled: document.getElementById('u60-wf-en-' + b).checked,
							ssid: ssid,
							key: key,
							encryption: enc,
							channel: Number(document.getElementById('u60-wf-ch-' + b).value),
							htmode: document.getElementById('u60-wf-bw-' + b).value,
							txpower: txpVal
						};
					}

					btn.disabled = true;
					return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'set', JSON.stringify(payload), '--bg' ])
						.then(function(res) {
							var j = {};
							try { j = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
							if (j.rolled_back) {
								ui.addNotification(null, E('p', j.warning || '参数不兼容，已自动回退恢复热点'), 'warning');
							} else if (j.ok) {
								self.dirtyToggleUntil = 0;
								self.refreshLiveUi(j);
								toastInfo('Wi-Fi 7 设置已保存，正在后台应用射频配置…');
							} else {
								ui.addNotification(null, E('p', '保存失败：' + (j.error || (res && res.stdout) || '')), 'warning');
							}
						})
						.catch(function(err) {
							ui.addNotification(null, E('p', '保存请求异常：' + (err && err.message ? err.message : err)), 'warning');
						})
						.finally(function() { btn.disabled = false; });
				}
			}, [ '保存并应用设置' ])
		]));

		// Connected Clients Table (Wired + Wireless)
		var cliSec = E('div', { 'id': 'u60-wf-clients-sec', 'class': 'cbi-section', 'style': 'padding:18px;' }, [
			this.buildClientsTable(clients)
		]);
		root.appendChild(cliSec);

		var pollTick = 0;
		poll.add(function() {
			pollTick++;
			if (pollTick % 15 === 0) {
				return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'status' ]).then(function(res) {
					try {
						var d = JSON.parse((res && res.stdout) || '{}');
						if (d && d.ok) self.refreshLiveUi(d);
					} catch (e) {}
				});
			}
			return L.resolveDefault(fs.read('/tmp/u60-state.json'), '{}').then(function(raw) {
				try {
					var st = JSON.parse(raw || '{}');
					var d = st && st.wifi;
					if (d && d.ok) self.refreshLiveUi(d);
				} catch (e) {}
			});
		}, 2);

		return root;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
