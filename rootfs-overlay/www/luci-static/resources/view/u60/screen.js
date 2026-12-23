'use strict';
'require view';
'require fs';
'require rpc';
'require ui';
'require uqr';

var callFileWriteBin = rpc.declare({
	object: 'file',
	method: 'write',
	params: [ 'path', 'data', 'append', 'mode', 'base64' ]
});

function toastInfo(msg, kind) {
	try {
		var note = ui.addNotification(null, E('p', msg), kind || 'info');
		window.setTimeout(function() {
			if (note && note.parentNode) note.parentNode.removeChild(note);
		}, 2400);
		return note;
	} catch (e) {
		return null;
	}
}

var BUILTIN_THEMES = [
	{
		builtin: true, idx: 0,
		name: '地球 · 深空', short_name: '地球',
		desc: '星空穹顶与弧形蓝金晨昏线 · 默认深色毛玻璃',
		is_light: false, wp_style: 'planet',
		bg_top: '#04060c', bg_bot: '#05080f',
		wp_col1: '#2878ff', wp_col2: '#eba46e',
		card_bg: '#0d111a', card_alpha: 184,
		card_border: '#ffffff', border_alpha: 38,
		txt_main: '#ffffff', txt_sub: '#d2dcec', txt_muted: '#a2b0c6',
		accent: '#3b82f6', accent2: '#60a5fa',
		ok: '#34d399', warn: '#f5b841', bad: '#f87171',
		blur_radius: 10, star_pct: 85, wp_dim: 0
	},
	{
		builtin: true, idx: 1,
		name: '极光 · 星云', short_name: '极光',
		desc: '青蓝与星云紫双带流光 · 灵动通透暗色',
		is_light: false, wp_style: 'aurora',
		bg_top: '#080a18', bg_bot: '#060a14',
		wp_col1: '#18a5b2', wp_col2: '#4e2a91',
		card_bg: '#101426', card_alpha: 182,
		card_border: '#c8d7ff', border_alpha: 38,
		txt_main: '#ffffff', txt_sub: '#d4def4', txt_muted: '#a4b2d0',
		accent: '#6366f1', accent2: '#2dd4bf',
		ok: '#34d399', warn: '#fbbf24', bad: '#f87171',
		blur_radius: 10, star_pct: 72, wp_dim: 0
	},
	{
		builtin: true, idx: 2,
		name: '曜石 · 纯黑', short_name: '曜石',
		desc: '极简深邃暗夜底色 · 高对比度纯净卡片',
		is_light: false, wp_style: 'gradient',
		bg_top: '#040509', bg_bot: '#080a10',
		wp_col1: '#06080e', wp_col2: '#090d16',
		card_bg: '#12161f', card_alpha: 208,
		card_border: '#ffffff', border_alpha: 32,
		txt_main: '#ffffff', txt_sub: '#ced8e8', txt_muted: '#9eacc0',
		accent: '#3b82f6', accent2: '#38bdf8',
		ok: '#34d399', warn: '#f5b841', bad: '#f87171',
		blur_radius: 10, star_pct: 40, wp_dim: 0
	},
	{
		builtin: true, idx: 3,
		name: '凝霜 · 浅色', short_name: '凝霜',
		desc: '冰川晴空与白昼半透磨砂 · 清爽日间模式',
		is_light: true, wp_style: 'planet',
		bg_top: '#e2ecfa', bg_bot: '#d0e0f6',
		wp_col1: '#93c5fd', wp_col2: '#bae6fd',
		card_bg: '#ffffff', card_alpha: 196,
		card_border: '#ffffff', border_alpha: 165,
		txt_main: '#0f172a', txt_sub: '#475569', txt_muted: '#6c7a90',
		accent: '#2563eb', accent2: '#0ea5e9',
		ok: '#10b981', warn: '#d97706', bad: '#dc2626',
		blur_radius: 10, star_pct: 0, wp_dim: 0
	}
];

var STUDIO_PRESETS = [
	{
		name: '赛博 · 霓虹', short_name: '赛博',
		is_light: false, wp_style: 'aurora',
		bg_top: '#090418', bg_bot: '#05091a',
		wp_col1: '#ec4899', wp_col2: '#06b6d4',
		card_bg: '#140c28', card_alpha: 176,
		card_border: '#f472b6', border_alpha: 48,
		txt_main: '#ffffff', txt_sub: '#f3d8f8', txt_muted: '#b59ec9',
		accent: '#ec4899', accent2: '#22d3ee',
		ok: '#34d399', warn: '#fbbf24', bad: '#fb7185',
		blur_radius: 11, star_pct: 65, wp_dim: 0
	},
	{
		name: '翡翠 · 森屿', short_name: '翡翠',
		is_light: false, wp_style: 'planet',
		bg_top: '#030b09', bg_bot: '#04120e',
		wp_col1: '#10b981', wp_col2: '#84cc16',
		card_bg: '#0a1c16', card_alpha: 184,
		card_border: '#a7f3d0', border_alpha: 40,
		txt_main: '#ffffff', txt_sub: '#d1fae5', txt_muted: '#86b8a3',
		accent: '#10b981', accent2: '#34d399',
		ok: '#34d399', warn: '#f5b841', bad: '#f87171',
		blur_radius: 10, star_pct: 75, wp_dim: 0
	},
	{
		name: '落日 · 熔金', short_name: '熔金',
		is_light: false, wp_style: 'planet',
		bg_top: '#0f0608', bg_bot: '#140907',
		wp_col1: '#f97316', wp_col2: '#fb7185',
		card_bg: '#1e1010', card_alpha: 186,
		card_border: '#fed7aa', border_alpha: 42,
		txt_main: '#ffffff', txt_sub: '#fde4cf', txt_muted: '#c4a28e',
		accent: '#f59e0b', accent2: '#fb923c',
		ok: '#34d399', warn: '#fbbf24', bad: '#f87171',
		blur_radius: 10, star_pct: 60, wp_dim: 0
	},
	{
		name: '深海 · 蓝洞', short_name: '深海',
		is_light: false, wp_style: 'mesh',
		bg_top: '#03091c', bg_bot: '#021329',
		wp_col1: '#0284c7', wp_col2: '#4f46e5',
		card_bg: '#091830', card_alpha: 178,
		card_border: '#bae6fd', border_alpha: 42,
		txt_main: '#ffffff', txt_sub: '#cfe6fc', txt_muted: '#8eaecf',
		accent: '#0ea5e9', accent2: '#38bdf8',
		ok: '#34d399', warn: '#f5b841', bad: '#f87171',
		blur_radius: 12, star_pct: 45, wp_dim: 0
	},
	{
		name: '紫晶 · 幻境', short_name: '紫晶',
		is_light: false, wp_style: 'mesh',
		bg_top: '#0b0518', bg_bot: '#120824',
		wp_col1: '#8b5cf6', wp_col2: '#d946ef',
		card_bg: '#18102c', card_alpha: 180,
		card_border: '#e9d5ff', border_alpha: 44,
		txt_main: '#ffffff', txt_sub: '#e9d5ff', txt_muted: '#b29bd1',
		accent: '#8b5cf6', accent2: '#c084fc',
		ok: '#34d399', warn: '#fbbf24', bad: '#fb7185',
		blur_radius: 12, star_pct: 70, wp_dim: 0
	},
	{
		name: '樱花 · 初雪', short_name: '樱雪',
		is_light: true, wp_style: 'mesh',
		bg_top: '#fff1f5', bg_bot: '#fce7f3',
		wp_col1: '#f9a8d4', wp_col2: '#c4b5fd',
		card_bg: '#ffffff', card_alpha: 204,
		card_border: '#ffffff', border_alpha: 185,
		txt_main: '#1e1b2e', txt_sub: '#5b4b6a', txt_muted: '#8b799c',
		accent: '#e11d48', accent2: '#f43f5e',
		ok: '#10b981', warn: '#d97706', bad: '#dc2626',
		blur_radius: 11, star_pct: 0, wp_dim: 0
	}
];

function hexToRgb(hex) {
	var s = String(hex || '#000000').replace('#', '');
	if (s.length !== 6) return [ 0, 0, 0 ];
	var v = parseInt(s, 16);
	if (isNaN(v)) return [ 0, 0, 0 ];
	return [ (v >> 16) & 255, (v >> 8) & 255, v & 255 ];
}

function rgbToHex(r, g, b) {
	var cl = function(n) {
		n = Math.round(n);
		return n < 0 ? 0 : (n > 255 ? 255 : n);
	};
	return '#' + [ cl(r), cl(g), cl(b) ].map(function(x) {
		var h = x.toString(16);
		return h.length < 2 ? '0' + h : h;
	}).join('');
}

function clamp255(v) {
	v = Math.round(v);
	return v < 0 ? 0 : (v > 255 ? 255 : v);
}

function hashU32(x) {
	x = (x ^ (x >>> 16)) >>> 0;
	x = Math.imul(x, 0x7feb352d) >>> 0;
	x = (x ^ (x >>> 15)) >>> 0;
	x = Math.imul(x, 0x846ca68b) >>> 0;
	x = (x ^ (x >>> 16)) >>> 0;
	return x >>> 0;
}

function uint8ToBase64(u8) {
	var CHUNK = 8192;
	var parts = [];
	for (var i = 0; i < u8.length; i += CHUNK) {
		var sub = u8.subarray(i, Math.min(i + CHUNK, u8.length));
		parts.push(String.fromCharCode.apply(null, sub));
	}
	return window.btoa(parts.join(''));
}

function boxBlurRgba(src, dst, w, h, rad) {
	if (rad <= 0) {
		dst.set(src);
		return;
	}
	var tmp = new Uint8ClampedArray(src.length);
	var div = 2 * rad + 1;
	for (var y = 0; y < h; y++) {
		var sr = 0, sg = 0, sb = 0;
		var row = y * w;
		for (var i = -rad; i <= rad; i++) {
			var ix = i < 0 ? 0 : (i >= w ? w - 1 : i);
			var p = (row + ix) * 4;
			sr += src[p]; sg += src[p + 1]; sb += src[p + 2];
		}
		for (var x = 0; x < w; x++) {
			var dp = (row + x) * 4;
			tmp[dp] = (sr / div) | 0;
			tmp[dp + 1] = (sg / div) | 0;
			tmp[dp + 2] = (sb / div) | 0;
			tmp[dp + 3] = 255;
			var io = x - rad; if (io < 0) io = 0;
			var ii = x + rad + 1; if (ii >= w) ii = w - 1;
			var po = (row + io) * 4, pi = (row + ii) * 4;
			sr += src[pi] - src[po];
			sg += src[pi + 1] - src[po + 1];
			sb += src[pi + 2] - src[po + 2];
		}
	}
	for (var x2 = 0; x2 < w; x2++) {
		var sr2 = 0, sg2 = 0, sb2 = 0;
		for (var j = -rad; j <= rad; j++) {
			var iy = j < 0 ? 0 : (j >= h ? h - 1 : j);
			var p2 = (iy * w + x2) * 4;
			sr2 += tmp[p2]; sg2 += tmp[p2 + 1]; sb2 += tmp[p2 + 2];
		}
		for (var y2 = 0; y2 < h; y2++) {
			var dp2 = (y2 * w + x2) * 4;
			dst[dp2] = (sr2 / div) | 0;
			dst[dp2 + 1] = (sg2 / div) | 0;
			dst[dp2 + 2] = (sb2 / div) | 0;
			dst[dp2 + 3] = 255;
			var jo = y2 - rad; if (jo < 0) jo = 0;
			var ji = y2 + rad + 1; if (ji >= h) ji = h - 1;
			var pjo = (jo * w + x2) * 4, pji = (ji * w + x2) * 4;
			sr2 += tmp[pji] - tmp[pjo];
			sg2 += tmp[pji + 1] - tmp[pjo + 1];
			sb2 += tmp[pji + 2] - tmp[pjo + 2];
		}
	}
}

function roundRectPath(ctx, x, y, w, h, r) {
	r = Math.min(r, w / 2, h / 2);
	ctx.beginPath();
	ctx.moveTo(x + r, y);
	ctx.arcTo(x + w, y, x + w, y + h, r);
	ctx.arcTo(x + w, y + h, x, y + h, r);
	ctx.arcTo(x, y + h, x, y, r);
	ctx.arcTo(x, y, x + w, y, r);
	ctx.closePath();
}

return view.extend({
	load: function() {
		return Promise.all([
			L.resolveDefault(fs.read('/tmp/u60-state.json'), '{}'),
			L.resolveDefault(fs.exec('/usr/bin/u60-ctl', [ 'theme-list' ]), { stdout: '{}' })
		]).then(function(res) {
			var st = {}, tl = {};
			try { st = JSON.parse(res[0] || '{}'); } catch (e) {}
			try { tl = JSON.parse((res[1] && res[1].stdout) || '{}'); } catch (e) {}
			return { st: st, tl: tl };
		});
	},

	saveScreenCfg: function(silentMsg) {
		var pinEl = document.getElementById('u60-scr-pin');
		var pinVal = ((pinEl && pinEl.value) || '0000').trim();
		if (!/^\d{4}$/.test(pinVal)) {
			toastInfo('锁屏密码必须为 4 位纯数字（如 0000、1234）！', 'warning');
			return Promise.resolve();
		}
		var req = {
			brightness: Number(document.getElementById('u60-scr-br').value),
			timeout_sec: Number(document.getElementById('u60-scr-to').value),
			cover_enabled: document.getElementById('u60-scr-cover').checked,
			lock_enabled: document.getElementById('u60-scr-lock').checked,
			dt2w: document.getElementById('u60-scr-dt2w').checked,
			show_bat_pct: document.getElementById('u60-scr-batpct').checked,
			unit_mb_s: document.getElementById('u60-scr-unit').value === '1',
			pin: pinVal
		};
		return fs.exec('/usr/bin/u60-ctl', [ 'screen-set', JSON.stringify(req) ]).then(function(res) {
			var out = {};
			try { out = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
			if (!res || res.code !== 0 || !out.ok) {
				toastInfo('保存屏幕设置失败：' + ((out && out.error) || (res && res.stderr && res.stderr.trim()) || '执行异常'), 'warning');
				return;
			}
			toastInfo(silentMsg || '机身屏幕与锁屏设置已保存生效');
		}).catch(function(err) {
			toastInfo('保存屏幕设置失败：' + ((err && err.message) || err), 'warning');
		});
	},

	cloneThemeDraft: function(src, asNew) {
		return {
			id: asNew ? '' : (src.id || ''),
			name: asNew ? ((src.name || '新主题') + (src.builtin ? ' · 改' : '')) : (src.name || '自定义主题'),
			short_name: src.short_name || '自定',
			is_light: !!src.is_light,
			wp_style: src.wp_style || 'planet',
			bg_top: src.bg_top || '#04060c',
			bg_bot: src.bg_bot || '#05080f',
			wp_col1: src.wp_col1 || '#3b82f6',
			wp_col2: src.wp_col2 || '#f59e0b',
			card_bg: src.card_bg || (src.is_light ? '#ffffff' : '#0d111a'),
			card_alpha: (src.card_alpha != null) ? Number(src.card_alpha) : 184,
			card_border: src.card_border || '#ffffff',
			border_alpha: (src.border_alpha != null) ? Number(src.border_alpha) : (src.is_light ? 165 : 38),
			txt_main: src.txt_main || (src.is_light ? '#0f172a' : '#ffffff'),
			txt_sub: src.txt_sub || (src.is_light ? '#475569' : '#d2dcec'),
			txt_muted: src.txt_muted || (src.is_light ? '#6c7a90' : '#a2b0c6'),
			accent: src.accent || '#3b82f6',
			accent2: src.accent2 || '#60a5fa',
			ok: src.ok || (src.is_light ? '#10b981' : '#34d399'),
			warn: src.warn || (src.is_light ? '#d97706' : '#f5b841'),
			bad: src.bad || (src.is_light ? '#dc2626' : '#f87171'),
			blur_radius: (src.blur_radius != null) ? Number(src.blur_radius) : 10,
			star_pct: (src.star_pct != null) ? Number(src.star_pct) : (src.is_light ? 0 : 75),
			wp_dim: (src.wp_dim != null) ? Number(src.wp_dim) : 0,
			thumb: (!asNew && src.thumb) ? src.thumb : ''
		};
	},

	buildWallpaperCanvas: function(d) {
		var W = 320, H = 480;
		var wpCv = this._wpCanvas || (this._wpCanvas = document.createElement('canvas'));
		wpCv.width = W; wpCv.height = H;
		var wctx = wpCv.getContext('2d');
		var imgData = wctx.createImageData(W, H);
		var px = imgData.data;

		var style = d.wp_style || 'planet';
		var usedImage = false;

		if (style === 'image' && (this._uploadedImg || this._thumbImg)) {
			var srcImg = this._uploadedImg || this._thumbImg;
			var iw = srcImg.naturalWidth || srcImg.width || W;
			var ih = srcImg.naturalHeight || srcImg.height || H;
			wctx.fillStyle = d.bg_top || '#04060c';
			wctx.fillRect(0, 0, W, H);

			var fitMode = this._imgFit || 'cover';
			var zoom = (this._imgZoom || 100) / 100;
			var panX = (this._imgPanX || 0) / 100;
			var panY = (this._imgPanY || 0) / 100;

			var baseScale = (fitMode === 'contain') ? Math.min(W / iw, H / ih) : Math.max(W / iw, H / ih);
			var scale = baseScale * zoom;
			var dw = iw * scale, dh = ih * scale;
			var dx = (W - dw) * 0.5 + panX * Math.max(24, Math.abs(W - dw) * 0.5);
			var dy = (H - dh) * 0.5 + panY * Math.max(24, Math.abs(H - dh) * 0.5);
			wctx.drawImage(srcImg, dx, dy, dw, dh);

			/* Capture pure un-dimmed cropped 320x480 image for .ppm export (C applies wp_dim natively!) */
			this._rawImageCropData = wctx.getImageData(0, 0, W, H);
			imgData = wctx.getImageData(0, 0, W, H);
			px = imgData.data;
			usedImage = true;
		} else {
			this._rawImageCropData = null;
			if (style === 'image') style = 'mesh';
		}

		var tc = hexToRgb(d.bg_top);
		var bc = hexToRgb(d.bg_bot);
		var c1 = hexToRgb(d.wp_col1);
		var c2 = hexToRgb(d.wp_col2);
		var ac = hexToRgb(d.accent);

		if (!usedImage) {
			for (var y = 0; y < H; y++) {
				var fy = y / (H - 1);
				for (var x = 0; x < W; x++) {
					var r = 0, g = 0, b = 0;
					if (style === 'planet') {
						var d0 = Math.hypot(x - 266, y - 886) - 600;
						var u = (x - 188) / 124;
						if (u < 0) u = 0; if (u > 1) u = 1;
						u = u * u * (3 - 2 * u);
						r = d0 < 0 ? bc[0] : tc[0];
						g = d0 < 0 ? bc[1] : tc[1];
						b = d0 < 0 ? bc[2] : tc[2];
						var ad = Math.abs(d0);
						var haze = Math.exp(-ad / (d0 < 0 ? 34 : 26));
						var mid = Math.exp(-ad / (d0 < 0 ? 11 : 8.5));
						var rim = Math.exp(-ad / 2.5);
						var gr = (1 - u) * c1[0] + u * c2[0];
						var gg = (1 - u) * c1[1] + u * c2[1];
						var gb = (1 - u) * c1[2] + u * c2[2];
						var rr = gr * 0.45 + (d.is_light ? 255 : 240) * 0.55;
						var rg = gg * 0.45 + (d.is_light ? 255 : 244) * 0.55;
						var rb = gb * 0.45 + 255 * 0.55;
						r += gr * haze * 0.68 + gr * mid * 0.42 + rr * rim * 0.78;
						g += gg * haze * 0.68 + gg * mid * 0.42 + rg * rim * 0.78;
						b += gb * haze * 0.68 + gb * mid * 0.42 + rb * rim * 0.78;
					} else if (style === 'aurora') {
						var wave = 268 + 38 * Math.sin(x * 0.017) - x * 0.11;
						var g1 = Math.exp(-Math.abs(y - wave) / 44);
						var g2 = Math.exp(-Math.abs(y - (wave + 52)) / 58);
						r = tc[0] * (1 - fy) + bc[0] * fy + c1[0] * g1 * 0.68 + c2[0] * g2 * 0.52;
						g = tc[1] * (1 - fy) + bc[1] * fy + c1[1] * g1 * 0.68 + c2[1] * g2 * 0.52;
						b = tc[2] * (1 - fy) + bc[2] * fy + c1[2] * g1 * 0.68 + c2[2] * g2 * 0.52;
					} else if (style === 'mesh') {
						var fx = x / (W - 1);
						var tmix = 0.6 * fy + 0.4 * fx;
						r = tc[0] * (1 - tmix) + bc[0] * tmix;
						g = tc[1] * (1 - tmix) + bc[1] * tmix;
						b = tc[2] * (1 - tmix) + bc[2] * tmix;
						var dm1 = (x - 68) * (x - 68) + (y - 132) * (y - 132);
						var dm2 = (x - 254) * (x - 254) + (y - 344) * (y - 344);
						var dm3 = (x - 228) * (x - 228) + (y - 88) * (y - 88);
						var w1 = Math.exp(-dm1 / 24000) * 0.62;
						var w2 = Math.exp(-dm2 / 28000) * 0.58;
						var w3 = Math.exp(-dm3 / 19000) * 0.36;
						r = r * (1 - w1 * 0.55) + c1[0] * w1;
						g = g * (1 - w1 * 0.55) + c1[1] * w1;
						b = b * (1 - w1 * 0.55) + c1[2] * w1;
						r = r * (1 - w2 * 0.55) + c2[0] * w2;
						g = g * (1 - w2 * 0.55) + c2[1] * w2;
						b = b * (1 - w2 * 0.55) + c2[2] * w2;
						r += ac[0] * w3 * 0.45;
						g += ac[1] * w3 * 0.45;
						b += ac[2] * w3 * 0.45;
					} else {
						var fx2 = x / (W - 1);
						var tt = 0.72 * fy + 0.28 * fx2;
						if (tt < 0.5) {
							var u1 = tt * 2;
							r = tc[0] * (1 - u1) + c1[0] * u1;
							g = tc[1] * (1 - u1) + c1[1] * u1;
							b = tc[2] * (1 - u1) + c1[2] * u1;
						} else {
							var u2 = (tt - 0.5) * 2;
							r = c1[0] * (1 - u2) + bc[0] * u2;
							g = c1[1] * (1 - u2) + bc[1] * u2;
							b = c1[2] * (1 - u2) + bc[2] * u2;
						}
					}
					var idx = (y * W + x) * 4;
					px[idx] = clamp255(r);
					px[idx + 1] = clamp255(g);
					px[idx + 2] = clamp255(b);
					px[idx + 3] = 255;
				}
			}

			var sp = Number(d.star_pct || 0);
			if (sp > 0) {
				var scnt = Math.floor((200 * sp) / 100);
				for (var si = 0; si < scnt; si++) {
					var h1 = hashU32(si * 23 + 11);
					var h2 = hashU32(si * 43 + 97);
					var sx = Math.floor(((h1 % 3160) * 0.1) + 2);
					var sy = Math.floor(((h2 % 4720) * 0.1) + 2);
					var al = (55 + ((h2 >>> 16) % 130)) / 255;
					var p0 = (sy * W + sx) * 4;
					px[p0] = clamp255(px[p0] + 240 * al);
					px[p0 + 1] = clamp255(px[p0 + 1] + 246 * al);
					px[p0 + 2] = clamp255(px[p0 + 2] + 255 * al);
				}
			}
		}

		var dim = Number(d.wp_dim || 0);
		if (dim > 0) {
			var tgt = d.is_light ? 250 : 4;
			var keep = 100 - dim;
			for (var k = 0; k < W * H * 4; k += 4) {
				px[k] = ((px[k] * keep + tgt * dim) / 100) | 0;
				px[k + 1] = ((px[k + 1] * keep + tgt * dim) / 100) | 0;
				px[k + 2] = ((px[k + 2] * keep + tgt * dim) / 100) | 0;
			}
		}

		wctx.putImageData(imgData, 0, 0);

		var blurCv = this._blurCanvas || (this._blurCanvas = document.createElement('canvas'));
		blurCv.width = W; blurCv.height = H;
		var bctx = blurCv.getContext('2d');
		var blurImg = bctx.createImageData(W, H);
		var brad = Math.max(0, Math.min(18, Number(d.blur_radius != null ? d.blur_radius : 10)));
		if (brad <= 0) {
			blurImg.data.set(px);
		} else {
			var midBuf = new Uint8ClampedArray(px.length);
			boxBlurRgba(px, midBuf, W, H, Math.max(1, brad - 1));
			boxBlurRgba(midBuf, blurImg.data, W, H, Math.max(1, brad - 2));
		}
		bctx.putImageData(blurImg, 0, 0);

		return { sharp: wpCv, blur: blurCv };
	},

	renderPreviewCanvas: function() {
		var cv = document.getElementById('u60-theme-cv');
		if (!cv) return;
		var ctx = cv.getContext('2d');
		var d = this._draft;
		var wps = this.buildWallpaperCanvas(d);
		var scene = this._previewScene || 'home';

		ctx.clearRect(0, 0, 320, 480);
		ctx.drawImage(wps.sharp, 0, 0);

		var cardRgb = hexToRgb(d.card_bg);
		var brdRgb = hexToRgb(d.card_border);
		var accRgb = hexToRgb(d.accent);
		var acc2Rgb = hexToRgb(d.accent2);

		var drawGlass = function(x, y, w, h, rad, active) {
			ctx.save();
			roundRectPath(ctx, x, y, w, h, rad);
			ctx.clip();
			ctx.drawImage(wps.blur, 0, 0);
			var tr = cardRgb[0], tg = cardRgb[1], tb = cardRgb[2];
			var ta = (d.card_alpha != null ? d.card_alpha : 184) / 255;
			if (active) {
				if (!d.is_light) {
					tr = Math.round((tr * 3 + accRgb[0]) / 4);
					tg = Math.round((tg * 3 + accRgb[1]) / 4);
					tb = Math.round((tb * 3 + accRgb[2]) / 4);
					ta = 176 / 255;
				} else {
					tr = Math.round((tr * 6 + accRgb[0]) / 7);
					tg = Math.round((tg * 6 + accRgb[1]) / 7);
					tb = Math.round((tb * 6 + accRgb[2]) / 7);
				}
			}
			ctx.fillStyle = 'rgba(' + tr + ',' + tg + ',' + tb + ',' + ta.toFixed(3) + ')';
			ctx.fillRect(x, y, w, h);
			ctx.restore();

			ctx.save();
			roundRectPath(ctx, x + 0.5, y + 0.5, w - 1, h - 1, rad);
			var ba = active ? 0.55 : ((d.border_alpha != null ? d.border_alpha : 38) / 255);
			var bc = active ? acc2Rgb : brdRgb;
			ctx.strokeStyle = 'rgba(' + bc[0] + ',' + bc[1] + ',' + bc[2] + ',' + ba.toFixed(3) + ')';
			ctx.lineWidth = 1;
			ctx.stroke();
			ctx.restore();
		};

		var drawNum = function(txt, x, y, pxSize, col, align) {
			ctx.save();
			ctx.fillStyle = col;
			ctx.textAlign = align || 'left';
			ctx.textBaseline = 'middle';
			ctx.font = '700 ' + pxSize + 'px "DIN Alternate", "Bahnschrift", "Arial Narrow", system-ui, sans-serif';
			ctx.translate(x, y);
			ctx.scale(0.76, 1.0);
			ctx.fillText(txt, 0, 0);
			ctx.restore();
		};

		/* Top Status Bar */
		ctx.fillStyle = d.txt_main;
		ctx.textBaseline = 'middle';
		ctx.textAlign = 'left';
		if (scene === 'cover') {
			ctx.font = '600 13px system-ui, -apple-system, sans-serif';
			ctx.fillText('中国移动 5G', 30, 14);
		} else {
			drawNum('19:30', 12, 14, 16, d.txt_main, 'left');
			drawNum('5G', 214, 14, 15, d.txt_main, 'left');
		}
		for (var sb = 0; sb < 4; sb++) {
			var bh = 3 + sb * 3;
			ctx.fillStyle = d.txt_main;
			ctx.fillRect((scene === 'cover' ? 12 : 231) + sb * 4, 20 - bh, 2.8, bh);
		}
		drawNum('80%', 278, 14, 14, d.txt_main, 'right');
		ctx.strokeStyle = d.txt_sub;
		ctx.lineWidth = 1;
		roundRectPath(ctx, 283, 8, 23, 12, 3);
		ctx.stroke();
		ctx.fillStyle = '#48dae2';
		roundRectPath(ctx, 285, 10, 16, 8, 2);
		ctx.fill();

		if (scene === 'cover') {
			ctx.textAlign = 'center';
			ctx.fillStyle = d.txt_sub;
			ctx.font = '500 13px system-ui, sans-serif';
			ctx.fillText('11月25日 星期三', 160, 50);
			drawNum('19:30', 160, 114, 78, d.txt_main, 'center');

			var rings = [
				{ cx: 64,  pct: 0.18, col: d.accent2, val: '18%', lbl: 'CPU' },
				{ cx: 160, pct: 0.78, col: d.ok,      val: '5G',  lbl: 'N41' },
				{ cx: 256, pct: 0.45, col: d.accent,  val: '89.0', sub: 'GB', lbl: '流量' }
			];
			rings.forEach(function(rg) {
				ctx.beginPath();
				ctx.arc(rg.cx, 218, 29, 0, Math.PI * 2);
				ctx.strokeStyle = d.is_light ? 'rgba(15,23,42,0.12)' : 'rgba(255,255,255,0.13)';
				ctx.lineWidth = 4.5;
				ctx.stroke();

				ctx.beginPath();
				ctx.arc(rg.cx, 218, 29, -Math.PI / 2, -Math.PI / 2 + Math.PI * 2 * rg.pct);
				ctx.strokeStyle = rg.col;
				ctx.lineWidth = 4.5;
				ctx.lineCap = 'round';
				ctx.stroke();

				if (rg.sub) {
					drawNum(rg.val, rg.cx, 212, 16, d.txt_main, 'center');
					ctx.fillStyle = d.txt_sub;
					ctx.font = '500 10px system-ui, sans-serif';
					ctx.textAlign = 'center';
					ctx.fillText(rg.sub, rg.cx, 228);
				} else {
					drawNum(rg.val, rg.cx, 219, 18, d.txt_main, 'center');
				}
				ctx.fillStyle = d.txt_muted;
				ctx.font = '500 11px system-ui, sans-serif';
				ctx.textAlign = 'center';
				ctx.fillText(rg.lbl, rg.cx, 266);
			});

			drawGlass(18, 306, 284, 78, 16, false);
			drawGlass(10, 296, 300, 82, 18, false);
			ctx.fillStyle = '#7c3aed';
			roundRectPath(ctx, 22, 310, 34, 34, 9);
			ctx.fill();
			ctx.strokeStyle = '#ffffff';
			ctx.lineWidth = 1.6;
			ctx.beginPath(); ctx.arc(34.5, 326.5, 3.8, 0, Math.PI * 2); ctx.stroke();
			ctx.beginPath(); ctx.arc(43.5, 326.5, 3.8, 0, Math.PI * 2); ctx.stroke();
			ctx.beginPath(); ctx.moveTo(34.5, 330.3); ctx.lineTo(43.5, 330.3); ctx.stroke();

			ctx.textAlign = 'left';
			ctx.fillStyle = d.txt_main;
			ctx.font = '600 14px system-ui, sans-serif';
			ctx.fillText('语音留言 · 10086', 66, 315);
			ctx.fillStyle = d.txt_sub;
			ctx.font = '400 12px system-ui, sans-serif';
			ctx.fillText('新语音留言 · 时长 26 秒', 66, 338);
			ctx.fillStyle = d.txt_muted;
			ctx.font = '400 11px system-ui, sans-serif';
			ctx.fillText('未读留言 · 请前往网页后台收听', 66, 359);
			ctx.textAlign = 'right';
			ctx.fillText('现在', 296, 315);
			drawNum('1/3 ›', 296, 359, 12, d.accent2, 'right');

			drawGlass(106, 438, 108, 26, 13, false);
			ctx.textAlign = 'center';
			ctx.fillStyle = d.txt_sub;
			ctx.font = '500 12px system-ui, sans-serif';
			ctx.fillText('⌃ 上滑解锁', 160, 451);
			ctx.textAlign = 'left';
		} else if (scene === 'shade') {
			var qLbls = [ '数据', '飞行', '反充', '工具', '设置' ];
			for (var qi = 0; qi < 5; qi++) {
				var qx = 10 + qi * 61;
				drawGlass(qx, 32, 56, 58, 14, qi === 0);
				ctx.fillStyle = (qi === 0) ? d.accent : (qi === 3 ? d.accent2 : (d.is_light ? '#94a3b8' : '#475569'));
				roundRectPath(ctx, qx + 14, 38, 28, 28, 8);
				ctx.fill();
				ctx.textAlign = 'center';
				ctx.fillStyle = d.txt_main;
				ctx.font = '500 11px system-ui, sans-serif';
				ctx.fillText(qLbls[qi], qx + 28, 78);
			}
			drawGlass(10, 98, 300, 46, 15, false);
			ctx.fillStyle = d.warn;
			ctx.beginPath(); ctx.arc(28, 121, 5, 0, Math.PI * 2); ctx.fill();
			ctx.fillStyle = d.is_light ? 'rgba(15,23,42,0.12)' : 'rgba(255,255,255,0.16)';
			roundRectPath(ctx, 46, 115, 210, 12, 6); ctx.fill();
			ctx.fillStyle = d.accent2;
			roundRectPath(ctx, 46, 115, 145, 12, 6); ctx.fill();
			ctx.fillStyle = '#ffffff';
			ctx.beginPath(); ctx.arc(191, 121, 8, 0, Math.PI * 2); ctx.fill();
			drawNum('70%', 298, 121, 14, d.txt_main, 'right');

			ctx.textAlign = 'left';
			ctx.fillStyle = d.txt_main;
			ctx.font = '600 14px system-ui, sans-serif';
			ctx.fillText('通知中心', 14, 165);
			ctx.fillStyle = d.accent;
			roundRectPath(ctx, 76, 156, 22, 18, 9); ctx.fill();
			drawNum('3', 87, 165, 12, '#ffffff', 'center');

			var cards = [
				{ col: '#7c3aed', t: '语音留言 · 10086', s1: '新语音留言 · 时长 26 秒', s2: '未读留言 · 请前往网页后台收听', r: '3分钟前' },
				{ col: d.bad,     t: '未接来电 · 021-50808888', s1: '5G VoNR 呼入未接听', s2: '点击查看记录 · 左滑可清除通知', r: '18分钟前' },
				{ col: d.accent,  t: '系统状态', s1: 'IPAv5.5 + WDI3 硬件直通已就绪', s2: 'mwrt.me · 192.168.0.1', r: '刚刚' }
			];
			cards.forEach(function(it, ci) {
				var ry = 184 + ci * 82;
				drawGlass(10, ry, 300, 76, 16, false);
				ctx.fillStyle = it.col;
				roundRectPath(ctx, 20, ry + 12, 32, 32, 8); ctx.fill();
				ctx.textAlign = 'left';
				ctx.fillStyle = d.txt_main;
				ctx.font = '600 13px system-ui, sans-serif';
				ctx.fillText(it.t, 60, ry + 20);
				ctx.fillStyle = d.txt_sub;
				ctx.font = '400 12px system-ui, sans-serif';
				ctx.fillText(it.s1, 60, ry + 41);
				ctx.fillStyle = d.txt_muted;
				ctx.font = '400 11px system-ui, sans-serif';
				ctx.fillText(it.s2, 60, ry + 60);
				ctx.textAlign = 'right';
				ctx.fillText(it.r, 298, ry + 20);
			});
			ctx.fillStyle = d.txt_muted;
			roundRectPath(ctx, 132, 466, 56, 5, 2.5); ctx.fill();
			ctx.textAlign = 'left';
		} else {
			/* Exact u60-screen-ui Home Bento Dashboard (matches physical LCD 1:1) */
			drawGlass(10, 34, 300, 90, 16, false);
			drawNum('5G', 26, 68, 44, d.txt_main, 'left');
			ctx.textAlign = 'right';
			ctx.fillStyle = d.ok;
			ctx.font = '600 12px system-ui, sans-serif';
			ctx.fillText('● 信号良好', 294, 68);
			ctx.textAlign = 'left';
			ctx.fillStyle = d.txt_sub;
			ctx.font = '400 12px system-ui, sans-serif';
			ctx.fillText('中国移动 · n41', 24, 106);
			ctx.textAlign = 'right';
			ctx.fillStyle = d.txt_muted;
			ctx.font = '400 11px system-ui, sans-serif';
			ctx.fillText('-86 dBm · SINR 16.5', 294, 106);

			/* Card 2: Full-width Dual Speed + Sparkline Card (y=132, h=124) */
			drawGlass(10, 132, 300, 124, 16, false);
			ctx.textAlign = 'left';
			ctx.fillStyle = d.accent2;
			ctx.font = '600 12px system-ui, sans-serif';
			ctx.fillText('↓', 24, 152);
			ctx.fillStyle = d.txt_muted;
			ctx.fillText('下行', 38, 152);
			drawNum('12.8', 24, 182, 34, d.txt_main, 'left');
			ctx.fillStyle = d.txt_muted;
			ctx.font = '400 11px system-ui, sans-serif';
			ctx.fillText('Mbps', 79, 188);

			ctx.textAlign = 'right';
			ctx.fillStyle = d.warn;
			ctx.font = '600 12px system-ui, sans-serif';
			ctx.fillText('↑', 262, 152);
			ctx.fillStyle = d.txt_muted;
			ctx.fillText('上行', 294, 152);
			drawNum('2.4', 256, 182, 34, d.txt_main, 'right');
			ctx.fillStyle = d.txt_muted;
			ctx.font = '400 11px system-ui, sans-serif';
			ctx.fillText('Mbps', 294, 188);

			ctx.strokeStyle = d.accent2;
			ctx.lineWidth = 1.8;
			ctx.beginPath();
			[ 242, 232, 236, 220, 222, 238, 212, 236, 230, 238, 224, 214, 236, 231, 228 ].forEach(function(py, pi) {
				var px2 = 24 + pi * 19.3;
				if (pi === 0) ctx.moveTo(px2, py); else ctx.lineTo(px2, py);
			});
			ctx.stroke();
			ctx.strokeStyle = d.warn;
			ctx.lineWidth = 1.4;
			ctx.beginPath();
			[ 244, 241, 243, 238, 242, 242, 239, 243, 241, 243, 239, 241, 242, 241, 240 ].forEach(function(py, pi) {
				var px2 = 24 + pi * 19.3;
				if (pi === 0) ctx.moveTo(px2, py); else ctx.lineTo(px2, py);
			});
			ctx.stroke();

			/* Card 3: Traffic & Clients Row (y=264, h=90) */
			drawGlass(10, 264, 146, 90, 16, false);
			ctx.textAlign = 'left';
			ctx.fillStyle = d.txt_muted;
			ctx.font = '500 12px system-ui, sans-serif';
			ctx.fillText('今日流量 ›', 22, 284);
			drawNum('651', 22, 312, 28, d.txt_main, 'left');
			ctx.fillStyle = d.txt_muted;
			ctx.font = '400 11px system-ui, sans-serif';
			ctx.fillText('MB', 62, 316);
			ctx.fillText('本月 88.9 GB (29%)', 22, 339);

			drawGlass(164, 264, 146, 90, 16, false);
			ctx.fillStyle = d.txt_muted;
			ctx.font = '500 12px system-ui, sans-serif';
			ctx.fillText('接入终端 ›', 176, 284);
			drawNum('1', 176, 312, 28, d.txt_main, 'left');
			ctx.fillStyle = d.txt_muted;
			ctx.font = '400 11px system-ui, sans-serif';
			ctx.fillText('台', 192, 316);
			ctx.fillStyle = d.txt_sub;
			ctx.fillText('无线 5G 在线', 176, 339);

			/* Card 4: Power & Segmented Battery Card (y=362, h=92) */
			drawGlass(10, 362, 300, 92, 16, false);
			ctx.fillStyle = d.txt_main;
			ctx.font = '500 12px system-ui, sans-serif';
			ctx.fillText('旁路直供 · 电量 80%', 22, 382);
			ctx.textAlign = 'right';
			ctx.fillStyle = d.accent2;
			ctx.fillText('充电保护 ›', 296, 382);
			drawNum('80', 22, 412, 30, d.txt_main, 'left');
			ctx.textAlign = 'left';
			ctx.fillStyle = d.txt_muted;
			ctx.font = '400 11px system-ui, sans-serif';
			ctx.fillText('%', 50, 416);
			for (var bi = 0; bi < 20; bi++) {
				ctx.fillStyle = (bi < 16) ? d.ok : (d.is_light ? 'rgba(15,23,42,0.12)' : 'rgba(255,255,255,0.14)');
				roundRectPath(ctx, 84 + bi * 10.2, 405, 6.2, 14, 2);
				ctx.fill();
			}
			ctx.fillStyle = d.txt_muted;
			ctx.fillText('预计可用 11小时2分', 22, 439);
			ctx.textAlign = 'right';
			ctx.fillText('输入 1.9 W', 296, 439);
			ctx.textAlign = 'left';

			/* Bottom Page Dots */
			ctx.fillStyle = d.txt_muted;
			ctx.beginPath(); ctx.arc(146, 468, 2.5, 0, Math.PI * 2); ctx.fill();
			ctx.fillStyle = d.txt_main;
			roundRectPath(ctx, 154, 465.5, 12, 5, 2.5); ctx.fill();
			ctx.fillStyle = d.txt_muted;
			ctx.beginPath(); ctx.arc(174, 468, 2.5, 0, Math.PI * 2); ctx.fill();
		}
	},

	extractPaletteFromImage: function() {
		if (!this._uploadedImg && !this._thumbImg) {
			toastInfo('请先上传一张壁纸图片，再提取配色', 'warning');
			return;
		}
		this.buildWallpaperCanvas(this._draft);
		var crop = this._rawImageCropData;
		if (!crop) return;
		var data = crop.data;
		var lumSum = 0, cnt = 0;
		var buckets = [];
		for (var b = 0; b < 12; b++) buckets.push({ n: 0, r: 0, g: 0, b: 0, sat: 0 });

		for (var i = 0; i < data.length; i += 16) {
			var r = data[i], g = data[i + 1], bl = data[i + 2];
			var mx = Math.max(r, g, bl), mn = Math.min(r, g, bl);
			var lum = 0.299 * r + 0.587 * g + 0.114 * bl;
			lumSum += lum;
			cnt++;
			var dlt = mx - mn;
			var sat = mx === 0 ? 0 : dlt / mx;
			if (sat < 0.18 || mx < 38 || mn > 235) continue;
			var hue = 0;
			if (dlt > 0) {
				if (mx === r) hue = ((g - bl) / dlt) % 6;
				else if (mx === g) hue = (bl - r) / dlt + 2;
				else hue = (r - g) / dlt + 4;
				hue *= 60;
				if (hue < 0) hue += 360;
			}
			var bi = Math.floor(hue / 30) % 12;
			buckets[bi].n++;
			buckets[bi].r += r;
			buckets[bi].g += g;
			buckets[bi].b += bl;
			buckets[bi].sat += sat;
		}

		buckets.sort(function(a, b2) { return (b2.n * (0.6 + b2.sat / (b2.n || 1))) - (a.n * (0.6 + a.sat / (a.n || 1))); });
		var avgLum = cnt ? (lumSum / cnt) : 80;
		var d = this._draft;

		if (buckets[0].n > 10) {
			var p1 = buckets[0];
			d.accent = rgbToHex(p1.r / p1.n, p1.g / p1.n, p1.b / p1.n);
			var p2 = (buckets[1] && buckets[1].n > 8) ? buckets[1] : p1;
			d.accent2 = rgbToHex(Math.min(255, p2.r / p2.n + 26), Math.min(255, p2.g / p2.n + 26), Math.min(255, p2.b / p2.n + 26));
			if (!d.is_light) {
				d.card_bg = rgbToHex((p1.r / p1.n) * 0.16 + 8, (p1.g / p1.n) * 0.16 + 10, (p1.b / p1.n) * 0.18 + 16);
			}
		}
		if (!d.is_light && avgLum > 150 && d.wp_dim < 22) {
			d.wp_dim = 26;
		}
		this.syncStudioInputsFromDraft();
		this.renderPreviewCanvas();
		toastInfo('已根据壁纸画面智能提取强调色与毛玻璃底色');
	},

	buildPpmBytesAndThumb: function() {
		var W = 320, H = 480;
		this.buildWallpaperCanvas(this._draft);
		var crop = this._rawImageCropData;
		if (!crop) return null;

		var header = 'P6\n320 480\n255\n';
		var ppm = new Uint8Array(header.length + W * H * 3);
		for (var hi = 0; hi < header.length; hi++)
			ppm[hi] = header.charCodeAt(hi);

		var src = crop.data;
		var o = header.length;
		for (var i = 0; i < W * H * 4; i += 4) {
			ppm[o++] = src[i];
			ppm[o++] = src[i + 1];
			ppm[o++] = src[i + 2];
		}

		var tcv = document.createElement('canvas');
		tcv.width = 96; tcv.height = 144;
		var tctx = tcv.getContext('2d');
		tctx.drawImage(this._wpCanvas, 0, 0, 96, 144);
		var thumbUrl = tcv.toDataURL('image/jpeg', 0.78);
		return { ppm: ppm, thumb: thumbUrl };
	},

	uploadPpmInChunks: function(ppmBytes, onProgress) {
		var CHUNK = 36000; /* Divisible by 3 -> clean Base64 chunking (< 49KB RPC frame) */
		var total = ppmBytes.length;
		var offset = 0;
		var step = 0;
		var totalSteps = Math.ceil(total / CHUNK);

		var next = function() {
			if (offset >= total) return Promise.resolve();
			var end = Math.min(offset + CHUNK, total);
			var b64 = uint8ToBase64(ppmBytes.subarray(offset, end));
			var isAppend = (step > 0);
			step++;
			offset = end;
			if (onProgress) onProgress(step, totalSteps);
			return callFileWriteBin('/tmp/.u60-theme-wp.ppm', b64, isAppend, 384, true).then(next);
		};
		return next();
	},

	saveCustomTheme: function(applyNow) {
		var self = this;
		var d = this._draft;
		d.name = (document.getElementById('ct-name').value || '').trim() || '自定义主题';
		d.short_name = (document.getElementById('ct-short').value || '').trim() || d.name.slice(0, 3);

		var btnSaveApply = document.getElementById('ct-btn-save-apply');
		var origTxt = btnSaveApply ? btnSaveApply.textContent : '';
		var setBusy = function(txt, dis) {
			if (btnSaveApply) {
				btnSaveApply.disabled = !!dis;
				btnSaveApply.textContent = txt;
			}
		};

		var payload = Object.assign({}, d, { apply: !!applyNow });
		var prepPromise = Promise.resolve();

		if (d.wp_style === 'image') {
			if (this._uploadedImg && (this._imgDirty || !d.id || !d.thumb)) {
				var built = this.buildPpmBytesAndThumb();
				if (!built) {
					toastInfo('生成 320×480 壁纸数据失败，请重新选择图片', 'warning');
					return Promise.resolve();
				}
				payload.thumb = built.thumb;
				setBusy('正在上传壁纸 (0%)...', true);
				prepPromise = this.uploadPpmInChunks(built.ppm, function(cur, tot) {
					setBusy('正在上传壁纸 (' + Math.round((cur * 100) / tot) + '%)...', true);
				}).then(function() {
					self._imgDirty = false;
				});
			} else if (!d.id && !d.thumb) {
				toastInfo('请先点击「选择壁纸图片」上传一张图片！', 'warning');
				return Promise.resolve();
			}
		}

		return prepPromise.then(function() {
			setBusy('正在写入主题配置...', true);
			return fs.write('/tmp/.u60-theme-req.json', JSON.stringify(payload));
		}).then(function() {
			return fs.exec('/usr/bin/u60-ctl', [ 'theme-save', '/tmp/.u60-theme-req.json' ]);
		}).then(function(res) {
			setBusy(origTxt, false);
			var out = {};
			try { out = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
			if (!out.ok) {
				toastInfo(out.error || '保存主题失败', 'warning');
				return;
			}
			self._customThemes = out.custom_themes || [];
			self._activeTheme = out.active_theme != null ? out.active_theme : self._activeTheme;
			self._draft.id = out.id || self._draft.id;
			if (out.id) {
				var saved = self._customThemes.find(function(x) { return x.id === out.id; });
				if (saved && saved.thumb) {
					self._draft.thumb = saved.thumb;
					if (!self._uploadedImg)
						self.loadThumbPreviewImg(saved.thumb);
				}
			}
			self.refreshGalleryDom();
			self.syncStudioHeaderBadge();
			toastInfo(applyNow ? ('主题「' + d.name + '」已保存并立即应用到机身小屏幕！') : ('主题「' + d.name + '」已保存到主题库'));
		}).catch(function(err) {
			setBusy(origTxt, false);
			toastInfo('保存出错：' + (err && err.message ? err.message : String(err)), 'warning');
		});
	},

	applyThemeIdx: function(idx, label) {
		var self = this;
		return fs.exec('/usr/bin/u60-ctl', [ 'screen-set', JSON.stringify({ theme: idx }) ]).then(function(res) {
			var out = {};
			try { out = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
			if (!res || res.code !== 0 || !out.ok) {
				toastInfo('切换屏幕主题失败：' + ((out && out.error) || '执行异常'), 'warning');
				return;
			}
			self._activeTheme = idx;
			self.refreshGalleryDom();
			toastInfo('已切换机身小屏幕主题为「' + label + '」');
		}).catch(function(err) {
			toastInfo('切换屏幕主题失败：' + ((err && err.message) || err), 'warning');
		});
	},

	deleteCustomTheme: function(item) {
		var self = this;
		if (!window.confirm('确定删除自定义主题「' + item.name + '」吗？')) return;
		fs.exec('/usr/bin/u60-ctl', [ 'theme-delete', item.id ]).then(function(res) {
			var out = {};
			try { out = JSON.parse((res && res.stdout) || '{}'); } catch (e) {}
			self._customThemes = out.custom_themes || [];
			self._activeTheme = out.active_theme != null ? out.active_theme : 0;
			if (self._draft.id === item.id) {
				self._draft.id = '';
				self.syncStudioHeaderBadge();
			}
			self.refreshGalleryDom();
			toastInfo('已删除主题「' + item.name + '」');
		});
	},

	exportThemeJson: function(item) {
		var clean = Object.assign({}, item);
		delete clean.builtin;
		delete clean.idx;
		var blob = new Blob([ JSON.stringify(clean, null, 2) ], { type: 'application/json' });
		var a = document.createElement('a');
		a.href = URL.createObjectURL(blob);
		a.download = 'u60-theme-' + (item.short_name || item.name || 'custom') + '.json';
		document.body.appendChild(a);
		a.click();
		document.body.removeChild(a);
		window.setTimeout(function() { URL.revokeObjectURL(a.href); }, 1500);
	},

	loadThumbPreviewImg: function(dataUrl) {
		var self = this;
		if (!dataUrl) {
			this._thumbImg = null;
			this.renderPreviewCanvas();
			return;
		}
		var im = new Image();
		im.onload = function() {
			self._thumbImg = im;
			self.renderPreviewCanvas();
		};
		im.src = dataUrl;
	},

	loadThemeIntoStudio: function(src, asNew) {
		this._draft = this.cloneThemeDraft(src, asNew);
		this._uploadedImg = null;
		this._imgDirty = false;
		this._imgZoom = 100;
		this._imgPanX = 0;
		this._imgPanY = 0;
		this.syncStudioInputsFromDraft();
		this.syncStudioHeaderBadge();
		if (this._draft.wp_style === 'image' && this._draft.thumb) {
			this.loadThumbPreviewImg(this._draft.thumb);
		} else {
			this._thumbImg = null;
			this.renderPreviewCanvas();
		}
		var stBox = document.getElementById('u60-theme-studio-sec');
		if (stBox && stBox.scrollIntoView) stBox.scrollIntoView({ behavior: 'smooth', block: 'start' });
	},

	syncStudioHeaderBadge: function() {
		var badge = document.getElementById('ct-edit-mode-badge');
		if (!badge) return;
		if (this._draft.id) {
			badge.textContent = '正在编辑已保存主题：' + (this._draft.name || this._draft.id);
			badge.style.background = 'rgba(245, 158, 11, 0.16)';
			badge.style.color = '#d97706';
		} else {
			badge.textContent = '新建自定义主题模式';
			badge.style.background = 'rgba(59, 130, 246, 0.14)';
			badge.style.color = '#2563eb';
		}
	},

	syncStudioInputsFromDraft: function() {
		var d = this._draft;
		var setVal = function(id, v) { var el = document.getElementById(id); if (el) el.value = v; };
		var setTxt = function(id, v) { var el = document.getElementById(id); if (el) el.textContent = v; };

		setVal('ct-name', d.name || '');
		setVal('ct-short', d.short_name || '');
		setVal('ct-light', d.is_light ? '1' : '0');
		setVal('ct-wp-style', d.wp_style || 'planet');

		var colorKeys = [ 'bg_top', 'bg_bot', 'wp_col1', 'wp_col2', 'card_bg', 'card_border', 'accent', 'accent2', 'txt_main', 'txt_sub', 'txt_muted' ];
		colorKeys.forEach(function(k) {
			setVal('ct-col-' + k, d[k]);
			setVal('ct-hex-' + k, d[k]);
		});

		var caPct = Math.round((d.card_alpha * 100) / 255);
		var baPct = Math.round((d.border_alpha * 100) / 255);
		setVal('ct-card-alpha', String(caPct));
		setTxt('ct-card-alpha-val', caPct + '%');
		setVal('ct-brd-alpha', String(baPct));
		setTxt('ct-brd-alpha-val', baPct + '%');
		setVal('ct-blur', String(d.blur_radius));
		setTxt('ct-blur-val', d.blur_radius + ' px');
		setVal('ct-star', String(d.star_pct));
		setTxt('ct-star-val', d.star_pct + '%');
		setVal('ct-dim', String(d.wp_dim));
		setTxt('ct-dim-val', d.wp_dim + '%');

		var imgWrap = document.getElementById('ct-img-upload-box');
		var procColors = document.getElementById('ct-proc-wp-colors');
		if (imgWrap) imgWrap.style.display = (d.wp_style === 'image') ? 'flex' : 'none';
		if (procColors) procColors.style.display = (d.wp_style === 'image') ? 'none' : 'grid';
	},

	buildMiniCardThumbStyle: function(t) {
		if (t.wp_style === 'image' && t.thumb) {
			return 'background-image:url(' + t.thumb + ');background-size:cover;background-position:center;';
		}
		if (t.wp_style === 'aurora') {
			return 'background:radial-gradient(120% 70% at 25% 60%, ' + t.wp_col1 + '88 0%, transparent 65%), radial-gradient(110% 70% at 80% 72%, ' + t.wp_col2 + '88 0%, transparent 65%), linear-gradient(180deg, ' + t.bg_top + ', ' + t.bg_bot + ');';
		}
		if (t.wp_style === 'mesh') {
			return 'background:radial-gradient(85% 65% at 22% 28%, ' + t.wp_col1 + 'aa 0%, transparent 68%), radial-gradient(85% 65% at 82% 75%, ' + t.wp_col2 + 'aa 0%, transparent 68%), linear-gradient(145deg, ' + t.bg_top + ', ' + t.bg_bot + ');';
		}
		if (t.wp_style === 'planet') {
			return 'background:radial-gradient(130% 55% at 65% 96%, ' + t.wp_col2 + 'cc 0%, ' + t.wp_col1 + '99 28%, transparent 62%), linear-gradient(180deg, ' + t.bg_top + ' 0%, ' + t.bg_bot + ' 100%);';
		}
		return 'background:linear-gradient(155deg, ' + t.bg_top + ' 0%, ' + (t.wp_col1 || t.bg_bot) + ' 52%, ' + t.bg_bot + ' 100%);';
	},

	refreshGalleryDom: function() {
		var host = document.getElementById('u60-theme-gallery');
		if (!host) return;
		var self = this;
		host.innerHTML = '';

		var all = BUILTIN_THEMES.concat(this._customThemes.map(function(ct, i) {
			return Object.assign({}, ct, { builtin: false, idx: 4 + i });
		}));

		all.forEach(function(t) {
			var isAct = (self._activeTheme === t.idx);
			var cardRgba = hexToRgb(t.card_bg || '#0d111a');
			var glassCss = 'background:rgba(' + cardRgba[0] + ',' + cardRgba[1] + ',' + cardRgba[2] + ',' + ((t.card_alpha || 184) / 255 * 0.85).toFixed(2) + ');border:1px solid rgba(255,255,255,0.22);backdrop-filter:blur(6px);-webkit-backdrop-filter:blur(6px);';

			var miniScreen = E('div', {
				'style': 'width:80px;height:120px;border-radius:11px;padding:7px;display:flex;flex-direction:column;justify-content:space-between;flex-shrink:0;position:relative;overflow:hidden;box-shadow:0 6px 16px rgba(0,0,0,0.22);border:1px solid rgba(255,255,255,0.18);cursor:pointer;' + self.buildMiniCardThumbStyle(t),
				'click': function() { self.applyThemeIdx(t.idx, t.name); }
			}, [
				E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;font-size:8px;font-weight:700;color:' + t.txt_main + ';' }, [
					E('span', {}, [ '5G' ]),
					E('span', { 'style': 'width:12px;height:6px;border-radius:2px;background:' + t.ok + ';display:inline-block;' })
				]),
				E('div', { 'style': 'text-align:center;font-family:system-ui,sans-serif;font-weight:800;font-size:19px;transform:scaleX(0.76);color:' + t.txt_main + ';' }, [ '19:30' ]),
				E('div', { 'style': 'border-radius:7px;padding:5px;' + glassCss }, [
					E('div', { 'style': 'display:flex;align-items:center;justify-content:space-between;margin-bottom:4px;' }, [
						E('span', { 'style': 'font-size:9px;font-weight:700;color:' + t.txt_main + ';' }, [ t.short_name || 'U60' ]),
						E('span', { 'style': 'width:14px;height:8px;border-radius:4px;background:' + t.accent + ';display:inline-block;' })
					]),
					E('div', { 'style': 'height:4px;border-radius:2px;background:' + t.accent2 + ';width:72%;' })
				])
			]);

			var actions = [
				E('button', {
					'class': isAct ? 'cbi-button cbi-button-apply' : 'cbi-button cbi-button-action',
					'style': 'padding:3px 10px;font-size:12px;min-height:28px;',
					'click': function() { self.applyThemeIdx(t.idx, t.name); }
				}, [ isAct ? '✓ 当前使用中' : '立即应用' ])
			];

			if (t.builtin) {
				actions.push(E('button', {
					'class': 'cbi-button',
					'style': 'padding:3px 9px;font-size:12px;min-height:28px;',
					'click': function() {
						self.loadThemeIntoStudio(t, true);
						toastInfo('已载入「' + t.name + '」参数作为制作模板');
					}
				}, [ '以此为模板' ]));
			} else {
				actions.push(E('button', {
					'class': 'cbi-button',
					'style': 'padding:3px 9px;font-size:12px;min-height:28px;',
					'click': function() {
						self.loadThemeIntoStudio(t, false);
						toastInfo('正在编辑主题「' + t.name + '」');
					}
				}, [ '编辑' ]));
				actions.push(E('button', {
					'class': 'cbi-button',
					'style': 'padding:3px 9px;font-size:12px;min-height:28px;',
					'click': function() { self.exportThemeJson(t); }
				}, [ '导出' ]));
				actions.push(E('button', {
					'class': 'cbi-button cbi-button-remove',
					'style': 'padding:3px 9px;font-size:12px;min-height:28px;',
					'click': function() { self.deleteCustomTheme(t); }
				}, [ '删除' ]));
			}

			var styleTagMap = { planet: '星球地平线', aurora: '极光流彩', mesh: '流体弥散', gradient: '极简渐变', image: '图片壁纸' };
			var cardEl = E('div', {
				'style': 'display:flex;gap:14px;padding:14px;border-radius:14px;align-items:center;transition:all .15s ease;' +
					(isAct
						? 'border:2px solid #3b82f6;background:rgba(59,130,246,0.07);box-shadow:0 4px 14px rgba(59,130,246,0.12);'
						: 'border:1px solid rgba(148,163,184,0.25);background:rgba(148,163,184,0.04);')
			}, [
				miniScreen,
				E('div', { 'style': 'flex:1;min-width:0;display:flex;flex-direction:column;gap:6px;' }, [
					E('div', { 'style': 'display:flex;align-items:center;gap:6px;flex-wrap:wrap;' }, [
						E('strong', { 'style': 'font-size:14px;' }, [ t.name ]),
						E('span', {
							'style': 'font-size:11px;padding:1px 7px;border-radius:999px;font-weight:600;' +
								(t.builtin ? 'background:rgba(100,116,139,0.16);color:#64748b;' : 'background:rgba(139,92,246,0.16);color:#7c3aed;')
						}, [ t.builtin ? '官方内置' : '自制主题' ]),
						E('span', {
							'style': 'font-size:11px;padding:1px 7px;border-radius:999px;background:rgba(14,165,233,0.13);color:#0284c7;'
						}, [ styleTagMap[t.wp_style] || '动态壁纸' ])
					]),
					E('div', { 'style': 'font-size:12px;opacity:0.75;line-height:1.4;' }, [
						t.desc || ((t.is_light ? '浅色凝霜' : '深色毛玻璃') + ' · 模糊 ' + (t.blur_radius ?? 10) + 'px · 不透明度 ' + Math.round(((t.card_alpha || 184) * 100) / 255) + '%')
					]),
					E('div', { 'style': 'display:flex;align-items:center;gap:6px;margin:2px 0;' }, [
						[ t.bg_top, t.wp_col1 || t.accent, t.accent, t.accent2, t.card_bg ].map(function(col) {
							return E('span', {
								'title': col,
								'style': 'width:15px;height:15px;border-radius:50%;display:inline-block;border:1px solid rgba(128,128,128,0.35);background:' + col + ';'
							});
						})
					].reduce(function(a, b) { return a.concat(b); }, [])),
					E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;margin-top:2px;' }, actions)
				])
			]);

			host.appendChild(cardEl);
		});
	},

	makeColorControl: function(key, label) {
		var self = this;
		return E('div', { 'style': 'display:flex;flex-direction:column;gap:4px;' }, [
			E('label', { 'style': 'font-size:12px;font-weight:600;opacity:0.88;' }, [ label ]),
			E('div', { 'style': 'display:flex;align-items:center;gap:6px;' }, [
				E('input', {
					'id': 'ct-col-' + key,
					'type': 'color',
					'value': this._draft[key] || '#3b82f6',
					'style': 'width:34px;height:30px;padding:1px;border-radius:6px;border:1px solid rgba(148,163,184,0.4);cursor:pointer;background:transparent;',
					'input': function(ev) {
						var v = ev.target.value.toLowerCase();
						self._draft[key] = v;
						var hexEl = document.getElementById('ct-hex-' + key);
						if (hexEl) hexEl.value = v;
						self.renderPreviewCanvas();
					}
				}),
				E('input', {
					'id': 'ct-hex-' + key,
					'type': 'text',
					'maxlength': '7',
					'value': this._draft[key] || '#3b82f6',
					'class': 'cbi-input-text',
					'style': 'width:100%;min-width:78px;font-family:monospace;font-size:12px;height:30px;padding:2px 8px;',
					'change': function(ev) {
						var raw = ev.target.value.trim();
						if (/^[0-9a-fA-F]{6}$/.test(raw)) raw = '#' + raw;
						if (/^#[0-9a-fA-F]{6}$/.test(raw)) {
							raw = raw.toLowerCase();
							self._draft[key] = raw;
							ev.target.value = raw;
							var colEl = document.getElementById('ct-col-' + key);
							if (colEl) colEl.value = raw;
							self.renderPreviewCanvas();
						} else {
							ev.target.value = self._draft[key];
						}
					}
				})
			])
		]);
	},

	render: function(data) {
		var self = this;
		var st = (data && data.st) || {};
		var tl = (data && data.tl) || {};
		var scr = (st.system && st.system.screen) || {
			brightness: 65, timeout_sec: 120, lock_enabled: false, dt2w: true,
			cover_enabled: true, show_bat_pct: true, unit_mb_s: false, theme: 0, pin: '0000'
		};

		this._customThemes = Array.isArray(tl.custom_themes) ? tl.custom_themes : [];
		this._activeTheme = (tl.active_theme != null) ? Number(tl.active_theme) : Number(scr.theme || 0);
		this._previewScene = 'home';
		this._imgFit = 'cover';
		this._imgZoom = 100;
		this._imgPanX = 0;
		this._imgPanY = 0;
		this._draft = this.cloneThemeDraft(STUDIO_PRESETS[0], true);

		var appUrl = window.location.protocol + '//' + (window.location.host || '192.168.0.1') + '/u60/';
		var qrBox = E('div', { 'style': 'padding:10px;background:#fff;border-radius:12px;line-height:0;box-shadow:0 2px 10px rgba(0,0,0,0.08);' });
		try {
			qrBox.innerHTML = uqr.renderSVG(appUrl, { pixelSize: 5, whiteColor: '#ffffff', blackColor: '#0f172a' });
		} catch (e) {}

		var importFileInput = E('input', {
			'type': 'file',
			'accept': '.json,application/json',
			'style': 'display:none;',
			'change': function(ev) {
				var file = ev.target.files && ev.target.files[0];
				if (!file) return;
				var reader = new FileReader();
				reader.onload = function(re) {
					try {
						var j = JSON.parse(re.target.result || '{}');
						if (!j || typeof j !== 'object') throw new Error('invalid');
						self.loadThemeIntoStudio(j, true);
						toastInfo('已导入主题配置「' + (j.name || '导入主题') + '」，点击底部「保存并立即应用」即可生效');
					} catch (err) {
						toastInfo('JSON 主题文件格式无效', 'warning');
					}
				};
				reader.readAsText(file);
				ev.target.value = '';
			}
		});

		var wpImageInput = E('input', {
			'type': 'file',
			'accept': 'image/*',
			'style': 'display:none;',
			'change': function(ev) {
				var file = ev.target.files && ev.target.files[0];
				if (!file) return;
				var reader = new FileReader();
				reader.onload = function(re) {
					var im = new Image();
					im.onload = function() {
						self._uploadedImg = im;
						self._imgDirty = true;
						self._draft.wp_style = 'image';
						self.syncStudioInputsFromDraft();
						self.renderPreviewCanvas();
						var fnSpan = document.getElementById('ct-img-filename');
						if (fnSpan) fnSpan.textContent = '已载入：' + file.name + ' (' + im.naturalWidth + '×' + im.naturalHeight + ')';
						toastInfo('壁纸已载入 320×480 画布，点击底部「保存并立即应用」即可同步至机身小屏幕');
					};
					im.src = re.target.result;
				};
				reader.readAsDataURL(file);
				ev.target.value = '';
			}
		});

		var sceneTabs = [
			[ 'cover', '锁屏封面' ],
			[ 'home',  '首页仪表盘' ],
			[ 'shade', '下拉通知中心' ]
		].map(function(pair) {
			return E('button', {
				'class': 'cbi-button' + (self._previewScene === pair[0] ? ' cbi-button-action' : ''),
				'data-scene': pair[0],
				'style': 'padding:4px 12px;font-size:12px;min-height:28px;',
				'click': function(ev) {
					self._previewScene = pair[0];
					var p = ev.target.parentNode;
					Array.prototype.forEach.call(p.querySelectorAll('button'), function(b) {
						b.className = 'cbi-button' + (b.getAttribute('data-scene') === pair[0] ? ' cbi-button-action' : '');
					});
					self.renderPreviewCanvas();
				}
			}, [ pair[1] ]);
		});

		var presetButtons = STUDIO_PRESETS.map(function(pr) {
			return E('button', {
				'class': 'cbi-button',
				'style': 'padding:4px 10px;font-size:12px;display:inline-flex;align-items:center;gap:6px;min-height:28px;',
				'click': function() {
					var keepId = self._draft.id;
					self._draft = self.cloneThemeDraft(pr, true);
					self._draft.id = keepId;
					self._uploadedImg = null;
					self._thumbImg = null;
					self.syncStudioInputsFromDraft();
					self.renderPreviewCanvas();
					toastInfo('已套用灵感模板「' + pr.name + '」');
				}
			}, [
				E('span', { 'style': 'width:10px;height:10px;border-radius:50%;display:inline-block;background:' + pr.accent + ';' }),
				E('span', {}, [ pr.name ])
			]);
		});

		var root = E('div', { 'class': 'cbi-map', 'style': 'display:flex;flex-direction:column;gap:18px;' }, [
			E('h2', {}, [ '机身屏幕与移动端控制台' ]),
			importFileInput,
			wpImageInput,

			/* 1. Theme Gallery (Built-in + Custom Themes) */
			E('div', { 'class': 'cbi-section', 'style': 'padding:20px;display:flex;flex-direction:column;gap:14px;' }, [
				E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;' }, [
					E('div', {}, [
						E('h3', { 'style': 'margin:0;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ '小屏幕主题库（一键更换）' ]),
						E('p', { 'style': 'margin:4px 0 0 0;font-size:12px;opacity:0.75;' }, [
							'点击任意主题缩略图或「立即应用」，机身 320×480 触控屏与锁屏界面将在毫秒级实时切换生效（同步出现在机身「设置 → 屏幕与外观」列表中）。'
						])
					]),
					E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
						E('button', {
							'class': 'cbi-button',
							'click': function() { importFileInput.click(); }
						}, [ '导入主题 JSON' ]),
						E('button', {
							'class': 'cbi-button cbi-button-action',
							'click': function() {
								self.loadThemeIntoStudio(STUDIO_PRESETS[0], true);
							}
						}, [ '+ 新建自定义主题' ])
					])
				]),
				E('div', {
					'id': 'u60-theme-gallery',
					'style': 'display:grid;grid-template-columns:repeat(auto-fill, minmax(310px, 1fr));gap:14px;'
				})
			]),

			/* 2. Interactive Theme Maker Studio */
			E('div', { 'id': 'u60-theme-studio-sec', 'class': 'cbi-section', 'style': 'padding:20px;display:flex;flex-direction:column;gap:16px;' }, [
				E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;' }, [
					E('div', { 'style': 'display:flex;align-items:center;gap:10px;flex-wrap:wrap;' }, [
						E('h3', { 'style': 'margin:0;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ '小屏幕主题制作工作台' ]),
						E('span', {
							'id': 'ct-edit-mode-badge',
							'style': 'font-size:12px;padding:3px 10px;border-radius:999px;font-weight:600;background:rgba(59,130,246,0.14);color:#2563eb;'
						}, [ '新建自定义主题模式' ])
					]),
					E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center;' }, [
						E('span', { 'style': 'font-size:12px;opacity:0.75;' }, [ '一键灵感模板：' ])
					].concat(presetButtons))
				]),

				E('div', { 'style': 'display:flex;flex-wrap:wrap;gap:24px;align-items:flex-start;' }, [
					/* Left: Authentic U60 Pro 3.5" Chassis & 320x480 Live Simulator */
					E('div', { 'style': 'display:flex;flex-direction:column;align-items:center;gap:10px;flex-shrink:0;margin:0 auto;' }, [
						E('div', { 'style': 'display:flex;gap:6px;' }, sceneTabs),
						E('div', {
							'style': 'width:242px;padding:22px 13px 38px 13px;border-radius:36px;background:linear-gradient(180deg,#151b28 0%,#090d16 100%);border:2px solid rgba(148,163,184,0.28);box-shadow:0 18px 40px rgba(0,0,0,0.34),inset 0 1px 1px rgba(255,255,255,0.12);display:flex;flex-direction:column;align-items:center;box-sizing:border-box;'
						}, [
							E('div', { 'style': 'width:34px;height:4px;border-radius:2px;background:rgba(255,255,255,0.12);margin-bottom:14px;' }),
							E('canvas', {
								'id': 'u60-theme-cv',
								'width': '320',
								'height': '480',
								'style': 'width:212px !important;height:318px !important;max-width:none !important;aspect-ratio:2/3;border-radius:14px;display:block;box-shadow:0 0 0 1px rgba(255,255,255,0.08);'
							}),
							E('div', { 'style': 'margin-top:16px;font-size:10px;font-weight:700;letter-spacing:2px;color:rgba(148,163,184,0.38);' }, [ 'U60 PRO 5G' ])
						]),
						E('span', { 'style': 'font-size:12px;opacity:0.72;' }, [ '3.5 英寸实物比例 · 320×480 实时毛玻璃预览' ])
					]),

					/* Right: Theme Studio Controls */
					E('div', { 'style': 'flex:1;min-width:300px;display:flex;flex-direction:column;gap:16px;' }, [
						/* Basic Identity & Mode */
						E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(160px, 1fr));gap:12px;' }, [
							E('div', {}, [
								E('label', { 'style': 'display:block;font-size:12px;font-weight:700;margin-bottom:5px;' }, [ '主题名称' ]),
								E('input', {
									'id': 'ct-name',
									'type': 'text',
									'maxlength': '24',
									'value': this._draft.name,
									'placeholder': '如：赛博 · 霓虹',
									'class': 'cbi-input-text',
									'style': 'width:100%;',
									'input': function(ev) { self._draft.name = ev.target.value; }
								})
							]),
							E('div', {}, [
								E('label', { 'style': 'display:block;font-size:12px;font-weight:700;margin-bottom:5px;' }, [ '小屏简称 (2~4 字)' ]),
								E('input', {
									'id': 'ct-short',
									'type': 'text',
									'maxlength': '8',
									'value': this._draft.short_name,
									'placeholder': '如：赛博',
									'class': 'cbi-input-text',
									'style': 'width:100%;',
									'input': function(ev) { self._draft.short_name = ev.target.value; }
								})
							]),
							E('div', {}, [
								E('label', { 'style': 'display:block;font-size:12px;font-weight:700;margin-bottom:5px;' }, [ '明暗视觉模式' ]),
								E('select', {
									'id': 'ct-light',
									'class': 'cbi-input-select',
									'style': 'width:100%;',
									'change': function(ev) {
										var toLight = (ev.target.value === '1');
										self._draft.is_light = toLight;
										if (toLight) {
											self._draft.card_bg = '#ffffff';
											self._draft.card_alpha = 200;
											self._draft.border_alpha = 170;
											self._draft.txt_main = '#0f172a';
											self._draft.txt_sub = '#475569';
											self._draft.txt_muted = '#6c7a90';
										} else {
											self._draft.card_bg = '#0d111a';
											self._draft.card_alpha = 184;
											self._draft.border_alpha = 40;
											self._draft.txt_main = '#ffffff';
											self._draft.txt_sub = '#d2dcec';
											self._draft.txt_muted = '#a2b0c6';
										}
										self.syncStudioInputsFromDraft();
										self.renderPreviewCanvas();
									}
								}, [
									E('option', { 'value': '0' }, [ '深色毛玻璃模式 (Dark)' ]),
									E('option', { 'value': '1' }, [ '浅色凝霜模式 (Light)' ])
								])
							]),
							E('div', {}, [
								E('label', { 'style': 'display:block;font-size:12px;font-weight:700;margin-bottom:5px;' }, [ '背景壁纸引擎' ]),
								E('select', {
									'id': 'ct-wp-style',
									'class': 'cbi-input-select',
									'style': 'width:100%;',
									'change': function(ev) {
										self._draft.wp_style = ev.target.value;
										self.syncStudioInputsFromDraft();
										self.renderPreviewCanvas();
									}
								}, [
									E('option', { 'value': 'planet' },   [ '星球地平线 (Starry Horizon)' ]),
									E('option', { 'value': 'aurora' },   [ '极光双带流彩 (Aurora)' ]),
									E('option', { 'value': 'mesh' },     [ '流体弥散光斑 (Fluid Mesh)' ]),
									E('option', { 'value': 'gradient' }, [ '极简三色渐变 (Gradient)' ]),
									E('option', { 'value': 'image' },    [ '自定义上传图片壁纸 (Photo)' ])
								])
							])
						]),

						/* Custom Image Upload & Crop Box */
						E('div', {
							'id': 'ct-img-upload-box',
							'style': 'display:none;flex-direction:column;gap:10px;padding:14px;border-radius:12px;background:rgba(59,130,246,0.06);border:1px dashed rgba(59,130,246,0.45);'
						}, [
							E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;' }, [
								E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;' }, [
									E('button', {
										'class': 'cbi-button cbi-button-action',
										'click': function() { wpImageInput.click(); }
									}, [ '选择壁纸图片 (JPG / PNG / WebP)' ]),
									E('button', {
										'class': 'cbi-button',
										'click': function() { self.extractPaletteFromImage(); }
									}, [ '✨ 从壁纸智能取色' ])
								]),
								E('span', { 'id': 'ct-img-filename', 'style': 'font-size:12px;opacity:0.8;' }, [ '自动裁剪转换至机身 320×480 分辨率' ])
							]),
							E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(140px, 1fr));gap:10px;' }, [
								E('div', {}, [
									E('label', { 'style': 'font-size:11px;font-weight:600;' }, [ '裁剪填充方式' ]),
									E('select', {
										'class': 'cbi-input-select',
										'style': 'width:100%;',
										'change': function(ev) {
											self._imgFit = ev.target.value;
											if (self._uploadedImg) self._imgDirty = true;
											self.renderPreviewCanvas();
										}
									}, [
										E('option', { 'value': 'cover' },   [ '铺满全屏裁剪 (推荐)' ]),
										E('option', { 'value': 'contain' }, [ '完整居中留边' ])
									])
								]),
								E('div', {}, [
									E('label', { 'style': 'font-size:11px;font-weight:600;' }, [ '画面缩放 (1.0x~2.5x)' ]),
									E('input', {
										'type': 'range', 'min': '100', 'max': '250', 'value': '100', 'style': 'width:100%;',
										'input': function(ev) { self._imgZoom = Number(ev.target.value); if (self._uploadedImg) self._imgDirty = true; self.renderPreviewCanvas(); }
									})
								]),
								E('div', {}, [
									E('label', { 'style': 'font-size:11px;font-weight:600;' }, [ '水平构图偏移' ]),
									E('input', {
										'type': 'range', 'min': '-100', 'max': '100', 'value': '0', 'style': 'width:100%;',
										'input': function(ev) { self._imgPanX = Number(ev.target.value); if (self._uploadedImg) self._imgDirty = true; self.renderPreviewCanvas(); }
									})
								]),
								E('div', {}, [
									E('label', { 'style': 'font-size:11px;font-weight:600;' }, [ '垂直构图偏移' ]),
									E('input', {
										'type': 'range', 'min': '-100', 'max': '100', 'value': '0', 'style': 'width:100%;',
										'input': function(ev) { self._imgPanY = Number(ev.target.value); if (self._uploadedImg) self._imgDirty = true; self.renderPreviewCanvas(); }
									})
								])
							])
						]),

						/* Procedural Wallpaper Color Pickers */
						E('div', {
							'id': 'ct-proc-wp-colors',
							'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(140px, 1fr));gap:12px;'
						}, [
							this.makeColorControl('bg_top',  '深空/背景顶部色'),
							this.makeColorControl('bg_bot',  '地表/背景底部色'),
							this.makeColorControl('wp_col1', '壁纸光效主色'),
							this.makeColorControl('wp_col2', '壁纸光效副色')
						]),

						/* UI & Glass Color Pickers */
						E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(140px, 1fr));gap:12px;' }, [
							this.makeColorControl('accent',      '强调主色 (开关/高亮)'),
							this.makeColorControl('accent2',     '强调副色 (曲线/进度)'),
							this.makeColorControl('card_bg',     '毛玻璃卡片底色'),
							this.makeColorControl('card_border', '卡片高光描边色'),
							this.makeColorControl('txt_main',    '主要文字/大数字色'),
							this.makeColorControl('txt_sub',     '次要正文颜色'),
							this.makeColorControl('txt_muted',   '辅助标签颜色')
						]),

						/* Glass Blur, Opacity, Dimming & Starlight Sliders */
						E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(175px, 1fr));gap:14px;padding:12px 14px;border-radius:12px;background:rgba(148,163,184,0.06);' }, [
							E('div', {}, [
								E('label', { 'style': 'display:flex;justify-content:space-between;font-size:12px;font-weight:600;margin-bottom:4px;' }, [
									E('span', {}, [ '毛玻璃卡片不透明度' ]),
									E('span', { 'id': 'ct-card-alpha-val' }, [ '72%' ])
								]),
								E('input', {
									'id': 'ct-card-alpha', 'type': 'range', 'min': '20', 'max': '95', 'value': '72', 'style': 'width:100%;',
									'input': function(ev) {
										var pct = Number(ev.target.value);
										self._draft.card_alpha = Math.round((pct * 255) / 100);
										document.getElementById('ct-card-alpha-val').textContent = pct + '%';
										self.renderPreviewCanvas();
									}
								})
							]),
							E('div', {}, [
								E('label', { 'style': 'display:flex;justify-content:space-between;font-size:12px;font-weight:600;margin-bottom:4px;' }, [
									E('span', {}, [ '背板高斯模糊半径' ]),
									E('span', { 'id': 'ct-blur-val' }, [ '10 px' ])
								]),
								E('input', {
									'id': 'ct-blur', 'type': 'range', 'min': '0', 'max': '18', 'value': '10', 'style': 'width:100%;',
									'input': function(ev) {
										var v = Number(ev.target.value);
										self._draft.blur_radius = v;
										document.getElementById('ct-blur-val').textContent = v + ' px';
										self.renderPreviewCanvas();
									}
								})
							]),
							E('div', {}, [
								E('label', { 'style': 'display:flex;justify-content:space-between;font-size:12px;font-weight:600;margin-bottom:4px;' }, [
									E('span', {}, [ '卡片高光边缘强度' ]),
									E('span', { 'id': 'ct-brd-alpha-val' }, [ '15%' ])
								]),
								E('input', {
									'id': 'ct-brd-alpha', 'type': 'range', 'min': '0', 'max': '90', 'value': '15', 'style': 'width:100%;',
									'input': function(ev) {
										var pct = Number(ev.target.value);
										self._draft.border_alpha = Math.round((pct * 255) / 100);
										document.getElementById('ct-brd-alpha-val').textContent = pct + '%';
										self.renderPreviewCanvas();
									}
								})
							]),
							E('div', {}, [
								E('label', { 'style': 'display:flex;justify-content:space-between;font-size:12px;font-weight:600;margin-bottom:4px;' }, [
									E('span', {}, [ '壁纸对比度压暗/柔化' ]),
									E('span', { 'id': 'ct-dim-val' }, [ '0%' ])
								]),
								E('input', {
									'id': 'ct-dim', 'type': 'range', 'min': '0', 'max': '70', 'value': '0', 'style': 'width:100%;',
									'input': function(ev) {
										var v = Number(ev.target.value);
										self._draft.wp_dim = v;
										document.getElementById('ct-dim-val').textContent = v + '%';
										self.renderPreviewCanvas();
									}
								})
							]),
							E('div', {}, [
								E('label', { 'style': 'display:flex;justify-content:space-between;font-size:12px;font-weight:600;margin-bottom:4px;' }, [
									E('span', {}, [ '星空粒子密度' ]),
									E('span', { 'id': 'ct-star-val' }, [ '65%' ])
								]),
								E('input', {
									'id': 'ct-star', 'type': 'range', 'min': '0', 'max': '100', 'value': '65', 'style': 'width:100%;',
									'input': function(ev) {
										var v = Number(ev.target.value);
										self._draft.star_pct = v;
										document.getElementById('ct-star-val').textContent = v + '%';
										self.renderPreviewCanvas();
									}
								})
							])
						]),

						/* Studio Save & Apply Action Row */
						E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;padding-top:4px;' }, [
							E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
								E('button', {
									'class': 'cbi-button',
									'click': function() {
										self.loadThemeIntoStudio(STUDIO_PRESETS[0], true);
										toastInfo('已切换为新建主题空白草稿');
									}
								}, [ '重置为新建' ]),
								E('button', {
									'class': 'cbi-button',
									'click': function() { self.exportThemeJson(self._draft); }
								}, [ '导出当前草稿 JSON' ])
							]),
							E('div', { 'style': 'display:flex;gap:10px;flex-wrap:wrap;' }, [
								E('button', {
									'class': 'cbi-button',
									'click': function() { return self.saveCustomTheme(false); }
								}, [ '仅保存到主题库' ]),
								E('button', {
									'id': 'ct-btn-save-apply',
									'class': 'cbi-button cbi-button-save',
									'style': 'font-weight:700;',
									'click': function() { return self.saveCustomTheme(true); }
								}, [ '保存并立即应用到小屏幕' ])
							])
						])
					])
				])
			]),

			/* 3. Hardware Screen Settings */
			E('div', { 'class': 'cbi-section', 'style': 'padding:20px;display:flex;flex-direction:column;gap:14px;' }, [
				E('h3', { 'style': 'margin:0;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ '机身触控屏常规设置 (320×480)' ]),
				E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fit, minmax(210px, 1fr));gap:16px;' }, [
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:700;margin-bottom:6px;' }, [
							'屏幕背光亮度 (%)：', E('span', { 'id': 'u60-scr-br-val' }, [ String(scr.brightness) + '%' ])
						]),
						E('input', {
							'id': 'u60-scr-br',
							'type': 'range', 'min': '5', 'max': '100',
							'value': String(scr.brightness),
							'style': 'width:100%;',
							'input': function(ev) {
								document.getElementById('u60-scr-br-val').textContent = ev.target.value + '%';
							},
							'change': function(ev) {
								return self.saveScreenCfg('屏幕亮度已设为 ' + ev.target.value + '%');
							}
						})
					]),
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:700;margin-bottom:6px;' }, [ '自动息屏时间' ]),
						E('select', {
							'id': 'u60-scr-to',
							'class': 'cbi-input-select',
							'style': 'width:100%;',
							'change': function() { return self.saveScreenCfg('自动息屏时间已保存'); }
						}, [
							E('option', { 'value': '15',  'selected': scr.timeout_sec === 15 ? '' : null },  [ '15 秒' ]),
							E('option', { 'value': '30',  'selected': scr.timeout_sec === 30 ? '' : null },  [ '30 秒' ]),
							E('option', { 'value': '60',  'selected': scr.timeout_sec === 60 ? '' : null },  [ '1 分钟' ]),
							E('option', { 'value': '120', 'selected': scr.timeout_sec === 120 ? '' : null }, [ '2 分钟' ]),
							E('option', { 'value': '0',   'selected': scr.timeout_sec === 0 ? '' : null },   [ '保持常亮' ])
						])
					]),
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:700;margin-bottom:6px;' }, [ '速率显示单位' ]),
						E('select', {
							'id': 'u60-scr-unit',
							'class': 'cbi-input-select',
							'style': 'width:100%;',
							'change': function() { return self.saveScreenCfg('速率显示单位已更新'); }
						}, [
							E('option', { 'value': '0', 'selected': !scr.unit_mb_s ? '' : null }, [ 'Mbps (兆比特/秒)' ]),
							E('option', { 'value': '1', 'selected': scr.unit_mb_s ? '' : null },  [ 'MB/s (兆字节/秒)' ])
						])
					]),
					E('div', {}, [
						E('label', { 'style': 'display:block;font-size:12px;font-weight:700;margin-bottom:6px;' }, [ '4 位数字锁屏密码 (PIN)' ]),
						E('input', {
							'id': 'u60-scr-pin',
							'type': 'text',
							'inputmode': 'numeric',
							'maxlength': '4',
							'placeholder': '默认 0000',
							'value': String(scr.pin || '0000'),
							'class': 'cbi-input-text',
							'style': 'width:100%;font-family:monospace;letter-spacing:3px;font-weight:700;'
						})
					])
				]),
				E('div', { 'style': 'display:flex;gap:20px;flex-wrap:wrap;padding-top:4px;' }, [
					E('label', { 'style': 'display:inline-flex;align-items:center;gap:8px;cursor:pointer;font-weight:600;' }, [
						E('input', {
							'id': 'u60-scr-cover', 'type': 'checkbox',
							'checked': scr.cover_enabled !== false ? '' : null,
							'change': function(ev) {
								return self.saveScreenCfg(ev.target.checked ? '已启用锁屏时间与通知封面' : '已关闭锁屏封面');
							}
						}),
						E('span', {}, [ '启用锁屏时间与通知封面' ])
					]),
					E('label', { 'style': 'display:inline-flex;align-items:center;gap:8px;cursor:pointer;font-weight:600;' }, [
						E('input', {
							'id': 'u60-scr-lock', 'type': 'checkbox',
							'checked': scr.lock_enabled ? '' : null,
							'change': function(ev) {
								return self.saveScreenCfg(ev.target.checked ? '已启用 4 位锁屏密码' : '已关闭锁屏密码');
							}
						}),
						E('span', {}, [ '启用 4 位数字锁屏密码' ])
					]),
					E('label', { 'style': 'display:inline-flex;align-items:center;gap:8px;cursor:pointer;font-weight:600;' }, [
						E('input', {
							'id': 'u60-scr-dt2w', 'type': 'checkbox',
							'checked': scr.dt2w ? '' : null,
							'change': function(ev) {
								return self.saveScreenCfg(ev.target.checked ? '已启用息屏双击唤醒' : '已关闭息屏双击唤醒');
							}
						}),
						E('span', {}, [ '息屏时支持双击屏幕唤醒' ])
					]),
					E('label', { 'style': 'display:inline-flex;align-items:center;gap:8px;cursor:pointer;font-weight:600;' }, [
						E('input', {
							'id': 'u60-scr-batpct', 'type': 'checkbox',
							'checked': scr.show_bat_pct !== false ? '' : null,
							'change': function(ev) {
								return self.saveScreenCfg(ev.target.checked ? '状态栏显示电量百分比' : '状态栏隐藏电量百分比');
							}
						}),
						E('span', {}, [ '状态栏显示电量百分比' ])
					])
				]),
				E('div', { 'style': 'display:flex;justify-content:flex-end;' }, [
					E('button', {
						'class': 'cbi-button cbi-button-save',
						'click': function() { return self.saveScreenCfg(); }
					}, [ '保存屏幕常规设置' ])
				])
			]),

			/* 4. Mobile Web Console (/u60/) Entry & QR */
			E('div', {
				'class': 'cbi-section',
				'style': 'padding:20px;display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;gap:20px;'
			}, [
				E('div', { 'style': 'flex:1;min-width:260px;display:flex;flex-direction:column;gap:8px;' }, [
					E('h3', { 'style': 'margin:0;padding:0;background:transparent;border:none;border-radius:0;box-shadow:none;' }, [ '移动端 Web 控制台 (/u60/)' ]),
					E('p', { 'style': 'margin:0;font-size:13px;opacity:0.82;line-height:1.6;' }, [
						'适配手机浏览器与 PWA 主屏幕全屏模式的随身控制台。支持实时流量与射频指标、邻区扫描与锁小区、Wi-Fi 7 频段与扫码分享、语音通话与留言收听、短信收发回复以及机身屏幕主题切换。'
					]),
					E('div', { 'style': 'margin-top:6px;display:flex;gap:10px;flex-wrap:wrap;' }, [
						E('a', {
							'class': 'cbi-button cbi-button-action',
							'href': '/u60/?ui=mobile',
							'target': '_blank',
							'style': 'text-decoration:none;font-weight:700;'
						}, [ '在新标签页打开 /u60/' ])
					])
				]),
				E('div', { 'style': 'display:flex;flex-direction:column;align-items:center;gap:6px;' }, [
					qrBox,
					E('span', { 'style': 'font-size:12px;opacity:0.75;' }, [ '手机扫码访问 · 可添加至主屏幕' ])
				])
			])
		]);

		window.requestAnimationFrame(function() {
			self.refreshGalleryDom();
			self.syncStudioInputsFromDraft();
			self.renderPreviewCanvas();
		});

		return root;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
