'use strict';
'require view';
'require dom';
'require fs';
'require ui';

var UPD = '/usr/sbin/u60-update';

function parseKV(txt) {
	var out = {};
	String(txt || '').split('\n').forEach(function(line) {
		var i = line.indexOf('=');
		if (i <= 0)
			return;
		out[line.substring(0, i)] = line.substring(i + 1);
	});
	return out;
}

function fmtSize(n) {
	n = Number(n) || 0;
	if (n <= 0)
		return '未知';
	if (n < 1024)
		return n + ' B';
	if (n < 1048576)
		return (n / 1024).toFixed(0) + ' KB';
	if (n < 1073741824)
		return (n / 1048576).toFixed(1) + ' MB';
	return (n / 1073741824).toFixed(2) + ' GB';
}

function fmtTime(s) {
	if (!s)
		return '--';
	return String(s).replace('T', ' ').replace('Z', ' UTC');
}

function shortSha(s) {
	return s ? String(s).substring(0, 16) + '…' : '--';
}

function bar(value, max) {
	var pct = Math.max(0, Math.min(100, Math.round((Number(value) || 0) * 100 / (Number(max) || 100))));
	return E('div', {
		'style': 'background:rgba(127,127,127,.22);border-radius:6px;height:10px;overflow:hidden;margin:6px 0;'
	}, [
		E('div', {
			'style': 'height:100%;width:' + pct + '%;background:linear-gradient(90deg,#2563eb,#22c55e);transition:width .3s;'
		})
	]);
}

function row(label, value) {
	return E('tr', { 'class': 'tr' }, [
		E('td', { 'class': 'td', 'style': 'width:34%;white-space:nowrap;' }, label),
		E('td', { 'class': 'td' }, value || '--')
	]);
}

var STAGE_TEXT = {
	queued: '排队中',
	download: '下载安装包',
	verify: '校验安装包',
	installer: '下载安装脚本',
	install: '执行保配置升级',
	reboot: '等待重启'
};

return view.extend({
	load: function() {
		return Promise.all([
			L.resolveDefault(fs.exec(UPD, [ 'status' ]), { stdout: '' }),
			L.resolveDefault(fs.exec(UPD, [ 'notes' ]), { stdout: '' })
		]).then(function(res) {
			return {
				status: parseKV(res[0] && res[0].stdout),
				notes: (res[1] && res[1].stdout) || ''
			};
		});
	},

	callUpd: function(args) {
		return fs.exec(UPD, args).then(function(res) {
			if (res && res.code != 0)
				throw new Error(((res.stderr || '') + (res.stdout || '')).trim() || ('命令退出码 ' + res.code));
			return parseKV(res && res.stdout);
		});
	},

	reload: function() {
		var self = this;
		return self.callUpd([ 'status' ]).then(function(st) {
			self.state = st;
			return L.resolveDefault(fs.exec(UPD, [ 'notes' ]), { stdout: '' });
		}).then(function(res) {
			self.notes = (res && res.stdout) || '';
			self.renderLive();
			return self.fillLog().then(function() {
				return self.schedulePoll();
			});
		}).catch(function(err) {
			ui.addNotification(null, E('p', {}, _('读取更新状态失败：') + (err.message || err)), 'danger');
		});
	},

	fillLog: function() {
		return L.resolveDefault(fs.exec(UPD, [ 'log', '200' ]), { stdout: '' }).then(function(res) {
			var el = document.getElementById('u60upd-log');
			if (el)
				el.textContent = ((res && res.stdout) || '').trim() || _('（暂无日志）');
		});
	},

	schedulePoll: function() {
		var self = this;
		if (self.timer)
			window.clearTimeout(self.timer);
		if (!self.state || self.state.job_state != 'running')
			return;
		self.timer = window.setTimeout(function() { self.reload(); }, 2500);
	},

	handleCheck: function(ev) {
		var self = this;
		var btn = ev.currentTarget;
		var orig = btn.textContent;

		btn.disabled = true;
		btn.textContent = _('正在检查…');
		return self.callUpd([ 'check' ]).then(function() {
			btn.disabled = false;
			btn.textContent = orig;
			return self.reload();
		}).catch(function(err) {
			btn.disabled = false;
			btn.textContent = orig;
			// 传输层失败时，检查可能已在设备侧完成，先回读状态再决定是否报错
			return self.reload().then(function() {
				if (!self.state || !self.state.checked_at)
					ui.addNotification(null, E('p', {}, _('检查更新失败：') + (err.message || err)), 'danger');
			});
		});
	},

	handleSaveUrl: function(ev) {
		var self = this;
		var input = document.getElementById('u60upd-url');
		var url = input ? input.value.trim() : '';

		if (!url) {
			ui.addNotification(null, E('p', {}, _('更新源地址不能为空')), 'warning');
			return;
		}
		return self.callUpd([ 'set-url', url ]).then(function() {
			ui.addNotification(null, E('p', {}, _('更新源已保存：') + url), 'info');
			return self.reload();
		}).catch(function(err) {
			ui.addNotification(null, E('p', {}, _('保存更新源失败：') + (err.message || err)), 'danger');
		});
	},

	handleStart: function(ev) {
		var self = this;
		var btn = ev.currentTarget;

		btn.disabled = true;
		return self.callUpd([ 'start' ]).then(function() {
			ui.hideModal();
			ui.addNotification(null, E('p', {}, _('更新已开始：下载 → 校验 → 保配置升级。请勿断电。')), 'info');
			return self.reload();
		}).catch(function(err) {
			btn.disabled = false;
			ui.hideModal();
			ui.addNotification(null, E('p', {}, _('无法开始更新：') + (err.message || err)), 'danger');
		});
	},

	handleCancel: function(ev) {
		var self = this;
		var btn = ev.currentTarget;

		btn.disabled = true;
		return self.callUpd([ 'cancel' ]).then(function() {
			ui.addNotification(null, E('p', {}, _('已请求取消更新任务')), 'info');
			return self.reload();
		}).catch(function(err) {
			btn.disabled = false;
			ui.addNotification(null, E('p', {}, _('取消失败：') + (err.message || err)), 'danger');
		});
	},

	handleConfirm: function(ev) {
		var self = this;
		var st = self.state || {};
		var notes = (self.notes || '').trim();

		ui.showModal(_('确认在线更新'), [
			E('p', {}, [
				_('将把系统从 '), E('strong', {}, st.current_version || '--'),
				_(' 升级到 '), E('strong', {}, st.latest_version || '--'), '。'
			]),
			E('ul', {}, [
				E('li', {}, _('只替换 /data/openwrt-custom 下的 Mwrt 根文件系统与 B 槽签名内核')),
				E('li', {}, _('A 槽原厂系统、基带与签名引导分区不会被改动')),
				E('li', {}, _('现有配置、密码与 SSH 主机密钥保留')),
				E('li', {}, _('升级后首次启动失败会自动回滚到当前版本')),
				E('li', {}, _('过程中请勿断电；完成后需要手动重启'))
			]),
			notes ? E('details', {}, [
				E('summary', {}, _('本次更新说明')),
				E('pre', { 'style': 'white-space:pre-wrap;max-height:240px;overflow:auto;' }, notes)
			]) : '',
			E('div', { 'class': 'right' }, [
				E('button', { 'class': 'btn', 'click': ui.hideModal }, _('取消')),
				' ',
				E('button', {
					'class': 'cbi-button cbi-button-action important',
					'click': ui.createHandlerFn(self, 'handleStart')
				}, _('开始更新'))
			])
		]);
	},

	renderJob: function(st) {
		var state = st.job_state || 'idle';

		if (state == 'idle' || state == 'cancelled')
			return E('div', {});

		var stageText = STAGE_TEXT[st.job_stage] || st.job_stage || '--';
		var pct = Math.max(0, Math.min(100, Number(st.job_progress) || 0));
		var nodes = [
			E('h3', {}, _('更新任务')),
			E('p', {}, [
				E('strong', {}, stageText), ' ',
				E('span', { 'style': 'opacity:.7' }, pct + '% · ' + (st.job_package || ''))
			]),
			bar(pct, 100)
		];

		if (state == 'running') {
			nodes.push(E('div', { 'class': 'cbi-page-actions' }, [
				E('button', {
					'class': 'cbi-button cbi-button-reset',
					'click': ui.createHandlerFn(this, 'handleCancel')
				}, _('取消更新'))
			]));
		}
		else if (state == 'done') {
			nodes.push(E('p', { 'class': 'alert-message success' }, _('升级已完成并已切换到新版本，重启后生效。')));
			nodes.push(E('div', { 'class': 'cbi-page-actions' }, [
				E('a', {
					'class': 'cbi-button cbi-button-action important',
					'href': L.url('admin/system/reboot')
				}, _('重启以完成升级'))
			]));
		}
		else if (state == 'failed' || state == 'stale') {
			nodes.push(E('p', { 'class': 'alert-message danger' }, [
				_('更新失败：'), st.job_error || _('未知错误'), _('（系统仍运行当前版本）')
			]));
		}

		nodes.push(E('details', {}, [
			E('summary', {}, _('升级日志')),
			E('pre', {
				'id': 'u60upd-log',
				'style': 'white-space:pre-wrap;max-height:260px;overflow:auto;font-size:12px;'
			}, '')
		]));

		return E('div', { 'class': 'cbi-section' }, nodes);
	},

	renderLive: function() {
		var self = this;
		var st = self.state || {};
		var avail = (st.update_available == '1');
		var nodes = [];

		// 更新源
		nodes.push(E('div', { 'class': 'cbi-section' }, [
			E('h3', {}, _('更新源')),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('清单地址')),
				E('div', { 'class': 'cbi-value-field' }, [
					E('input', {
						'id': 'u60upd-url',
						'type': 'text',
						'style': 'width:100%;',
						'value': st.manifest_url || '',
						'placeholder': 'https://mwrt.me/update/u60pro/manifest.json'
					}),
					E('div', { 'class': 'cbi-value-description' },
						_('更新清单（manifest.json）地址，支持 http/https。')),
					E('div', { 'class': 'cbi-page-actions' }, [
						E('button', { 'class': 'cbi-button', 'click': ui.createHandlerFn(self, 'handleSaveUrl') }, _('保存')),
						' ',
						E('button', { 'class': 'cbi-button cbi-button-action', 'click': ui.createHandlerFn(self, 'handleCheck') }, _('检查更新'))
					])
				])
			])
		]));

		// 版本比对结果
		var rows = [
			row(_('当前版本'), E('strong', {}, st.current_version || '--')),
			row(_('最新版本'), st.latest_version ? E('strong', {}, st.latest_version) : '--'),
			row(_('最近检查'), fmtTime(st.checked_at))
		];
		if (st.released)
			rows.push(row(_('发布日期'), st.released));
		if (st.error)
			rows.push(row(_('检查结果'), E('span', { 'style': 'color:#dc2626;' }, st.error)));
		else if (avail)
			rows.push(row(_('检查结果'), E('span', { 'style': 'color:#16a34a;font-weight:600;' }, _('发现新版本'))));
		else if (st.latest_version)
			rows.push(row(_('检查结果'), _('当前已是最新版本')));

		var card = [
			E('h3', {}, _('版本状态')),
			E('table', { 'class': 'table' }, [ E('tbody', {}, rows) ])
		];

		if (avail && st.job_state != 'done' && st.job_state != 'running') {
			var notes = (self.notes || '').trim();
			card.push(E('div', { 'style': 'margin-top:12px;' }, [
				E('p', {}, [
					_('安装包 '), E('code', {}, fmtSize(st.pkg_size)), ' · ',
					_('SHA-256 '), E('code', {}, shortSha(st.pkg_sha256))
				]),
				notes ? E('details', { 'open': '' }, [
					E('summary', {}, _('更新说明')),
					E('pre', { 'style': 'white-space:pre-wrap;max-height:220px;overflow:auto;' }, notes)
				]) : '',
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'class': 'cbi-button cbi-button-action important',
						'click': ui.createHandlerFn(self, 'handleConfirm')
					}, _('立即更新到 ') + st.latest_version)
				])
			]));
		}

		nodes.push(E('div', { 'class': 'cbi-section' }, card));
		nodes.push(self.renderJob(st));

		// 首次渲染时创建容器，之后原地更新
		if (!self.liveEl) {
			self.liveEl = E('div', {});
		}
		dom.content(self.liveEl, nodes);
		return self.liveEl;
	},

	render: function(data) {
		var self = this;

		self.state = data.status || {};
		self.notes = data.notes || '';

		var live = self.renderLive();

		// render() 返回后节点才插入 DOM，延到下一拍再填日志
		window.setTimeout(function() { self.fillLog(); }, 0);
		self.schedulePoll();

		return E('div', {}, [
			E('h2', {}, _('在线更新')),
			E('p', { 'class': 'cbi-section-descr' },
				_('从更新源获取 Mwrt 系统更新包，校验 SHA-256 后执行保配置升级。只替换 /data/openwrt-custom 下的根文件系统与 B 槽签名内核，A 槽原厂系统与基带分区不受影响；升级后首次启动失败会自动回滚。')),
			live,
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('安全说明')),
				E('ul', {}, [
					E('li', {}, _('安装包与安装脚本的 SHA-256 均取自更新清单，任一不符立即中止，不写入任何分区。')),
					E('li', {}, _('升级沿用 u60-install.sh 的原子切换：新版本写入独立版本目录，成功后才切换 current 链接。')),
					E('li', {}, _('失败回滚由 rollback_on_fail 与 90 秒启动看门狗完成，A 槽原厂系统始终可用。')),
					E('li', {}, _('Web 端通用 sysupgrade 刷机仍然禁用，本页不会改动签名引导分区。'))
				])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
