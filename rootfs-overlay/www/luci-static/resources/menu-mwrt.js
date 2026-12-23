'use strict';
'require baseclass';
'require ui';
'require fs';

/*
 * menu-mwrt.js — Navigation, 4-Way Appearance, Spotlight (⌘K), & Device Telemetry
 * for the mwrt Apple Light-Skeuomorphic Frosted Glass LuCI Theme.
 */

function installU60AutoDismiss(u) {
	if (!u || u.__u60AutoDismiss) return;
	u.__u60AutoDismiss = true;
	var proto = Object.getPrototypeOf(u) || u;
	var orig = proto.addNotification || u.addNotification;
	if (typeof orig === 'function') {
		var wrapped = function(title, children) {
			var classes = Array.prototype.slice.call(arguments, 2);
			var msg = orig.apply(this, arguments);
			var isWarnOrErr = (classes.length === 0) || classes.some(function(c) {
				return c === 'warning' || c === 'error' || c === 'danger' || c === 'alert-error';
			});
			if (isWarnOrErr && msg) {
				msg.__u60Keep = true;
			} else if (!isWarnOrErr && msg && !msg.__u60Timer) {
				msg.__u60Timer = window.setTimeout(function() {
					msg.style.transition = 'opacity 0.25s ease';
					msg.style.opacity = '0';
					window.setTimeout(function() {
						if (msg.parentNode) msg.parentNode.removeChild(msg);
					}, 250);
				}, 2000);
			}
			return msg;
		};
		proto.addNotification = wrapped;
		u.addNotification = wrapped;
		if (window.L && window.L.ui) window.L.ui.addNotification = wrapped;
	}
}

const SVG_ICONS = {
	status: '<rect x="3.8" y="3.8" width="6.8" height="6.8" rx="1.7"/><rect x="13.4" y="3.8" width="6.8" height="6.8" rx="1.7"/><rect x="3.8" y="13.4" width="6.8" height="6.8" rx="1.7"/><rect x="13.4" y="13.4" width="6.8" height="6.8" rx="1.7"/>',
	modem: '<path d="M4.5 18.5v-3M9.5 18.5v-6M14.5 18.5V9M19.5 18.5V5.5" stroke-width="2.2"/>',
	system: '<circle cx="12" cy="12" r="3"/><path d="M19.4 13.5a7.6 7.6 0 0 0 0-3l2-1.5-2-3.4-2.3 1a7.5 7.5 0 0 0-2.6-1.5L14 2.6h-4l-.5 2.5A7.5 7.5 0 0 0 6.9 6.6l-2.3-1-2 3.4 2 1.5a7.6 7.6 0 0 0 0 3l-2 1.5 2 3.4 2.3-1a7.5 7.5 0 0 0 2.6 1.5l.5 2.5h4l.5-2.5a7.5 7.5 0 0 0 2.6-1.5l2.3 1 2-3.4z"/>',
	services: '<rect x="3.5" y="4.5" width="17" height="15" rx="3"/><path d="M3.5 9.5h17"/><circle cx="7" cy="7" r="0.9" fill="currentColor" stroke="none"/><circle cx="10" cy="7" r="0.9" fill="currentColor" stroke="none"/>',
	store: '<path d="M4 9.5L5.6 4.8h12.8L20 9.5"/><path d="M4 9.5a2.6 2.6 0 0 0 5.2 0 2.6 2.6 0 0 0 5.6 0 2.6 2.6 0 0 0 5.2 0"/><path d="M5.5 11.8v7.7h13v-7.7"/><path d="M10 19.5v-4.5h4v4.5"/>',
	network: '<circle cx="12" cy="5.5" r="2.3"/><circle cx="5.8" cy="18" r="2.3"/><circle cx="18.2" cy="18" r="2.3"/><path d="M12 7.8v4.4M12 12.2L6.8 15.8M12 12.2l5.2 3.6"/>',
	chevron: '<path d="M9.5 6.5l5.5 5.5-5.5 5.5"/>',
	search: '<circle cx="10.8" cy="10.8" r="6.3"/><path d="M15.5 15.5L20 20"/>',
	close: '<path d="M6.5 6.5l11 11M17.5 6.5l-11 11"/>'
};

function svgEl(name) {
	var span = document.createElement('span');
	span.innerHTML = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
		(SVG_ICONS[name] || SVG_ICONS.status) + '</svg>';
	return span.firstChild;
}

const CATEGORY_STYLE = {
	status: { icon: 'status', tone: 'blue', titleZh: '状态', sub: '设备状态、资源使用与网络连接' },
	modem: { icon: 'modem', tone: 'coral', titleZh: '蜂窝与基带', sub: '5G 射频信号、频段锁定、语音通话与短信' },
	system: { icon: 'system', tone: 'amber', titleZh: '系统', sub: '系统配置、管理权、备份升级与启动项' },
	services: { icon: 'services', tone: 'purple', titleZh: '服务', sub: '网络服务、内核模块与终端工具' },
	store: { icon: 'store', tone: 'violet', titleZh: '插件商店', sub: '软件包管理与扩展组件安装' },
	network: { icon: 'network', tone: 'green', titleZh: '网络', sub: 'Wi‑Fi 7、接口、DHCP 与防火墙策略' },
	vpn: { icon: 'services', tone: 'teal', titleZh: '虚拟专网', sub: '隧道与虚拟专网连接配置' },
	nas: { icon: 'services', tone: 'amber', titleZh: '网络存储', sub: '文件共享与存储挂载' },
	docker: { icon: 'services', tone: 'blue', titleZh: '容器', sub: 'Docker 容器与镜像管理' }
};

const QUICK_KEYWORDS = {
	'admin/status/overview': '概览 仪表盘 首页 overview status 流量 负载',
	'admin/modem/overview': '蜂窝 5G 基带 信号 RSRP SINR NR QMI modem',
	'admin/modem/neighbors': '邻区 扫频 信令 NAS RRC PCI EARFCN NR-ARFCN',
	'admin/modem/locks': '锁频 锁小区 双卡 SIM 频段 n41 n78 n79 SA NSA',
	'admin/modem/euicc': 'eSIM 写卡 eUICC LPA 二维码',
	'admin/modem/voice': '语音 通话 VoNR VoLTE SIP 电话 10086',
	'admin/modem/tools': '短信 SMS 流量预警 配额 Bark 推送 AT 命令 高铁模式',
	'admin/modem/screen': '小屏幕 机身屏幕 功耗 旁路供电 OTG 反向快充 深睡',
	'admin/network/u60wifi': 'Wi-Fi 7 无线 6GHz 320MHz MLO SSID 密码 二维码',
	'admin/network/u60repeater': '无线中继 WISP 热点桥接',
	'admin/network/network': '接口 WAN LAN IPv4 IPv6 网口',
	'admin/network/dhcp': 'DHCP DNS 设备 静态租约 hosts',
	'admin/network/firewall': '防火墙 端口转发 NAT 硬件加速 flow offload',
	'admin/services/u60kmods': '内核模块 ko 驱动 BBR IPA 硬件加速',
	'admin/services/speedtest': '测速 网络测速 speedtest 带宽 延迟 Ookla 全球网测',
	'admin/system/package-manager': '插件商店 软件包 opkg apk 安装',
	'admin/system/admin': '密码 SSH 密钥 登录安全',
	'admin/system/flash': '备份 升级 固件 恢复出厂',
	'admin/system/reboot': '重启 关机 reboot'
};

const ADVANCED_ONLY_CHILDREN = {
	status: { routes: 1, routesj: 1, iptables: 1, nftables: 1, processes: 1, channel_analysis: 1 },
	system: { startup: 1, crontab: 1, mounts: 1 },
	network: { wireless: 1, switch: 1, routes: 1, dns: 1, diagnostics: 1 }
};

return baseclass.extend({
	__init__() {
		installU60AutoDismiss(ui);
		try {
			var menuTag = String(L.env.resource_version || '') + '-mwrt2';
			if (L.session && L.session.getLocalData('u60MenuVer') !== menuTag) {
				ui.menu.flushCache();
				ui.menu.menu = null;
				L.session.setLocalData('u60MenuVer', menuTag);
			}
		} catch (e) {}

		this.navMode = this.getStored('mwrt.navMode', 'common') === 'advanced' ? 'advanced' : 'common';
		this.flatRoutes = [];
		this.adminRoot = null;

		this.initAppearance();
		this.initMobileDrawer();
		this.initTopbarActions();
		this.patchDynamicListFocus();

		ui.menu.load().then(L.bind(this.render, this));
	},

	getStored(k, def) {
		try {
			var v = window.localStorage.getItem(k);
			return v == null ? def : v;
		} catch (e) {
			return def;
		}
	},

	setStored(k, v) {
		try { window.localStorage.setItem(k, v); } catch (e) {}
	},

	patchDynamicListFocus() {
		var prototype = ui.Dropdown && ui.Dropdown.prototype;
		var setFocus = prototype && prototype.setFocus;
		if (typeof setFocus !== 'function' || setFocus.argonDynamicListGuard)
			return;
		var guardedFocus = function(node, item) {
			if (item && !item.parentNode && node && node.closest('.cbi-dynlist'))
				return;
			return setFocus.apply(this, arguments);
		};
		guardedFocus.argonDynamicListGuard = true;
		prototype.setFocus = guardedFocus;
	},

	/* ---------------- 4-Way Appearance Switcher (晨曦 / 银雾 / 夜幕 / 自动) ---------------- */
	initAppearance() {
		var themes = ['dawn', 'silver', 'night', 'auto'];
		var seg = document.getElementById('mwrt-theme-seg');
		var mq = window.matchMedia ? window.matchMedia('(prefers-color-scheme: dark)') : null;
		var self = this;

		var apply = function(pref, save) {
			if (themes.indexOf(pref) < 0) pref = 'dawn';
			if (save) self.setStored('mwrt.appearance', pref);
			var eff = pref === 'auto' ? ((mq && mq.matches) ? 'night' : 'dawn') : pref;
			var isDark = eff === 'night';
			var root = document.documentElement;
			root.setAttribute('data-mwrt-pref', pref);
			root.setAttribute('data-mwrt-theme', eff);
			root.setAttribute('data-darkmode', isDark ? 'true' : 'false');
			root.setAttribute('data-argon-mode', isDark ? 'dark' : 'light');
			var meta = document.getElementById('mwrt-meta-theme');
			if (meta)
				meta.setAttribute('content', isDark ? '#0c0f16' : (eff === 'silver' ? '#eceff4' : '#eff2f7'));
			if (seg) {
				var idx = themes.indexOf(pref);
				seg.style.setProperty('--i', idx >= 0 ? idx : 0);
				Array.prototype.forEach.call(seg.querySelectorAll('.mwrt-seg-btn'), function(btn, i) {
					btn.setAttribute('aria-checked', i === idx ? 'true' : 'false');
				});
			}
			window.dispatchEvent(new CustomEvent('mwrt:theme-change', { detail: { pref: pref, theme: eff, dark: isDark } }));
		};

		apply(this.getStored('mwrt.appearance', 'dawn'), false);
		if (seg) {
			Array.prototype.forEach.call(seg.querySelectorAll('.mwrt-seg-btn'), function(btn) {
				btn.addEventListener('click', function() {
					apply(btn.getAttribute('data-theme'), true);
				});
			});
		}
		if (mq && mq.addEventListener) {
			mq.addEventListener('change', function() {
				if (self.getStored('mwrt.appearance', 'dawn') === 'auto')
					apply('auto', false);
			});
		}
	},

	/* ---------------- Mobile Sidebar Drawer ---------------- */
	initMobileDrawer() {
		var burger = document.getElementById('mwrt-burger');
		var sidebar = document.getElementById('mainmenu');
		var scrim = document.getElementById('mwrt-scrim');
		if (!burger || !sidebar || !scrim) return;

		var setOpen = function(open) {
			sidebar.classList.toggle('is-open', open);
			scrim.classList.toggle('is-open', open);
			burger.setAttribute('aria-expanded', open ? 'true' : 'false');
		};
		this.closeMobileDrawer = function() { setOpen(false); };

		burger.addEventListener('click', function() {
			setOpen(!sidebar.classList.contains('is-open'));
		});
		scrim.addEventListener('click', function() { setOpen(false); });
		document.addEventListener('keydown', function(ev) {
			if (ev.key === 'Escape' && sidebar.classList.contains('is-open'))
				setOpen(false);
		});
	},

	/* ---------------- Sidebar Mode Switcher, Layout Button, Spotlight & Topbar ---------------- */
	initTopbarActions() {
		var self = this;

		/* 1. 常用 | 高级 Segmented Control */
		var navSeg = document.getElementById('mwrt-nav-mode');
		var syncNavSeg = function() {
			if (!navSeg) return;
			var idx = self.navMode === 'advanced' ? 1 : 0;
			navSeg.style.setProperty('--i', idx);
			Array.prototype.forEach.call(navSeg.querySelectorAll('.mwrt-seg-btn'), function(b, i) {
				b.setAttribute('aria-checked', i === idx ? 'true' : 'false');
			});
		};
		syncNavSeg();
		if (navSeg) {
			Array.prototype.forEach.call(navSeg.querySelectorAll('.mwrt-seg-btn'), function(b) {
				b.addEventListener('click', function() {
					var m = b.getAttribute('data-mode') === 'advanced' ? 'advanced' : 'common';
					if (m === self.navMode) return;
					self.navMode = m;
					self.setStored('mwrt.navMode', m);
					syncNavSeg();
					if (self.adminRoot)
						self.renderSidebarNav(self.adminRoot);
				});
			});
		}

		/* 2. 仪表盘布局 Button */
		var layoutBtn = document.getElementById('mwrt-layout-btn');
		if (layoutBtn) {
			layoutBtn.addEventListener('click', function() {
				if (self.closeMobileDrawer) self.closeMobileDrawer();
				var dashHost = document.getElementById('cb-dashboard');
				if (dashHost && typeof dashHost._cbCustomize === 'function') {
					dashHost._cbCustomize(layoutBtn);
				} else {
					window.location.href = L.url('admin/status/overview') + '#customize';
				}
			});
		}

		/* 3. 快速跳转 (⌘K / Ctrl+K) */
		var searchBtn = document.getElementById('mwrt-search-btn');
		if (searchBtn)
			searchBtn.addEventListener('click', function() { self.openSpotlight(); });
		document.addEventListener('keydown', function(ev) {
			if ((ev.metaKey || ev.ctrlKey) && (ev.key === 'k' || ev.key === 'K')) {
				ev.preventDefault();
				self.openSpotlight();
			}
		});

		/* 4. 设备数据 Live Telemetry Modal */
		var telBtn = document.getElementById('mwrt-telemetry-btn');
		if (telBtn)
			telBtn.addEventListener('click', function() { self.openTelemetryModal(); });

		/* 5. 刷新 Button */
		var refreshBtn = document.getElementById('mwrt-refresh-btn');
		if (refreshBtn) {
			refreshBtn.addEventListener('click', function() {
				refreshBtn.classList.add('is-spinning');
				var handled = false;
				var ev = new CustomEvent('mwrt:refresh', {
					detail: { markHandled: function() { handled = true; } }
				});
				window.dispatchEvent(ev);
				if (!handled) {
					if (window.L && L.Poll && typeof L.Poll. active === 'function' && L.Poll.active() && typeof L.Poll.step === 'function') {
						try { L.Poll.step(); handled = true; } catch (e) {}
					}
				}
				if (!handled) {
					window.setTimeout(function() { window.location.reload(); }, 180);
				} else {
					window.setTimeout(function() { refreshBtn.classList.remove('is-spinning'); }, 520);
				}
			});
		}
	},

	/* ---------------- Menu Tree Rendering ---------------- */
	render(tree) {
		var children = ui.menu.getChildren(tree);
		var activeRoot = null;
		for (var i = 0; i < children.length; i++) {
			var isAct = (L.env.requestpath.length ? children[i].name === L.env.requestpath[0] : i === 0);
			if (isAct) activeRoot = children[i];
		}
		if (!activeRoot && children.length) activeRoot = children[0];
		this.adminRoot = activeRoot;

		if (activeRoot) {
			this.collectRoutes(activeRoot, activeRoot.name, []);
			this.renderSidebarNav(activeRoot);
			this.updateTopbarHeading(activeRoot);
		}

		/* Render Level-3+ tabs if present (e.g. Firewall / Network sub-tabs) */
		var node = tree;
		var url = '';
		if (L.env.dispatchpath.length >= 3) {
			for (var j = 0; j < 3 && node; j++) {
				node = node.children ? node.children[L.env.dispatchpath[j]] : null;
				url = url + (url ? '/' : '') + L.env.dispatchpath[j];
			}
			if (node) this.renderTabMenu(node, url);
		}
	},

	collectRoutes(node, baseUrl, crumbs) {
		var list = [];
		var walk = function(n, url, pathTitles) {
			var ch = ui.menu.getChildren(n);
			if (!ch.length) return;
			ch.forEach(function(c) {
				if (c.name === 'leds' || c.name === 'argon-config' || c.name === 'logout') return;
				var nextUrl = url + '/' + c.name;
				var title = _(c.title);
				var nextTitles = pathTitles.concat([title]);
				var grand = ui.menu.getChildren(c);
				if (!grand.length || (c.action && c.action.type !== 'firstchild' && c.action.type !== 'alias')) {
					list.push({
						path: nextUrl,
						href: L.url(nextUrl),
						title: title,
						crumbs: pathTitles.join(' › '),
						search: (nextTitles.join(' ') + ' ' + nextUrl + ' ' + (QUICK_KEYWORDS[nextUrl] || '')).toLowerCase()
					});
				}
				if (grand.length)
					walk(c, nextUrl, nextTitles);
			});
		};
		walk(node, baseUrl, crumbs);
		this.flatRoutes = list;
	},

	updateTopbarHeading(adminNode) {
		var dp = L.env.dispatchpath || [];
		var pageId = document.body.dataset.page || '';
		var titleEl = document.getElementById('mwrt-page-title');
		var subEl = document.getElementById('mwrt-page-sub');
		if (!titleEl || !subEl) return;

		if (pageId === 'admin-status' || pageId === 'admin-status-overview' || dp.length < 2) {
			titleEl.textContent = '概览';
			subEl.textContent = '设备状态、资源使用与网络连接';
			return;
		}

		var secName = dp[1] || '';
		var cat = CATEGORY_STYLE[secName];
		var cur = adminNode;
		var titles = [];
		for (var i = 1; i < dp.length && cur; i++) {
			cur = cur.children ? cur.children[dp[i]] : null;
			if (cur && cur.title) titles.push(_(cur.title));
		}
		if (titles.length) {
			titleEl.textContent = titles[titles.length - 1];
			subEl.textContent = titles.length > 1
				? (titles.slice(0, -1).join(' › ') + (cat && cat.sub ? ' · ' + cat.sub : ''))
				: ((cat && cat.sub) || 'U60 Pro (MU5250)');
		}
	},

	buildSidebarCategories(adminNode, isAdvanced) {
		var byName = {};
		ui.menu.getChildren(adminNode).forEach(function(c) {
			byName[c.name] = c;
		});

		var pkgNode = byName.system && byName.system.children &&
			(byName.system.children['package-manager'] || byName.system.children.opkg);

		var order = ['status', 'modem', 'system', 'services', 'store', 'network'];
		var groups = [];

		order.forEach(function(key) {
			if (key === 'store') {
				if (!pkgNode) return;
				groups.push({
					key: 'store',
					name: 'package-manager',
					title: '插件商店',
					style: CATEGORY_STYLE.store,
					href: L.url('admin/system', pkgNode.name),
					direct: true,
					isCurrent: L.env.dispatchpath[1] === 'system' && L.env.dispatchpath[2] === pkgNode.name,
					children: []
				});
				return;
			}
			var src = byName[key];
			if (!src) return;
			var st = CATEGORY_STYLE[key] || { icon: 'services', tone: 'blue', titleZh: _(src.title) };
			var advMap = ADVANCED_ONLY_CHILDREN[key] || {};
			var isCur = L.env.dispatchpath[1] === key &&
				!(key === 'system' && pkgNode && L.env.dispatchpath[2] === pkgNode.name);
			var rawKids = ui.menu.getChildren(src).filter(function(k) {
				if (k.name === 'argon-config' || k.name === 'leds') return false;
				if (key === 'system' && (k.name === 'package-manager' || k.name === 'opkg')) return false;
				if (!isAdvanced && advMap[k.name] && !(isCur && L.env.dispatchpath[2] === k.name))
					return false;
				return true;
			});
			groups.push({
				key: key,
				name: src.name,
				title: _(src.title) || st.titleZh,
				style: st,
				href: L.url('admin', src.name),
				direct: rawKids.length === 0,
				isCurrent: isCur,
				children: rawKids.map(function(k) {
					return {
						name: k.name,
						title: _(k.title),
						href: L.url('admin', src.name, k.name),
						active: isCur && L.env.dispatchpath[2] === k.name
					};
				})
			});
		});

		/* Include any extra top-level menus (e.g. VPN / Docker / NAS) if installed */
		ui.menu.getChildren(adminNode).forEach(function(c) {
			if (order.indexOf(c.name) >= 0 || c.name === 'logout') return;
			var st = CATEGORY_STYLE[c.name] || { icon: 'services', tone: 'teal', titleZh: _(c.title) };
			var kids = ui.menu.getChildren(c).filter(function(k) {
				return k.name !== 'argon-config' && k.name !== 'leds';
			});
			var isCur = L.env.dispatchpath[1] === c.name;
			groups.push({
				key: c.name,
				name: c.name,
				title: _(c.title),
				style: st,
				href: L.url('admin', c.name),
				direct: kids.length === 0,
				isCurrent: isCur,
				children: kids.map(function(k) {
					return {
						name: k.name,
						title: _(k.title),
						href: L.url('admin', c.name, k.name),
						active: isCur && L.env.dispatchpath[2] === k.name
					};
				})
			});
		});

		return groups;
	},

	buildCommonCategories(adminNode) {
		return this.buildSidebarCategories(adminNode, false);
	},

	buildAdvancedCategories(adminNode) {
		return this.buildSidebarCategories(adminNode, true);
	},

	renderSidebarNav(adminNode) {
		var wrap = document.getElementById('mwrt-nav-wrap');
		if (!wrap) return;
		wrap.innerHTML = '';

		var groups = this.navMode === 'advanced'
			? this.buildAdvancedCategories(adminNode)
			: this.buildCommonCategories(adminNode);

		var pageId = document.body.dataset.page || '';
		var onOverview = (pageId === 'admin-status' || pageId === 'admin-status-overview' || pageId === '');

		var ul = E('ul', { 'class': 'mwrt-nav-list' });
		groups.forEach(function(g) {
			/* Keep Overview collapsed cleanly like the mockup unless user clicks to expand,
			   while subpages auto-open their active parent category! */
			var autoOpen = g.isCurrent && !(g.key === 'status' && onOverview);
			var li = E('li', {
				'class': 'mwrt-nav-group' + (g.isCurrent ? ' is-current' : '') + (autoOpen ? ' is-open' : '')
			});

			var ico = E('span', { 'class': 'mwrt-nav-ico', 'data-tone': g.style.tone }, [ svgEl(g.style.icon) ]);
			var labelChildren = [ E('span', {}, [ g.title ]) ];
			if (g.isCurrent)
				labelChildren.push(E('span', { 'class': 'mwrt-nav-badge' }, [ '当前' ]));

			var row = E('a', {
				'class': 'mwrt-nav-item',
				'href': g.href
			}, [
				ico,
				E('span', { 'class': 'mwrt-nav-label' }, labelChildren),
				g.direct ? E([]) : E('span', { 'class': 'mwrt-nav-chev' }, [ svgEl('chevron') ])
			]);

			if (!g.direct && g.children.length) {
				row.addEventListener('click', function(ev) {
					ev.preventDefault();
					var willOpen = !li.classList.contains('is-open');
					Array.prototype.forEach.call(ul.querySelectorAll('.mwrt-nav-group.is-open'), function(other) {
						if (other !== li) other.classList.remove('is-open');
					});
					li.classList.toggle('is-open', willOpen);
				});

				var subUl = E('ul', { 'class': 'mwrt-subnav' });
				g.children.forEach(function(ch) {
					subUl.appendChild(E('li', {}, [
						E('a', {
							'class': 'mwrt-subnav-link' + (ch.active ? ' is-active' : ''),
							'href': ch.href
						}, [ ch.title ])
					]));
				});
				li.appendChild(row);
				li.appendChild(subUl);
			} else {
				li.appendChild(row);
			}

			ul.appendChild(li);
		}, this);

		wrap.appendChild(ul);
	},

	renderTabMenu(tree, url, level) {
		var container = document.querySelector('#tabmenu');
		var currentLevel = (level || 0) + 1;
		var tabContainer = E('ul', { 'class': 'tabs' });
		var children = ui.menu.getChildren(tree);
		var activeNode = null;
		if (children.length === 0) return E([]);

		for (var i = 0; i < children.length; i++) {
			var child = children[i];
			var isActive = (L.env.dispatchpath[currentLevel + 2] === child.name);
			var className = 'tabmenu-item-%s %s'.format(child.name, isActive ? 'active' : '');
			tabContainer.appendChild(E('li', { 'class': className }, [
				E('a', { 'href': L.url(url, child.name) }, [ _(child.title) ])
			]));
			if (isActive) activeNode = child;
		}

		if (container) {
			container.appendChild(tabContainer);
			container.style.display = '';
			if (activeNode)
				this.renderTabMenu(activeNode, url + '/' + activeNode.name, currentLevel);
		}
		return tabContainer;
	},

	/* ---------------- Modal Scroll Lock Helper (iOS Safari + Android) ---------------- */
	setModalScrollLock(backdrop, lock) {
		if (lock) {
			document.body.classList.add('mwrt-modal-open');
			if (backdrop && !backdrop.__mwrtTouchGuard) {
				backdrop.__mwrtTouchGuard = true;
				var startY = 0;
				backdrop.addEventListener('touchstart', function(ev) {
					if (ev.touches && ev.touches.length === 1)
						startY = ev.touches[0].clientY;
				}, { passive: true });
				backdrop.addEventListener('touchmove', function(ev) {
					if (!ev.touches || ev.touches.length !== 1) return;
					var scroller = ev.target && ev.target.closest
						? ev.target.closest('.mwrt-dialog-body, .mwrt-spot-list')
						: null;
					if (!scroller) {
						if (ev.cancelable) ev.preventDefault();
						return;
					}
					if (scroller.scrollHeight <= scroller.clientHeight + 1) {
						if (ev.cancelable) ev.preventDefault();
						return;
					}
					var dy = ev.touches[0].clientY - startY;
					var atTop = scroller.scrollTop <= 0;
					var atBottom = scroller.scrollTop + scroller.clientHeight >= scroller.scrollHeight - 1;
					if ((atTop && dy > 0) || (atBottom && dy < 0)) {
						if (ev.cancelable) ev.preventDefault();
					}
				}, { passive: false });
			}
		} else {
			window.setTimeout(function() {
				if (!document.querySelector('.mwrt-modal-backdrop.is-open'))
					document.body.classList.remove('mwrt-modal-open');
			}, 30);
		}
	},

	/* ---------------- Spotlight Quick-Jump Modal (⌘K / Ctrl+K) ---------------- */
	openSpotlight() {
		var self = this;
		if (this.spotBackdrop) {
			this.spotBackdrop.classList.add('is-open');
			this.setModalScrollLock(this.spotBackdrop, true);
			this.spotInput.value = '';
			this.renderSpotResults('');
			window.setTimeout(function() { self.spotInput.focus(); }, 20);
			return;
		}

		var input = E('input', {
			'type': 'text',
			'class': 'mwrt-spot-input',
			'placeholder': '搜索页面、功能或设置（如：5G、锁频、Wi‑Fi 7、短信、重启）...'
		});
		var list = E('ul', { 'class': 'mwrt-spot-list' });
		var dialog = E('div', { 'class': 'mwrt-modal-dialog', 'role': 'dialog', 'aria-label': '快速跳转' }, [
			E('div', { 'class': 'mwrt-spot-head' }, [
				svgEl('search'),
				input,
				E('span', { 'class': 'mwrt-spot-kbd' }, [ 'ESC' ])
			]),
			list
		]);
		var backdrop = E('div', { 'class': 'mwrt-modal-backdrop' }, [ dialog ]);
		document.body.appendChild(backdrop);

		this.spotBackdrop = backdrop;
		this.spotInput = input;
		this.spotList = list;
		this.spotActive = 0;
		this.spotMatches = [];

		var close = function() {
			backdrop.classList.remove('is-open');
			self.setModalScrollLock(backdrop, false);
		};
		backdrop.addEventListener('click', function(ev) {
			if (ev.target === backdrop) close();
		});
		input.addEventListener('input', function() {
			self.renderSpotResults(input.value);
		});
		input.addEventListener('keydown', function(ev) {
			if (ev.key === 'Escape') {
				ev.preventDefault();
				close();
			} else if (ev.key === 'ArrowDown') {
				ev.preventDefault();
				self.moveSpotSelection(1);
			} else if (ev.key === 'ArrowUp') {
				ev.preventDefault();
				self.moveSpotSelection(-1);
			} else if (ev.key === 'Enter') {
				ev.preventDefault();
				var hit = self.spotMatches[self.spotActive];
				if (hit) {
					close();
					window.location.href = hit.href;
				}
			}
		});

		this.renderSpotResults('');
		this.setModalScrollLock(backdrop, true);
		requestAnimationFrame(function() {
			backdrop.classList.add('is-open');
			input.focus();
		});
	},

	renderSpotResults(q) {
		var tokens = String(q || '').trim().toLowerCase().split(/\s+/).filter(Boolean);
		var matches = this.flatRoutes.filter(function(r) {
			if (!tokens.length) return true;
			return tokens.every(function(tok) { return r.search.indexOf(tok) >= 0; });
		}).slice(0, 12);

		this.spotMatches = matches;
		this.spotActive = 0;
		this.spotList.innerHTML = '';

		if (!matches.length) {
			this.spotList.appendChild(E('li', { 'class': 'mwrt-spot-empty' }, [ '没有找到匹配的页面' ]));
			return;
		}
		var self = this;
		matches.forEach(function(m, idx) {
			var li = E('li', { 'class': 'mwrt-spot-item' + (idx === 0 ? ' is-active' : '') }, [
				E('div', { 'class': 'mwrt-spot-item-main' }, [
					E('span', { 'class': 'mwrt-spot-item-title' }, [ m.title ]),
					E('span', { 'class': 'mwrt-spot-item-sub' }, [ m.crumbs || m.path ])
				]),
				svgEl('chevron')
			]);
			li.addEventListener('mouseenter', function() {
				self.spotActive = idx;
				Array.prototype.forEach.call(self.spotList.children, function(c, i) {
					c.classList.toggle('is-active', i === idx);
				});
			});
			li.addEventListener('click', function() {
				self.spotBackdrop.classList.remove('is-open');
				self.setModalScrollLock(self.spotBackdrop, false);
				window.location.href = m.href;
			});
			self.spotList.appendChild(li);
		});
	},

	moveSpotSelection(delta) {
		var n = this.spotMatches.length;
		if (!n) return;
		this.spotActive = (this.spotActive + delta + n) % n;
		var items = this.spotList.children;
		for (var i = 0; i < items.length; i++) {
			items[i].classList.toggle('is-active', i === this.spotActive);
		}
		if (items[this.spotActive])
			items[this.spotActive].scrollIntoView({ block: 'nearest' });
	},

	/* ---------------- 设备数据 Live Hardware & Baseband Telemetry Modal ---------------- */
	openTelemetryModal() {
		var self = this;
		fs.read('/tmp/u60-state.json').then(function(raw) {
			try { return JSON.parse(raw || '{}') || {}; } catch (e) { return {}; }
		}).catch(function() { return {}; }).then(function(st) {
			var m = st.modem || {};
			var w = st.wan || {};
			var p = st.power || {};
			var wf = st.wifi || {};

			var carrier = [m.operator_zh || m.operator || '未注册', m.rat || ''].filter(Boolean).join(' · ');
			var band = m.ca_bands || m.band || '—';
			var sig = (m.rsrp != null) ? (m.rsrp + ' dBm / SINR ' + (m.sinr != null ? m.sinr + ' dB' : '—')) : '—';
			var rawSoc = (p.battery_pct != null) ? p.battery_pct : p.capacity;
			var batSoc = (rawSoc != null) ? (Math.round(rawSoc) + '%') : '—';
			var pwrMode = (p.otg_out || p.otg_reverse_charging || p.reverse_charge_mode) ? '18W 反向供电中'
				: ((p.mode === 'direct' || p.bypass_active || (p.usb_online && !p.charging)) ? '旁路直供'
				: (p.charging ? '充电中' : '电池供电'));
			var temps = [
				p.temp_cpu_c ? ('CPU ' + Math.round(p.temp_cpu_c) + '°C') : null,
				p.temp_mdm_c ? ('基带 ' + Math.round(p.temp_mdm_c) + '°C') : null,
				p.temp_bat_c ? ('电池 ' + Math.round(p.temp_bat_c) + '°C') : null
			].filter(Boolean).join(' · ') || '—';

			var cells = [
				['运营商与制式', carrier],
				['驻留频段 / 载波聚合', band],
				['射频信号 (RSRP / SINR)', sig],
				['电池与供电状态', batSoc + ' · ' + pwrMode],
				['蜂窝 IPv4', w.ipv4 || '—'],
				['蜂窝 IPv6', w.ipv6 || '—'],
				['硬件温度传感器', temps],
				['内核与系统版本', 'Linux ' + (document.body.dataset.mwrtKernel || '7.3.9') + ' · mwrt ' + (document.body.dataset.mwrtVersion || '25.12.6')]
			];

			var closeBtn = E('button', { 'type': 'button', 'class': 'mwrt-dialog-close', 'aria-label': '关闭' }, [ svgEl('close') ]);
			var goModem = E('a', { 'class': 'mwrt-pill-btn mwrt-pill-tint', 'href': L.url('admin/modem/overview') }, [ '打开蜂窝状态总览 ›' ]);
			var goScreen = E('a', { 'class': 'mwrt-pill-btn mwrt-pill-glass', 'href': L.url('admin/modem/screen') }, [ '电源与屏幕设置' ]);

			var dialog = E('div', { 'class': 'mwrt-modal-dialog', 'role': 'dialog', 'aria-label': '设备实时数据' }, [
				E('div', { 'class': 'mwrt-dialog-head' }, [
					E('h3', {}, [ '设备数据 · U60 Pro' ]),
					closeBtn
				]),
				E('div', { 'class': 'mwrt-dialog-body' }, [
					E('div', { 'class': 'mwrt-tel-grid' }, cells.map(function(c) {
						return E('div', { 'class': 'mwrt-tel-cell' }, [
							E('span', { 'class': 'mwrt-tel-label' }, [ c[0] ]),
							E('span', { 'class': 'mwrt-tel-val', 'title': c[1] }, [ c[1] ])
						]);
					})),
					E('div', { 'class': 'mwrt-dialog-foot' }, [ goScreen, goModem ])
				])
			]);
			var backdrop = E('div', { 'class': 'mwrt-modal-backdrop' }, [ dialog ]);
			document.body.appendChild(backdrop);

			var close = function() {
				backdrop.classList.remove('is-open');
				self.setModalScrollLock(backdrop, false);
				window.setTimeout(function() { backdrop.remove(); }, 200);
			};
			closeBtn.addEventListener('click', close);
			backdrop.addEventListener('click', function(ev) { if (ev.target === backdrop) close(); });
			self.setModalScrollLock(backdrop, true);
			requestAnimationFrame(function() { backdrop.classList.add('is-open'); });
		});
	}
});
