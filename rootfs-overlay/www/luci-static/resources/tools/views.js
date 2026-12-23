'use strict';
'require poll';
'require rpc';
'require uci';
'require fs';
'require ui';
'require view';

const callLogRead = rpc.declare({
	object: 'log',
	method: 'read',
	params: ['lines', 'stream', 'oneshot'],
	expect: { log: [] }
});

const ZTE_ROUTINE_POWER_RE = /\bpower zte_power: bat:\[/;

var CBILogreadBox = function(logtag, name) {
	return L.view.extend({
		logFacilityFilter: 'any',
		invertLogFacilitySearch: false,
		logSeverityFilter: 'any',
		invertLogSeveritySearch: false,
		logTextFilter: '',
		invertLogTextSearch: false,
		hideZteRoutine: true,
		logTagFilter: logtag ? logtag : '',
		logName: name ? name : _('System Log'),
		fetchMaxRows: 1000,

		facilities: [
			['any', 'any', _('Any')],
			['0', 'kern', _('Kernel')],
			['1', 'user', _('User')],
			['2', 'mail', _('Mail')],
			['3', 'daemon', _('Daemon')],
			['4', 'auth', _('Auth')],
			['5', 'syslog', _('Syslog')],
			['6', 'lpr', _('LPR')],
			['7', 'news', _('News')],
			['8', 'uucp', _('UUCP')],
			['9', 'cron', _('Cron')],
			['10', 'authpriv', _('Auth Priv')],
			['11', 'ftp', _('FTP')],
			['12', 'ntp', _('NTP')],
			['13', 'security', _('Log audit')],
			['14', 'console', _('Log alert')],
			['15', 'cron', _('Scheduling daemon')],
			['16', 'local0', _('Local 0')],
			['17', 'local1', _('Local 1')],
			['18', 'local2', _('Local 2')],
			['19', 'local3', _('Local 3')],
			['20', 'local4', _('Local 4')],
			['21', 'local5', _('Local 5')],
			['22', 'local6', _('Local 6')],
			['23', 'local7', _('Local 7')]
		],

		severity: [
			['any', 'any', _('Any')],
			['0', 'emerg', _('Emergency')],
			['1', 'alert', _('Alert')],
			['2', 'crit', _('Critical')],
			['3', 'err', _('Error')],
			['4', 'warn', _('Warning')],
			['5', 'notice', _('Notice')],
			['6', 'info', _('Info')],
			['7', 'debug', _('Debug')]
		],

		async retrieveLog() {
			try {
				const tz = uci.get('system', '@system[0]', 'zonename')?.replaceAll(' ', '_');
				const ts = uci.get('system', '@system[0]', 'clock_timestyle') || 0;
				const hc = uci.get('system', '@system[0]', 'clock_hourcycle') || 0;
				const hideRoutine = this.hideZteRoutine;

				let loglines = await callLogRead(this.fetchMaxRows, false, true).then((logEntries) => {
					const dateObj = new Intl.DateTimeFormat(undefined, {
						dateStyle: 'medium',
						timeStyle: (ts == 0) ? 'long' : 'full',
						hourCycle: (hc == 0) ? undefined : hc,
						timeZone: tz
					});
					const out = [];
					for (const entry of logEntries) {
						const msg = entry?.msg ?? '';
						const isZteRoutine = ZTE_ROUTINE_POWER_RE.test(msg);
						if (hideRoutine && isZteRoutine)
							continue;
						const time = new Date(entry?.time);
						const datestr = dateObj.format(time).replace(/(GMT[+-]\d+)(?=\d)/, '$1 ');
						const facIdx = Math.floor((entry?.priority ?? 0) / 8);
						let sevIdx = (entry?.priority ?? 0) % 8;
						if (facIdx === 0 && sevIdx === 0 && isZteRoutine)
							sevIdx = 7;
						const facility = this.facilities[facIdx + 1]?.[1] ?? 'unknown';
						const severity = this.severity[sevIdx + 1]?.[1] ?? 'unknown';
						out.push(`[${datestr}] ${facility}.${severity}: ${msg}`);
					}
					return out;
				}).catch(function() {
					return Promise.all([
						L.resolveDefault(fs.stat('/usr/libexec/syslog-wrapper'), null)
					]).then((stat) => {
						const logger = stat[0]?.path;
						return fs.exec_direct(logger).then(logdata => {
							return logdata.trim().split(/\n/).filter(ln => !hideRoutine || !ZTE_ROUTINE_POWER_RE.test(ln));
						});
					});
				});

				loglines = loglines.filter(line => {
					const sevMatch = this.logSeverityFilter === 'any' || line.includes(`.${this.logSeverityFilter}`);
					const facMatch = this.logFacilityFilter === 'any' || line.includes(`${this.logFacilityFilter}.`);
					return (this.invertLogSeveritySearch != sevMatch) && (this.invertLogFacilitySearch != facMatch);
				});
				loglines = loglines.filter(line => {
					return line.toLowerCase().includes(this.logTagFilter?.toLowerCase());
				});
				loglines = loglines.filter(line => {
					const match = line.includes(this.logTextFilter);
					return this.invertLogTextSearch ? !match : match;
				});

				return {
					value: loglines?.join('\n'),
					rows: loglines?.length + 1
				};
			} catch (err) {
				ui.addNotification(null, E('p', {}, _('Unable to load log data: ' + err.message)));
				return { value: '', rows: 0 };
			}
		},

		async pollLog() {
			const element = document.getElementById('syslog');
			if (element) {
				const log = await this.retrieveLog();
				element.value = log?.value;
				element.rows = log?.rows;
			}
		},

		async load() {
			poll.add(this.pollLog.bind(this));
			return Promise.all([uci.load('system')]).then(() => this.retrieveLog());
		},

		render(loglines) {
			const scrollDownButton = E('button', {
				'id': 'scrollDownButton',
				'class': 'cbi-button cbi-button-neutral'
			}, _('Scroll to tail', 'scroll to bottom (the tail) of the log file'));
			scrollDownButton.addEventListener('click', () => {
				scrollUpButton.scrollIntoView();
				scrollDownButton.blur();
			});

			const scrollUpButton = E('button', {
				'id': 'scrollUpButton',
				'class': 'cbi-button cbi-button-neutral'
			}, _('Scroll to head', 'scroll to top (the head) of the log file'));
			scrollUpButton.addEventListener('click', () => {
				scrollDownButton.scrollIntoView();
				scrollUpButton.blur();
			});

			const self = this;
			const facilityInvert = E('input', { 'id': 'invertLogFacilitySearch', 'type': 'checkbox', 'class': 'cbi-input-checkbox' });
			const facilitySelect = E('select', { 'id': 'logFacilitySelect', 'class': 'cbi-input-select', 'style': 'margin-bottom:10px' },
				this.facilities.map(([, val, label]) => (val == 'any') ? E('option', { value: val, selected: '' }, label) : E('option', { value: val }, label)));
			const severityInvert = E('input', { 'id': 'invertLogSeveritySearch', 'type': 'checkbox', 'class': 'cbi-input-checkbox' });
			const severitySelect = E('select', { 'id': 'logSeveritySelect', 'class': 'cbi-input-select' },
				this.severity.map(([, val, label]) => (val == 'any') ? E('option', { value: val, selected: '' }, label) : E('option', { value: val }, label)));
			const hideZteToggle = E('input', { 'id': 'hideZteRoutineSyslog', 'type': 'checkbox', 'class': 'cbi-input-checkbox', 'checked': 'checked' });
			const filterTextInvert = E('input', { 'id': 'invertLogTextSearch', 'type': 'checkbox', 'class': 'cbi-input-checkbox' });
			const filterTextInput = E('input', { 'id': 'logTextFilter', 'class': 'cbi-input-text' });
			const filterMaxRows = E('input', { 'id': 'logMaxRows', 'type': 'number', 'min': '1', 'placeholder': '1000', 'class': 'cbi-input-text' });

			function handleLogFilterChange() {
				self.logFacilityFilter = facilitySelect.value;
				self.invertLogFacilitySearch = facilityInvert.checked;
				self.logSeverityFilter = severitySelect.value;
				self.invertLogSeveritySearch = severityInvert.checked;
				self.hideZteRoutine = hideZteToggle.checked;
				self.logTextFilter = filterTextInput.value;
				self.invertLogTextSearch = filterTextInvert.checked;
				self.fetchMaxRows = Number.parseInt(filterMaxRows.value) || 1000;
				self.pollLog();
			}

			facilitySelect.addEventListener('change', handleLogFilterChange);
			facilityInvert.addEventListener('change', handleLogFilterChange);
			severitySelect.addEventListener('change', handleLogFilterChange);
			severityInvert.addEventListener('change', handleLogFilterChange);
			hideZteToggle.addEventListener('change', handleLogFilterChange);
			filterTextInput.addEventListener('input', handleLogFilterChange);
			filterTextInvert.addEventListener('change', handleLogFilterChange);
			filterMaxRows.addEventListener('change', handleLogFilterChange);

			return E([], [
				E('h2', {}, [this.logName]),
				E('div', { 'id': 'content_syslog', 'class': 'cbi-section' }, [
					E('div', { class: 'cbi-section-descr' },
						this.logTagFilter ? _('The syslog output, pre-filtered for messages related to: ' + this.logTagFilter) : ''),
					E('div', { 'style': 'margin-bottom:10px' }, [
						E('label', { 'for': 'invertLogFacilitySearch', 'style': 'margin-right:5px' }, _('Not')),
						facilityInvert,
						E('label', { 'for': 'logFacilitySelect', 'style': 'margin: 0 5px' }, _('facility:')),
						facilitySelect,
						E('label', { 'for': 'invertLogSeveritySearch', 'style': 'margin-right:5px' }, _('Not')),
						severityInvert,
						E('label', { 'for': 'logSeveritySelect', 'style': 'margin: 0 5px' }, _('severity:')),
						severitySelect,
						E('label', { 'for': 'hideZteRoutineSyslog', 'style': 'margin: 0 6px 0 16px' }, '隐藏原厂例行电源状态 (zte_power)'),
						hideZteToggle
					]),
					E('div', { 'style': 'margin-bottom:10px' }, [
						E('label', { 'for': 'invertLogTextSearch', 'style': 'margin-right:5px' }, _('Not')),
						filterTextInvert,
						E('label', { 'for': 'logTextFilter', 'style': 'margin: 0 5px' }, _('including:')),
						filterTextInput,
						E('label', { 'for': 'logMaxRows', 'style': 'margin: 0 5px' }, _('Max rows:')),
						filterMaxRows
					]),
					E('div', { 'style': 'padding-bottom: 20px' }, [scrollDownButton]),
					E('textarea', {
						'id': 'syslog',
						'style': 'font-size:12px',
						'readonly': 'readonly',
						'wrap': 'off',
						'rows': loglines?.rows
					}, [loglines?.value]),
					E('div', { 'style': 'padding-bottom: 20px' }, [scrollUpButton])
				])
			]);
		},

		handleSaveApply: null,
		handleSave: null,
		handleReset: null
	});
};

return L.Class.extend({
	LogreadBox: CBILogreadBox
});
