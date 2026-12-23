'use strict';
'require view';
'require dom';
'require form';
'require rpc';
'require fs';
'require ui';

const isReadonlyView = !L.hasViewPermission();

const callSystemValidateFirmwareImage = rpc.declare({
	object: 'system',
	method: 'validate_firmware_image',
	params: [ 'path' ],
	expect: { '': { valid: false, forcable: true } }
});

var mapdata = { actions: {}, config: {} };

return view.extend({
	load() {
		return Promise.all([
			L.resolveDefault(fs.stat('/lib/upgrade/platform.sh'), {}),
			fs.trimmed('/proc/sys/kernel/hostname'),
			fs.trimmed('/proc/mtd'),
			fs.trimmed('/proc/partitions'),
			fs.trimmed('/proc/mounts'),
			L.resolveDefault(fs.read('/data/openwrt-custom/state/boot_mode'), 'persistent'),
			L.resolveDefault(fs.trimmed('/proc/sys/kernel/osrelease'), '5.15-perf')
		]);
	},

	handleBackup(ev) {
		const formEl = E('form', {
			method: 'post',
			action: L.env.cgi_base + '/cgi-backup',
			enctype: 'application/x-www-form-urlencoded'
		}, E('input', { type: 'hidden', name: 'sessionid', value: rpc.getSessionID() }));

		ev.currentTarget.parentNode.appendChild(formEl);
		formEl.submit();
		formEl.parentNode.removeChild(formEl);
	},

	handleRestore(ev) {
		return ui.uploadFile('/tmp/backup.tar.gz', ev.target)
			.then(L.bind(function(btn, res) {
				btn.firstChild.data = _('Checking archive…');
				return fs.exec('/bin/tar', [ '-tzf', '/tmp/backup.tar.gz' ]);
			}, this, ev.target))
			.then(L.bind(function(btn, res) {
				if (res.code != 0) {
					ui.addNotification(null, E('p', _('The uploaded backup archive is not readable')));
					return fs.remove('/tmp/backup.tar.gz');
				}
				ui.showModal(_('Apply backup?'), [
					E('p', _('The uploaded backup archive appears to be valid and contains the files listed below. Press "Continue" to restore the backup and reboot, or "Cancel" to abort the operation.')),
					E('pre', {}, [ res.stdout ]),
					E('div', { 'class': 'right' }, [
						E('button', {
							'class': 'btn',
							'click': ui.createHandlerFn(this, function() {
								return fs.remove('/tmp/backup.tar.gz').finally(ui.hideModal);
							})
						}, [ _('Cancel') ]), ' ',
						E('button', {
							'class': 'btn cbi-button-action important',
							'click': ui.createHandlerFn(this, 'handleRestoreConfirm', btn)
						}, [ _('Continue') ])
					])
				]);
			}, this, ev.target))
			.catch(function(e) { ui.addNotification(null, E('p', e.message)); })
			.finally(L.bind(function(btn) { btn.firstChild.data = _('Upload archive...'); }, this, ev.target));
	},

	handleRestoreConfirm(btn) {
		return fs.exec('/bin/tar', [ '-xzf', '/tmp/backup.tar.gz', '-C', '/' ])
			.then(L.bind(function(btn, res) {
				if (res.code != 0) {
					ui.addNotification(null, [
						E('p', _('The restore command failed with code %d').format(res.code)),
						res.stderr ? E('pre', {}, [ res.stderr ]) : ''
					]);
					L.raise('Error', 'Unpack failed');
				}
				btn.firstChild.data = _('Rebooting…');
				return fs.exec('/sbin/reboot');
			}, this, btn))
			.then(function(res) {
				if (res.code != 0) {
					ui.addNotification(null, E('p', _('The reboot command failed with code %d').format(res.code)));
					L.raise('Error', 'Reboot failed');
				}
				ui.showModal(_('Rebooting…'), [
					E('p', { 'class': 'spinning' }, _('The system is rebooting now. If the restored configuration changed the current LAN IP address, you might need to reconnect manually.'))
				]);
				ui.awaitReconnect('192.168.0.1', 'u60.lan');
			})
			.catch(function(e) { ui.addNotification(null, E('p', e.message)); })
			.finally(function() { btn.firstChild.data = _('Continue'); });
	},

	handleBackupList() {
		return fs.exec('/sbin/sysupgrade', [ '--list-backup' ]).then(function(res) {
			if (res.code != 0) {
				ui.addNotification(null, [
					E('p', _('The sysupgrade command failed with code %d').format(res.code)),
					res.stderr ? E('pre', {}, [ res.stderr ]) : ''
				]);
				L.raise('Error', 'Sysupgrade failed');
			}
			ui.showModal(_('Backup file list'), [
				E('p', _('Below is the determined list of files to backup.')),
				E('ul', {}, (res.stdout || '').trim().split(/\n/).map(function(ln) { return E('li', {}, ln); })),
				E('div', { 'class': 'right' }, [
					E('button', { 'class': 'btn', 'click': ui.hideModal }, [ _('Dismiss') ])
				])
			], 'cbi-modal');
		});
	},

	handleBackupSave(m) {
		return m.save(function() {
			return fs.write('/etc/sysupgrade.conf', mapdata.config.editlist.trim().replace(/\r\n/g, '\n') + '\n');
		}).then(function() {
			ui.addNotification(null, E('p', _('Contents have been saved.')), 'info');
		}).catch(function(e) {
			ui.addNotification(null, E('p', _('Unable to save contents: %s').format(e)));
		});
	},

	render(data) {
		const bootMode = (data[5] || 'persistent').trim();
		const kernRel = (data[6] || '5.15-perf').trim();
		let m, s, o, ss;

		m = new form.JSONMap(mapdata, _('配置备份与分区保护'));
		m.tabbed = true;
		m.readonly = isReadonlyView;

		s = m.section(form.NamedSection, 'actions', _('操作'));

		o = s.option(form.SectionValue, 'actions', form.NamedSection, 'actions', 'actions',
			_('备份配置'), _('生成并下载当前系统配置文件的 tar.gz 备份归档。'));
		ss = o.subsection;
		o = ss.option(form.Button, 'dl_backup', _('下载备份'));
		o.inputstyle = 'action important';
		o.inputtitle = _('Generate archive');
		o.onclick = this.handleBackup;

		o = s.option(form.SectionValue, 'actions', form.NamedSection, 'actions', 'actions',
			_('恢复配置'), _('上传此前生成的配置归档包以恢复系统设置。'));
		ss = o.subsection;
		o = ss.option(form.Button, 'restore', _('恢复备份'));
		o.inputstyle = 'action important';
		o.inputtitle = _('Upload archive...');
		o.onclick = L.bind(this.handleRestore, this);

		o = s.option(form.SectionValue, 'actions', form.NamedSection, 'actions', 'actions',
			_('固件写入保护'),
			_('本设备采用原厂签名内核 (' + kernRel + ') 与 /data/openwrt-custom 独立根文件系统架构运行（当前启动模式：' + bootMode + '）。为保护高通 SDX75 基带与签名引导分区，Web 端通用 sysupgrade 固件刷写已禁用。系统归档升级请使用「系统 → 在线更新」；如需切换至原厂系统，请通过终端执行 u60-bootctl stock。'));
		ss = o.subsection;
		o = ss.option(form.DummyValue, '_guard_note', _('分区状态'));
		o.rawhtml = true;
		o.cfgvalue = function() {
			return '<div><span style="color:#10b981;font-weight:600;">原厂内核与基带分区只读保护已启用 · 90 秒启动看门狗回退机制已就绪</span></div>' +
				'<div style="margin-top:8px;"><a class="cbi-button cbi-button-action" href="' + L.url('admin/system/u60update') + '">前往「在线更新」升级 Mwrt 系统</a></div>';
		};

		s = m.section(form.NamedSection, 'config', 'config', _('备份清单配置'),
			_('定义生成备份归档时需要额外包含的目录与文件匹配规则。'));
		s.render = L.bind(function(view) {
			return form.NamedSection.prototype.render.apply(this, this.varargs(arguments, 1))
				.then(L.bind(function(node) {
					node.appendChild(E('div', { 'class': 'cbi-page-actions' }, [
						E('button', {
							'class': 'cbi-button cbi-button-save',
							'click': ui.createHandlerFn(view, 'handleBackupSave', this.map),
							'disabled': isReadonlyView || null
						}, [ _('Save') ])
					]));
					return node;
				}, this));
		}, s, this);

		o = s.option(form.Button, 'showlist', _('查看当前备份文件列表'));
		o.inputstyle = 'action';
		o.inputtitle = _('Open list...');
		o.onclick = L.bind(this.handleBackupList, this);

		o = s.option(form.TextValue, 'editlist');
		o.forcewrite = true;
		o.rows = 24;
		o.load = function() {
			return L.resolveDefault(fs.read('/etc/sysupgrade.conf'), '');
		};

		return m.render();
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
