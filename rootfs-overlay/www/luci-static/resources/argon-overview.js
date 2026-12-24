'use strict';
'require baseclass';
'require ui';
'require rpc';
'require fs';
'require poll';
'require carbon.traffic as traffic';

/*
 * Carbon Overview Dashboard — LuCI Overview Glue for U60 Pro (SDX75 · Wi-Fi 7)
 * Mounts luci-theme-carbon's Overview Dashboard inside the right-hand #maincontent
 * pane while keeping the existing Argon / Bootstrap shell, sidebar and login intact.
 */

const callBoard = rpc.declare({ object: 'system', method: 'board', expect: { '': {} } });
const callInfo = rpc.declare({ object: 'system', method: 'info', expect: { '': {} } });
const callIfaces = rpc.declare({ object: 'network.interface', method: 'dump', expect: { 'interface': [] } });
const callDevice = rpc.declare({ object: 'network.device', method: 'status', params: ['name'], expect: { '': {} } });
const callNetDevs = rpc.declare({ object: 'luci-rpc', method: 'getNetworkDevices', expect: { '': {} } });
const callLeases = rpc.declare({ object: 'luci-rpc', method: 'getDHCPLeases', expect: { '': {} } });
const callHostHints = rpc.declare({ object: 'luci-rpc', method: 'getHostHints', expect: { '': {} } });

const I18N_CATALOGUES = new Set([
	'de', 'es', 'fr', 'it', 'ja', 'ko', 'pt-br', 'ru', 'tr', 'vi', 'zh-cn', 'zh-tw'
]);
const LANG_ALIAS = {
	'zh': 'zh-cn', 'zh-hans': 'zh-cn', 'zh-sg': 'zh-cn',
	'zh-hant': 'zh-tw', 'zh-hk': 'zh-tw', 'zh-mo': 'zh-tw',
	'pt': 'pt-br'
};

function resolveCarbonLang() {
	const raw = (document.documentElement.getAttribute('lang') || navigator.language || 'zh-cn')
		.toLowerCase().replace(/_/g, '-');
	const mapped = LANG_ALIAS[raw] || raw;
	if (I18N_CATALOGUES.has(mapped)) return mapped;
	const base = mapped.split('-')[0];
	const baseMapped = LANG_ALIAS[base] || base;
	if (I18N_CATALOGUES.has(baseMapped)) return baseMapped;
	return base === 'en' ? '' : 'zh-cn';
}

function ensureStylesheet(href) {
	if (document.querySelector('link[data-carbon-dash]')) return;
	const link = document.createElement('link');
	link.rel = 'stylesheet';
	link.href = href;
	link.setAttribute('data-carbon-dash', '1');
	document.head.appendChild(link);
}

const scriptCache = new Map();
function loadScriptOnce(src) {
	if (scriptCache.has(src)) return scriptCache.get(src);
	const p = new Promise((resolve, reject) => {
		const s = document.createElement('script');
		s.src = src;
		s.async = false;
		s.onload = () => resolve(true);
		s.onerror = () => reject(new Error('Failed to load ' + src));
		document.head.appendChild(s);
	});
	scriptCache.set(src, p);
	return p;
}

function readMemoryInfo(text) {
	if (typeof text !== 'string' || !text) return null;
	const values = {};
	text.split('\n').forEach((line) => {
		const match = line.match(/^(MemTotal|MemFree|MemAvailable|Buffers|Cached|Shmem|SwapTotal|SwapFree):\s+(\d+)\s+kB\s*$/);
		if (!match) return;
		const bytes = Number(match[2]) * 1024;
		if (Number.isSafeInteger(bytes)) values[match[1]] = bytes;
	});
	if (!(values.MemTotal > 0) || values.MemFree == null) return null;
	const memory = {
		total: values.MemTotal,
		free: values.MemFree,
		buffered: values.Buffers || 0,
		cached: values.Cached || 0,
		shared: values.Shmem || 0
	};
	if (values.MemAvailable != null) memory.available = values.MemAvailable;
	const result = { memory: memory };
	if (values.SwapTotal != null && values.SwapFree != null)
		result.swap = { total: values.SwapTotal, free: values.SwapFree };
	return result;
}

/* Short-lived 1.5s caches so parallel Dashboard polls share a single read */
let u60Cache = null, u60CacheAt = 0, u60Inflight = null;
function getU60State() {
	const now = Date.now();
	if (u60Cache && now - u60CacheAt < 1500) return Promise.resolve(u60Cache);
	if (u60Inflight) return u60Inflight;
	u60Inflight = fs.read('/tmp/u60-state.json').then((raw) => {
		const parsed = JSON.parse(raw || '{}') || {};
		u60Cache = parsed;
		u60CacheAt = Date.now();
		u60Inflight = null;
		return parsed;
	}).catch(() => {
		u60Inflight = null;
		return u60Cache;
	});
	return u60Inflight;
}

let metricsCache = null, metricsCacheAt = 0, metricsInflight = null;
function getDashMetrics() {
	const now = Date.now();
	if (metricsCache && now - metricsCacheAt < 1500) return Promise.resolve(metricsCache);
	if (metricsInflight) return metricsInflight;
	metricsInflight = fs.exec_direct('/usr/bin/u60-ctl', ['dash-metrics'], 'json').then((res) => {
		if (res && res.ok) {
			metricsCache = res;
			metricsCacheAt = Date.now();
		}
		metricsInflight = null;
		return metricsCache;
	}).catch(() => {
		metricsInflight = null;
		return metricsCache;
	});
	return metricsInflight;
}

function buildU60Interfaces(baseIfs, st) {
	const out = [];
	const wan = (st && st.wan) || {};
	const mdm = (st && st.modem) || {};
	const rep = (st && st.wifi && st.wifi.repeater) || {};

	const wispUp = !!(rep.enabled && rep.connected && rep.ipv4 && !rep.subnet_conflict);
	const wispPrimary = !!(wispUp && rep.internet_ready);

	if (rep.enabled) {
		const wispRoutes = wispPrimary ? [{ target: '0.0.0.0', mask: 0, nexthop: rep.gw || '0.0.0.0' }] : [];
		out.push({
			interface: 'wisp',
			label: 'WISP',
			icon_name: 'wifi',
			up: wispUp,
			proto: 'dhcp',
			proto_label: ['无线中继', rep.ssid || rep.cfg_ssid].filter(Boolean).join(' · '),
			device: 'wlan0',
			l3_device: 'wlan0',
			'ipv4-address': rep.ipv4 ? [{ address: rep.ipv4, mask: 24 }] : [],
			route: wispRoutes
		});
	}

	const cellDev = wan.iface || 'rmnet_data0';
	const cellUp = !!(wan.up && (wan.ipv4 || wan.ipv6));
	const cellRoutes = [];
	if (cellUp && wan.ipv4 && !wispPrimary)
		cellRoutes.push({ target: '0.0.0.0', mask: 0, nexthop: '0.0.0.0' });
	if (cellUp && wan.ipv6)
		cellRoutes.push({ target: '::', mask: 0, nexthop: '::' });

	const carrierDesc = [
		'5G',
		mdm.operator_zh || mdm.operator || '蜂窝网络'
	].filter(Boolean).join(' · ');

	out.push({
		interface: '5g',
		label: carrierDesc,
		band_badge: mdm.ca_bands || mdm.band || (cellUp ? (mdm.rat || 'NR5G') : '未连接'),
		icon_name: 'zap',
		up: cellUp,
		proto: 'qmi',
		proto_label: carrierDesc,
		device: cellDev,
		l3_device: cellDev,
		'ipv4-address': wan.ipv4 ? [{ address: wan.ipv4, mask: 32 }] : [],
		'ipv6-address': wan.ipv6 ? [{ address: wan.ipv6, mask: 64 }] : [],
		route: cellRoutes
	});

	(Array.isArray(baseIfs) ? baseIfs : []).forEach((iface) => {
		if (!iface || iface.interface === '5g' || iface.interface === 'wisp') return;
		if ((iface.interface === 'wan' || iface.interface === 'wan6') &&
			(!iface.device || iface.device === cellDev || iface.l3_device === cellDev))
			return;
		out.push(iface);
	});

	return out.length ? out : null;
}

function buildU60Wireless(st) {
	const radios = st && st.wifi && st.wifi.radios;
	if (!radios || typeof radios !== 'object') return null;
	const sleeping = !!(st && st.wifi && st.wifi.idle_sleeping);
	const out = {};
	['2g', '5g', '6g'].forEach((b, idx) => {
		const r = radios[b];
		if (!r) return;
		const live = r.live || null;
		const ch = (live && live.channel) ? live.channel : r.channel;
		const ht = (live && live.width_mhz) ? ('EHT' + live.width_mhz) : (r.htmode || '');
		const enabled = !!r.enabled;
		const isUp = !!(enabled && r.active);
		const standby = !!(enabled && !r.active && sleeping);
		out['radio' + idx] = {
			up: isUp,
			standby: standby,
			disabled: !enabled,
			config: {
				band: b,
				channel: ch || 'auto',
				htmode: ht,
				disabled: !enabled || !isUp
			},
			interfaces: [{
				ifname: 'u60_' + b,
				config: {
					mode: 'ap',
					ssid: r.hidden ? '' : (r.ssid || ''),
					encryption: r.encryption || 'sae-mixed',
					disabled: !enabled
				}
			}]
		};
	});
	return out;
}

function buildU60Stations(st) {
	const clients = st && st.wifi && st.wifi.clients;
	if (!Array.isArray(clients)) return [];
	const list = [];
	clients.forEach((c) => {
		if (!c || c.wired || !c.mac) return;
		const bandStr = String(c.band || '').toUpperCase().replace(/\s+/g, '');
		const ifname = bandStr.indexOf('6G') >= 0 ? 'u60_6g' : (bandStr.indexOf('5G') >= 0 ? 'u60_5g' : 'u60_2g');
		list.push({
			ifname: ifname,
			mac: String(c.mac).toLowerCase(),
			signal: typeof c.signal_dbm === 'number' && c.signal_dbm < 0 ? c.signal_dbm : null
		});
	});
	return list;
}

const provider = {
	board: () => callBoard().then((r) => {
		if (!r || !r.hostname) return null;
		const model = (!r.model || /SDXPINN|Qualcomm/i.test(r.model))
			? 'U60 Pro (SDX75 · Wi-Fi 7)'
			: r.model;
		const desc = r.release && r.release.version
			? 'OpenWrt ' + r.release.version
			: (r.release && r.release.description);
		return Object.assign({}, r, {
			model: model,
			release: Object.assign({}, r.release || {}, desc ? { description: desc } : {})
		});
	}),

	info: () => Promise.all([
		callInfo(),
		fs.read('/proc/meminfo').catch(() => getDashMetrics().then((m) => m && m.meminfo))
	]).then(([r, text]) => {
		if (!r || !(r.memory || r.uptime != null)) return null;
		const meminfo = readMemoryInfo(text);
		return meminfo ? Object.assign({}, r, meminfo) : r;
	}),

	cpuStat: () => fs.read('/proc/stat').catch(() => getDashMetrics().then((m) => m && m.stat)),

	interfaces: () => Promise.all([
		callIfaces().catch(() => null),
		getU60State()
	]).then(([ifs, st]) => {
		const fallbackLan = Array.isArray(ifs) && ifs.length ? ifs : [{
			interface: 'lan',
			up: true,
			proto: 'static',
			device: 'br-lan',
			l3_device: 'br-lan',
			'ipv4-address': [{ address: window.location.hostname || '192.168.0.1', mask: 24 }],
			route: []
		}];
		return buildU60Interfaces(fallbackLan, st);
	}),

	devStats: (dev, alt) => callDevice(dev).then((r) => {
		if (r && r.statistics && r.statistics.rx_bytes != null)
			return r.statistics;
		throw new Error('no_stats');
	}).catch(() => getDashMetrics().then((m) => {
		const nd = m && m.netdevs;
		if (nd && (nd[dev] || (alt && nd[alt])))
			return nd[dev] || nd[alt];
		return getU60State().then((st) => {
			if (st && st.wan && (dev === st.wan.iface || dev === 'rmnet_data0') && st.wan.rx_bytes != null)
				return { rx_bytes: st.wan.rx_bytes, tx_bytes: st.wan.tx_bytes };
			return null;
		});
	})),

	netDevices: () => callNetDevs().then((r) => {
		if (r && typeof r === 'object' && Object.keys(r).length) return r;
		throw new Error('empty');
	}).catch(() => getDashMetrics().then((m) => {
		if (!m || !m.netdevs) return null;
		const out = {};
		Object.keys(m.netdevs).forEach((k) => {
			if (/^(rmnet_data0|rmnet_eth0|br-lan|eth\d+|usb0|ecm0|rndis0|ncm0|wlan0|wlan2)$/.test(k))
				out[k] = { name: k, up: true, stats: m.netdevs[k] };
		});
		return Object.keys(out).length ? out : null;
	})),

	leases: () => Promise.all([
		callLeases().catch(() => null),
		getU60State()
	]).then(([r, st]) => {
		const base = (r && Array.isArray(r.dhcp_leases)) ? r.dhcp_leases.slice() : [];
		const byMac = new Map();
		base.forEach((l) => {
			if (l && l.macaddr) byMac.set(String(l.macaddr).toLowerCase(), l);
		});
		const clients = (st && st.wifi && Array.isArray(st.wifi.clients)) ? st.wifi.clients : [];
		clients.forEach((c) => {
			if (!c || !c.mac) return;
			const mac = String(c.mac).toLowerCase();
			const existing = byMac.get(mac);
			const wlbl = (c.band && c.band !== '有线') ? c.band : (c.usb_proto || 'USB-CDC-NCM');
			const isDefUsbName = !c.hostname || c.hostname === 'USB 有线设备' || / 终端$/.test(c.hostname);
			if (existing) {
				if (c.wired) {
					existing.wired_label = wlbl;
					existing.active = true;
				}
				if (!existing.hostname && !isDefUsbName)
					existing.hostname = c.hostname;
				if (!existing.ipaddr && c.ip)
					existing.ipaddr = c.ip;
			} else {
				const entry = {
					macaddr: mac,
					ipaddr: c.ip || '',
					hostname: !isDefUsbName ? c.hostname : '',
					expires: null,
					lease: false,
					active: true,
					wired_label: c.wired ? wlbl : ''
				};
				base.push(entry);
				byMac.set(mac, entry);
			}
		});
		return {
			dhcp_leases: base,
			dhcp6_leases: (r && Array.isArray(r.dhcp6_leases)) ? r.dhcp6_leases : []
		};
	}),

	wireless: () => getU60State().then((st) => buildU60Wireless(st)),

	stations: () => getU60State().then((st) => buildU60Stations(st)),

	hostHints: () => callHostHints().catch(() => ({})),

	neighbors: () => fs.read('/proc/net/arp')
		.catch(() => getDashMetrics().then((m) => m && m.arp))
		.then((raw) => {
			if (typeof raw !== 'string' || !raw) return null;
			const lines = raw.split('\n');
			if (lines.length <= 1) return raw;
			/* Keep only downstream LAN bridge (br-lan) ARP entries so upstream WISP peers never appear as clients */
			return [lines[0]].concat(lines.slice(1).filter((ln) => /\sbr-lan\s*$/.test(ln))).join('\n');
		}),

	deviceTraffic: () => traffic.read('nlbwmon'),

	conntrack: () => Promise.all([
		fs.read('/proc/sys/net/netfilter/nf_conntrack_count'),
		fs.read('/proc/sys/net/netfilter/nf_conntrack_max').catch(() => null)
	]).catch(() => getDashMetrics().then((m) => m && m.conntrack)),

	temperatures: () => getU60State().then((st) => {
		const p = st && st.power;
		if (!p) return [];
		const list = [];
		if (typeof p.temp_cpu_c === 'number' && p.temp_cpu_c > 0)
			list.push({ name: '处理器', order: 1, value: Math.round(p.temp_cpu_c * 1000) });
		if (typeof p.temp_mdm_c === 'number' && p.temp_mdm_c > 0)
			list.push({ name: '5G 基带', order: 2, value: Math.round(p.temp_mdm_c * 1000) });
		if (typeof p.temp_bat_c === 'number' && p.temp_bat_c > 0)
			list.push({ name: '电池', order: 3, value: Math.round(p.temp_bat_c * 1000) });
		return list;
	}),

	u60Extra: () => getU60State().then((st) => {
		if (!st || typeof st !== 'object') return null;
		const m = st.modem || {};
		const p = st.power || {};
		const sms = st.sms || {};
		let ratShort = '5G';
		const ratRaw = String(m.rat || '').toUpperCase();
		const hasCa = !!(m.ca_bands && String(m.ca_bands).indexOf('+') >= 0) || (Array.isArray(m.carriers) && m.carriers.length > 1);
		if (st.airplane_mode) ratShort = '飞行模式';
		else if (ratRaw.indexOf('NR') >= 0 || ratRaw.indexOf('5G') >= 0) ratShort = hasCa ? '5G+' : '5G';
		else if (ratRaw.indexOf('LTE') >= 0 || ratRaw.indexOf('4G') >= 0) ratShort = hasCa ? '4G+' : '4G';
		else if (!m.registered) ratShort = '搜网中';

		let pwrMode = '电池供电';
		const isDirect = (p.mode === 'direct' || p.bypass_active || (p.usb_online && !p.charging));
		const isOtg = !!(p.otg_out || p.otg_reverse_charging || p.reverse_charge_mode);
		if (isOtg) pwrMode = '反向快充';
		else if (isDirect) pwrMode = '旁路直供';
		else if (p.charging) pwrMode = (p.fast_charge || (p.usb_power_w && p.usb_power_w >= 12)) ? '快充中' : '充电中';

		const rawSoc = typeof p.battery_pct === 'number' ? p.battery_pct : (typeof p.capacity === 'number' ? p.capacity : null);
		const unread = typeof m.sms_unread === 'number' ? m.sms_unread : (typeof sms.unread === 'number' ? sms.unread : 0);

		return {
			brand: 'mwrt',
			modelLine: 'U60 Pro (MU5250) · ' + ((document.body && document.body.dataset.mwrtVersion) || '25.12.7'),
			ratLabel: '蜂窝 · ' + ratShort,
			operator: m.operator_zh || m.operator || '5G 蜂窝网络',
			bandDisplay: m.ca_bands || m.band || (m.registered ? ratShort : '未驻留'),
			soc: rawSoc != null ? Math.round(rawSoc) : null,
			powerMode: pwrMode,
			chargingLike: !!(isDirect || p.charging || isOtg),
			unreadSms: unread
		};
	}),

	wifiQr: () => fs.exec_direct('/usr/sbin/u60-wifi-mgr', ['gen-qr'], 'json').catch(() =>
		fs.read('/tmp/u60-wifi-qr.txt').then((txt) => {
			const rows = String(txt || '').trim().split(/\r?\n/).filter((r) => /^[01]+$/.test(r));
			return rows.length ? { rows: rows } : null;
		}).catch(() => null)
	)
};

function installArgonPortFormatter(view) {
	if (!view || !window.MutationObserver) return;
	let frame = null;
	const update = () => {
		frame = null;
		view.querySelectorAll('.ifacebox > .ifacebox-body > img[src*="/icons/port_"]').forEach((icon) => {
			const box = icon.parentNode.parentNode;
			box.parentNode.classList.add('argon-port-grid');
			const container = box.lastElementChild.querySelector('.cbi-tooltip-container');
			if (!container || container.querySelector('.argon-port-traffic')) return;
			const values = {};
			const nodes = Array.from(container.childNodes);
			nodes.forEach((node) => {
				if (node.nodeType !== 3) return;
				const text = node.textContent.trim();
				if (text.charAt(0) === '▲' || text.charAt(0) === '▼')
					values[text.charAt(0)] = text.slice(1).trim();
			});
			if (!values['▲'] || !values['▼']) return;
			const list = document.createElement('dl');
			list.className = 'argon-port-traffic';
			[
				['tx', 'TX', _('Transmitted bytes'), values['▲']],
				['rx', 'RX', _('Received bytes'), values['▼']]
			].forEach((entry) => {
				const row = document.createElement('div');
				const label = document.createElement('dt');
				const value = document.createElement('dd');
				row.dataset.direction = entry[0];
				label.textContent = entry[1];
				label.title = entry[2];
				value.textContent = entry[3];
				row.append(label, value);
				list.append(row);
			});
			nodes.forEach((node) => {
				if (node.nodeType === 3 || node.nodeName === 'BR') node.remove();
			});
			container.prepend(list);
		});
	};
	const schedule = () => {
		if (frame === null) frame = requestAnimationFrame(update);
	};
	new MutationObserver(schedule).observe(view, { childList: true, subtree: true, characterData: true });
	schedule();
}

return baseclass.extend({
	__init__() {
		const main = document.getElementById('maincontent');
		const view = document.getElementById('view');
		if (!main || document.getElementById('cb-dashboard'))
			return;

		installArgonPortFormatter(view);

		const dashLink = document.querySelector('link[data-carbon-dash]');
		const dashQueryVer = dashLink && /[?&]v=([^&#]+)/.exec(dashLink.href || '');
		const ver = (dashQueryVer ? dashQueryVer[1] : encodeURIComponent((window.L && L.env && L.env.resource_version) || 'u60')) + '-2';
		ensureStylesheet('/luci-static/carbon/dashboard.css?v=' + ver);
		/* Hide LuCI default #view / h2 immediately while Carbon scripts load to prevent FOUC */
		document.body.classList.add('cb-has-dash');

		const lang = resolveCarbonLang();
		const loadI18n = lang
			? loadScriptOnce('/luci-static/carbon/i18n/' + lang + '.js?v=' + ver).catch(() => null)
			: Promise.resolve(null);

		return Promise.all([
			loadI18n.then(() => loadScriptOnce('/luci-static/carbon/carbon-dash.js?v=' + ver)),
			fs.exec_direct('/usr/bin/u60-ctl', ['dash-layout-get'], 'json').catch(() => null)
		]).then(([, layoutRes]) => {
			this.mountCarbon(main, view, (layoutRes && layoutRes.layout) || '');
		}).catch((err) => {
			document.body.classList.remove('cb-has-dash');
			if (window.console) console.error('[carbon-overview] failed to initialize:', err);
		});
	},

	mountCarbon(main, view, savedAttr) {
		const C = window.Carbon;
		if (!C || !C.Dashboard || document.getElementById('cb-dashboard'))
			return;

		const parent = (view && view.parentNode) || main;
		const host = E('div', { 'id': 'cb-dashboard' });
		parent.insertBefore(host, view || null);

		C.Dashboard.mount(host, provider, {
			urls: {
				network: L.url('admin/network/network'),
				wireless: L.url('admin/network/u60wifi'),
				devices: L.url('admin/network/dhcp'),
				modem: L.url('admin/modem/overview'),
				sms: L.url('admin/modem/tools'),
				quota: L.url('admin/modem/tools'),
				power: L.url('admin/modem/screen')
			},
			dashboardAttr: savedAttr || '',
			saveLayout: (layout) => {
				const attr = C.dashboardLayout.encodeAttr(layout);
				return fs.exec_direct('/usr/bin/u60-ctl', ['dash-layout-set', attr], 'json').then((res) => {
					if (!res || !res.ok) {
						const err = new Error((res && res.error) || 'save_failed');
						err.code = (res && res.error) || 'save_failed';
						throw err;
					}
					return res;
				});
			},
			resetLayout: () => fs.exec_direct('/usr/bin/u60-ctl', ['dash-layout-reset'], 'json').then((res) => {
				if (!res || !res.ok)
					throw new Error('reset_failed');
				return res;
			})
		});

		if (typeof C.initLeaseAvatars === 'function')
			C.initLeaseAvatars(main);

		document.addEventListener('poll-start', () => {
			if (!this.detailsOpen)
				window.setTimeout(() => this.gatePoll(this.detailsOpen), 0);
		});
		C.detailsToggle(host, false, (open) => this.gatePoll(open));
	},

	gatePoll(open) {
		this.detailsOpen = !!open;
		if (open) {
			if (!poll.active())
				poll.start();
		} else if (poll.active()) {
			poll.stop();
			if (typeof ui.hideIndicator === 'function')
				ui.hideIndicator('poll-status');
		}
	}
});
