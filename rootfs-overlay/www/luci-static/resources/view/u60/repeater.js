'use strict';
'require view';
'require dom';
'require fs';
'require ui';
'require poll';

function fmtBytes(b) {
	b = Number(b || 0);
	if (b >= 1073741824) return (b / 1073741824).toFixed(2) + ' GB';
	if (b >= 1048576) return (b / 1048576).toFixed(1) + ' MB';
	if (b >= 1024) return (b / 1024).toFixed(0) + ' KB';
	return b + ' B';
}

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

function encLabel(enc) {
	if (enc === 'none') return '开放无密码';
	if (enc === 'sae') return 'WPA3-SAE';
	if (enc === 'psk2') return 'WPA2-PSK';
	return 'WPA2/WPA3 自动';
}

function sigColor(dbm) {
	if (dbm == null) return '#94a3b8';
	if (dbm >= -65) return '#10b981';
	if (dbm >= -78) return '#3b82f6';
	if (dbm >= -86) return '#f59e0b';
	return '#ef4444';
}

return view.extend({
	load: function() {
		return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'status' ]).then(function(res) {
			try { return JSON.parse((res && res.stdout) || '{}'); }
			catch (e) { return {}; }
		});
	},

	renderStatusHero: function(data) {
		var rep = (data && data.repeater) || {};
		var radios = (data && data.radios) || {};
		var apBand = rep.ap_band || '5g';
		var apRadio = radios[apBand] || radios['5g'] || {};

		var badgeBg = '#64748b', badgeTxt = '未启用（当前使用蜂窝广域网）';
		if (rep.enabled) {
			if (rep.subnet_conflict) {
				badgeBg = '#ef4444';
				badgeTxt = '网段冲突（上游网段同为 192.168.0.0/24，已回退至蜂窝网络）';
			} else if (rep.internet_ready) {
				badgeBg = '#10b981';
				badgeTxt = '已连接 · 广域网流量优先经上游无线网络转发';
			} else if (rep.connected && rep.error === 'no_default_route') {
				badgeBg = '#d97706';
				badgeTxt = '已关联上游 AP · 但上游未提供可用默认路由（维持蜂窝网络）';
			} else if (rep.connected) {
				badgeBg = '#3b82f6';
				badgeTxt = '已关联上游 AP · 正在获取 DHCP 地址...';
			} else {
				badgeBg = '#f59e0b';
				badgeTxt = '正在连接上游无线网络 (' + (rep.wpa_state || 'SCANNING') + ') · 当前使用蜂窝网络';
			}
		}

		var self = this;
		var items = [
			[ '上游网络 (SSID)', rep.ssid || '未配置' ],
			[ '工作频段 / 信道', rep.connected ? ((rep.band || '--') + ' · CH ' + (rep.channel || '--') + ' (' + (rep.freq_mhz || '--') + ' MHz)') : '--' ],
			[ '信号强度 / 协商速率', rep.connected ? ((rep.signal_dbm != null ? rep.signal_dbm + ' dBm' : '--') + ' · ↓ ' + (rep.rx_mbps || 0) + ' / ↑ ' + (rep.tx_mbps || 0) + ' Mbps') : '--' ],
			[ '分配 IPv4 / 网关', rep.ipv4 ? (rep.ipv4 + ' / GW ' + (rep.gw || '--')) : '--' ],
			[ '上游 DNS 服务器', rep.dns || '--' ],
			[ '中继累计流量', rep.enabled ? ('↓ ' + fmtBytes(rep.rx_bytes) + ' / ↑ ' + fmtBytes(rep.tx_bytes)) : '0 B' ],
			[ '本机无线热点接口', rep.enabled
				? ('wlan2 · ' + (apBand === '6g' ? '6 GHz' : (apBand === '2g' ? '2.4 GHz' : '5 GHz')) + ' (' + (apRadio.ssid || 'Mwrt_U60Pro') + (apRadio.active ? ' · 运行中' : ' · 启动中') + ')')
				: '双频 AP 并发模式' ],
			[ '上游节点 BSSID', rep.bssid || (rep.cfg_bssid ? ('已指定 ' + rep.cfg_bssid) : '自动漫游') ]
		];

		return E('div', {
			'style': 'padding:20px;border-radius:14px;border:1px solid ' + (rep.internet_ready ? 'rgba(16,185,129,0.45)' : 'rgba(148,163,184,0.25)') + ';margin-bottom:18px;background-color:var(--surface-raised, var(--surface-color, rgba(15,23,42,0.03)));box-shadow:var(--section-shadow, 0 4px 12px rgba(15,23,42,0.04));'
		}, [
			E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:12px;margin-bottom:16px;' }, [
				E('div', { 'style': 'display:flex;align-items:center;gap:10px;flex-wrap:wrap;' }, [
					E('h3', { 'style': 'margin:0;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;font-size:18px;' }, [ '无线中继状态' ]),
					E('span', {
						'style': 'padding:4px 12px;border-radius:999px;font-size:12px;font-weight:700;color:#fff;background:' + badgeBg
					}, [ badgeTxt ])
				]),
				E('div', { 'style': 'display:flex;gap:10px;align-items:center;' }, [
					rep.enabled ? E('button', {
						'class': 'btn cbi-button cbi-button-neutral',
						'click': ui.createHandlerFn(self, 'handleToggle', false)
					}, [ '停用无线中继' ]) : E('span', {}, []),
					(!rep.enabled && rep.cfg_ssid) ? E('button', {
						'class': 'btn cbi-button cbi-button-apply',
						'click': ui.createHandlerFn(self, 'handleToggle', true)
					}, [ '启用中继：' + rep.cfg_ssid ]) : E('span', {}, [])
				])
			]),
			rep.subnet_conflict ? E('div', {
				'style': 'padding:12px 14px;border-radius:10px;background:rgba(239,68,68,0.12);border:1px solid rgba(239,68,68,0.4);color:#ef4444;margin-bottom:14px;font-size:13px;font-weight:600;'
			}, [
				'检测到上游网络网段同为 192.168.0.0/24，与本机 LAN 管理网段 (192.168.0.1/24) 冲突，已自动停用上游默认路由。如需接入该网络，请先在「网络 → 接口 → LAN」中修改本机局域网网段。'
			]) : E('span', {}, []),
			E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(220px, 1fr));gap:12px;' },
				items.map(function(kv) {
					return E('div', { 'style': 'padding:10px 12px;border-radius:10px;border:1px solid rgba(148,163,184,0.18);' }, [
						E('div', { 'style': 'font-size:12px;opacity:0.7;margin-bottom:4px;' }, [ kv[0] ]),
						E('div', { 'style': 'font-size:14px;font-weight:700;word-break:break-all;' }, [ kv[1] ])
					]);
				})
			)
		]);
	},

	renderSavedList: function(saved, currentSsid, currentEnabled) {
		var self = this;
		if (!saved || !saved.length) {
			return E('div', { 'style': 'font-size:13px;opacity:0.7;padding:8px 0;' }, [ '暂无已保存的上游无线网络，首次连接成功后将自动保存至此。' ]);
		}
		return E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(250px, 1fr));gap:10px;' },
			saved.map(function(it) {
				var isCur = (currentEnabled && it.ssid === currentSsid);
				return E('div', {
					'style': 'display:flex;justify-content:space-between;align-items:center;gap:8px;padding:10px 14px;border-radius:10px;border:1px solid ' + (isCur ? 'rgba(59,130,246,0.5)' : 'rgba(148,163,184,0.22)') + ';'
				}, [
					E('div', {}, [
						E('div', { 'style': 'font-weight:700;font-size:14px;' }, [ it.ssid ]),
						E('div', { 'style': 'font-size:12px;opacity:0.72;' }, [ encLabel(it.encryption) + (it.bssid ? (' · 锁 ' + it.bssid) : '') ])
					]),
					E('div', { 'style': 'display:flex;gap:6px;' }, [
						E('button', {
							'class': 'btn cbi-button cbi-button-action',
							'click': ui.createHandlerFn(self, 'handleQuickConnectSaved', it)
						}, [ isCur ? '重连' : '连接' ]),
						E('button', {
							'class': 'btn cbi-button cbi-button-remove',
							'click': ui.createHandlerFn(self, 'handleForgetSaved', it.ssid)
						}, [ '删除' ])
					])
				]);
			})
		);
	},

	handleToggle: function(enable) {
		var self = this;
		return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'repeater-toggle', enable ? '1' : '0', '--bg' ]).then(function(res) {
			var d = {};
			try { d = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
			if (!res || res.code || d.ok !== true) throw Error(d.error || '中继配置未生效');
			if (self.statusWrap) dom.content(self.statusWrap, self.renderStatusHero(d));
			if (self.savedWrap && d.repeater) dom.content(self.savedWrap, self.renderSavedList(d.repeater.saved, d.repeater.ssid, d.repeater.enabled));
			toastInfo(enable ? '已启用 Wi-Fi 无线中继！正在后台关联上级网络…' : '正在后台关闭 Wi-Fi 中继并恢复双频热点…');
		}).catch(function(err) {
			ui.addNotification(null, E('p', '操作失败：' + (err && err.message ? err.message : err)), 'danger');
		});
	},

	handleQuickConnectSaved: function(it) {
		document.getElementById('u60-rep-ssid').value = it.ssid || '';
		document.getElementById('u60-rep-bssid').value = it.bssid || '';
		document.getElementById('u60-rep-enc').value = it.encryption || 'sae-mixed';
		document.getElementById('u60-rep-key').value = it.key || '';
		return this.handleConnectApply();
	},

	handleForgetSaved: function(ssid) {
		var self = this;
		return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'repeater-forget', ssid ]).then(function(res) {
			var d = {};
			try { d = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
			if (self.savedWrap && d.saved) {
				dom.content(self.savedWrap, self.renderSavedList(d.saved, '', false));
			}
		});
	},

	handleScan: function() {
		var self = this;
		dom.content(self.scanWrap, E('p', { 'class': 'spinning' }, [ '正在扫描周边 2.4 GHz / 5 GHz / 6 GHz 无线网络…' ]));
		return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'scan' ]).then(function(res) {
			var d = {};
			try { d = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
			var nets = d.networks || [];
			if (!nets.length) {
				dom.content(self.scanWrap, E('p', { 'style': 'opacity:0.75;' }, [ '未扫描到周边 Wi-Fi 信号，请再试一次。' ]));
				return;
			}
			var rows = nets.map(function(n) {
				var bCol = n.band === '6G' ? '#8b5cf6' : (n.band === '5G' ? '#0ea5e9' : '#10b981');
				return E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td', 'style': 'font-weight:700;' }, [
						n.ssid,
						n.saved ? E('span', { 'style': 'margin-left:6px;padding:1px 6px;border-radius:6px;font-size:11px;background:rgba(59,130,246,0.18);color:#3b82f6;' }, [ '已保存' ]) : ''
					]),
					E('td', { 'class': 'td' }, [
						E('span', { 'style': 'padding:2px 8px;border-radius:999px;font-size:11px;font-weight:700;color:#fff;background:' + bCol }, [ n.band ]),
						' CH ' + n.channel
					]),
					E('td', { 'class': 'td', 'style': 'font-family:monospace;font-weight:700;color:' + sigColor(n.signal_dbm) }, [
						n.signal_dbm + ' dBm (' + n.quality + '%)'
					]),
					E('td', { 'class': 'td', 'style': 'font-size:12px;' }, [ encLabel(n.encryption) ]),
					E('td', { 'class': 'td', 'style': 'text-align:right;' }, [
						E('button', {
							'class': 'btn cbi-button cbi-button-action',
							'click': function() {
								document.getElementById('u60-rep-ssid').value = n.ssid;
								document.getElementById('u60-rep-enc').value = ([ 'none', 'psk2', 'sae', 'sae-mixed' ].indexOf(n.encryption) >= 0) ? n.encryption : 'sae-mixed';
								var lockBssid = document.getElementById('u60-rep-lock-bssid');
								document.getElementById('u60-rep-bssid').value = (lockBssid && lockBssid.checked) ? n.bssid : '';
								var keyEl = document.getElementById('u60-rep-key');
								if (n.encryption === 'none') keyEl.value = '';
								else keyEl.focus();
								document.getElementById('u60-rep-form-card').scrollIntoView({ behavior: 'smooth', block: 'center' });
							}
						}, [ '选择此网络' ])
					])
				]);
			});

			dom.content(self.scanWrap, E('table', { 'class': 'table cbi-section-table' }, [
				E('tr', { 'class': 'tr table-titles' }, [
					E('th', { 'class': 'th' }, [ 'Wi-Fi 名称 (SSID)' ]),
					E('th', { 'class': 'th' }, [ '频段 / 信道' ]),
					E('th', { 'class': 'th' }, [ '信号强度' ]),
					E('th', { 'class': 'th' }, [ '加密方式' ]),
					E('th', { 'class': 'th', 'style': 'text-align:right;' }, [ '操作' ])
				])
			].concat(rows)));
		}).catch(function(err) {
			dom.content(self.scanWrap, E('p', { 'style': 'color:#ef4444;' }, [ '扫描出错：' + (err && err.message ? err.message : err) ]));
		});
	},

	handleConnectApply: function() {
		var self = this;
		var ssid = (document.getElementById('u60-rep-ssid').value || '').trim();
		var enc  = document.getElementById('u60-rep-enc').value;
		var key  = document.getElementById('u60-rep-key').value || '';
		var bssid = (document.getElementById('u60-rep-bssid').value || '').trim();
		var apBand = document.getElementById('u60-rep-apband').value;
		var dns = (document.getElementById('u60-rep-dns').value || '').trim();

		if (!ssid) {
			ui.addNotification(null, E('p', '请先扫描选择或输入要中继的上级 Wi-Fi 名称 (SSID)！'), 'warning');
			return;
		}
		if (enc !== 'none' && key.length > 0 && key.length < 8) {
			ui.addNotification(null, E('p', 'Wi-Fi 密码长度至少为 8 位字符！'), 'warning');
			return;
		}

		var payload = {
			enabled: true,
			ssid: ssid,
			bssid: bssid,
			encryption: enc,
			key: key,
			use_saved: (key.length === 0 && enc !== 'none'),
			ap_band: apBand,
			metric: 5,
			custom_dns: dns
		};

		return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'repeater-set', JSON.stringify(payload), '--bg' ]).then(function(res) {
			var d = {};
			try { d = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
			if (!res || res.code || d.ok !== true) throw Error(d.error || '中继配置未生效');
			if (self.statusWrap) dom.content(self.statusWrap, self.renderStatusHero(d));
			if (self.savedWrap && d.repeater) dom.content(self.savedWrap, self.renderSavedList(d.repeater.saved, d.repeater.ssid, d.repeater.enabled));
			toastInfo('已启动对「' + ssid + '」的无线中继！正在后台连接并获取 IP…');
		}).catch(function(err) {
			ui.addNotification(null, E('p', '中继配置失败：' + (err && err.message ? err.message : err)), 'danger');
		});
	},

	render: function(data) {
		var self = this;
		var rep = (data && data.repeater) || {};

		this.statusWrap = E('div', {}, [ this.renderStatusHero(data) ]);
		this.scanWrap   = E('div', { 'style': 'margin-top:12px;' }, [
			E('p', { 'style': 'font-size:13px;opacity:0.72;margin:0;' }, [ '点击上方「扫描周边 Wi-Fi」即可列出附近所有 2.4G / 5G / 6G 网络并一键填入。' ])
		]);
		this.savedWrap  = E('div', {}, [ this.renderSavedList(rep.saved || [], rep.ssid, rep.enabled) ]);

		var repTick = 0;
		poll.add(function() {
			repTick++;
			if (repTick % 15 === 0) {
				return fs.exec('/usr/sbin/u60-wifi-mgr', [ 'status' ]).then(function(res) {
					try {
						var d = JSON.parse((res && res.stdout) || '{}');
						if (self.statusWrap && d && d.ok) dom.content(self.statusWrap, self.renderStatusHero(d));
					} catch (e) {}
				});
			}
			return L.resolveDefault(fs.read('/tmp/u60-state.json'), '{}').then(function(raw) {
				try {
					var st = JSON.parse(raw || '{}');
					var d = st && st.wifi;
					if (self.statusWrap && d && d.ok) dom.content(self.statusWrap, self.renderStatusHero(d));
				} catch (e) {}
			});
		}, 2);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, [ '无线中继 (WISP)' ]),
			E('div', { 'class': 'cbi-map-descr', 'style': 'margin-bottom:14px;' }, [
				'基于 FastConnect 7800 (WCN7851) 双 MAC 并发架构：通过 wlan0 连接上游无线网络作为广域网出口（支持 2.4 GHz / 5 GHz / 6 GHz 与 WPA2 / WPA3），同时通过 wlan2 提供本机无线热点；上游连接中断时自动回退至蜂窝数据网络。'
			]),

			this.statusWrap,

			/* Scanner Card */
			E('div', { 'class': 'cbi-section', 'style': 'padding:18px;border-radius:12px;' }, [
				E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;' }, [
					E('h3', { 'style': 'margin:0;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ '扫描周边无线网络' ]),
					E('div', { 'style': 'display:flex;align-items:center;gap:14px;' }, [
						E('label', { 'style': 'font-size:12px;display:inline-flex;align-items:center;gap:6px;cursor:pointer;' }, [
							E('input', { 'id': 'u60-rep-lock-bssid', 'type': 'checkbox', 'style': 'width:15px;height:15px;min-height:0;margin:0;padding:0;position:static;top:auto;right:auto;' }),
							'选择时锁定目标节点 BSSID'
						]),
						E('button', {
							'class': 'btn cbi-button cbi-button-action',
							'click': ui.createHandlerFn(self, 'handleScan')
						}, [ '扫描周边网络' ])
					])
				]),
				this.scanWrap
			]),

			/* Connection Config Card */
			E('div', { 'id': 'u60-rep-form-card', 'class': 'cbi-section', 'style': 'padding:18px;border-radius:12px;' }, [
				E('h3', { 'style': 'margin-top:0;margin-bottom:14px;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ '连接参数与本机热点频段' ]),
				E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(210px, 1fr));gap:14px;' }, [
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:600;margin-bottom:4px;' }, [ '上游无线名称 (SSID)' ]),
						E('input', { 'id': 'u60-rep-ssid', 'type': 'text', 'class': 'cbi-input-text', 'style': 'width:100%;', 'placeholder': '输入或从上方扫描选择', 'value': rep.cfg_ssid || '' })
					]),
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:600;margin-bottom:4px;' }, [ '上游无线密码' ]),
						E('div', { 'style': 'display:flex;gap:6px;' }, [
							E('input', { 'id': 'u60-rep-key', 'type': 'password', 'class': 'cbi-input-text', 'style': 'width:100%;font-family:monospace;', 'placeholder': '开放网络可留空', 'value': rep.key || '' }),
							E('button', {
								'class': 'btn cbi-button',
								'type': 'button',
								'click': function(ev) {
									var inp = document.getElementById('u60-rep-key');
									inp.type = (inp.type === 'password') ? 'text' : 'password';
									ev.target.textContent = (inp.type === 'password') ? '显示' : '隐藏';
								}
							}, [ '显示' ])
						])
					]),
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:600;margin-bottom:4px;' }, [ '加密认证方式' ]),
						E('select', { 'id': 'u60-rep-enc', 'class': 'cbi-input-select', 'style': 'width:100%;' }, [
							E('option', { 'value': 'sae-mixed', 'selected': (!rep.encryption || rep.encryption === 'sae-mixed') ? '' : null }, [ 'WPA2 / WPA3 自动协商' ]),
							E('option', { 'value': 'psk2', 'selected': rep.encryption === 'psk2' ? '' : null }, [ '仅 WPA2-PSK' ]),
							E('option', { 'value': 'sae', 'selected': rep.encryption === 'sae' ? '' : null }, [ '仅 WPA3-SAE（含 6 GHz 上游）' ]),
							E('option', { 'value': 'none', 'selected': rep.encryption === 'none' ? '' : null }, [ '不加密 (开放网络)' ])
						])
					]),
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:600;margin-bottom:4px;' }, [ '本机并发热点频段 (wlan2)' ]),
						E('select', { 'id': 'u60-rep-apband', 'class': 'cbi-input-select', 'style': 'width:100%;' }, [
							E('option', { 'value': '5g', 'selected': (!rep.ap_band || rep.ap_band === '5g') ? '' : null }, [ '5 GHz 频段（推荐）' ]),
							E('option', { 'value': '2g', 'selected': rep.ap_band === '2g' ? '' : null }, [ '2.4 GHz 频段' ]),
							E('option', { 'value': '6g', 'selected': rep.ap_band === '6g' ? '' : null }, [ '6 GHz 频段 (320 MHz)' ])
						])
					]),
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:600;margin-bottom:4px;' }, [ '指定上游 BSSID（选填，留空自动漫游）' ]),
						E('input', { 'id': 'u60-rep-bssid', 'type': 'text', 'class': 'cbi-input-text', 'style': 'width:100%;font-family:monospace;', 'placeholder': '例如 aa:bb:cc:dd:ee:ff', 'value': rep.cfg_bssid || '' })
					]),
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:600;margin-bottom:4px;' }, [ '自定义上游 DNS（选填，留空跟随 DHCP）' ]),
						E('input', { 'id': 'u60-rep-dns', 'type': 'text', 'class': 'cbi-input-text', 'style': 'width:100%;font-family:monospace;', 'placeholder': '例如 223.5.5.5 119.29.29.29', 'value': rep.custom_dns || '' })
					])
				]),
				E('div', { 'style': 'margin-top:16px;display:flex;justify-content:flex-end;gap:10px;' }, [
					E('button', {
						'class': 'btn cbi-button cbi-button-apply',
						'click': ui.createHandlerFn(self, 'handleConnectApply')
					}, [ '保存并启用无线中继' ])
				])
			]),

			/* Saved Profiles Card */
			E('div', { 'class': 'cbi-section', 'style': 'padding:18px;border-radius:12px;' }, [
				E('h3', { 'style': 'margin-top:0;margin-bottom:12px;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ '已保存的上游网络' ]),
				this.savedWrap
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
