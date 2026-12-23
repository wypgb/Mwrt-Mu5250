(function () {
  'use strict';

  const API = '/cgi-bin/u60-api';
  const NR_BANDS = [1, 3, 5, 8, 20, 28, 38, 40, 41, 77, 78, 79];
  const LTE_BANDS = [1, 3, 5, 7, 8, 20, 28, 34, 38, 39, 40, 41];

  let token = sessionStorage.getItem('u60_token') || localStorage.getItem('u60_token') || '';
  let curTab = 'home';
  let cellSub = 'sig';   // sig | nbr | lock | imei (default shows live signaling analysis)
  let hubSub = 'voice';  // voice | sms
  let nbrStreaming = true;
  let nbrFilter = 'all'; // all | inter | intra
  let nbrHoldUntil = 0;
  let nbrSweepOptimisticUntil = 0;
  let sigStatus = null;
  let sigItems = [];
  let sigDur = '60';
  let sigLim = '2000';
  let sigMode = 'all';
  let sigProfile = 'eco';
  let sigIdleUs = '';
  let sigFltRat = 'all';
  let sigFltLayer = 'all';
  let sigFltDir = 'all';
  let sigFltPci = 'all';
  let sigQuery = '';
  let sigBusy = false;
  let sigDetailBusy = false;
  let sigDetailReqId = 0;
  let sigPollBusy = false;
  let sigForceQueued = false;
  let sigWarmBusy = false;
  let sigEpoch = 0;
  let sigWarmed = false;
  let sigHoldUntil = 0;
  let lastSigHash = '';
  let nbrPollBusy = false;
  let state = null;
  let nbrData = null;
  let smsData = null;
  let barkData = null;
  let smsSelKey = null;
  let smsComposeOpen = false;
  let smsPushCfgOpen = false;
  let smsPushTab = '';
  let smsDraftTo = '';
  let smsDraftBody = '';
  let smsReplyDrafts = {};
  let smsListScrollTop = 0;
  let smsPendingReload = false;
  let lastPolledSmsUnread = -1;
  let lastPolledSmsCount = -1;
  let lastPolledSmsTime = '';
  let voiceData = null;
  let voiceDataTs = 0;
  let stateVoiceTs = 0;
  let vmReadOptimisticUntil = 0;
  let initialVoiceFetched = false;
  let voiceAudioStartingPromise = null;
  let voiceAudioSessionId = 0;
  let dialInput = '';
  let showSipPass = false;
  let delays = {};
  let modePrefOptimistic = null;
  let modePrefOptimisticUntil = 0;
  let cellLockOptimistic = null;
  let cellLockOptimisticUntil = 0;
  let bandsResetOptimisticUntil = 0;
  let simSlotOptimistic = null;
  let simSlotOptimisticUntil = 0;
  let revChgOptimistic = null;
  let revChgOptimisticUntil = 0;
  let chgPolOptimistic = null;
  let chgPolOptimisticUntil = 0;
  let screenOptimistic = null;
  let screenOptimisticUntil = 0;

  // ---------- BROWSER WEBAUDIO <-> WSS 16kHz HD VOICE ENGINE ----------
  const voiceAudio = {
    ws: null,
    pingTimer: null,
    ctx: null,
    dlMode: '',
    dlDestNode: null,
    dlAudioEl: null,
    dlWriter: null,
    dlGen: null,
    dlPtsUs: 0,
    micStream: null,
    micReady: false,
    spkReady: false,
    trackReader: null,
    ulCtx: null,
    procNode: null,
    srcNode: null,
    sinkNode: null,
    workletUrl: null,
    realmIframe: null,
    active: false,
    sawInCall: false,
    nextPlayTime: 0,
    ulBuf: new Int16Array(320),
    ulPos: 0,
    posFrac: 0
  };

  const VOICE_WORKLET_CODE = [
    'class U60VoiceCapture extends AudioWorkletProcessor {',
    '  constructor() {',
    '    super();',
    '    this.buf = new Int16Array(320);',
    '    this.pos = 0;',
    '    this.frac = 0;',
    '  }',
    '  process(inputs) {',
    '    const ch = inputs && inputs[0] && inputs[0][0];',
    '    if (!ch || !ch.length) return true;',
    '    const ratio = (sampleRate || 48000) / 16000.0;',
    '    let p = this.frac;',
    '    while (p < ch.length) {',
    '      const i0 = p | 0;',
    '      let i1 = Math.floor(p + ratio);',
    '      if (i1 <= i0) i1 = i0 + 1;',
    '      if (i1 > ch.length) i1 = ch.length;',
    '      let sum = 0;',
    '      for (let k = i0; k < i1; k++) sum += ch[k];',
    '      let s = sum / (i1 - i0);',
    '      if (s > 1) s = 1; else if (s < -1) s = -1;',
    '      this.buf[this.pos++] = s < 0 ? (s * 32768) : (s * 32767);',
    '      if (this.pos >= 320) {',
    '        const out = new Int16Array(this.buf);',
    '        this.port.postMessage(out.buffer, [out.buffer]);',
    '        this.pos = 0;',
    '      }',
    '      p += ratio;',
    '    }',
    '    this.frac = p - ch.length;',
    '    return true;',
    '  }',
    '}',
    'registerProcessor("u60-voice-capture", U60VoiceCapture);'
  ].join('\n');

  function getCleanMediaRealm() {
    if (voiceAudio.realmIframe && voiceAudio.realmIframe.contentWindow) {
      return voiceAudio.realmIframe.contentWindow;
    }
    try {
      const ifr = document.createElement('iframe');
      ifr.style.display = 'none';
      ifr.setAttribute('aria-hidden', 'true');
      ifr.setAttribute('allow', 'microphone; autoplay');
      (document.body || document.documentElement).appendChild(ifr);
      voiceAudio.realmIframe = ifr;
      return ifr.contentWindow || window;
    } catch (e) {
      return window;
    }
  }

  function fmtCallDur(sec) {
    sec = Math.max(0, Math.floor(Number(sec || 0)));
    const m = Math.floor(sec / 60);
    const s = sec % 60;
    return (m < 10 ? '0' + m : '' + m) + ':' + (s < 10 ? '0' + s : '' + s);
  }

  function callStateLabel(st, vmActive) {
    if (vmActive) return '语音信箱自动答录留言中...';
    if (st === 'incoming') return '来电振铃中';
    if (st === 'dialing') return '正在呼叫...';
    if (st === 'alerting') return '对方振铃中...';
    if (st === 'active') return '通话中';
    if (st === 'holding') return '通话保持';
    if (st === 'ending') return '正在挂断...';
    if (st === 'disabled') return '语音总开关已关闭';
    return '待机就绪';
  }

  function cleanupVoiceUplink() {
    voiceAudio.micReady = false;
    if (voiceAudio.trackReader) {
      const tr = voiceAudio.trackReader;
      voiceAudio.trackReader = null;
      try { tr.cancel(); } catch (e) {}
    }
    if (voiceAudio.procNode) {
      try {
        if (voiceAudio.procNode.port) voiceAudio.procNode.port.onmessage = null;
        voiceAudio.procNode.onaudioprocess = null;
        voiceAudio.procNode.disconnect();
      } catch (e) {}
      voiceAudio.procNode = null;
    }
    if (voiceAudio.sinkNode) {
      try { voiceAudio.sinkNode.disconnect(); } catch (e) {}
      voiceAudio.sinkNode = null;
    }
    if (voiceAudio.srcNode) {
      try { voiceAudio.srcNode.disconnect(); } catch (e) {}
      voiceAudio.srcNode = null;
    }
    if (voiceAudio.mediaRecorder) {
      const mr = voiceAudio.mediaRecorder;
      voiceAudio.mediaRecorder = null;
      mr.ondataavailable = null;
      try { if (mr.state !== 'inactive') mr.stop(); } catch (e) {}
    }
    if (voiceAudio.micStream) {
      try { voiceAudio.micStream.getTracks().forEach(t => t.stop()); } catch (e) {}
      voiceAudio.micStream = null;
    }
    if (voiceAudio.ulCtx) {
      const uctx = voiceAudio.ulCtx;
      voiceAudio.ulCtx = null;
      if (uctx !== voiceAudio.ctx) {
        try { uctx.close(); } catch (e) {}
      }
    }
    if (voiceAudio.workletUrl) {
      try { URL.revokeObjectURL(voiceAudio.workletUrl); } catch (e) {}
      voiceAudio.workletUrl = null;
    }
    voiceAudio.ulPos = 0;
    voiceAudio.posFrac = 0;
  }

  function stopWebVoiceAudio(silent) {
    voiceAudioSessionId++;
    voiceAudio.active = false;
    voiceAudio.sawInCall = false;
    voiceAudio.spkReady = false;
    if (voiceAudio.pingTimer) {
      clearInterval(voiceAudio.pingTimer);
      voiceAudio.pingTimer = null;
    }
    cleanupVoiceUplink();
    if (voiceAudio.dlWriter) {
      const dw = voiceAudio.dlWriter;
      voiceAudio.dlWriter = null;
      try { dw.close(); } catch (e) {}
    }
    if (voiceAudio.dlGen) {
      const dg = voiceAudio.dlGen;
      voiceAudio.dlGen = null;
      try { dg.stop(); } catch (e) {}
    }
    if (voiceAudio.dlAudioEl) {
      const da = voiceAudio.dlAudioEl;
      voiceAudio.dlAudioEl = null;
      try { da.pause(); da.srcObject = null; if (da.parentNode) da.parentNode.removeChild(da); } catch (e) {}
    }
    voiceAudio.dlDestNode = null;
    voiceAudio.dlMode = '';
    if (voiceAudio.ws) {
      const ws = voiceAudio.ws;
      voiceAudio.ws = null;
      try {
        ws.onclose = null;
        ws.onerror = null;
        ws.onmessage = null;
        ws.close();
      } catch (e) {}
    }
    if (voiceAudio.ctx) {
      const ctx = voiceAudio.ctx;
      voiceAudio.ctx = null;
      try { ctx.close(); } catch (e) {}
    }
    if (!silent && curTab === 'hub' && hubSub === 'voice') renderHub();
    updateCallFloat();
  }

  function pushFloatTo16k(input, inRate) {
    if (!voiceAudio.ws || voiceAudio.ws.readyState !== 1) return;
    const ratio = (inRate || 48000) / 16000.0;
    let pos = voiceAudio.posFrac;
    while (pos < input.length) {
      const i0 = Math.floor(pos);
      const i1 = Math.min(input.length, Math.max(i0 + 1, Math.floor(pos + ratio)));
      let sum = 0;
      for (let k = i0; k < i1; k++) sum += input[k];
      const s = Math.max(-1, Math.min(1, sum / (i1 - i0)));
      voiceAudio.ulBuf[voiceAudio.ulPos++] = s < 0 ? (s * 32768) : (s * 32767);
      if (voiceAudio.ulPos >= 320) {
        voiceAudio.ulFrames = (voiceAudio.ulFrames || 0) + 1;
        if (!voiceAudio.micReady && voiceAudio.active) voiceAudio.micReady = true;
        const pkt = new Int16Array(voiceAudio.ulBuf);
        try { voiceAudio.ws.send(pkt.buffer); } catch (we) {}
        voiceAudio.ulPos = 0;
      }
      pos += ratio;
    }
    voiceAudio.posFrac = pos - input.length;
  }

  let appAudioGestureBound = false;

  function logAppVoiceClient(tag, extra) {
    try {
      const c = voiceAudio.ctx;
      const info = Object.assign({
        ver: 'u60-mobile-v3',
        tag,
        t: new Date().toISOString(),
        proto: location.protocol,
        sec: !!window.isSecureContext,
        ctxState: c ? c.state : 'none',
        sr: c ? (c.sampleRate || 0) : 0,
        ct: c ? Math.round((c.currentTime || 0) * 1000) / 1000 : 0,
        dlMode: voiceAudio.dlMode || '',
        spkReady: !!voiceAudio.spkReady,
        micReady: !!voiceAudio.micReady,
        ua: navigator.userAgent || ''
      }, extra || {});
      api('voice_client_log', { msg: JSON.stringify(info) }).catch(() => {});
    } catch (e) {}
  }

  function ensureAppAudioGestureUnlock() {
    if (appAudioGestureBound) return;
    appAudioGestureBound = true;
    const onGesture = () => {
      const c = voiceAudio.ctx;
      if (voiceAudio.active && c && c.state !== 'running' && c.state !== 'closed') {
        try {
          const b = c.createBuffer(1, 1, c.sampleRate || 48000);
          const s = c.createBufferSource();
          s.buffer = b;
          s.connect(c.destination);
          if (s.start) s.start(0);
        } catch (e0) {}
        try {
          if (c.resume) c.resume().catch(() => {});
        } catch (e1) {}
      }
      if (voiceAudio.active && voiceAudio.dlAudioEl && voiceAudio.dlAudioEl.paused) {
        try { voiceAudio.dlAudioEl.play().catch(() => {}); } catch (e2) {}
      }
    };
    ['pointerdown', 'touchend', 'mousedown', 'keydown'].forEach((evName) => {
      window.addEventListener(evName, onGesture, { capture: true, passive: true });
    });
  }

  function bindAppCtxAutoResume(ctx) {
    if (!ctx || ctx.__u60AutoResume) return;
    ctx.__u60AutoResume = true;
    ctx.onstatechange = () => {
      if (voiceAudio.active && ctx.state !== 'running' && ctx.state !== 'closed' && ctx.resume) {
        try { ctx.resume().catch(() => {}); } catch (e) {}
      }
    };
  }

  function resumeAppCtxWithTimeout(ctx, ms) {
    if (!ctx) return Promise.resolve(false);
    if (ctx.state === 'running') return Promise.resolve(true);
    if (typeof ctx.resume !== 'function') return Promise.resolve(ctx.state === 'running');
    return new Promise((resolve) => {
      let done = false;
      const timer = setTimeout(() => {
        if (!done) { done = true; resolve(ctx.state === 'running'); }
      }, ms || 400);
      try {
        ctx.resume().then(
          () => { if (!done) { done = true; clearTimeout(timer); resolve(ctx.state === 'running'); } },
          () => { if (!done) { done = true; clearTimeout(timer); resolve(false); } }
        );
      } catch (e) {
        if (!done) { done = true; clearTimeout(timer); resolve(false); }
      }
    });
  }

  function unlockAppDownlinkCtxSync() {
    ensureAppAudioGestureUnlock();
    if (voiceAudio.ctx && voiceAudio.ctx.state !== 'closed') {
      bindAppCtxAutoResume(voiceAudio.ctx);
      try {
        const tb0 = voiceAudio.ctx.createBuffer(1, 1, voiceAudio.ctx.sampleRate || 48000);
        const ts0 = voiceAudio.ctx.createBufferSource();
        ts0.buffer = tb0;
        ts0.connect(voiceAudio.ctx.destination);
        if (ts0.start) ts0.start(0);
      } catch (e0) {}
      try {
        if (voiceAudio.ctx.state !== 'running' && voiceAudio.ctx.resume) {
          voiceAudio.ctx.resume().catch(() => {});
        }
      } catch (e1) {}
      voiceAudio.dlMode = 'webaudio';
      voiceAudio.spkReady = true;
      return true;
    }
    const AC = window.AudioContext || window.webkitAudioContext;
    if (typeof AC !== 'function') return false;
    let ctx = null;
    try {
      ctx = new AC();
      bindAppCtxAutoResume(ctx);
      const tbuf = ctx.createBuffer(1, 1, ctx.sampleRate || 48000);
      const tsrc = ctx.createBufferSource();
      tsrc.buffer = tbuf;
      tsrc.connect(ctx.destination);
      if (tsrc.start) tsrc.start(0);
      if (ctx.state !== 'running' && ctx.resume) {
        ctx.resume().catch(() => {});
      }
      voiceAudio.ctx = ctx;
      voiceAudio.dlMode = 'webaudio';
      voiceAudio.spkReady = true;
      return true;
    } catch (e) {
      if (ctx) { try { ctx.close(); } catch (ce) {} }
      return false;
    }
  }

  function activateAppMstgDownlink() {
    const cleanWin = getCleanMediaRealm();
    const MSTG = (cleanWin && cleanWin.MediaStreamTrackGenerator) || window.MediaStreamTrackGenerator;
    const AD = (cleanWin && cleanWin.AudioData) || window.AudioData;
    if (typeof MSTG !== 'function' || typeof AD !== 'function') return false;
    try {
      const gen = new MSTG({ kind: 'audio' });
      const writer = gen.writable.getWriter();
      const MS = window.MediaStream || (cleanWin && cleanWin.MediaStream);
      const ael = document.createElement('audio');
      ael.autoplay = true;
      ael.playsInline = true;
      ael.muted = false;
      ael.volume = 1.0;
      ael.style.cssText = 'position:fixed;left:-9999px;top:-9999px;width:1px;height:1px;opacity:0;pointer-events:none;';
      (document.body || document.documentElement).appendChild(ael);
      ael.srcObject = new MS([gen]);
      ael.play().catch(() => {});
      voiceAudio.dlMode = 'mstg';
      voiceAudio.dlGen = gen;
      voiceAudio.dlWriter = writer;
      voiceAudio.dlAudioEl = ael;
      voiceAudio.dlPtsUs = 0;
      voiceAudio.spkReady = true;
      return true;
    } catch (e) {
      return false;
    }
  }

  async function tryAppRealmDownlinkCtx(win) {
    const AC = win && (win.AudioContext || win.webkitAudioContext);
    if (typeof AC !== 'function') return false;
    let ctx = null;
    try {
      ctx = new AC();
      bindAppCtxAutoResume(ctx);
      const tb = ctx.createBuffer(1, 1, ctx.sampleRate || 48000);
      const ts = ctx.createBufferSource();
      ts.buffer = tb;
      ts.connect(ctx.destination);
      if (ts.start) ts.start(0);
      const ok = await resumeAppCtxWithTimeout(ctx, 400);
      if (ok || win === window) {
        voiceAudio.ctx = ctx;
        voiceAudio.dlMode = 'webaudio';
        voiceAudio.spkReady = true;
        return true;
      }
      try { ctx.close(); } catch (ce) {}
      return false;
    } catch (e) {
      if (ctx) { try { ctx.close(); } catch (ce2) {} }
      return false;
    }
  }

  async function initAppDownlink() {
    if (unlockAppDownlinkCtxSync()) return true;
    if (await tryAppRealmDownlinkCtx(window)) return true;
    if (await tryAppRealmDownlinkCtx(getCleanMediaRealm())) return true;
    if (activateAppMstgDownlink()) return true;
    return false;
  }

  function playAppDownlinkPcm16(pcm16) {
    if (!pcm16 || !pcm16.length) return;
    if (voiceAudio.dlMode === 'mstg' && voiceAudio.dlWriter) {
      try {
        const cleanWin = getCleanMediaRealm();
        const AD = (cleanWin && cleanWin.AudioData) || window.AudioData;
        if (voiceAudio.dlAudioEl && voiceAudio.dlAudioEl.paused) {
          voiceAudio.dlAudioEl.play().catch(() => {});
        }
        let baseUs = Math.round(((window.performance && performance.now) ? performance.now() : Date.now()) * 1000);
        if (baseUs <= voiceAudio.dlPtsUs) baseUs = voiceAudio.dlPtsUs + 10000;
        const step = 160;
        for (let off = 0; off < pcm16.length; off += step) {
          const len = Math.min(step, pcm16.length - off);
          const f32 = new Float32Array(len);
          for (let i = 0; i < len; i++) f32[i] = pcm16[off + i] / 32768.0;
          const tsUs = baseUs + Math.round((off * 1000000) / 16000);
          voiceAudio.dlPtsUs = tsUs;
          const ad = new AD({
            format: 'f32-planar',
            sampleRate: 16000,
            numberOfFrames: len,
            numberOfChannels: 1,
            timestamp: tsUs,
            data: f32
          });
          voiceAudio.dlWriter.write(ad).then(
            () => { try { ad.close(); } catch (e) {} },
            () => { try { ad.close(); } catch (e) {} }
          );
        }
        voiceAudio.dlPlayed = (voiceAudio.dlPlayed || 0) + 1;
        return;
      } catch (e) {}
    }

    const curCtx = voiceAudio.ctx;
    if (!curCtx) {
      if (activateAppMstgDownlink()) playAppDownlinkPcm16(pcm16);
      return;
    }
    try {
      // Mobile Safari WebKit transitions AudioContext to 'interrupted' (not just 'suspended') during VPIO mic activation!
      if (curCtx.state !== 'running' && curCtx.state !== 'closed' && curCtx.resume) {
        curCtx.resume().catch(() => {});
      }
      const outRate = curCtx.sampleRate || 48000;
      const gainMul = 1.28;
      let abuf;
      if (outRate === 16000) {
        abuf = curCtx.createBuffer(1, pcm16.length, 16000);
        const ch0 = abuf.getChannelData(0);
        for (let i = 0; i < pcm16.length; i++) {
          const v0 = (pcm16[i] / 32768.0) * gainMul;
          ch0[i] = v0 > 1.0 ? 1.0 : (v0 < -1.0 ? -1.0 : v0);
        }
      } else {
        const ratio = outRate / 16000.0;
        const outLen = Math.max(1, Math.round(pcm16.length * ratio));
        abuf = curCtx.createBuffer(1, outLen, outRate);
        const ch = abuf.getChannelData(0);
        const maxIdx = pcm16.length - 1;
        for (let j = 0; j < outLen; j++) {
          const srcPos = j / ratio;
          const i0 = Math.floor(srcPos);
          const i1 = i0 < maxIdx ? (i0 + 1) : maxIdx;
          const frac = srcPos - i0;
          const s = (((1.0 - frac) * pcm16[i0] + frac * pcm16[i1]) / 32768.0) * gainMul;
          ch[j] = s > 1.0 ? 1.0 : (s < -1.0 ? -1.0 : s);
        }
      }
      const now = curCtx.currentTime;
      if (voiceAudio.nextPlayTime < now || voiceAudio.nextPlayTime > now + 0.22) {
        voiceAudio.nextPlayTime = now + 0.04;
      }
      const bsrc = curCtx.createBufferSource();
      bsrc.buffer = abuf;
      try {
        bsrc.connect(voiceAudio.dlMode === 'webaudio-msd' && voiceAudio.dlDestNode ? voiceAudio.dlDestNode : curCtx.destination);
      } catch (connErr) {
        if (String((connErr && connErr.message) || '').includes('call stack') && activateAppMstgDownlink()) {
          try { curCtx.close(); } catch (ce) {}
          voiceAudio.ctx = null;
          playAppDownlinkPcm16(pcm16);
          return;
        }
      }
      bsrc.start(voiceAudio.nextPlayTime);
      voiceAudio.nextPlayTime += abuf.duration;
      voiceAudio.dlPlayed = (voiceAudio.dlPlayed || 0) + 1;
    } catch (e2) {
      voiceAudio.lastDlErr = String((e2 && e2.message) || e2);
    }
  }

  function playAppSpeakerTestTone() {
    unlockAppDownlinkCtxSync();
    const total = Math.round(16000 * 0.36);
    const pcm = new Int16Array(total);
    const half = Math.floor(total / 2);
    for (let i = 0; i < total; i++) {
      const freq = i < half ? 523.25 : 659.25;
      const local = i < half ? (i / half) : ((i - half) / (total - half));
      const env = Math.sin(Math.PI * Math.min(1, local * 6)) * (1 - 0.55 * local);
      pcm[i] = Math.round(Math.sin((2 * Math.PI * freq * i) / 16000) * 11000 * Math.max(0.15, env));
    }
    playAppDownlinkPcm16(pcm);
    logAppVoiceClient('spk-test', {});
    toast('已播放扬声器测试提示音');
  }

  async function acquireAppMicStream() {
    const constraints = {
      audio: { echoCancellation: true, noiseSuppression: true, autoGainControl: true, channelCount: 1 }
    };
    const cleanWin = getCleanMediaRealm();
    const isStack = (err) => err && (err.name === 'RangeError' || (err instanceof RangeError) || String(err.message || err || '').includes('call stack'));

    const tryModern = (w) => new Promise((resolve, reject) => {
      try {
        const md = w && w.navigator && w.navigator.mediaDevices;
        if (!md || typeof md.getUserMedia !== 'function') return reject(new Error('NO_API'));
        md.getUserMedia(constraints).then(resolve, reject);
      } catch (e) { reject(e); }
    });

    const tryLegacy = (w) => new Promise((resolve, reject) => {
      try {
        const nav = w && w.navigator;
        const fn = nav && (nav.webkitGetUserMedia || nav.mozGetUserMedia || nav.getUserMedia);
        if (typeof fn !== 'function') return reject(new Error('NO_API'));
        fn.call(nav, constraints, resolve, reject);
      } catch (e) { reject(e); }
    });

    let lastErr = null;
    const attempts = [
      { iframe: false, fn: () => tryModern(window) },
      { iframe: false, fn: () => tryLegacy(window) },
      { iframe: true,  fn: () => tryModern(cleanWin) },
      { iframe: true,  fn: () => tryLegacy(cleanWin) }
    ];
    for (const item of attempts) {
      try {
        return await item.fn();
      } catch (err) {
        lastErr = err;
        const nm = String((err && err.name) || '');
        if (nm === 'NotAllowedError' || nm === 'PermissionDeniedError' || nm === 'NotFoundError') {
          throw err;
        }
        if (item.iframe || isStack(err) || (err && err.message === 'NO_API')) continue;
      }
    }
    throw (lastErr || new Error('无法获取麦克风音轨'));
  }

  function tryAppRealmWebAudioCapture(win, stream) {
    return new Promise((resolve, reject) => {
      const sharedMainCtx = !!(win === window && voiceAudio.ctx && voiceAudio.ctx.state !== 'closed');
      const AC = win && (win.AudioContext || win.webkitAudioContext);
      if (!sharedMainCtx && typeof AC !== 'function') return reject(new Error('NO_AC'));
      let uctx = null;
      try { uctx = sharedMainCtx ? voiceAudio.ctx : new AC(); } catch (e) { return reject(e); }
      const cleanup = () => { if (uctx && !sharedMainCtx) { try { uctx.close(); } catch (ce) {} } uctx = null; };

      resumeAppCtxWithTimeout(uctx, 450).then(() => {
        if (!uctx || uctx.state !== 'running') { cleanup(); return reject(new Error('SUSPENDED')); }
        let src = null;
        try { src = uctx.createMediaStreamSource(stream); } catch (se) { cleanup(); return reject(se); }

        const tryScript = () => {
          let settled = false;
          let proc = null;
          let sink = null;
          try {
            proc = uctx.createScriptProcessor(1024, 1, 1);
            const inRate = uctx.sampleRate || 48000;
            proc.onaudioprocess = (e) => {
              if (!settled) {
                settled = true;
                voiceAudio.ulCtx = uctx;
                voiceAudio.srcNode = src;
                voiceAudio.procNode = proc;
                voiceAudio.sinkNode = (sink && sink !== uctx.destination) ? sink : null;
                voiceAudio.micReady = true;
                resolve(true);
              }
              pushFloatTo16k(e.inputBuffer.getChannelData(0), inRate);
            };
            try { src.connect(proc); } catch (ce1) {}
            try {
              sink = uctx.createMediaStreamDestination ? uctx.createMediaStreamDestination() : uctx.destination;
            } catch (msdErr) {
              sink = uctx.destination;
            }
            try { proc.connect(sink); } catch (ce2) {}
          } catch (pe) { cleanup(); return reject(pe); }
          setTimeout(() => {
            if (!settled) {
              settled = true;
              if (proc) { proc.onaudioprocess = null; try { proc.disconnect(); } catch (e) {} }
              try { src.disconnect(); } catch (e2) {}
              cleanup();
              reject(new Error('NO_SCRIPT_FRAMES'));
            }
          }, 550);
        };

        const AWNode = win.AudioWorkletNode;
        const BlobCtor = win.Blob || window.Blob;
        const URLObj = win.URL || window.URL;
        if (uctx.audioWorklet && typeof AWNode === 'function' && BlobCtor && URLObj && URLObj.createObjectURL) {
          const blob = new BlobCtor([VOICE_WORKLET_CODE], { type: 'application/javascript' });
          const url = URLObj.createObjectURL(blob);
          uctx.audioWorklet.addModule(url).then(() => {
            let settledWk = false;
            const wn = new AWNode(uctx, 'u60-voice-capture', { numberOfInputs: 1, numberOfOutputs: 0 });
            wn.port.onmessage = (mev) => {
              voiceAudio.ulFrames = (voiceAudio.ulFrames || 0) + 1;
              if (!settledWk) {
                settledWk = true;
                voiceAudio.ulCtx = uctx;
                voiceAudio.srcNode = src;
                voiceAudio.procNode = wn;
                voiceAudio.workletUrl = url;
                voiceAudio.micReady = true;
                resolve(true);
              }
              if (voiceAudio.ws && voiceAudio.ws.readyState === 1 && mev.data) {
                try { voiceAudio.ws.send(mev.data); } catch (we) {}
              }
            };
            try { src.connect(wn); } catch (ceWk) {}
            setTimeout(() => {
              if (!settledWk) {
                settledWk = true;
                wn.port.onmessage = null;
                try { wn.disconnect(); } catch (e) {}
                try { URLObj.revokeObjectURL(url); } catch (e2) {}
                tryScript();
              }
            }, 500);
          }).catch(() => {
            try { URLObj.revokeObjectURL(url); } catch (e) {}
            tryScript();
          });
        } else {
          tryScript();
        }
      }, (re) => { cleanup(); reject(re); });
    });
  }

  function tryAppWebmRecorderCapture(stream) {
    return new Promise((resolve, reject) => {
      const cleanWin = getCleanMediaRealm();
      const MRCtor = (cleanWin && cleanWin.MediaRecorder) || window.MediaRecorder;
      if (typeof MRCtor !== 'function' || !MRCtor.isTypeSupported || !MRCtor.isTypeSupported('audio/webm;codecs=pcm')) {
        return reject(new Error('NO_WEBM_PCM'));
      }
      let rec = null;
      try { rec = new MRCtor(stream, { mimeType: 'audio/webm;codecs=pcm' }); } catch (e) { return reject(e); }
      const tracks = stream.getAudioTracks ? stream.getAudioTracks() : [];
      const settings = (tracks[0] && tracks[0].getSettings) ? tracks[0].getSettings() : {};
      let inRate = settings.sampleRate || 48000;
      let channels = settings.channelCount || 1;
      let bitDepth = 32;
      let buf = new Uint8Array(0);
      let settled = false;

      const readVint = (b, pos, strip) => {
        if (pos >= b.length || b[pos] === 0) return null;
        let len = 1, mask = 0x80;
        while (len <= 8 && (b[pos] & mask) === 0) { len++; mask >>= 1; }
        if (len > 8 || pos + len > b.length) return null;
        let val = strip ? (b[pos] & (mask - 1)) : b[pos];
        let allOnes = strip && (val === (mask - 1));
        for (let i = 1; i < len; i++) {
          val = val * 256 + b[pos + i];
          if (b[pos + i] !== 0xFF) allOnes = false;
        }
        return { val, len, unknown: allOnes };
      };
      const isMaster = (id) => id === 0x1A45DFA3 || id === 0x18538067 || id === 0x1654AE6B || id === 0xAE || id === 0xE1 || id === 0x1F43B675;

      rec.ondataavailable = (ev) => {
        if (!ev || !ev.data || !ev.data.size || !voiceAudio.active) return;
        ev.data.arrayBuffer().then((ab) => {
          const chunk = new Uint8Array(ab);
          const merged = new Uint8Array(buf.length + chunk.length);
          merged.set(buf, 0);
          merged.set(chunk, buf.length);
          buf = merged;
          let off = 0;
          while (off < buf.length) {
            const idV = readVint(buf, off, false);
            if (!idV) break;
            const szV = readVint(buf, off + idV.len, true);
            if (!szV) break;
            const hdrEnd = off + idV.len + szV.len;
            if (isMaster(idV.val) || szV.unknown) { off = hdrEnd; continue; }
            if (hdrEnd + szV.val > buf.length) break;
            const pStart = hdrEnd, pLen = szV.val;
            if (idV.val === 0x9F && pLen >= 1) channels = Math.max(1, buf[pStart]);
            else if (idV.val === 0x6264 && pLen >= 1) bitDepth = buf[pStart];
            else if (idV.val === 0xB5 && (pLen === 4 || pLen === 8)) {
              const dvR = new DataView(buf.buffer, buf.byteOffset + pStart, pLen);
              const sr = pLen === 8 ? dvR.getFloat64(0, false) : dvR.getFloat32(0, false);
              if (sr >= 8000 && sr <= 192000) inRate = Math.round(sr);
            } else if (idV.val === 0xA3 && pLen > 4) {
              const aBytes = pLen - 4;
              const dv = new DataView(buf.buffer, buf.byteOffset + pStart + 4, aBytes);
              if (bitDepth === 16) {
                const n = Math.floor(aBytes / (2 * channels));
                if (n > 0) {
                  const f = new Float32Array(n);
                  for (let k = 0; k < n; k++) f[k] = dv.getInt16(k * channels * 2, true) / 32768.0;
                  pushFloatTo16k(f, inRate);
                }
              } else {
                const n = Math.floor(aBytes / (4 * channels));
                if (n > 0) {
                  const f = new Float32Array(n);
                  for (let k = 0; k < n; k++) f[k] = dv.getFloat32(k * channels * 4, true);
                  pushFloatTo16k(f, inRate);
                }
              }
              if (!settled) {
                settled = true;
                voiceAudio.mediaRecorder = rec;
                voiceAudio.micReady = true;
                resolve(true);
              }
            }
            off = hdrEnd + pLen;
          }
          if (off > 0) buf = buf.slice(off);
        }).catch(() => {});
      };
      rec.onerror = (ev) => {
        if (!settled) { settled = true; try { rec.stop(); } catch (e) {} reject((ev && ev.error) || new Error('REC_ERR')); }
      };
      try { rec.start(20); } catch (se) { return reject(se); }
      setTimeout(() => {
        if (!settled) { settled = true; try { rec.stop(); } catch (e) {} reject(new Error('REC_TIMEOUT')); }
      }, 450);
    });
  }

  function startWebVoiceAudio() {
    // Synchronously unlock iOS/Android WebKit AudioContext on line 1 BEFORE any await!
    const syncSpkOk = unlockAppDownlinkCtxSync();
    if (voiceAudio.active && voiceAudio.ws && voiceAudio.ws.readyState <= 1) {
      if (voiceAudio.micReady || !window.isSecureContext) {
        return Promise.resolve(true);
      }
    }
    if (voiceAudioStartingPromise) return voiceAudioStartingPromise;
    voiceAudioStartingPromise = (async () => {
      const mySession = ++voiceAudioSessionId;
      try {
        let wsTok = (voiceData && voiceData.ws_token) || token || '';
        if (!wsTok) {
          const vr = await api('voice_status').catch(() => null);
          if (vr) applyFreshVoiceData(vr);
          wsTok = (voiceData && voiceData.ws_token) || token || '';
        }
        if (mySession !== voiceAudioSessionId) return false;
        const cleanWin = getCleanMediaRealm();

        // 1. Connect WebSocket + Speaker Downlink immediately (works on BOTH HTTP :8443 and HTTPS :443!)
        if (!syncSpkOk) await initAppDownlink();
        if (mySession !== voiceAudioSessionId) return false;

        if (!voiceAudio.ws || voiceAudio.ws.readyState > 1) {
          const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
          const rawHost = location.hostname || '192.168.0.1';
          let wsHost = (rawHost === 'localhost' || rawHost === '[::1]' || rawHost === '::1') ? '127.0.0.1' : rawHost;
          if (wsHost.indexOf(':') >= 0 && wsHost.charAt(0) !== '[') wsHost = '[' + wsHost + ']';
          const hostPort = location.protocol === 'https:' ? location.host : (wsHost + ':8443');
          const wsUrl = `${proto}//${hostPort}/ws-voice${wsTok ? ('?token=' + encodeURIComponent(wsTok)) : ''}`;
          const ws = new window.WebSocket(wsUrl);
          ws.binaryType = 'arraybuffer';

          const curSt = (voiceData && voiceData.call_state) || (state && state.voice && state.voice.call_state) || 'idle';
          voiceAudio.ws = ws;
          voiceAudio.active = true;
          voiceAudio.sawInCall = ['incoming', 'dialing', 'alerting', 'active', 'holding'].includes(curSt);
          voiceAudio.nextPlayTime = 0;
          voiceAudio.dlFrames = 0;
          voiceAudio.dlPlayed = 0;
          voiceAudio.lastDlErr = '';
          voiceAudio.ulPos = 0;
          voiceAudio.posFrac = 0;
          logAppVoiceClient('ws-open-init', {});

          if (voiceAudio.pingTimer) clearInterval(voiceAudio.pingTimer);
          voiceAudio.pingTimer = setInterval(() => {
            if (voiceAudio.ws && voiceAudio.ws.readyState === 1) {
              try { voiceAudio.ws.send('{"ping":1}'); } catch (e) {}
            }
          }, 25000);

          const onAppBinaryPcm = (ab) => {
            if (!ab || typeof ab.byteLength !== 'number' || ab.byteLength < 2) return;
            voiceAudio.dlFrames = (voiceAudio.dlFrames || 0) + 1;
            const pcm16 = new Int16Array(ab);
            playAppDownlinkPcm16(pcm16);
            if (voiceAudio.dlFrames === 25) {
              logAppVoiceClient('dl-25', {
                dlFrames: voiceAudio.dlFrames,
                dlPlayed: voiceAudio.dlPlayed || 0,
                lastDlErr: voiceAudio.lastDlErr || ''
              });
            }
          };

          ws.onmessage = (ev) => {
            if (typeof ev.data === 'string') {
              try {
                const j = JSON.parse(ev.data);
                if (j && j.ok && j.call_state) {
                  if (['incoming', 'dialing', 'alerting', 'active', 'holding', 'ending'].includes(j.call_state)) {
                    voiceAudio.sawInCall = true;
                  }
                  applyFreshVoiceData(j);
                  patchVoiceLive(getMergedVoice());
                  updateCallFloat();
                  updateHubBadgesLive();
                }
              } catch (e) {}
              return;
            }
            if (ev.data && typeof ev.data.arrayBuffer === 'function') {
              ev.data.arrayBuffer().then(onAppBinaryPcm).catch(() => {});
              return;
            }
            onAppBinaryPcm(ev.data);
          };

          ws.onclose = () => {
            if (voiceAudio.active) stopWebVoiceAudio(false);
          };
          ws.onerror = () => {
            toast('网页语音通道连接异常', true);
          };
        }

        // On HTTP (!isSecureContext), 16 kHz speaker downlink + DTMF keypad work natively; only microphone requires HTTPS.
        if (!window.isSecureContext) {
          voiceAudio.micReady = false;
          logAppVoiceClient('http-spk-ready', {});
          try { if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub(); } catch (re0) {}
          try { updateCallFloat(); } catch (ue0) {}
          if (voiceAudio.spkReady) {
            toast('扬声器通话收听已接通（如需开启手机麦克风对讲请点上方切换 HTTPS）');
            return true;
          }
          toast('无法初始化手机扬声器，请点击上方「切换至 HTTPS」重试', true);
          return false;
        }

        // 2. Clean up any pre-existing mic/uplink state before opening Microphone + 16 kHz Uplink
        cleanupVoiceUplink();
        voiceAudio.ulFrames = 0;
        const stream = await acquireAppMicStream();
        if (mySession !== voiceAudioSessionId) {
          try { stream.getTracks().forEach(t => t.stop()); } catch (e) {}
          return false;
        }
        voiceAudio.micStream = stream;
        // Mobile Safari VPIO switches AudioContext to 'interrupted' on getUserMedia — resume immediately!
        if (voiceAudio.ctx && voiceAudio.ctx.state !== 'running' && voiceAudio.ctx.resume) {
          try { voiceAudio.ctx.resume().catch(() => {}); } catch (reVpio) {}
        }
        logAppVoiceClient('mic-stream-ok', {});

        try {
          await tryAppRealmWebAudioCapture(window, stream);
        } catch (e1) {
          try {
            await tryAppRealmWebAudioCapture(cleanWin, stream);
          } catch (e2) {
            await tryAppWebmRecorderCapture(stream);
          }
        }

        if (voiceAudio.ctx && voiceAudio.ctx.state !== 'running' && voiceAudio.ctx.resume) {
          try { voiceAudio.ctx.resume().catch(() => {}); } catch (rePost) {}
        }
        logAppVoiceClient('audio-all-ready', {});
        try { if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub(); } catch (re) {}
        try { updateCallFloat(); } catch (ue) {}
        return true;
      } catch (err) {
        console.error('[u60-voice-app] mic error:', err);
        logAppVoiceClient('mic-error', { err: String((err && err.message) || err) });
        if (mySession !== voiceAudioSessionId) return false;
        if (voiceAudio.ulFrames > 0 || voiceAudio.micReady) {
          voiceAudio.micReady = true;
          try { if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub(); } catch (re2) {}
          try { updateCallFloat(); } catch (ue2) {}
          return true;
        }
        await new Promise((r) => setTimeout(r, 380));
        if (mySession !== voiceAudioSessionId) return false;
        if (voiceAudio.ulFrames > 0 || voiceAudio.micReady) {
          voiceAudio.micReady = true;
          try { if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub(); } catch (re3) {}
          try { updateCallFloat(); } catch (ue3) {}
          return true;
        }
        voiceAudio.micReady = false;
        if (voiceAudio.spkReady) {
          try { if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub(); } catch (re4) {}
          try { updateCallFloat(); } catch (ue4) {}
          toast('麦克风未就绪，已保持扬声器收听连接', true);
          return true;
        }
        stopWebVoiceAudio(true);
        toast('无法启用麦克风：' + ((err && err.message) || '权限被拒绝'), true);
        return false;
      }
    })().finally(() => {
      voiceAudioStartingPromise = null;
    });
    return voiceAudioStartingPromise;
  }

  function esc(s) {
    return String(s == null ? '' : s)
      .replace(/&/g, '&amp;').replace(/</g, '&lt;')
      .replace(/>/g, '&gt;').replace(/"/g, '&quot;');
  }

  function fmtBps(bps) {
    bps = Number(bps || 0);
    if (bps >= 1e9) return (bps / 1e9).toFixed(2) + ' Gbps';
    if (bps >= 1e6) return (bps / 1e6).toFixed(2) + ' Mbps';
    if (bps >= 1e3) return (bps / 1e3).toFixed(1) + ' Kbps';
    return bps + ' bps';
  }

  function fmtBytes(b) {
    b = Number(b || 0);
    if (b >= 1073741824) return (b / 1073741824).toFixed(2) + ' GB';
    if (b >= 1048576) return (b / 1048576).toFixed(1) + ' MB';
    if (b >= 1024) return (b / 1024).toFixed(1) + ' KB';
    return b + ' B';
  }

  function fmtUptime(s) {
    s = Number(s || 0);
    const d = Math.floor(s / 86400);
    const h = Math.floor((s % 86400) / 3600);
    const m = Math.floor((s % 3600) / 60);
    return (d ? d + '天 ' : '') + h + '小时 ' + m + '分';
  }

  function pct(v, lo, hi) {
    if (v == null || isNaN(v)) return 0;
    return Math.max(4, Math.min(100, Math.round(((v - lo) / (hi - lo)) * 100)));
  }

  let toastTimer = null;
  function toast(msg, isWarn) {
    const el = document.getElementById('toast');
    el.textContent = msg;
    el.classList.remove('hidden');
    clearTimeout(toastTimer);
    const keep = isWarn || /失败|错误|回滚|异常|不能为空|不合法|请先/.test(String(msg || ''));
    el.onclick = () => el.classList.add('hidden');
    if (!keep) {
      toastTimer = setTimeout(() => el.classList.add('hidden'), 2000);
    }
  }

  async function copyText(str) {
    const text = String(str == null ? '' : str);
    if (!text) return false;
    if (window.isSecureContext && navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
      try {
        await navigator.clipboard.writeText(text);
        return true;
      } catch (e) {}
    }
    const ta = document.createElement('textarea');
    ta.value = text;
    ta.setAttribute('readonly', '');
    ta.style.cssText = 'position:fixed;top:-9999px;left:-9999px;opacity:0;pointer-events:none;font-size:16px;';
    document.body.appendChild(ta);
    let ok = false;
    try {
      ta.focus();
      ta.select();
      ta.setSelectionRange(0, text.length);
      ok = !!document.execCommand('copy');
    } catch (e) {
      ok = false;
    }
    ta.remove();
    return ok;
  }

  function isLoginModalOpen() {
    const lm = document.getElementById('login-modal');
    return !!(lm && !lm.classList.contains('hidden'));
  }

  function isMainViewInputFocused() {
    const main = document.getElementById('main-view');
    const ae = document.activeElement;
    if (!main || !ae || !main.contains(ae)) return false;
    const tag = (ae.tagName || '').toUpperCase();
    if (tag === 'TEXTAREA') return true;
    if (tag === 'INPUT') {
      const t = (ae.type || 'text').toLowerCase();
      return !['checkbox', 'radio', 'button', 'submit', 'reset', 'range'].includes(t);
    }
    return false;
  }

  function applyFreshVoiceData(r) {
    if (!r || typeof r !== 'object' || r.ok === false) return;
    voiceData = Object.assign({}, voiceData || {}, r);
    const hasVoiceFields = (
      r.call_state != null || r.voicemails != null || r.history != null ||
      r.vm_unread != null || r.sip_user != null || r.muted != null || r.enabled != null
    );
    if (hasVoiceFields) {
      voiceDataTs = Date.now();
      if (state) {
        state.voice = Object.assign({}, state.voice || {}, r);
      }
    }
  }

  const READ_ONLY_ACTIONS = new Set([
    'status', 'neighbors', 'sms_list', 'bark_status', 'wifi_status',
    'wifi_qr', 'wifi_scan', 'theme_list', 'traffic_get',
    'speedtest_get', 'ip_check', 'voice_status',
    'sig_status', 'sig_list', 'sig_detail', 'sig_export'
  ]);

  async function api(action, body) {
    const reqToken = token;
    const headers = { 'Accept': 'application/json', 'X-U60-API': '1' };
    if (reqToken) headers['Authorization'] = 'Bearer ' + reqToken;
    let opts;
    if (body || !READ_ONLY_ACTIONS.has(action)) {
      headers['Content-Type'] = 'application/json';
      opts = { method: 'POST', headers, credentials: 'same-origin', body: JSON.stringify({ action, ...(body || {}) }) };
    } else {
      opts = { method: 'GET', headers, credentials: 'same-origin' };
    }
    const r = await fetch(API + '?action=' + encodeURIComponent(action), opts);
    const refTok = r.headers.get('X-U60-Refresh-Token');
    if (refTok && /^[0-9a-f]{32}$/.test(refTok)) {
      token = refTok;
      try {
        if (localStorage.getItem('u60_token')) {
          localStorage.setItem('u60_token', refTok);
        } else {
          sessionStorage.setItem('u60_token', refTok);
        }
      } catch (e) {}
    }
    const j = await r.json().catch(() => ({}));
    if (r.status === 401 || j.auth_required) {
      if (token === reqToken) {
        token = '';
        sessionStorage.removeItem('u60_token');
        localStorage.removeItem('u60_token');
        document.getElementById('login-modal').classList.remove('hidden');
      }
      throw new Error('AUTH');
    }
    return j;
  }

  function qciText(qci) {
    qci = Number(qci || 0);
    if (qci === 1 || qci === 2) return '会话语音 / 视频承载 (GBR)';
    if (qci === 5) return 'IMS 信令承载';
    if (qci === 6) return '高优先级数据承载 (QCI 6)';
    if (qci === 7) return '实时媒体数据承载 (QCI 7)';
    if (qci === 8) return '优选商业数据承载 (QCI 8)';
    if (qci === 9) return '标准默认数据承载 (QCI 9)';
    return qci ? '标准数据承载' : '等待会话协商';
  }

  function updateHeader(st) {
    if (!st) return;
    const m = st.modem || {};
    const p = st.power || {};
    const air = !!st.airplane_mode;
    document.getElementById('hdr-title').textContent = air ? 'mwrt · 飞行模式' : ((m.operator_zh || 'mwrt') + ' · ' + (m.rat || '5G'));
    document.getElementById('hdr-sub').textContent = air
      ? '蜂窝射频已关闭 · Wi-Fi 保持可用'
      : ('频段 ' + (m.band || '--') + ' · ↓ ' + fmtBps((st.wan || {}).rx_bps));
    const batEl = document.getElementById('hdr-bat');
    const pTag = p.mode === 'otg' ? 'OTG ' : (p.mode === 'direct' ? '直供 ' : (p.charging ? '充电 ' : ''));
    batEl.textContent = pTag + (p.battery_pct != null ? p.battery_pct + '%' : '--%');
    const dot = document.getElementById('hdr-dot');
    dot.style.background = air ? 'var(--amber)' : (m.registered ? 'var(--green)' : 'var(--amber)');
  }

  // ---------- TAB 1: HOME ----------
  function sigStatusCls(metric, rawVal) {
    if (rawVal === null || rawVal === undefined || rawVal === '' || rawVal === '-') return 'unknown';
    const v = Number(rawVal);
    if (!Number.isFinite(v)) return 'unknown';
    if (metric === 'rsrp') {
      if (v === 0 || v <= -140) return 'unknown';
      if (v >= -85) return 'excellent';
      if (v >= -95) return 'good';
      if (v >= -105) return 'fair';
      return 'poor';
    }
    if (metric === 'rsrq') {
      if (v === 0 || v <= -43) return 'unknown';
      if (v >= -8) return 'excellent';
      if (v >= -11) return 'good';
      if (v >= -15) return 'fair';
      return 'poor';
    }
    if (metric === 'sinr') {
      if (v <= -23) return 'unknown';
      if (v >= 20) return 'excellent';
      if (v >= 13) return 'good';
      if (v > 0) return 'fair';
      return 'poor';
    }
    if (v === 0 || v <= -120) return 'unknown';
    if (v >= -65) return 'excellent';
    if (v >= -75) return 'good';
    if (v >= -85) return 'fair';
    return 'poor';
  }

  function fmtCaBand(rawBand, rat) {
    if (!rawBand || rawBand === '--' || rawBand === '-') return '-';
    const s = String(rawBand).trim();
    if (!s) return '-';
    if (/^[nNbB]\d+/.test(s)) return s.toUpperCase();
    if (/^\d+$/.test(s)) return ((String(rat || '').toLowerCase() === 'lte') ? 'B' : 'N') + s;
    return s.toUpperCase();
  }

  function fmtCaSig(metric, val) {
    if (val === null || val === undefined || val === '' || val === '-') return '-';
    const n = Number(val);
    if (!Number.isFinite(n)) return '-';
    if (metric === 'rsrp' && (n === 0 || n < -140)) return '-';
    if (metric === 'rsrq' && (n === 0 || n <= -43)) return '-';
    if (metric === 'sinr' && n <= -23) return '-';
    if (metric === 'rssi' && (n === 0 || n <= -120)) return '-';
    const rounded = Math.round(n * 10) / 10;
    return Number.isInteger(rounded) ? String(rounded) : rounded.toFixed(1);
  }

  function fmtPowerW(val) {
    if (val === null || val === undefined || val === '') return '-- W';
    const n = Number(val);
    return Number.isFinite(n) ? (n.toFixed(1) + ' W') : '-- W';
  }

  function buildCarrierCardData(st) {
    const m = (st && st.modem) || {};
    const w = (st && st.wan) || {};
    const air = !!(st && st.airplane_mode);
    const dataOn = !(st && st.data_enabled === false);
    const reg = !air && !!m.registered;
    const ratRaw = String(m.rat || '5G');
    const is4gOnly = !air && /^4G/i.test(ratRaw);
    const title = air ? '载波信息' : (is4gOnly ? '4G 载波信息' : '5G 载波信息');
    const freqTh = is4gOnly ? '信道' : '频点';

    const hasV4 = !air && !!(w.ipv4 && w.ipv4 !== '--' && w.ipv4 !== '0');
    const hasV6 = !air && !!(w.ipv6 && w.ipv6 !== '--' && w.ipv6 !== '0');
    let connText = '未连接';
    let connCls = 'danger';
    if (hasV4 && hasV6) {
      connText = 'IPv4/IPv6';
      connCls = 'success';
    } else if (hasV4) {
      connText = 'IPv4';
      connCls = 'success';
    } else if (hasV6) {
      connText = 'IPv6';
      connCls = 'success';
    } else if (reg && dataOn) {
      connText = '连接中';
      connCls = 'warn';
    }

    const rawList = (!air && Array.isArray(m.carriers)) ? m.carriers.slice() : [];
    // When on 5G NSA (EN-DC), place primary 5G NR leg or primary carrier consistently and fill fallback PCC if needed
    if (reg && rawList.length === 0 && (m.band || m.arfcn || m.pci)) {
      rawList.push({
        rat: is4gOnly ? 'lte' : '5gnr',
        band: (m.band && m.band !== '--') ? String(m.band).split('+')[0] : '',
        arfcn: m.arfcn || 0,
        pci: m.pci || 0,
        bandwidth_mhz: m.bandwidth_mhz || 0,
        rsrp: m.rsrp,
        rsrq: m.rsrq,
        sinr: m.sinr,
        rssi: m.rssi
      });
    }

    const bandNames = rawList
      .map(c => fmtCaBand(c && c.band, c && c.rat))
      .filter(b => b && b !== '-');
    let tagText = '未注册';
    let tagCls = 'muted-tag';
    if (air) {
      tagText = '飞行模式';
      tagCls = 'warn';
    } else if (reg || bandNames.length > 0) {
      const headRat = is4gOnly
        ? (rawList.length >= 2 ? '4G+' : '4G')
        : ratRaw;
      tagText = bandNames.length ? `${headRat} (${bandNames.join(', ')})` : headRat;
      tagCls = 'success';
    }

    const minRows = 3; // PCC + SCC0 + SCC1 (U60 Pro 3CC)
    const totalRows = Math.max(minRows, rawList.length);
    const rowsHtml = [];
    for (let i = 0; i < totalRows; i++) {
      const role = i === 0 ? 'PCC' : ('SCC' + (i - 1));
      const c = (!air && rawList[i]) ? rawList[i] : null;
      const isPcc = (i === 0 && reg);
      const pciVal = c && c.pci ? String(c.pci) : (isPcc && m.pci != null && m.pci !== 0 ? String(m.pci) : '-');
      const bandVal = c ? fmtCaBand(c.band, c.rat) : (isPcc ? fmtCaBand((m.band || '').split('+')[0], is4gOnly ? 'lte' : '5gnr') : '-');
      const arfcnNum = c && c.arfcn ? c.arfcn : (isPcc && m.arfcn ? m.arfcn : 0);
      const arfcnVal = arfcnNum ? String(arfcnNum) : '-';
      const bwNum = c && c.bandwidth_mhz ? c.bandwidth_mhz : (isPcc && rawList.length <= 1 && m.bandwidth_mhz ? m.bandwidth_mhz : 0);
      const bwHtml = bwNum ? (esc(String(bwNum)) + 'M<span class="ca-bw-hz">hz</span>') : '-';

      const rawRsrp = (c && c.rsrp != null) ? c.rsrp : (isPcc ? m.rsrp : null);
      const rawRsrq = (c && c.rsrq != null) ? c.rsrq : (isPcc ? m.rsrq : null);
      const rawSinr = (c && c.sinr != null) ? c.sinr : (isPcc ? m.sinr : null);
      const rawRssi = (c && c.rssi != null) ? c.rssi : (isPcc ? m.rssi : null);

      // SCC configured by RRC but MAC-CE deactivated by gNB (no DL demand): MPSS reports sentinel -140
      const sccIdle = (i > 0 && c && (Number(c.state) === 1 || (c.rsrp != null && Number(c.rsrp) <= -140)));
      const sRsrp = sccIdle ? '未激活' : fmtCaSig('rsrp', rawRsrp);
      const sRsrq = sccIdle ? '-' : fmtCaSig('rsrq', rawRsrq);
      const sSinr = sccIdle ? '-' : fmtCaSig('sinr', rawSinr);
      const sRssi = sccIdle ? '-' : fmtCaSig('rssi', rawRssi);

      const cRsrp = (sccIdle || sRsrp === '-') ? 'unknown' : sigStatusCls('rsrp', rawRsrp);
      const cRsrq = sRsrq === '-' ? 'unknown' : sigStatusCls('rsrq', rawRsrq);
      const cSinr = sSinr === '-' ? 'unknown' : sigStatusCls('sinr', rawSinr);
      const cRssi = sRssi === '-' ? 'unknown' : sigStatusCls('rssi', rawRssi);

      rowsHtml.push(`
        <tr>
          <td>${role}</td>
          <td>${esc(pciVal)}</td>
          <td>${esc(bandVal)}</td>
          <td>${esc(arfcnVal)}</td>
          <td>${bwHtml}</td>
          <td class="sig-val ${cRsrp}">${esc(sRsrp)}</td>
          <td class="sig-val ${cRsrq}">${esc(sRsrq)}</td>
          <td class="sig-val ${cSinr}">${esc(sSinr)}</td>
          <td class="sig-val ${cRssi}">${esc(sRssi)}</td>
        </tr>
      `);
    }

    return { title, freqTh, tagText, tagCls, connText, connCls, tbodyHtml: rowsHtml.join('') };
  }

  function renderHome() {
    const st = state || {};
    const m = st.modem || {};
    const w = st.wan || {};
    const p = st.power || {};
    const wf = st.wifi || {};
    const prx = st.proxy || {};
    const cl = m.cell_lock || {};
    const r2 = (wf.radios && wf.radios['2g']) || {};
    const r5 = (wf.radios && wf.radios['5g']) || {};
    const r6 = (wf.radios && wf.radios['6g']) || {};

    const wfTags = [];
    if (r2.active) wfTags.push('2.4G');
    if (r5.active) wfTags.push('5G');
    if (r6.active) wfTags.push('6G·320MHz');
    const wiredCli = (wf.clients || []).find(c => c && c.wired);
    const caView = buildCarrierCardData(st);

    const air = !!st.airplane_mode;

    document.getElementById('main-view').innerHTML = `
      <section class="card hero-card">
        <div class="row-between">
          <div style="display:flex;gap:6px;flex-wrap:wrap;">
            <span class="badge ${air ? 'b-amber' : 'b-green'}" id="hm-rat">${air ? '飞行模式' : esc(m.rat || '5G')}</span>
            <span class="badge b-amber" id="hm-roam" style="${(!air && m.roaming) ? '' : 'display:none;'}">R</span>
            <span class="badge b-purp" id="hm-hst" style="${(!air && m.hst_mode) ? '' : 'display:none;'}">${m.hst_5g && m.hst_lte ? '高铁模式 · 5G+4G' : (m.hst_5g ? '高铁模式 · 5G' : (m.hst_lte ? '高铁模式 · 4G' : '高铁模式'))}</span>
            <span class="badge b-blue" id="hm-band">${air ? '射频已关' : (esc(m.band || '--') + ' · ' + (m.bandwidth_mhz || 0) + ' MHz')}</span>
            <span class="badge b-amber" id="hm-lock" style="${(cl.nr_locked || cl.lte_locked) ? '' : 'display:none;'}">小区锁定</span>
          </div>
          <span class="muted" id="hm-pci">${air ? 'PCI -- · ARFCN --' : `PCI ${m.pci ?? '--'} · ARFCN ${m.arfcn ?? '--'}`}</span>
        </div>
        <div class="hero-op" id="hm-op">${air ? '蜂窝射频已关闭' : esc(m.operator_zh || '搜索网络中')}</div>
        <div class="muted" id="hm-ip">WAN: ${esc(w.ipv4 || '--')}${w.ipv6 ? ' · IPv6 已连接' : ''}</div>
        <div class="speed-grid">
          <div>
            <div class="mini-lbl">实时下行速率</div>
            <div class="speed-val" style="color:var(--c-rx);" id="hm-rx">↓ ${fmtBps(w.rx_bps)}</div>
            <div class="muted" id="hm-rxb">累计 ${fmtBytes(w.rx_bytes)}</div>
          </div>
          <div>
            <div class="mini-lbl">实时上行速率</div>
            <div class="speed-val" style="color:var(--c-tx);" id="hm-tx">↑ ${fmtBps(w.tx_bps)}</div>
            <div class="muted" id="hm-txb">累计 ${fmtBytes(w.tx_bytes)}</div>
          </div>
        </div>
      </section>

      <section class="grid-2">
        <div class="card">
          <div class="mini-lbl">承载优先级 (QCI / 5QI)</div>
          <div style="font-size:22px;font-weight:800;color:var(--c-ok);margin:4px 0;" id="hm-qci">${m.qci ? ('5QI / QCI ' + m.qci) : '--'}</div>
          <div class="muted" id="hm-qci-desc">${qciText(m.qci)} ${m.dnn ? '· ' + esc(m.dnn) : ''}</div>
        </div>
        <div class="card">
          <div class="mini-lbl">会话协商速率 (AMBR)</div>
          <div style="font-size:17px;font-weight:800;margin:6px 0;" id="hm-ambr">↓ ${m.ambr_dl_mbps || '--'} / ↑ ${m.ambr_ul_mbps || '--'} Mbps</div>
          <div class="muted">QMI 会话协商上限</div>
        </div>
      </section>

      <section class="card ca-card">
        <div class="ca-card-hdr">
          <div class="ca-hdr-left">
            <svg viewBox="0 0 24 24" class="ca-hdr-ic" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M2 20h.01"/><path d="M7 20v-4"/><path d="M12 20v-8"/><path d="M17 20V8"/><path d="M22 4v16"/></svg>
            <h3 class="sec-title" style="margin:0;" id="hm-ca-title">${esc(caView.title)}</h3>
          </div>
          <div class="ca-hdr-right">
            <span class="ca-tag ${caView.tagCls}" id="hm-ca-tag">${esc(caView.tagText)}</span>
            <span class="ca-tag conn-status ${caView.connCls}" id="hm-ca-conn">${esc(caView.connText)}</span>
          </div>
        </div>
        <div class="ca-table-wrap">
          <table class="u60-ca-table">
            <colgroup>
              <col class="col-role">
              <col class="col-pci">
              <col class="col-band">
              <col class="col-freq">
              <col class="col-bw">
              <col class="col-rsrp">
              <col class="col-rsrq">
              <col class="col-sinr">
              <col class="col-rssi">
            </colgroup>
            <thead>
              <tr>
                <th></th>
                <th>PCI</th>
                <th>频段</th>
                <th id="hm-ca-freq-th">${esc(caView.freqTh)}</th>
                <th>带宽</th>
                <th>RSRP</th>
                <th>RSRQ</th>
                <th>SINR</th>
                <th>RSSI</th>
              </tr>
            </thead>
            <tbody id="hm-ca-tbody">${caView.tbodyHtml}</tbody>
          </table>
        </div>
      </section>

      <section class="card">
        <h3 class="sec-title">无线 · 硬件加速 · 电源与温控</h3>
        <div class="grid-3">
          <div class="mini-stat">
            <div class="mini-lbl">Wi-Fi 7</div>
            <div class="mini-val" style="font-size:14px;" id="hm-wf-val">${wfTags.length ? wfTags.join(' + ') : '已关闭'}</div>
            <div class="muted" id="hm-wf-sub">终端 ${(wf.clients || []).length} 台 · ${esc(wiredCli ? (wiredCli.band || wf.usb_protocol || 'USB-CDC-NCM') : (wf.country_code || 'CN'))}</div>
          </div>
          <div class="mini-stat">
            <div class="mini-lbl" id="hm-oc-lbl">IPA 硬件卸载</div>
            <div class="mini-val" style="font-size:14px;color:${(state && state.system && state.system.ipa_accel && state.system.ipa_accel.active) ? 'var(--c-ok)' : 'var(--sub)'};" id="hm-oc-val">${(state && state.system && state.system.ipa_accel && state.system.ipa_accel.active) ? '运行中' : '待机'}</div>
            <div class="muted" id="hm-oc-sub">IPAv5.5 + WDI3 直通</div>
          </div>
          <div class="mini-stat">
            <div class="mini-lbl">功耗 / 温度</div>
            <div class="mini-val" style="font-size:14px;" id="hm-pwr-val">${fmtPowerW(p.power_w)}</div>
            <div class="muted pwr-temps" id="hm-pwr-sub"><span id="hm-pwr-mdm">基带 ${p.temp_mdm_c ?? '--'}°C</span><span id="hm-pwr-bat">电池 ${p.temp_bat_c ?? '--'}°C</span></div>
          </div>
        </div>
      </section>
    `;
  }

  function patchHomeLive(st) {
    const m = st.modem || {};
    const w = st.wan || {};
    const p = st.power || {};
    const wf = st.wifi || {};
    const prx = st.proxy || {};
    const cl = m.cell_lock || {};
    const air = !!st.airplane_mode;
    const setTxt = (id, v) => { const e = document.getElementById(id); if (e && e.textContent !== v) e.textContent = v; };

    const ratEl = document.getElementById('hm-rat');
    if (ratEl) {
      ratEl.textContent = air ? '飞行模式' : (m.rat || '5G');
      ratEl.className = 'badge ' + (air ? 'b-amber' : 'b-green');
    }
    const roamEl = document.getElementById('hm-roam');
    if (roamEl) roamEl.style.display = (!air && m.roaming) ? '' : 'none';
    const hstEl = document.getElementById('hm-hst');
    if (hstEl) {
      hstEl.style.display = (!air && m.hst_mode) ? '' : 'none';
      const hstTxt = m.hst_5g && m.hst_lte ? '高铁模式 · 5G+4G' : (m.hst_5g ? '高铁模式 · 5G' : (m.hst_lte ? '高铁模式 · 4G' : '高铁模式'));
      if (hstEl.textContent !== hstTxt) hstEl.textContent = hstTxt;
    }
    const lockEl = document.getElementById('hm-lock');
    if (lockEl) lockEl.style.display = (cl.nr_locked || cl.lte_locked) ? '' : 'none';

    setTxt('hm-band', air ? '射频已关' : ((m.band || '--') + ' · ' + (m.bandwidth_mhz || 0) + ' MHz'));
    setTxt('hm-pci', air ? 'PCI -- · ARFCN --' : ('PCI ' + (m.pci ?? '--') + ' · ARFCN ' + (m.arfcn ?? '--')));
    setTxt('hm-op', air ? '蜂窝射频已关闭' : (m.operator_zh || '搜索网络中'));
    setTxt('hm-ip', 'WAN: ' + (w.ipv4 || '--') + (w.ipv6 ? ' · IPv6 已连接' : ''));
    setTxt('hm-rx', '↓ ' + fmtBps(w.rx_bps));
    setTxt('hm-tx', '↑ ' + fmtBps(w.tx_bps));
    setTxt('hm-rxb', '累计 ' + fmtBytes(w.rx_bytes));
    setTxt('hm-txb', '累计 ' + fmtBytes(w.tx_bytes));
    setTxt('hm-qci', m.qci ? ('5QI / QCI ' + m.qci) : '--');
    setTxt('hm-qci-desc', qciText(m.qci) + (m.dnn ? ' · ' + m.dnn : ''));
    setTxt('hm-ambr', '↓ ' + (m.ambr_dl_mbps || '--') + ' / ↑ ' + (m.ambr_ul_mbps || '--') + ' Mbps');

    // Live 1s update for WebSSH-style Carrier & RF Signal Table
    const caView = buildCarrierCardData(st);
    setTxt('hm-ca-title', caView.title);
    setTxt('hm-ca-freq-th', caView.freqTh);
    const caTagEl = document.getElementById('hm-ca-tag');
    if (caTagEl) {
      caTagEl.textContent = caView.tagText;
      caTagEl.className = 'ca-tag ' + caView.tagCls;
    }
    const caConnEl = document.getElementById('hm-ca-conn');
    if (caConnEl) {
      caConnEl.textContent = caView.connText;
      caConnEl.className = 'ca-tag conn-status ' + caView.connCls;
    }
    const caTbody = document.getElementById('hm-ca-tbody');
    if (caTbody && caTbody.innerHTML !== caView.tbodyHtml) {
      caTbody.innerHTML = caView.tbodyHtml;
    }

    // Live update for Wi-Fi / Mwrt / Power & Temp summary
    const r2 = (wf.radios && wf.radios['2g']) || {};
    const r5 = (wf.radios && wf.radios['5g']) || {};
    const r6 = (wf.radios && wf.radios['6g']) || {};
    const wfTags = [];
    if (r2.active) wfTags.push('2.4G');
    if (r5.active) wfTags.push('5G');
    if (r6.active) wfTags.push('6G·320MHz');
    const wiredCli = (wf.clients || []).find(c => c && c.wired);
    setTxt('hm-wf-val', wfTags.length ? wfTags.join(' + ') : '已关闭');
    setTxt('hm-wf-sub', '终端 ' + (wf.clients || []).length + ' 台 · ' + (wiredCli ? (wiredCli.band || wf.usb_protocol || 'USB-CDC-NCM') : (wf.country_code || 'US')));
    const ipaLive = (st.system && st.system.ipa_accel) || {};
    const ocValEl = document.getElementById('hm-oc-val');
    if (ocValEl) {
      ocValEl.textContent = ipaLive.active ? '运行中' : '待机';
      ocValEl.style.color = ipaLive.active ? 'var(--c-ok)' : 'var(--sub)';
    }
    setTxt('hm-oc-sub', ipaLive.active ? 'IPAv5.5 + WDI3 直通' : '软件转发');
    setTxt('hm-pwr-val', fmtPowerW(p.power_w));
    setTxt('hm-pwr-mdm', '基带 ' + (p.temp_mdm_c ?? '--') + '°C');
    setTxt('hm-pwr-bat', '电池 ' + (p.temp_bat_c ?? '--') + '°C');
  }

  // ---------- TAB 2: SIGNALING / NEIGHBORS / LOCKS / IMEI ----------
  function calcLuhn(s14) {
    let sum = 0;
    for (let i = 0; i < 14; i++) {
      let d = Number(s14[i]);
      if (i % 2 === 1) { d *= 2; if (d > 9) d -= 9; }
      sum += d;
    }
    return String((10 - (sum % 10)) % 10);
  }

  function fmtSigTime(ms) {
    const d = new Date(Number(ms || 0));
    if (isNaN(d.getTime()) || Number(ms || 0) <= 0) return '--';
    return d.toLocaleTimeString('zh-CN', { hour12: false }) + '.' + String(d.getMilliseconds()).padStart(3, '0');
  }

  function sigReasonLabel(reason) {
    return ({
      duration: '已达设定时长',
      record_limit: '已达记录上限',
      stopped: '已手动停止',
      process_exit: '抓取已结束',
      cleared: '记录已清空',
      idle_timeout: '解码器休眠',
      idle_client_timeout: '闲置自动停止'
    })[reason] || reason || '就绪 · 点击开始抓取';
  }

  function sigMetricText(st) {
    if (!st.by_log_id) return '';
    const lines = ['耗时 µs：P50 / P99 / 最大值（样本数）'];
    const names = { global_gap: '全局槽间隔', burst_gap: '连续轮询间隔', idle_gap: '经过等待的间隔',
      global_query: '全局查询', dedicated_query: '专槽查询', poll: '整轮查询' };
    for (const k of Object.keys(names)) {
      if (!st[k + '_samples']) continue;
      lines.push(names[k] + '：' + st[k + '_p50_us'] + ' / ' + st[k + '_p99_us'] + ' / ' +
        st[k + '_max_us'] + '（' + st[k + '_samples'] + '）');
    }
    lines.push('耗时分位取最近 1024 个样本；最大值和计数为全程。');
    if (st.diag_enabled) lines.push('单次 DIAG 回调观测峰值：' + st.diag_batch_max);
    if (st.diag_enabled && st.diag_ambiguous != null) lines.push('已匹配中存在多候选或仅前缀匹配：' + st.diag_ambiguous);
    if (st.diag_delay_p50_ms != null) lines.push('匹配时差 DIAG − ZLOG（ms）P50 / P99：' +
      st.diag_delay_p50_ms + ' / ' + st.diag_delay_p99_ms);
    lines.push('', '日志 ID：ZLOG / DCI / AUX 明文 · 匹配 / 未匹配');
    for (const id of Object.keys(st.by_log_id)) {
      const x = st.by_log_id[id];
      lines.push(id + '：' + x.zlog_records + ' / ' + x.dci_records + ' / ' + x.aux_records +
        ' · ' + (x.diag_observed ? x.zlog_matched + ' / ' + x.zlog_missed : '—'));
    }
    lines.push('未匹配不等于空口丢包。');
    return lines.join('\n');
  }

  const sigProfiles = {
    eco: { label: '省电', wait: 1500 },
    balanced: { label: '均衡', wait: 750 },
    performance: { label: '高性能', wait: 250 }
  };

  function sigProfileStatus(st) {
    const p = sigProfiles[st.capture_profile];
    const wait = st.idle_wait_us;
    const warming = st.prewarm_count != null || st.prewarm_active;
    return (p ? ` · ${p.label}` : '') + (wait != null ? ` · 空闲等待 ${wait} µs` : '') +
      (warming ? ` · ${st.running && st.prewarm_active ? '采集预热中' : '采集预热'} ${Number(st.prewarm_count || 0)} 次` : '');
  }

  function sigModeLabel(mode) {
    return ({
      all: '全量 RRC + NAS',
      nas: '4G + 5G · 独立 NAS',
      rrc: '仅 RRC 空口',
      nr: '仅 5G NR',
      nr_nas: '5G NR · 独立 NAS',
      nr_rrc: '5G NR · 仅 RRC',
      lte: '仅 4G LTE'
    })[mode] || '全量 RRC + NAS';
  }

  function sigModeHint(mode) {
    return ({
      all: '全量抓取 4G/5G RRC 与 NAS（4G 自动走 DCI 明文队列；5G 突发下 NR RRC 仍可能覆写共享槽内同毫秒明文 NAS）',
      nas: '仅抓取独立 NAS 钩子（5G B80A/B80B/B800 独占 ZLOG 防 RRC 覆写 + 4G DCI NAS）；仅随 NR rrcSetupComplete/ULInformationTransfer 携带的 NAS 需用全量模式',
      rrc: '仅捕获 4G/5G RRC 空口信令（5G ZLOG B821 + 4G DCI B0C0），减少非空口轮询开销',
      nr: '仅捕获 5G NR（NR RRC + 5GMM/5GSM），排除 4G 干扰',
      nr_nas: '只订阅 5GMM / 5GSM 独立日志，不订阅 B821 或 LTE。仅由 RRC 携带的 NAS 可能缺失。',
      nr_rrc: '只订阅 NR RRC（B821），不轮询 NAS 专槽。解码器仍会尝试展开 RRC 内嵌的 NAS。',
      lte: '仅捕获 4G LTE（纯 DCI 明文队列，无 1016 B 截断且零 QMI 轮询开销）'
    })[mode] || '全量抓取 4G/5G RRC 与 NAS';
  }

  function fmtHexDump(hex) {
    hex = String(hex || '').replace(/[^0-9a-f]/gi, '');
    if (!hex) return '无数据';
    const out = [];
    for (let off = 0; off < hex.length; off += 32) {
      const part = hex.slice(off, off + 32);
      const bytes = [];
      let asc = '';
      for (let i = 0; i < part.length; i += 2) {
        const b = parseInt(part.slice(i, i + 2), 16);
        bytes.push(part.slice(i, i + 2).toUpperCase());
        asc += (b >= 32 && b <= 126) ? String.fromCharCode(b) : '.';
      }
      out.push(('000000' + (off / 2).toString(16)).slice(-6) + '  ' + bytes.join(' ').padEnd(47, ' ') + '  |' + asc + '|');
    }
    return out.join('\n');
  }

  function buildSigTreeHtml(label, val, depth) {
    if (val === null || typeof val !== 'object') {
      return `<li><b style="color:var(--txt-2);">${esc(label)}:</b> <span>${esc(String(val))}</span></li>`;
    }
    let title = label;
    let children = val;
    if (!Array.isArray(val) && val.name && Array.isArray(val.children)) {
      title = String(val.name) + (val.value != null && val.value !== '' ? (': ' + val.value) : '');
      children = val.children;
    } else if (!Array.isArray(val) && val.choice != null && val.value !== undefined) {
      title = label + ' · ' + val.choice;
      children = val.value;
    }
    const entries = Array.isArray(children)
      ? children.map((v, i) => [String(i), v])
      : (children && typeof children === 'object' ? Object.keys(children).map(k => [k, children[k]]) : []);
    const inner = entries.length
      ? entries.map(([k, v]) => buildSigTreeHtml(k, v, depth + 1)).join('')
      : '<li class="muted">空</li>';
    return `<li><details ${depth < 2 ? 'open' : ''}><summary>${esc(title)}</summary><ul class="sig-tree-sub">${inner}</ul></details></li>`;
  }

  function syncSigPciSelect() {
    const sel = document.getElementById('sig-flt-pci');
    if (!sel) return;
    const seen = Object.create(null);
    const cells = [];
    let hasNoPci = false;
    (sigItems || []).forEach(r => {
      const p = Number(r.pci || 0);
      if (p > 0) {
        const k = `${r.rat || ''}:${p}`;
        if (!seen[k]) {
          seen[k] = true;
          cells.push({ key: k, rat: r.rat || '', pci: p });
        }
      } else {
        hasNoPci = true;
      }
    });
    cells.sort((a, b) => (a.rat !== b.rat ? (a.rat < b.rat ? -1 : 1) : (a.pci - b.pci)));
    const opts = [['all', '全部 PCI']];
    cells.forEach(c => opts.push([c.key, `${c.rat} PCI ${c.pci}（含 ${c.rat} NAS）`]));
    if (hasNoPci) opts.push(['NAS_ONLY', '仅核心网 NAS（无 PCI）']);
    const sig = opts.map(o => o[0]).join('|');
    if (sel.dataset.sig === sig) return;
    sel.dataset.sig = sig;
    sel.innerHTML = opts.map(([v, t]) => `<option value="${esc(v)}">${esc(t)}</option>`).join('');
    if (!opts.some(o => o[0] === sigFltPci)) sigFltPci = 'all';
    sel.value = sigFltPci;
  }

  function getFilteredSigItems() {
    const q = sigQuery.toLowerCase().trim();
    return (sigItems || []).filter(r => {
      if (sigFltRat !== 'all' && r.rat !== sigFltRat) return false;
      if (sigFltLayer !== 'all' && r.layer !== sigFltLayer && !(sigFltLayer === 'NAS' && (['5GMM', '5GSM', 'EMM', 'ESM'].includes(r.layer) || r.nas_encrypted || r.nas_decrypted || String(r.name || '').includes(' / ')))) return false;
      if (sigFltDir !== 'all' && r.direction !== sigFltDir) return false;
      if (sigFltPci === 'NAS_ONLY') {
        if (Number(r.pci || 0) > 0) return false;
      } else if (sigFltPci !== 'all') {
        const parts = sigFltPci.split(':');
        const fRat = parts[0], fPci = Number(parts[1] || 0);
        if (r.rat !== fRat) return false;
        const rPci = Number(r.pci || 0);
        if (rPci > 0) {
          if (rPci !== fPci) return false;
        } else if (r.layer === 'RRC') {
          return false;
        }
      }
      if (q) {
        const hay = ['#' + r.seq, r.name, r.inferred_name, r.security_header_label, r.source, r.diag_seq, r.rat, r.layer, r.channel, r.direction, r.log_id, r.pci, r.arfcn, r.pdu_id, r.qxdm_ts].join(' ').toLowerCase();
        if (!hay.includes(q)) return false;
      }
      return true;
    }).slice().reverse();
  }

  function renderSigListHtml() {
    const list = getFilteredSigItems();
    if (!list.length) {
      const hasAny = (sigItems || []).length > 0;
      const running = !!(sigStatus && sigStatus.running);
      const msg = hasAny
        ? '当前筛选条件下暂无匹配信令'
        : (running
            ? '正在实时监听 SDX75 空口 RRC / NAS 信令（切换网络制式、开关飞行模式或重拨可立即触发建链信令）...'
            : '暂无信令记录，选择时长后点「开始抓取」即可实时捕获 4G/5G RRC 与 NAS 信令');
      return `<div class="muted" style="text-align:center;padding:22px 10px;line-height:1.5;">${esc(msg)}</div>`;
    }
    return list.map(r => {
      const isDecrypted = !!r.nas_decrypted;
      const isEnc = !isDecrypted && (String(r.name || '').includes('已加密') || String(r.name || '').includes('Security protected'));
      const dirBadge = r.direction === 'downlink'
        ? '<span class="badge b-blue">↓ 下行</span>'
        : (r.direction === 'uplink'
            ? '<span class="badge b-green">↑ 上行</span>'
            : `<span class="badge b-gray">${esc(r.direction || '--')}</span>`);
      const radioMeta = (r.pci || r.arfcn) ? `PCI ${r.pci ?? '--'} · 频点 ${r.arfcn ?? '--'}` : (`Log 0x${r.log_id || '--'}`);
      const encLabel = r.security_header_type === 4
        ? 'SHT=4 新上下文加密'
        : (r.security_header_type === 2 ? 'SHT=2 加密' : '加密头');
      const statusBadge = r.dropped_in_zlog
        ? '<span class="badge b-amber">仅日志头 · 未匹配</span>'
        : (r.diag_observed
        ? '<span class="badge b-gray">仅 DIAG 日志头</span>'
        : (r.incomplete_segments
        ? `<span class="badge b-amber" title="missing_mask=0x${Number(r.missing_mask || 0).toString(16)}">分段缺片</span>`
        : (r.truncated
        ? '<span class="badge b-amber">已截断</span>'
        : (isDecrypted ? '<span class="badge b-green">已解密</span>'
        : (isEnc ? `<span class="badge b-amber" title="${esc(r.security_header_label || '')}">${encLabel}</span>` : '')))));
      const chanBadge = window.U60SignalFlow ? `<span class="muted">${esc(window.U60SignalFlow.evidence(r))}</span>` : '';
      return `
        <div class="sig-item" data-seq="${r.seq}">
          <div class="row-between">
            <div style="display:flex;gap:5px;align-items:center;flex-wrap:wrap;">
              <span class="badge b-gray sig-mono">#${r.seq}</span>
              <span class="badge ${r.rat === 'NR' ? 'b-purp' : 'b-blue'}">${esc(r.rat || '--')}</span>
              ${dirBadge}
              <span class="sig-mono" style="color:var(--txt-2);">${esc((r.layer || '--') + ' / ' + (r.channel || '--'))}</span>
              ${statusBadge}${chanBadge}
            </div>
            <span class="sig-mono muted">${esc(fmtSigTime(r.ts_ms))}</span>
          </div>
          <div class="sig-msg-name">${esc(r.name || r.channel || '--')}${r.cause_code != null ? ` · #${esc(String(r.cause_code))} ${esc(r.cause_text || '未知原因')}` : ''}</div>
          ${r.inferred_name ? `<div class="muted">时序提示 · ${esc(r.inferred_name)}</div>` : ''}
          <div class="row-between muted sig-mono">
            <span>#${r.seq} · ${esc(radioMeta)}</span>
            <span>${r.diag_observed ? '›' : `${Number(r.length || 0)} B ›`}</span>
          </div>
        </div>
      `;
    }).join('');
  }

  function bindSigItemClicks() {
    const captureIds = new Map(sigItems.map(r => [Number(r.seq), r.capture_id]));
    document.querySelectorAll('.sig-item[data-seq]').forEach(el => {
      const seq = Number(el.dataset.seq);
      el.onclick = () => openSigDetailSheet(seq, captureIds.get(seq));
    });
  }

  async function openSigDetailSheet(seq, captureId) {
    if (!seq || sigDetailBusy) return;
    sigDetailBusy = true;
    const reqId = ++sigDetailReqId;
    const modal = document.getElementById('sheet-modal');
    const body = document.getElementById('sheet-body');
    const closeSheet = () => {
      sigDetailReqId++;
      sigDetailBusy = false;
      modal.classList.add('hidden');
      body.className = 'sheet';
    };
    body.className = 'sheet sheet-sig-detail';
    const warmTxt = (sigStatus && sigStatus.decoder_warm)
      ? '正在读取常驻解码结果...'
      : '正在唤醒 pycrate 解码引擎解析 3GPP ASN.1 / NAS（首次约 5~10 秒）...';
    body.innerHTML = `
      <div class="row-between">
        <b style="font-size:15px;">信令详情 #${seq}</b>
        <button class="btn-soft" style="padding:5px 11px;font-size:12px;" id="sig-det-close-tmp">关闭</button>
      </div>
      <div class="muted" style="padding:18px 6px;text-align:center;">${esc(warmTxt)}</div>
    `;
    modal.classList.remove('hidden');
    document.getElementById('sig-det-close-tmp').onclick = closeSheet;

    try {
      const res = await api('sig_detail', { seq });
      if (reqId !== sigDetailReqId || modal.classList.contains('hidden')) return;
      sigDetailBusy = false;
      if (!res || !res.ok || !res.record) {
        toast('读取信令详情失败', true);
        closeSheet();
        return;
      }
      const rec = res.record || {};
      if (captureId && rec.capture_id !== captureId) {
        toast('采集会话已切换，请重新选择记录', true); closeSheet(); return;
      }
      const det = res.detail || {};
      const navList = getFilteredSigItems();
      const idx = navList.findIndex(x => Number(x.seq) === Number(rec.seq));
      const prevSeq = idx > 0 ? navList[idx - 1].seq : 0;
      const nextSeq = (idx >= 0 && idx + 1 < navList.length) ? navList[idx + 1].seq : 0;

      const treeHtml = det.value != null
        ? `<ul class="sig-tree-ul">${buildSigTreeHtml(det.name || det.asn1_type || det.decoder_class || 'Message', det.value, 0)}</ul>`
        : '<div class="muted" style="padding:12px 4px;">暂无结构化解码树，请切换至 HEX 或 JSON 查看原始字节。</div>';
      const textRaw = det.text || '';
      const shtLabel = det.security_header_label || (Array.isArray(det.embedded_nas) ? ((det.embedded_nas.find(x => x && x.security_header_label) || {}).security_header_label) : '');
      const jsonRaw = JSON.stringify({ record: rec, decoded: det.decoded, nas_encrypted: !!det.nas_encrypted, security_header_type: det.security_header_type, security_header_label: shtLabel || undefined, embedded_nas: det.embedded_nas, value: det.value, reason: det.reason, inferred_name: det.inferred_name, inference_seq: det.inference_seq, inference_delay_ms: det.inference_delay_ms }, null, 2);
      const payloadLength = rec.truncated && rec.declared_payload_len != null
        ? `${Number(rec.length || 0)} / ${Number(rec.declared_payload_len)} B（已截断）`
        : `${Number(rec.length || 0)} B`;
      const recordLabel = rec.truncated ? '原始记录前段' : '原始记录';
      const hexRaw = rec.diag_observed ? '仅采集到 DIAG 日志头，消息载荷不可用。' : `净载荷 (${payloadLength})\n${fmtHexDump(rec.payload_hex)}\n\n${recordLabel} (${Number(rec.record_len || 0)} B)\n${fmtHexDump(rec.raw_hex)}`;

      const warnMsg = (det.nas_encrypted || !det.decoded || det.message)
        ? (det.message || det.reason || '该信令包含加密或未完全解码字段，原始字节已完整保留。')
        : '';

      body.innerHTML = `
        <div class="row-between" style="gap:6px;">
          <div style="min-width:0;flex:1;">
            <div style="font-size:14.5px;font-weight:800;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;">${esc(det.name || rec.name || rec.channel || '信令详情')}</div>
            <div class="muted sig-mono">#${rec.seq} · ${esc(fmtSigTime(rec.ts_ms))}</div>
          </div>
          <div style="display:flex;gap:5px;flex-shrink:0;">
            <button class="btn-soft" style="padding:5px 9px;font-size:11.5px;${prevSeq ? '' : 'opacity:0.4;'}" id="sig-prev-btn" ${prevSeq ? '' : 'disabled'}>上一条</button>
            <button class="btn-soft" style="padding:5px 9px;font-size:11.5px;${nextSeq ? '' : 'opacity:0.4;'}" id="sig-next-btn" ${nextSeq ? '' : 'disabled'}>下一条</button>
            <button class="btn-soft" style="padding:5px 10px;font-size:11.5px;" id="sig-det-close">关闭</button>
          </div>
        </div>
        <div class="sig-meta-grid">
          ${rec.dnn ? `<div class="sig-meta-cell"><small>DNN</small><span>${esc(rec.dnn)}</span></div>` : ''}
          ${Array.isArray(rec.five_qi) && rec.five_qi.length ? `<div class="sig-meta-cell"><small>5QI</small><span>${esc(rec.five_qi.join(', '))}</span></div>` : ''}
          ${(det.psi ?? rec.psi) != null ? `<div class="sig-meta-cell"><small>PDU 会话 ID</small><span>${esc(String(det.psi ?? rec.psi))}</span></div>` : ''}
          ${(det.pti ?? rec.pti) != null ? `<div class="sig-meta-cell"><small>PTI</small><span>${esc(String(det.pti ?? rec.pti))}</span></div>` : ''}
          ${window.U60SignalFlow ? `<div class="sig-meta-cell"><small>来源 / 证据</small><span>${esc(window.U60SignalFlow.evidence({...rec,...det}))}</span></div>` : ''}
          ${det.rrc_tx != null ? `<div class="sig-meta-cell"><small>RRC 事务 ID</small><span>${esc(String(det.rrc_tx))}</span></div>` : ''}
          ${(det.cause_code ?? rec.cause_code) != null ? `<div class="sig-meta-cell"><small>NAS 原因码</small><span>#${esc(String(det.cause_code ?? rec.cause_code))} ${esc(det.cause_text || rec.cause_text || '未知原因')}</span></div>` : ''}
          ${rec.recv_mono_ms != null ? `<div class="sig-meta-cell"><small>主机接收时间（单调）</small><span>${esc(rec.recv_mono_us != null ? rec.recv_mono_us + ' µs' : rec.recv_mono_ms + ' ms')}</span></div>` : ''}
          <div class="sig-meta-cell"><small>制式 / 方向</small><span class="sig-mono">${esc(rec.rat || '--')} · ${rec.direction === 'downlink' ? '下行' : (rec.direction === 'uplink' ? '上行' : esc(rec.direction || '--'))}</span></div>
          <div class="sig-meta-cell"><small>协议层 / 信道</small><span class="sig-mono">${esc((rec.layer || '--') + ' / ' + (rec.channel || '--'))}</span></div>
          ${shtLabel ? `<div class="sig-meta-cell"><small>NAS 安全头 (SHT)</small><span>${esc(shtLabel)}</span></div>` : ''}
          <div class="sig-meta-cell"><small>PCI / ARFCN</small><span class="sig-mono">${(rec.pci || rec.arfcn) ? esc((rec.pci ?? '--') + ' / ' + (rec.arfcn ?? '--')) : '--'}</span></div>
          <div class="sig-meta-cell"><small>LogID / 长度</small><span class="sig-mono">0x${esc(rec.log_id || '--')}${rec.source === 'diag_dci' ? ' (DCI)' : ''} · ${esc(rec.diag_observed ? '载荷不可用' : payloadLength)}</span></div>
          ${rec.incomplete_segments ? `<div class="sig-meta-cell"><small>分段 / 缺片</small><span class="sig-mono">0x${Number(rec.seg_mask || 0).toString(16)} / 缺 0x${Number(rec.missing_mask || 0).toString(16)}</span></div>` : ''}
        </div>
        ${rec.diag_observed && rec.diag_seq != null ? `<div class="muted">DIAG 序号 ${esc(String(rec.diag_seq))}${(rec.diag_item_len ?? rec.declared_payload_len) != null ? ` · 日志项长度 ${Number(rec.diag_item_len ?? rec.declared_payload_len)} B` : ''}</div>` : ''}
        ${warnMsg ? `<div class="sig-warn-banner">${esc(warnMsg)}</div>` : ''}
        ${det.inferred_name ? `<div class="sig-warn-banner">时序提示 · ${esc(det.inferred_name)}${det.inference_seq != null ? `（依据 #${Number(det.inference_seq)}，间隔 ${Number(det.inference_delay_ms)} ms）` : ''}</div>` : ''}
        <div class="row-between" style="gap:6px;">
          <div class="seg-bar" style="flex:1;">
            <button class="seg-btn active" data-sdtab="tree">解码树</button>
            <button class="seg-btn" data-sdtab="text">文本</button>
            <button class="seg-btn" data-sdtab="json">JSON</button>
            <button class="seg-btn" data-sdtab="hex">HEX</button>
          </div>
          <button class="icon-btn" id="sig-copy-btn">复制</button>
        </div>
        <div class="sig-detail-scroll" id="sig-det-pane"></div>
      `;

      let curDTab = det.value != null ? 'tree' : 'hex';
      const paneEl = document.getElementById('sig-det-pane');
      const renderPane = (tab) => {
        curDTab = tab;
        body.querySelectorAll('[data-sdtab]').forEach(b => b.classList.toggle('active', b.dataset.sdtab === tab));
        if (tab === 'tree') paneEl.innerHTML = treeHtml;
        else if (tab === 'text') paneEl.innerHTML = `<pre>${esc(textRaw || '暂无可读解码文本')}</pre>`;
        else if (tab === 'json') paneEl.innerHTML = `<pre>${esc(jsonRaw)}</pre>`;
        else paneEl.innerHTML = `<pre class="hex-pre">${esc(hexRaw)}</pre>`;
      };
      renderPane(curDTab);

      body.querySelectorAll('[data-sdtab]').forEach(b => {
        b.onclick = () => renderPane(b.dataset.sdtab);
      });
      document.getElementById('sig-det-close').onclick = closeSheet;
      if (prevSeq) document.getElementById('sig-prev-btn').onclick = () => openSigDetailSheet(prevSeq, rec.capture_id);
      if (nextSeq) document.getElementById('sig-next-btn').onclick = () => openSigDetailSheet(nextSeq, rec.capture_id);
      document.getElementById('sig-copy-btn').onclick = async () => {
        const rawCopy = curDTab === 'hex' ? hexRaw : (curDTab === 'json' ? jsonRaw : (textRaw || jsonRaw));
        const ok = await copyText(rawCopy);
        toast(ok ? '已复制当前内容' : '复制失败，请长按手动复制', !ok);
      };
    } catch (e) {
      if (reqId !== sigDetailReqId) return;
      sigDetailBusy = false;
      if (!e || e.message !== 'AUTH') toast('读取详情异常', true);
      closeSheet();
    }
  }

  function patchSigLiveDom() {
    const st = sigStatus || {};
    const running = !!st.running;
    const activeMode = st.capture_mode || sigMode || 'all';
    if (running && st.capture_mode) sigMode = st.capture_mode;
    const dot = document.getElementById('sig-live-dot');
    if (dot) dot.className = 'sig-dot' + (running ? ' live' : '');
    const titleEl = document.getElementById('sig-live-title');
    if (titleEl) {
      titleEl.textContent = running
        ? ((st.capture_ready === false ? '正在初始化采集器' : `信令抓取运行中（${sigModeLabel(activeMode)}）`) + (Number(st.duration_sec || 0) > 0 ? ` · 剩余 ${Number(st.remaining_sec || 0)}s` : ' · 持续监听'))
        : sigReasonLabel(st.reason);
    }
    const statEl = document.getElementById('sig-live-stats');
    if (statEl) {
      const dci = st.dci_enabled ? ` · 4G DCI ${Number(st.dci_records || 0)} 条` : '';
      const diag = st.diag_enabled
        ? ` · DIAG 观测 ${Number(st.diag_observed || 0)}（匹配 ${Number(st.zlog_matched || 0)} / 仅日志头 ${Number(st.zlog_missed || 0)}）` : '';
      const p99 = st.global_gap_samples ? ` · 全局槽间隔 P99 ${st.global_gap_p99_us} µs` : (st.poll_p99_us ? ` · 轮询 P99 ${Number(st.poll_p99_us)} µs` : '');
      const rdrop = st.ring_dropped ? ` · 环丢弃 ${Number(st.ring_dropped)}` : '';
      const dropped = st.diag_queue_dropped ? ` · DIAG 队列丢弃 ${Number(st.diag_queue_dropped)}` : '';
      const shutdown = st.diag_shutdown_timeout ? ' · DIAG 退出超时' : '';
      statEl.textContent = `模式 ${sigModeLabel(activeMode)}${sigProfileStatus(st)} · 输出 ${Number(st.count || 0)} 条记录 · 原始 ${fmtBytes(st.raw_bytes || 0)} · 错误 ${Number(st.errors || 0)}${dci}${diag}${p99}${rdrop}${dropped}${shutdown}`;
    }
    const metrics = document.getElementById('sig-metrics');
    if (metrics) {
      metrics.hidden = !st.by_log_id;
      metrics.querySelector('pre').textContent = sigMetricText(st);
    }
    const decEl = document.getElementById('sig-dec-pill');
    if (decEl) {
      if (st.decoder_available === false) {
        decEl.className = 'sig-dec-pill warn';
        decEl.textContent = '仅原始字节 / HEX';
      } else if (st.decoder_last_error) {
        decEl.className = 'sig-dec-pill warn';
        decEl.textContent = '协议模块加载失败：' + st.decoder_last_error;
      } else if (st.decoder_warm) {
        decEl.className = 'sig-dec-pill ready';
        decEl.textContent = `pycrate 就绪 · 缓存 ${Number(st.decoder_cache_entries || 0)}`;
      } else if (st.decoder_state === 'starting' || st.decoder_state === 'loading') {
        decEl.className = 'sig-dec-pill';
        decEl.textContent = '正在加载协议表…';
      } else {
        decEl.className = 'sig-dec-pill';
        decEl.textContent = '解码引擎待命';
      }
    }
    const progTrack = document.getElementById('sig-prog-track');
    const progBar = document.getElementById('sig-prog-bar');
    if (progTrack && progBar) {
      const secs = Number(st.duration_sec || 0);
      progTrack.className = 'sig-prog-track' + (running && secs === 0 ? ' continuous' : '');
      if (!(running && secs === 0)) {
        const p = (running && secs > 0) ? Math.max(0, Math.min(100, ((secs - Number(st.remaining_sec || 0)) * 100) / secs)) : 0;
        progBar.style.width = p + '%';
      } else {
        progBar.style.width = '';
      }
    }
    const toggleBtn = document.getElementById('sig-toggle-btn');
    if (toggleBtn) {
      toggleBtn.disabled = sigBusy;
      toggleBtn.className = running ? 'btn-danger' : 'btn-primary';
      toggleBtn.textContent = sigBusy ? '处理中...' : (running ? '停止抓取' : '开始抓取');
    }
    const durSel = document.getElementById('sig-dur-sel');
    if (durSel) durSel.disabled = running || sigBusy;
    const limSel = document.getElementById('sig-lim-sel');
    if (limSel) limSel.disabled = running || sigBusy;
    const modeSel = document.getElementById('sig-mode-sel');
    if (modeSel) {
      if (running && st.capture_mode) modeSel.value = st.capture_mode;
      modeSel.disabled = running || sigBusy;
    }
    const profileSel = document.getElementById('sig-profile-sel');
    const idleInput = document.getElementById('sig-idle-us');
    if (profileSel && idleInput) {
      if (running && sigProfiles[st.capture_profile]) {
        sigProfile = profileSel.value = st.capture_profile;
        if (st.idle_wait_us != null && Number(st.idle_wait_us) !== (sigIdleUs === '' ? sigProfiles[sigProfile].wait : Number(sigIdleUs))) {
          sigIdleUs = Number(st.idle_wait_us) === sigProfiles[sigProfile].wait ? '' : String(st.idle_wait_us);
          idleInput.value = sigIdleUs;
        }
      }
      idleInput.placeholder = `默认 ${sigProfiles[sigProfile].wait}`;
      profileSel.disabled = idleInput.disabled = running || sigBusy;
    }
    const modeHintEl = document.getElementById('sig-mode-hint');
    if (modeHintEl) modeHintEl.textContent = sigModeHint((modeSel && modeSel.value) || activeMode);
    const clrBtn = document.getElementById('sig-clear-btn');
    if (clrBtn) clrBtn.disabled = running || sigBusy || !Number(st.count || 0);
    const expBtn = document.getElementById('sig-export-btn');
    if (expBtn) expBtn.disabled = !Number(st.count || 0);
    const expPcapBtn = document.getElementById('sig-export-pcap-btn');
    if (expPcapBtn) expPcapBtn.disabled = !Number(st.count || 0);
    syncSigPciSelect();
    if (window.U60SignalFlow) window.U60SignalFlow.mount(document.getElementById('sig-flow'),
      document.getElementById('sig-raw-view'), sigItems, st, openSigDetailSheet);

    const shownEl = document.getElementById('sig-shown-cnt');
    const filtered = getFilteredSigItems();
    if (shownEl) {
      shownEl.textContent = `显示 ${filtered.length} / 最近 ${(sigItems || []).length} 条（共 ${Number(st.count || 0)} 条）`;
    }

    const listEl = document.getElementById('sig-list');
    if (listEl && Date.now() >= sigHoldUntil) {
      const h = filtered.map(r => `${r.capture_id}:${r.seq}:${r.name}:${r.inferred_name || ''}:${r.security_header_type ?? ''}:${r.nas_decrypted ? 1 : 0}:${r.diag_seq ?? ''}:${r.direction}:${r.length}:${r.decoded}:${r.parent_seq}`).join('|') + `|run:${running}|cnt:${(sigItems || []).length}`;
      if (h !== lastSigHash) {
        lastSigHash = h;
        listEl.innerHTML = renderSigListHtml();
        bindSigItemClicks();
      }
    }
  }

  async function pollSignalingOnce(force) {
    if (!force && document.visibilityState === 'hidden') return;
    if (isLoginModalOpen()) return;
    if (curTab !== 'cell' || cellSub !== 'sig') return;
    if (sigPollBusy) {
      if (force) sigForceQueued = true;
      return;
    }
    if (!sigWarmed && !sigWarmBusy) {
      sigWarmBusy = true;
      api('sig_warm', {}).then(r => {
        if (r && r.ok) sigWarmed = true;
      }).catch(() => {}).finally(() => {
        sigWarmBusy = false;
      });
    }
    sigPollBusy = true;
    const myEpoch = sigEpoch;
    try {
      const [st, lst] = await Promise.all([
        api('sig_status'),
        api('sig_list', null)
      ]);
      if (myEpoch !== sigEpoch) return;
      if (st && st.ok) sigStatus = st;
      if (lst && Array.isArray(lst.items)) sigItems = lst.items;
      if (force) lastSigHash = '';
      if (curTab === 'cell' && cellSub === 'sig') patchSigLiveDom();
    } catch (e) {
    } finally {
      sigPollBusy = false;
      if (sigForceQueued) {
        sigForceQueued = false;
        pollSignalingOnce(true);
      }
    }
  }

  function nbrBlockedText(nd) {
    if (nd && nd.busy) return '信令采集正在使用 DIAG 通道，结束后将自动恢复邻区测量';
    return nd && nd.sweep_blocked ? '信令采集期间不可全频扫描' : '';
  }

  function renderNbrListHtml(nd) {
    const allCells = (nd && nd.cells) || [];
    const cells = allCells.filter(c => {
      const sc = c.scope || (c.serving ? 'serving' : 'intra');
      if (nbrFilter === 'inter') return sc === 'serving' || sc === 'inter';
      if (nbrFilter === 'intra') return sc === 'serving' || sc === 'scc' || sc === 'intra_band' || sc === 'intra';
      return true;
    });
    if (!cells.length) {
      const msg = nbrStreaming
        ? (nd && nd.busy ? '等待 DIAG 通道释放...' : nbrFilter === 'inter' && !(nd && nd.sweep_blocked)
            ? '连接态下基站未下发跨频段测量，点右上角「全频扫描」即可主动探测全频段异频小区'
            : '正在实时订阅 SDX75 多频段 QSH 测量流 (约 1 秒)...')
        : '实时扫描已暂停';
      return `<div class="muted" style="text-align:center;padding:20px 8px;">${msg}</div>`;
    }
    return cells.map(c => {
      const hasRsrp = (c.rsrp != null);
      const rsrp = hasRsrp ? Number(c.rsrp) : -115;
      const col = rsrp >= -85 ? 'var(--c-ok)' : (rsrp >= -100 ? 'var(--c-tx)' : (rsrp >= -112 ? 'var(--c-warn)' : 'var(--c-err)'));
      const bStr = String(c.band || '').replace(/^[nB]/i, '');
      const bNum = Number(bStr) || 0;
      const scs = (c.rat === 'LTE') ? 0 : ((['1','2','3','5','7','8','20','25','26','28','66','71'].includes(bStr) || Number(c.arfcn) < 460000) ? 15 : 30);
      const sc = c.scope || (c.serving ? 'serving' : 'intra');
      const scBadge = (sc === 'serving' || c.serving)
        ? '<span class="badge b-green">主服务</span>'
        : (sc === 'scc'
            ? '<span class="badge b-purp">辅载波</span>'
            : (sc === 'inter'
                ? '<span class="badge b-amber">异频段</span>'
                : (sc === 'intra_band'
                    ? '<span class="badge b-blue">异频点</span>'
                    : '<span class="badge b-gray">同频</span>')));
      const am = Number(c.age_ms ?? 0);
      const ageTxt = am >= 60000 ? ((am / 60000).toFixed(1) + 'm') : (am >= 1000 ? ((am / 1000).toFixed(1) + 's') : (am + 'ms'));
      return `
        <div class="nbr-item ${c.serving ? 'serving' : ''}">
          <div class="row-between">
            <div style="display:flex;gap:6px;align-items:center;flex-wrap:wrap;">
              ${scBadge}
              <span class="badge ${c.rat === 'NR5G' ? 'b-purp' : 'b-blue'}">${esc(c.rat)} · ${esc(c.band ? (/^\d+$/.test(String(c.band)) ? ((c.rat === 'LTE' ? 'B' : 'n') + c.band) : c.band) : '--')}</span>
              <b>PCI ${c.pci}</b>
              <span class="muted">频点 ${c.arfcn}</span>
            </div>
            <button class="icon-btn nbr-lock-btn" data-rat="${esc(c.rat)}" data-pci="${c.pci}" data-arfcn="${c.arfcn}" data-scs="${scs}" data-band="${bNum}">锁定</button>
          </div>
          <div class="row-between" style="font-size:12.5px;">
            <span style="font-weight:700;color:${hasRsrp ? col : 'var(--sub)'};">${hasRsrp ? ('RSRP ' + rsrp.toFixed(1) + ' dBm') : '辅载波聚合中'}</span>
            <span class="muted">RSRQ ${(c.rsrq != null && c.rsrq > -40) ? Number(c.rsrq).toFixed(1) + ' dB' : '--'} · ${ageTxt}</span>
          </div>
          ${hasRsrp ? `<div class="bar-track"><div class="bar-fill" style="width:${pct(rsrp,-128,-65)}%;background:${col};"></div></div>` : ''}
        </div>
      `;
    }).join('');
  }

  function patchNbrLockBanner() {
    const el = document.getElementById('nbr-lock-banner');
    if (!el) return;
    const cl = (state && state.modem && state.modem.cell_lock) || {};
    if (cl.nr_locked || cl.lte_locked) {
      el.style.cssText = 'margin-bottom:10px;padding:8px 12px;border-radius:10px;background:rgba(217,119,6,0.12);border:1px solid rgba(217,119,6,0.32);font-size:12px;color:var(--c-warn);font-weight:600;';
      el.textContent = '已锁定物理小区：' + (cl.nr_locked
        ? `5G NR PCI ${cl.nr_pci} · 频点 ${cl.nr_arfcn}`
        : `4G LTE PCI ${cl.lte_pci} · 频点 ${cl.lte_earfcn}`);
    } else {
      el.style.cssText = 'display:none;';
      el.textContent = '';
    }
  }

  function bindNbrLockBtns() {
    document.querySelectorAll('.nbr-lock-btn').forEach(btn => {
      btn.onclick = async () => {
        const rat = btn.dataset.rat === 'LTE' ? 'LTE' : 'NR5G';
        const pci = Number(btn.dataset.pci);
        const arfcn = Number(btn.dataset.arfcn);
        const scs = Number(btn.dataset.scs || 30);
        const band = Number(btn.dataset.band || 0);
        toast(`正在锁定 ${rat} PCI ${pci} 并触发基带重驻留...`);
        const r = await api('lock_cell', { rat, pci, arfcn, scs, band }).catch(() => ({ ok: false }));
        if (r && r.ok) {
          const nextLock = rat === 'LTE'
            ? { nr_locked: false, lte_locked: true, lte_pci: pci, lte_earfcn: arfcn }
            : { nr_locked: true, lte_locked: false, nr_pci: pci, nr_arfcn: arfcn, nr_scs: scs };
          if (state) {
            if (!state.modem) state.modem = {};
            state.modem.cell_lock = nextLock;
          }
          cellLockOptimistic = nextLock;
          cellLockOptimisticUntil = Date.now() + 4000;
          patchNbrLockBanner();
          toast(`已锁定小区 PCI ${pci} (${arfcn})，约 3 秒生效`);
          setTimeout(async () => {
            await pollStatus(false);
            if (curTab === 'cell' && cellSub === 'nbr') patchNbrLockBanner();
            else if (curTab === 'cell' && cellSub === 'lock' && !isMainViewInputFocused()) renderCell();
          }, 3800);
        } else {
          toast('锁小区失败: ' + ((r && r.error) || '请检查参数'), true);
        }
      };
    });
  }

  function renderCell() {
    const st = state || {};
    const m = st.modem || {};
    const cl = m.cell_lock || {};
    const main = document.getElementById('main-view');

    const segHtml = `
      <div class="seg-bar">
        <button class="seg-btn ${cellSub === 'sig' ? 'active' : ''}" data-csub="sig">信令分析</button>
        <button class="seg-btn ${cellSub === 'nbr' ? 'active' : ''}" data-csub="nbr">邻区监测</button>
        <button class="seg-btn ${cellSub === 'lock' ? 'active' : ''}" data-csub="lock">制式与频段</button>
        <button class="seg-btn ${cellSub === 'imei' ? 'active' : ''}" data-csub="imei">IMEI 配置</button>
      </div>
    `;

    const bindCellSubTabs = () => {
      document.querySelectorAll('[data-csub]').forEach(b => {
        b.onclick = () => {
          cellSub = b.dataset.csub;
          renderCell();
        };
      });
    };

    if (cellSub === 'sig') {
      const sst = sigStatus || {};
      const running = !!sst.running;
      lastSigHash = '';
      main.innerHTML = segHtml + `
        <section class="card">
          <div class="row-between" style="align-items:flex-start;gap:8px;">
            <div style="min-width:0;flex:1;">
              <div style="display:flex;align-items:center;gap:7px;">
                <span class="sig-dot ${running ? 'live' : ''}" id="sig-live-dot"></span>
                <h3 class="sec-title" style="margin:0;" id="sig-live-title">${esc(running ? '信令抓取运行中' : sigReasonLabel(sst.reason))}</h3>
              </div>
              <div class="muted sig-mono" id="sig-live-stats" style="margin-top:4px;">输出 ${Number(sst.count || 0)} 条记录 · 原始 ${fmtBytes(sst.raw_bytes || 0)} · 错误 ${Number(sst.errors || 0)}</div>
              <details id="sig-metrics" hidden><summary>采样间隔与分日志统计</summary><pre style="overflow:auto;font-size:12px;"></pre></details>
            </div>
            <span class="sig-dec-pill ${sst.decoder_warm ? 'ready' : ''}" id="sig-dec-pill">${sst.decoder_warm ? `pycrate 就绪 · 缓存 ${Number(sst.decoder_cache_entries || 0)}` : '解码预热中…'}</span>
          </div>
          <div class="sig-prog-track ${running && Number(sst.duration_sec || 0) === 0 ? 'continuous' : ''}" id="sig-prog-track">
            <div class="sig-prog-bar" id="sig-prog-bar"></div>
          </div>
          <div style="margin-bottom:8px;">
            <select id="sig-mode-sel" class="ios-select" style="width:100%;padding:8px 10px;font-size:14px;" ${running ? 'disabled' : ''}>
              <option value="all" ${sigMode === 'all' ? 'selected' : ''}>模式：全量 RRC + NAS</option>
              <option value="nas" ${sigMode === 'nas' ? 'selected' : ''}>模式：4G + 5G · 独立 NAS</option>
              <option value="rrc" ${sigMode === 'rrc' ? 'selected' : ''}>模式：仅 RRC 空口</option>
              <option value="nr" ${sigMode === 'nr' ? 'selected' : ''}>模式：仅 5G NR</option>
              <option value="nr_nas" ${sigMode === 'nr_nas' ? 'selected' : ''}>模式：5G NR · 独立 NAS</option>
              <option value="nr_rrc" ${sigMode === 'nr_rrc' ? 'selected' : ''}>模式：5G NR · 仅 RRC</option>
              <option value="lte" ${sigMode === 'lte' ? 'selected' : ''}>模式：仅 4G LTE</option>
            </select>
            <div id="sig-mode-hint" class="muted" style="font-size:11.5px;margin-top:4px;line-height:1.45;">${esc(sigModeHint(sigMode))}</div>
          </div>
          <div class="grid-2" style="margin-bottom:4px;">
            <label style="min-width:0;">轮询策略
              <select id="sig-profile-sel" class="ios-select" style="width:100%;padding:8px;font-size:14px;" ${running || sigBusy ? 'disabled' : ''}>
                ${Object.entries(sigProfiles).map(([key, p]) => `<option value="${key}" ${sigProfile === key ? 'selected' : ''}>${p.label} · ${p.wait} µs</option>`).join('')}
              </select>
            </label>
            <label style="min-width:0;">空闲等待（µs）
              <input id="sig-idle-us" class="ios-input" type="text" inputmode="numeric" style="width:100%;box-sizing:border-box;padding:8px;font-size:14px;" placeholder="默认 ${sigProfiles[sigProfile].wait}" value="${esc(sigIdleUs)}" ${running || sigBusy ? 'disabled' : ''}>
            </label>
          </div>
          <div class="muted" style="font-size:11.5px;margin-bottom:9px;">留空跟随策略，填写 0–5000 的整数可覆盖默认值。0 为持续轮询，功耗和发热较高。</div>
          <div class="grid-2" style="margin-bottom:9px;">
            <select id="sig-dur-sel" class="ios-select" style="padding:8px 10px;font-size:14px;" ${running ? 'disabled' : ''}>
              <option value="10" ${sigDur === '10' ? 'selected' : ''}>时长：10 秒</option>
              <option value="30" ${sigDur === '30' ? 'selected' : ''}>时长：30 秒</option>
              <option value="60" ${sigDur === '60' ? 'selected' : ''}>时长：60 秒</option>
              <option value="300" ${sigDur === '300' ? 'selected' : ''}>时长：5 分钟</option>
              <option value="0" ${sigDur === '0' ? 'selected' : ''}>持续抓取</option>
            </select>
            <select id="sig-lim-sel" class="ios-select" style="padding:8px 10px;font-size:14px;" ${running ? 'disabled' : ''}>
              <option value="500" ${sigLim === '500' ? 'selected' : ''}>上限：500 条</option>
              <option value="2000" ${sigLim === '2000' ? 'selected' : ''}>上限：2000 条</option>
              <option value="5000" ${sigLim === '5000' ? 'selected' : ''}>上限：5000 条</option>
            </select>
          </div>
          <div style="display:grid;grid-template-columns:1.25fr 0.9fr 0.9fr 0.75fr;gap:6px;">
            <button class="${running ? 'btn-danger' : 'btn-primary'}" style="padding:9px 8px;font-size:13px;" id="sig-toggle-btn">${running ? '停止抓取' : '开始抓取'}</button>
            <button class="btn-soft" style="padding:9px 6px;font-size:13px;" id="sig-export-btn" ${Number(sst.count || 0) ? '' : 'disabled'}>导出 JSONL</button>
            <button class="btn-soft" style="padding:9px 6px;font-size:13px;" id="sig-export-pcap-btn" ${Number(sst.count || 0) ? '' : 'disabled'}>导出 PCAPNG</button>
            <button class="btn-soft" style="padding:9px 6px;font-size:13px;" id="sig-clear-btn" ${(running || !Number(sst.count || 0)) ? 'disabled' : ''}>清空</button>
          </div>
        </section>

        <section class="card">
          <div id="sig-flow"></div>
          <div id="sig-raw-view">
          <div class="grid-2" style="margin-bottom:8px;gap:8px;">
            <select id="sig-flt-rat" class="ios-select" style="padding:7px 8px;font-size:13px;">
              <option value="all" ${sigFltRat === 'all' ? 'selected' : ''}>全部制式</option>
              <option value="NR" ${sigFltRat === 'NR' ? 'selected' : ''}>5G NR</option>
              <option value="LTE" ${sigFltRat === 'LTE' ? 'selected' : ''}>4G LTE</option>
            </select>
            <select id="sig-flt-layer" class="ios-select" style="padding:7px 8px;font-size:13px;">
              <option value="all" ${sigFltLayer === 'all' ? 'selected' : ''}>全部层</option>
              <option value="RRC" ${sigFltLayer === 'RRC' ? 'selected' : ''}>RRC 空口</option>
              <option value="NAS" ${sigFltLayer === 'NAS' ? 'selected' : ''}>NAS 信令</option>
            </select>
            <select id="sig-flt-dir" class="ios-select" style="padding:7px 8px;font-size:13px;">
              <option value="all" ${sigFltDir === 'all' ? 'selected' : ''}>全部方向</option>
              <option value="downlink" ${sigFltDir === 'downlink' ? 'selected' : ''}>↓ 下行</option>
              <option value="uplink" ${sigFltDir === 'uplink' ? 'selected' : ''}>↑ 上行</option>
            </select>
            <select id="sig-flt-pci" class="ios-select" style="padding:7px 8px;font-size:13px;">
              <option value="all" ${sigFltPci === 'all' ? 'selected' : ''}>全部 PCI</option>
            </select>
          </div>
          <input id="sig-flt-q" type="search" class="ios-input" style="padding:8px 11px;font-size:14px;margin-bottom:8px;" placeholder="搜索消息名称、信道、PCI、频点…" value="${esc(sigQuery)}">
          <div class="muted sig-mono" id="sig-shown-cnt" style="margin-bottom:8px;">显示 ${getFilteredSigItems().length} / 最近 ${(sigItems || []).length} 条</div>
          <div id="sig-list" style="display:flex;flex-direction:column;gap:8px;">
            ${renderSigListHtml()}
          </div>
          </div>
        </section>
      `;
      bindCellSubTabs();
      bindSigItemClicks();

      const slist = document.getElementById('sig-list');
      slist.onpointerdown = () => { sigHoldUntil = Date.now() + 900; };
      slist.onpointerup = () => { sigHoldUntil = 0; };

      document.getElementById('sig-mode-sel').onchange = (e) => {
        sigMode = e.target.value;
        const hintEl = document.getElementById('sig-mode-hint');
        if (hintEl) hintEl.textContent = sigModeHint(sigMode);
      };
      document.getElementById('sig-dur-sel').onchange = (e) => { sigDur = e.target.value; };
      document.getElementById('sig-profile-sel').onchange = (e) => {
        sigProfile = e.target.value;
        document.getElementById('sig-idle-us').placeholder = `默认 ${sigProfiles[sigProfile].wait}`;
      };
      document.getElementById('sig-idle-us').oninput = (e) => { sigIdleUs = e.target.value; };
      document.getElementById('sig-lim-sel').onchange = (e) => { sigLim = e.target.value; };
      document.getElementById('sig-flt-rat').onchange = (e) => { sigFltRat = e.target.value; lastSigHash = ''; patchSigLiveDom(); };
      document.getElementById('sig-flt-layer').onchange = (e) => { sigFltLayer = e.target.value; lastSigHash = ''; patchSigLiveDom(); };
      document.getElementById('sig-flt-dir').onchange = (e) => { sigFltDir = e.target.value; lastSigHash = ''; patchSigLiveDom(); };
      document.getElementById('sig-flt-pci').onchange = (e) => { sigFltPci = e.target.value; lastSigHash = ''; patchSigLiveDom(); };
      document.getElementById('sig-flt-q').oninput = (e) => { sigQuery = e.target.value; lastSigHash = ''; patchSigLiveDom(); };
      syncSigPciSelect();

      document.getElementById('sig-toggle-btn').onclick = async () => {
        if (sigBusy) return;
        if (!sigStatus?.running) {
          const idle = document.getElementById('sig-idle-us');
          sigIdleUs = idle.value.trim();
          if (sigIdleUs && (!/^\d+$/.test(sigIdleUs) || Number(sigIdleUs) > 5000)) {
            idle.focus();
            return toast('空闲等待需留空或填写 0–5000 的整数（µs）', true);
          }
          sigProfile = document.getElementById('sig-profile-sel').value;
          idle.value = sigIdleUs;
        }
        sigBusy = true;
        patchSigLiveDom();
        try {
          if (sigStatus && sigStatus.running) {
            sigEpoch++;
            const r = await api('sig_stop', {});
            sigEpoch++;
            if (r && r.ok !== false) {
              sigStatus = Object.assign({}, sigStatus || {}, r, { running: false });
              toast('已停止信令抓取');
            } else {
              toast('停止失败: ' + ((r && r.error) || '未知错误'), true);
            }
          } else {
            sigMode = (document.getElementById('sig-mode-sel') || {}).value || 'all';
            sigDur = document.getElementById('sig-dur-sel').value;
            sigLim = document.getElementById('sig-lim-sel').value;
            sigEpoch++;
            const params = { duration: Number(sigDur), limit: Number(sigLim), mode: sigMode, profile: sigProfile };
            if (sigIdleUs !== '') params.idle_us = Number(sigIdleUs);
            const r = await api('sig_start', params);
            sigEpoch++;
            if (r && r.ok) {
              sigStatus = Object.assign({}, sigStatus || {}, r);
              toast(`已开始信令抓取（${sigModeLabel(sigMode)}）`);
            } else {
              toast('启动失败: ' + ((r && r.error) || '未知错误'), true);
            }
          }
          await pollSignalingOnce(true);
        } finally {
          sigBusy = false;
          patchSigLiveDom();
        }
      };

      document.getElementById('sig-clear-btn').onclick = async () => {
        if (sigStatus && sigStatus.running) return toast('请先停止抓取再清空');
        if (!confirm('确认清空当前已捕获的信令记录？')) return;
        sigEpoch++;
        const r = await api('sig_clear', {});
        sigEpoch++;
        if (r && r.ok) {
          sigItems = [];
          sigStatus = Object.assign({}, sigStatus, r);
          lastSigHash = '';
          patchSigLiveDom();
          toast('信令记录已清空');
        } else {
          toast('清空失败: ' + ((r && r.error) || '未知错误'), true);
        }
      };

      const downloadSigExport = async (fmt) => {
        const reqToken = token;
        const isPcapng = (fmt === 'pcapng');
        const isPcap = (fmt === 'pcap' || isPcapng);
        try {
          const headers = { 'X-U60-API': '1' };
          if (reqToken) headers['Authorization'] = 'Bearer ' + reqToken;
          const resp = await fetch(API + '?action=sig_export&format=' + encodeURIComponent(fmt), { headers, credentials: 'same-origin' });
          if (resp.status === 401) {
            if (token === reqToken) {
              document.getElementById('login-modal').classList.remove('hidden');
            }
            toast('登录已过期，请重新登录', true);
            return;
          }
          if (!resp.ok) {
            toast('导出失败 (HTTP ' + resp.status + ')', true);
            return;
          }
          const mime = isPcapng ? 'application/x-pcapng' : (isPcap ? 'application/vnd.tcpdump.pcap' : 'application/x-ndjson;charset=utf-8');
          const blob = isPcap ? await resp.blob() : new Blob([await resp.text()], { type: mime });
          if (!blob || !blob.size) return toast('暂无可导出的信令数据');
          const d = new Date();
          const stamp = d.getFullYear() + String(d.getMonth() + 1).padStart(2, '0') + String(d.getDate()).padStart(2, '0') + '-' +
            String(d.getHours()).padStart(2, '0') + String(d.getMinutes()).padStart(2, '0') + String(d.getSeconds()).padStart(2, '0');
          const fname = isPcapng ? `u60-signaling-${stamp}.pcapng` : (isPcap ? `u60-signaling-${stamp}.pcap` : `u60-signaling-decoded-${stamp}.jsonl`);
          if (window.navigator.standalone && typeof navigator.share === 'function' && typeof navigator.canShare === 'function' && typeof File === 'function') {
            try {
              const shareFiles = [new File([blob], fname, { type: mime })];
              if (navigator.canShare({ files: shareFiles })) {
                await navigator.share({ files: shareFiles });
                toast('已导出信令文件');
                return;
              }
            } catch (shareErr) {
              if (shareErr && shareErr.name === 'AbortError') return;
            }
          }
          const url = URL.createObjectURL(blob);
          const a = document.createElement('a');
          a.href = url;
          a.download = fname;
          document.body.appendChild(a);
          a.click();
          a.remove();
          setTimeout(() => URL.revokeObjectURL(url), 60000);
          toast(isPcapng ? '已导出 Wireshark PCAPNG（含注释）' : (isPcap ? '已导出 Wireshark PCAP' : '已导出解码 JSONL'));
        } catch (e) {
          toast('导出失败', true);
        }
      };

      document.getElementById('sig-export-btn').onclick = () => downloadSigExport('jsonl');
      document.getElementById('sig-export-pcap-btn').onclick = () => downloadSigExport('pcapng');

      pollSignalingOnce(true);
      return;
    }

    if (cellSub === 'nbr') {
      const blocked = nbrBlockedText(nbrData);
      const sweeping = !blocked && (!!(nbrData && nbrData.sweeping) || (Date.now() < nbrSweepOptimisticUntil));
      const lockBannerHtml = (cl.nr_locked || cl.lte_locked)
        ? `<div id="nbr-lock-banner" style="margin-bottom:10px;padding:8px 12px;border-radius:10px;background:rgba(217,119,6,0.12);border:1px solid rgba(217,119,6,0.32);font-size:12px;color:var(--c-warn);font-weight:600;">已锁定物理小区：${cl.nr_locked ? `5G NR PCI ${cl.nr_pci} · 频点 ${cl.nr_arfcn}` : `4G LTE PCI ${cl.lte_pci} · 频点 ${cl.lte_earfcn}`}</div>`
        : `<div id="nbr-lock-banner" style="display:none;"></div>`;
      main.innerHTML = segHtml + `
        <section class="card">
          <div class="row-between" style="margin-bottom:8px;align-items:flex-start;">
            <div>
              <h3 class="sec-title" style="margin:0;">邻区信号监测</h3>
              <div class="muted" id="nbr-meta">${blocked || '实时测量（同频 / 异频 / 辅载波）'}</div>
            </div>
            <div style="display:flex;gap:6px;flex-wrap:wrap;justify-content:flex-end;">
              <button class="btn-primary" style="padding:6px 10px;font-size:12px;" id="nbr-sweep-btn" ${sweeping || blocked ? 'disabled' : ''}>${sweeping ? '扫描中...' : '全频扫描'}</button>
              <button class="btn-soft" style="padding:6px 10px;font-size:12px;" id="nbr-toggle-btn" ${nbrStreaming && nbrData && nbrData.busy ? 'disabled' : ''}>${nbrStreaming ? '暂停' : '启动'}</button>
              <button class="btn-danger" style="padding:6px 10px;font-size:12px;" id="nbr-unlock-btn">解锁</button>
            </div>
          </div>
          ${lockBannerHtml}
          <div style="display:flex;gap:6px;margin-bottom:10px;">
            <button class="btn-soft nbr-flt-btn ${nbrFilter === 'all' ? 'active' : ''}" style="padding:4px 10px;font-size:11.5px;${nbrFilter === 'all' ? 'border-color:var(--accent);color:var(--accent);background:rgba(0,122,255,0.11);' : ''}" data-flt="all">全部</button>
            <button class="btn-soft nbr-flt-btn ${nbrFilter === 'inter' ? 'active' : ''}" style="padding:4px 10px;font-size:11.5px;${nbrFilter === 'inter' ? 'border-color:var(--amber);color:var(--c-warn);background:rgba(217,119,6,0.11);' : ''}" data-flt="inter">异频段</button>
            <button class="btn-soft nbr-flt-btn ${nbrFilter === 'intra' ? 'active' : ''}" style="padding:4px 10px;font-size:11.5px;${nbrFilter === 'intra' ? 'border-color:var(--cyan);color:var(--c-tx);background:rgba(0,122,255,0.10);' : ''}" data-flt="intra">同频段</button>
          </div>
          <div id="nbr-list" style="display:flex;flex-direction:column;gap:8px;">
            ${renderNbrListHtml(nbrData)}
          </div>
          <div class="muted" style="margin-top:10px;font-size:11.5px;line-height:1.45;">连接态下为避免异频测量间隙损耗 5G 网速，基站默认仅测量当前频段；点「全频扫描」可主动探测周边全部 4G / 5G 频段（结果保留 10 分钟）。</div>
        </section>
      `;
      const nlist = document.getElementById('nbr-list');
      nlist.onpointerdown = () => { nbrHoldUntil = Date.now() + 900; };
      nlist.onpointerup = () => { nbrHoldUntil = 0; };
      document.getElementById('nbr-sweep-btn').onclick = async () => {
        nbrStreaming = true;
        nbrSweepOptimisticUntil = Date.now() + 4000;
        const sbtn = document.getElementById('nbr-sweep-btn');
        if (sbtn) { sbtn.disabled = true; sbtn.textContent = '扫描中...'; }
        const r = await api('neighbors_sweep', {}).catch(() => null) || {};
        if (r.ok && !r.busy) {
          toast('已启动全频段扫描（约 12 秒），完成后自动恢复原制式');
        } else {
          nbrSweepOptimisticUntil = 0;
          const busy = r.error === 'signaling_active' || r.busy;
          if (sbtn) { sbtn.disabled = !!busy; sbtn.textContent = '全频扫描'; }
          toast(busy ? '信令采集期间不可全频扫描' : '全频扫描启动失败');
        }
        pollNeighborsOnce();
      };
      document.getElementById('nbr-toggle-btn').onclick = async () => {
        nbrStreaming = !nbrStreaming;
        if (!nbrStreaming) await api('neighbors', { stop: true });
        renderCell();
      };
      document.getElementById('nbr-unlock-btn').onclick = async () => {
        toast('正在解除物理小区锁定并恢复原网络制式...');
        const r = await api('unlock_cell', {}).catch(() => ({ ok: false }));
        if (r && r.ok !== false) {
          const nextLock = { nr_locked: false, lte_locked: false };
          if (state) {
            if (!state.modem) state.modem = {};
            state.modem.cell_lock = nextLock;
          }
          cellLockOptimistic = nextLock;
          cellLockOptimisticUntil = Date.now() + 3800;
          patchNbrLockBanner();
          toast('已解除所有小区锁定');
          setTimeout(async () => {
            await pollStatus(false);
            if (curTab === 'cell' && cellSub === 'nbr') patchNbrLockBanner();
            else if (curTab === 'cell' && cellSub === 'lock' && !isMainViewInputFocused()) renderCell();
          }, 3600);
        } else {
          toast('解除锁定失败: ' + ((r && r.error) || '未知错误'), true);
        }
      };
      document.querySelectorAll('.nbr-flt-btn').forEach(b => {
        b.onclick = () => {
          nbrFilter = b.dataset.flt;
          renderCell();
        };
      });
      bindNbrLockBtns();
      if (nbrStreaming) pollNeighborsOnce();
    } else if (cellSub === 'lock') {
      const curLte = {}, curNr = {};
      String(m.lte_bands || '').split(/[^0-9]+/).forEach(x => { if (x) curLte[Number(x)] = true; });
      String(m.nr_sa_bands || '').split(/[^0-9]+/).forEach(x => { if (x) curNr[Number(x)] = true; });
      const defRat = cl.lte_locked ? 'LTE' : (cl.nr_locked ? 'NR5G' : (String(m.rat || '').includes('4G') ? 'LTE' : 'NR5G'));
      const initArfcn = cl.nr_locked ? cl.nr_arfcn : (cl.lte_locked ? cl.lte_earfcn : (m.arfcn ?? ''));
      const initPci = cl.nr_locked ? cl.nr_pci : (cl.lte_locked ? cl.lte_pci : (m.pci ?? ''));
      const defScs = cl.nr_locked ? Number(cl.nr_scs || 30) : ((Number(initArfcn) >= 100000 && Number(initArfcn) < 460000) ? 15 : 30);

      const hasIntSim = !!(m.has_internal_sim || st.has_internal_sim);
      const hasExtSim = (m.has_external_sim != null) ? !!m.has_external_sim : (st.has_external_sim !== false);
      const curSim = m.current_sim || st.current_sim || 'unknown';
      const dualSimCardHtml = hasIntSim ? `
        <section class="card">
          <div class="row-between" style="margin-bottom:10px;">
            <h3 class="sec-title" style="margin:0;">双卡数据切换</h3>
            <span class="muted" style="font-size:11.5px;">${curSim === 'unknown' ? '当前数据卡未知' : '切换后自动重拨生效'}</span>
          </div>
          <div class="grid-2">
            <button class="${curSim === 'external' ? 'btn-primary' : 'btn-soft'} sim-slot-btn" data-slot="external" ${!hasExtSim ? 'disabled style="opacity:0.55;"' : ''}>
              外插实体卡${!hasExtSim ? ' (未插卡)' : (curSim === 'external' ? ' · 当前' : '')}
            </button>
            <button class="${curSim === 'internal' ? 'btn-primary' : 'btn-soft'} sim-slot-btn" data-slot="internal">
              内置贴片卡${curSim === 'internal' ? ' · 当前' : ''}
            </button>
          </div>
        </section>
      ` : '';

      main.innerHTML = segHtml + dualSimCardHtml + `
        <section class="card">
          <div class="row-between" style="margin-bottom:10px;">
            <h3 class="sec-title" style="margin:0;">首选网络制式</h3>
            <button class="btn-danger" style="padding:5px 10px;font-size:12px;" id="btn-reset-locks">恢复默认</button>
          </div>
          <div class="grid-2">
            ${[
              ['5g_4g', '5G / 4G (推荐)'],
              ['auto', '全制式含 3G'],
              ['5g_sa', '仅 5G SA'],
              ['4g_only', '仅 4G LTE']
            ].map(([k, lbl]) => `
              <button class="${(m.mode_pref || '5g_4g') === k ? 'btn-primary' : 'btn-soft'} mode-btn" data-mode="${k}">${lbl}</button>
            `).join('')}
          </div>
        </section>

        <section class="card">
          <h3 class="sec-title">5G NR 频段配置</h3>
          <div class="chip-wrap" id="nr-chips">
            ${NR_BANDS.map(b => `<span class="band-chip ${(Object.keys(curNr).length === 0 || curNr[b]) ? 'on' : ''}" data-b="${b}">n${b}</span>`).join('')}
          </div>
          <h3 class="sec-title" style="margin-top:14px;">4G LTE 频段配置</h3>
          <div class="chip-wrap" id="lte-chips">
            ${LTE_BANDS.map(b => `<span class="band-chip ${(Object.keys(curLte).length === 0 || curLte[b]) ? 'on' : ''}" data-b="${b}">B${b}</span>`).join('')}
          </div>
          <button class="btn-primary full" style="margin-top:14px;" id="btn-save-bands">应用频段配置</button>
          <div class="muted" style="margin-top:10px;font-size:11.5px;line-height:1.45;">仅列国内常用频段并随 SIM 卡策略回显生效项；点「恢复默认」可启用含国际漫游的全部出厂频段。</div>
        </section>

        <section class="card">
          <h3 class="sec-title">物理小区锁定 (PCI + ARFCN)</h3>
          <div class="muted" style="margin-bottom:8px;font-size:12px;">当前驻留：${esc(m.rat || '--')} · ${esc(m.band || '--')} · PCI ${esc(m.pci ?? '--')} · ARFCN ${esc(m.arfcn ?? '--')}${(cl.nr_locked || cl.lte_locked) ? ' · <span style="color:var(--c-warn);font-weight:700;">已启用小区锁</span>' : ''}</div>
          <div class="grid-2" style="margin-bottom:8px;">
            <select id="lk-rat" class="ios-select">
              <option value="NR5G" ${defRat === 'NR5G' ? 'selected' : ''}>5G NR (SA)</option>
              <option value="LTE" ${defRat === 'LTE' ? 'selected' : ''}>4G LTE</option>
            </select>
            <select id="lk-scs" class="ios-select">
              <option value="30" ${defScs === 30 ? 'selected' : ''}>SCS 30 kHz (TDD)</option>
              <option value="15" ${defScs === 15 ? 'selected' : ''}>SCS 15 kHz (FDD)</option>
            </select>
          </div>
          <div class="grid-2" style="margin-bottom:10px;">
            <input id="lk-pci" type="number" class="ios-input" placeholder="PCI" value="${initPci}">
            <input id="lk-arfcn" type="number" class="ios-input" placeholder="ARFCN 频点" value="${initArfcn}">
          </div>
          <div class="grid-2">
            <button class="btn-primary" id="btn-do-lock">锁定小区</button>
            <button class="btn-soft" id="btn-do-unlock">解除锁定</button>
          </div>
        </section>
      `;

      const arIn = document.getElementById('lk-arfcn');
      arIn.oninput = () => {
        const v = Number(arIn.value || 0);
        if (v > 0 && v < 100000) document.getElementById('lk-rat').value = 'LTE';
        else if (v >= 100000) {
          document.getElementById('lk-rat').value = 'NR5G';
          document.getElementById('lk-scs').value = (v < 460000) ? '15' : '30';
        }
      };

      document.querySelectorAll('.band-chip').forEach(ch => {
        ch.onclick = () => ch.classList.toggle('on');
      });
      document.querySelectorAll('.sim-slot-btn').forEach(b => {
        b.onclick = async () => {
          const slot = b.dataset.slot;
          const liveSim = (state && ((state.modem && state.modem.current_sim) || state.current_sim)) || curSim;
          if (!slot || slot === liveSim) return;
          if (st.airplane_mode) return toast('请先关闭飞行模式再切换数据卡');
          const lbl = (slot === 'internal') ? '内置贴片卡' : '外插实体卡';
          if (!confirm(`确认切换数据卡至「${lbl}」？蜂窝网络将短暂重连。`)) return;
          toast(`正在切换至${lbl}并自动重拨...`);
          const r = await api('set_sim', { slot }).catch(() => ({ ok: false }));
          if (r && r.ok) {
            if (state) {
              state.current_sim = slot;
              if (!state.modem) state.modem = {};
              state.modem.current_sim = slot;
            }
            simSlotOptimistic = slot;
            simSlotOptimisticUntil = Date.now() + 3500;
            if (curTab === 'cell' && cellSub === 'lock' && !isMainViewInputFocused()) renderCell();
            toast(`已切换至${lbl}，正在等待网络注册...`);
            setTimeout(async () => {
              await pollStatus(false);
              if (curTab === 'cell' && cellSub === 'lock' && !isMainViewInputFocused()) renderCell();
            }, 3200);
          } else {
            toast('切换失败: ' + ((r && r.error) || '未知错误'), true);
          }
        };
      });
      document.querySelectorAll('.mode-btn').forEach(b => {
        b.onclick = async () => {
          const nextMode = b.dataset.mode;
          const prevMode = (state && state.modem && state.modem.mode_pref) || '5g_4g';
          const syncModeBtns = (mVal) => {
            document.querySelectorAll('.mode-btn').forEach(btn => {
              btn.className = (btn.dataset.mode === mVal ? 'btn-primary' : 'btn-soft') + ' mode-btn';
            });
          };
          syncModeBtns(nextMode);
          document.querySelectorAll('.mode-btn').forEach(btn => { btn.disabled = true; });
          toast('正在切换网络制式...');
          try {
            const r = await api('set_mode', { mode: nextMode });
            if (r && r.ok !== false) {
              if (state) {
                if (!state.modem) state.modem = {};
                state.modem.mode_pref = nextMode;
              }
              modePrefOptimistic = nextMode;
              modePrefOptimisticUntil = Date.now() + 2800;
              toast('制式切换完成');
              setTimeout(() => pollStatus(false), 2500);
            } else {
              syncModeBtns(prevMode);
              toast('制式切换失败: ' + ((r && r.error) || '未知错误'), true);
            }
          } catch (e) {
            syncModeBtns(prevMode);
            if (!e || e.message !== 'AUTH') toast('制式切换失败', true);
          } finally {
            document.querySelectorAll('.mode-btn').forEach(btn => { btn.disabled = false; });
          }
        };
      });
      document.getElementById('btn-save-bands').onclick = async () => {
        const nr = Array.from(document.querySelectorAll('#nr-chips .band-chip.on')).map(e => e.dataset.b);
        const lte = Array.from(document.querySelectorAll('#lte-chips .band-chip.on')).map(e => e.dataset.b);
        if (!nr.length && !lte.length) return toast('请至少选择一个频段');
        toast('正在写入频段掩码...');
        const r = await api('set_bands', { lte: lte.join(',') || 'keep', nr_sa: nr.join(',') || 'keep', nr_nsa: nr.join(',') || 'keep' }).catch(() => ({ ok: false }));
        if (r && r.ok) {
          if (state && state.modem) {
            if (lte.length) state.modem.lte_bands = lte.join(',');
            if (nr.length) state.modem.nr_sa_bands = nr.join(',');
          }
          toast('锁频已生效');
        } else {
          toast('锁频失败: ' + ((r && r.error) || '未知错误'), true);
        }
      };
      document.getElementById('btn-do-lock').onclick = async () => {
        const rat = document.getElementById('lk-rat').value;
        const scs = Number(document.getElementById('lk-scs').value);
        const pciStr = document.getElementById('lk-pci').value.trim();
        const arfcn = document.getElementById('lk-arfcn').value.trim();
        if (pciStr === '' || arfcn === '') return toast('请填写完整的 PCI 与频点 ARFCN', true);
        const pciNum = Number(pciStr), arfcnNum = Number(arfcn);
        const maxPci = rat === 'LTE' ? 503 : 1007;
        if (!(Number.isInteger(pciNum) && pciNum >= 0 && pciNum <= maxPci && Number.isInteger(arfcnNum) && arfcnNum > 0)) {
          return toast(`参数不合法：${rat === 'LTE' ? 'LTE PCI 须为 0~503' : 'NR PCI 须为 0~1007'} 且频点须为正整数`, true);
        }
        toast('正在写入 QMI 小区锁并触发重驻留...');
        const r = await api('lock_cell', { rat, pci: pciNum, arfcn: arfcnNum, scs }).catch(() => ({ ok: false }));
        if (r && r.ok) {
          const nextLock = rat === 'LTE'
            ? { nr_locked: false, lte_locked: true, lte_pci: pciNum, lte_earfcn: arfcnNum }
            : { nr_locked: true, lte_locked: false, nr_pci: pciNum, nr_arfcn: arfcnNum, nr_scs: scs };
          if (state) {
            if (!state.modem) state.modem = {};
            state.modem.cell_lock = nextLock;
          }
          cellLockOptimistic = nextLock;
          cellLockOptimisticUntil = Date.now() + 4200;
          toast('小区已锁定，约 3 秒完成驻留切换');
          setTimeout(async () => {
            await pollStatus(false);
            if (curTab === 'cell' && cellSub === 'lock' && !isMainViewInputFocused()) renderCell();
            else if (curTab === 'cell' && cellSub === 'nbr') patchNbrLockBanner();
          }, 4000);
        } else {
          toast('锁定失败: ' + ((r && r.error) || '请检查参数'), true);
        }
      };
      document.getElementById('btn-do-unlock').onclick = async () => {
        toast('正在解除小区锁定并恢复原制式...');
        const r = await api('unlock_cell', {}).catch(() => ({ ok: false }));
        if (r && r.ok !== false) {
          const nextLock = { nr_locked: false, lte_locked: false };
          if (state) {
            if (!state.modem) state.modem = {};
            state.modem.cell_lock = nextLock;
          }
          cellLockOptimistic = nextLock;
          cellLockOptimisticUntil = Date.now() + 3800;
          toast('已解除小区锁定');
          setTimeout(async () => {
            await pollStatus(false);
            if (curTab === 'cell' && cellSub === 'lock' && !isMainViewInputFocused()) renderCell();
            else if (curTab === 'cell' && cellSub === 'nbr') patchNbrLockBanner();
          }, 3600);
        } else {
          toast('解除锁定失败: ' + ((r && r.error) || '未知错误'), true);
        }
      };
      document.getElementById('btn-reset-locks').onclick = async () => {
        toast('正在恢复出厂全频段并解锁...');
        try {
          const r = await api('reset_locks', {});
          if (r && r.ok !== false) {
            const nextLock = { nr_locked: false, lte_locked: false };
            if (state) {
              if (!state.modem) state.modem = {};
              state.modem.mode_pref = '5g_4g';
              state.modem.lte_bands = '';
              state.modem.nr_sa_bands = '';
              state.modem.cell_lock = nextLock;
            }
            modePrefOptimistic = '5g_4g';
            modePrefOptimisticUntil = Date.now() + 2800;
            cellLockOptimistic = nextLock;
            cellLockOptimisticUntil = Date.now() + 3000;
            bandsResetOptimisticUntil = Date.now() + 2800;
            if (curTab === 'cell' && cellSub === 'lock') renderCell();
            toast('已恢复默认全频段');
            setTimeout(() => pollStatus(false), 2600);
          } else {
            toast('恢复默认失败: ' + ((r && r.error) || '未知错误'), true);
          }
        } catch (e) {
          if (!e || e.message !== 'AUTH') toast('恢复默认失败', true);
        }
      };
    } else {
      main.innerHTML = segHtml + `
        <section class="card">
          <h3 class="sec-title">设备识别码配置 (IMEI)</h3>
          <div class="muted" style="margin-bottom:4px;">当前设备 IMEI：<b style="color:var(--txt);font-family:monospace;">${esc(m.imei || '--')}</b></div>
          <div class="muted" style="margin-bottom:12px;">出厂备份 IMEI：<b style="color:var(--c-ok);font-family:monospace;">${esc(m.original_imei || m.imei || '--')}</b></div>
          <input id="im-val" type="text" maxlength="15" class="ios-input" style="font-family:monospace;margin-bottom:10px;" value="${esc(m.imei || '')}" placeholder="输入 14 位或 15 位数字 IMEI">
          <div class="grid-2" style="margin-bottom:10px;">
            <button class="btn-soft" id="im-gen">随机生成 / 校验位</button>
            <button class="btn-primary" id="im-save">写入 IMEI</button>
          </div>
          <button class="btn-danger full" id="im-restore">恢复出厂 IMEI</button>
          <p class="muted" style="margin-top:10px;">说明：写入 NV 完成后，请重启设备以重新向核心网注册生效。</p>
        </section>
        <section class="card" style="margin-top:12px;">
          <h3 class="sec-title">第二卡槽 IMEI (IMEI2)</h3>
          <div class="muted" style="margin-bottom:4px;">当前 IMEI2：<b style="color:#fff;font-family:monospace;">${esc(m.imei2 || '--')}</b></div>
          <div class="muted" style="margin-bottom:12px;">出厂备份 IMEI2：<b style="color:#34d399;font-family:monospace;">${esc(m.original_imei2 || m.imei2 || '--')}</b></div>
          <input id="im2-val" type="text" maxlength="15" class="ios-input" style="font-family:monospace;margin-bottom:10px;" placeholder="输入 14 位或 15 位数字 IMEI2">
          <div class="grid-2" style="margin-bottom:10px;">
            <button class="btn-soft" id="im2-gen">随机生成 / 校验位</button>
            <button class="btn-primary" id="im2-save">写入 IMEI2</button>
          </div>
          <div class="grid-2">
            <button class="btn-soft" id="im2-read">重读 IMEI2</button>
            <button class="btn-danger" id="im2-restore">恢复出厂</button>
          </div>
          <p class="muted" style="margin-top:10px;">说明：写入 [NV_EFS0] filepath=/nvm/context1/550，与卡槽1互不影响；重启生效。</p>
        </section>
      `;
      document.getElementById('im-gen').onclick = () => {
        let base = '86824507';
        for (let i = 0; i < 6; i++) base += Math.floor(Math.random() * 10);
        document.getElementById('im-val').value = base + calcLuhn(base);
      };
      document.getElementById('im-save').onclick = async () => {
        let v = document.getElementById('im-val').value.replace(/\D/g, '');
        if (v.length === 14) v += calcLuhn(v);
        if (v.length !== 15 || calcLuhn(v.slice(0, 14)) !== v[14]) return toast('IMEI 校验位不合法');
        const r = await api('set_imei', { imei: v });
        toast(r.ok ? '写入成功，重启后生效' : '写入失败');
      };
      document.getElementById('im-restore').onclick = async () => {
        const r = await api('restore_imei', {});
        toast(r.ok ? '已恢复原机备份 IMEI' : (r.error || '恢复失败'));
      };
      const im2El = document.getElementById('im2-val');
      if (im2El && m.imei2) im2El.value = m.imei2;
      document.getElementById('im2-gen').onclick = () => {
        let base = '86824507';
        for (let i = 0; i < 6; i++) base += Math.floor(Math.random() * 10);
        im2El.value = base + calcLuhn(base);
      };
      document.getElementById('im2-save').onclick = async () => {
        let v = im2El.value.replace(/\D/g, '');
        if (v.length === 14) v += calcLuhn(v);
        if (v.length !== 15 || calcLuhn(v.slice(0, 14)) !== v[14]) return toast('IMEI2 校验位不合法');
        if (v === ((state && state.modem && state.modem.imei) || '')) return toast('IMEI2 不能与 IMEI1 相同');
        const r = await api('set_imei2', { imei: v });
        toast(r.ok ? 'IMEI2 写入成功，重启后生效' : ('写入失败: ' + ((r && r.error) || '')));
      };
      document.getElementById('im2-read').onclick = async () => {
        const r = await api('get_imei2', {});
        if (r && r.ok && r.imei2) {
          im2El.value = r.imei2;
          if (state && state.modem) state.modem.imei2 = r.imei2;
          toast('IMEI2：' + r.imei2);
        } else {
          toast((r && r.error) || '未读到 IMEI2', true);
        }
      };
      document.getElementById('im2-restore').onclick = async () => {
        const r = await api('restore_imei2', {});
        toast(r.ok ? '已恢复原机备份 IMEI2' : (r.error || '恢复失败'));
      };
    }

    bindCellSubTabs();
  }

  // ---------- TAB 3: WI-FI 7 ----------
  function renderWifi() {
    const wf = (state && state.wifi) || {};
    const r2 = (wf.radios && wf.radios['2g']) || { enabled: true, ssid: 'Mwrt_U60Pro', key: '', channel: 11, htmode: 'EHT40', txpower: 30 };
    const r5 = (wf.radios && wf.radios['5g']) || { enabled: true, ssid: 'Mwrt_U60Pro', key: '', channel: 36, htmode: 'EHT80', txpower: 30 };
    const r6 = (wf.radios && wf.radios['6g']) || { enabled: false, ssid: 'Mwrt_U60Pro_6G', key: '', channel: 37, htmode: 'EHT320', txpower: 30 };
    const cc = wf.country_code || 'US';
    const countryOpts = [
      ['US', 'US · 美国 (6 GHz 320 MHz)'],
      ['HK', 'HK · 中国香港 (6 GHz + 5 GHz)'],
      ['JP', 'JP · 日本 (6 GHz 320 MHz)'],
      ['TW', 'TW · 中国台湾 (6 GHz)'],
      ['SG', 'SG · 新加坡 (6 GHz)'],
      ['DE', 'DE · 德国 / 欧盟'],
      ['CN', 'CN · 中国大陆 (2.4 GHz / 5 GHz)']
    ];
    if (cc && !countryOpts.some(([k]) => k === cc)) {
      countryOpts.push([cc, cc]);
    }

    const bandBlock = (k, title, tag, r, chs, bws) => {
      const defCh = k === '2g' ? 11 : (k === '5g' ? 36 : 37);
      const rawCh = Number(r.channel);
      const selCh = (Number.isFinite(rawCh) && rawCh > 0) ? rawCh : defCh;
      const chList = chs.slice();
      if (!chList.includes(selCh)) {
        chList.push(selCh);
        chList.sort((a, b) => a - b);
      }
      const bwList = bws.slice();
      const selBw = String(r.htmode || '').trim() || bwList[0][0];
      if (selBw && !bwList.some(([v]) => v === selBw)) {
        bwList.push([selBw, selBw]);
      }
      return `
      <section class="card">
        <div class="row-between" style="margin-bottom:10px;">
          <div>
            <div style="display:flex;align-items:center;gap:6px;">
              <b style="font-size:15px;">${title}</b>
              <span class="badge ${r.active ? 'b-green' : 'b-gray'}">${r.active ? tag : '已关闭'}</span>
            </div>
            <div class="muted">${r.active && r.live ? `${r.live.iface}${r.live.mlo_link_id != null ? ' (MLO Link ' + r.live.mlo_link_id + ')' : ''} · CH${r.live.channel} (${r.live.width_mhz}MHz)${r.live.txpower_dbm ? ' · ' + r.live.txpower_dbm + 'dBm' : ''}` : '独立开关控制'}</div>
          </div>
          <label class="ios-switch">
            <input type="checkbox" id="wf-en-${k}" ${r.enabled ? 'checked' : ''} data-band="${k}">
            <span class="ios-slider"></span>
          </label>
        </div>
        <div class="grid-2" style="margin-bottom:8px;">
          <input id="wf-ssid-${k}" class="ios-input" value="${esc(r.ssid || '')}" placeholder="SSID 名称">
          <input id="wf-key-${k}" class="ios-input" value="${esc(r.key || '')}" placeholder="密码 (8~63位)">
        </div>
        <div class="grid-3">
          <select id="wf-ch-${k}" class="ios-select">
            ${chList.map(c => `<option value="${c}" ${selCh === c ? 'selected' : ''}>CH ${c}</option>`).join('')}
          </select>
          <select id="wf-bw-${k}" class="ios-select">
            ${bwList.map(([v, l]) => `<option value="${v}" ${selBw === v ? 'selected' : ''}>${esc(l)}</option>`).join('')}
          </select>
          <input id="wf-tx-${k}" type="number" min="8" max="30" class="ios-input" value="${r.txpower || 30}" placeholder="dBm">
        </div>
      </section>
      `;
    };

    document.getElementById('main-view').innerHTML = `
      <section class="card">
        <div class="row-between" style="margin-bottom:8px;">
          <span class="badge b-green">FastConnect 7800 · 支持 6 GHz 320 MHz</span>
          <span class="muted">${wf.mlo_active ? '802.11be MLO 聚合中' : '双路 2×2 并发'}</span>
        </div>
        ${wf.mlo_supported ? `
        <div class="row-between" style="padding:8px 0 10px;margin-bottom:8px;border-bottom:1px solid rgba(148,163,184,0.14);">
          <div>
            <div style="display:flex;align-items:center;gap:6px;">
              <b style="font-size:14px;">Wi‑Fi 7 MLO 双频聚合</b>
              <span class="badge ${wf.mlo_active ? 'b-green' : 'b-gray'}">${wf.mlo_active ? 'MLO 已生效' : (wf.mlo_enabled ? '需双频同名同密' : '独立双频')}</span>
            </div>
            <div class="muted" style="font-size:12px;">开启后自动聚合双频链路（兼容旧设备 WPA2/WPA3 接入）</div>
          </div>
          <label class="ios-switch">
            <input type="checkbox" id="wf-mlo" ${wf.mlo_enabled ? 'checked' : ''}>
            <span class="ios-slider"></span>
          </label>
        </div>` : ''}
        <label class="mini-lbl" style="display:block;margin-bottom:5px;">国家与地区代码 (Country Code)</label>
        <select id="wf-country" class="ios-select">
          ${countryOpts.map(([k, l]) => `<option value="${esc(k)}" ${cc === k ? 'selected' : ''}>${esc(l)}</option>`).join('')}
        </select>
      </section>

      ${bandBlock('2g', '2.4 GHz 频段', '运行中', r2, [1, 6, 11, 13], [['EHT40', '40 MHz'], ['EHT20', '20 MHz']])}
      ${bandBlock('5g', '5 GHz 频段', '运行中', r5, [36, 40, 44, 48, 52, 60, 64, 100, 149, 153, 157, 161, 165], [['EHT160', '160 MHz'], ['EHT80', '80 MHz'], ['EHT40', '40 MHz'], ['EHT20', '20 MHz']])}
      ${bandBlock('6g', '6 GHz 频段', (r6.live && r6.live.width_mhz ? r6.live.width_mhz + ' MHz' : '6 GHz'), r6, [5, 21, 37, 53, 69, 85, 101, 117, 133, 149, 165, 181, 197, 213], [['EHT320', '320 MHz (双频 160 MHz)'], ['EHT160', '160 MHz'], ['EHT80', '80 MHz']])}

      <button class="btn-primary full" id="wf-apply-btn">保存并应用无线设置</button>

      <section class="card" style="margin-top:12px;">
        <div class="row-between" style="margin-bottom:8px;">
          <b style="font-size:15px;">当前已连接终端 (${(wf.clients || []).length} 台)</b>
          ${wf.usb_protocol ? `<span class="badge b-blue">${esc(wf.usb_protocol)}</span>` : ''}
        </div>
        ${(wf.clients || []).length === 0
          ? `<div class="muted">暂无有线或无线终端接入</div>`
          : (wf.clients || []).map(c => {
              const bLbl = c.wired ? ((c.band && c.band !== '有线') ? c.band : (c.usb_proto || wf.usb_protocol || 'USB-CDC-NCM')) : (c.band || 'Wi-Fi');
              const rLbl = c.wired
                ? (c.rate_mbps >= 1000 ? ('USB ' + (c.rate_mbps / 1000) + ' Gbps') : ('USB ' + (c.rate_mbps || 480) + ' Mbps'))
                : ((c.signal_dbm != null ? c.signal_dbm + ' dBm · ' : '') + (c.tx_mbps || 0) + ' Mbps');
              return `<div class="row-between" style="padding:8px 0;border-top:1px solid rgba(148,163,184,0.12);">
                <div>
                  <div style="font-weight:700;font-size:13.5px;">${esc(c.hostname || (c.wired ? (bLbl + ' 终端') : '无线终端'))}</div>
                  <div class="muted" style="font-size:12px;">${esc(c.ip || '--')} · <span style="font-family:monospace;">${esc(c.mac || '--')}</span></div>
                </div>
                <div style="text-align:right;">
                  <span class="badge ${c.wired ? 'b-blue' : 'b-green'}">${esc(bLbl)}</span>
                  <div class="muted" style="font-size:11.5px;margin-top:3px;">${esc(rLbl)}</div>
                </div>
              </div>`;
            }).join('')}
      </section>
    `;

    const repOn = !!(wf.repeater && wf.repeater.enabled && wf.repeater.ssid);
    ['2g', '5g', '6g'].forEach(b => {
      document.getElementById('wf-en-' + b).onchange = async (ev) => {
        const en = ev.target.checked;
        const prevEn = {
          '2g': b === '2g' ? !en : document.getElementById('wf-en-2g').checked,
          '5g': b === '5g' ? !en : document.getElementById('wf-en-5g').checked,
          '6g': b === '6g' ? !en : document.getElementById('wf-en-6g').checked
        };
        const prevCc = document.getElementById('wf-country').value;
        const revertToggleUi = () => {
          ['2g', '5g', '6g'].forEach(k => {
            const el = document.getElementById('wf-en-' + k);
            if (el) el.checked = prevEn[k];
          });
          const ccEl = document.getElementById('wf-country');
          if (ccEl) ccEl.value = prevCc;
        };
        if (repOn && en) {
          ['2g', '5g', '6g'].forEach(ob => {
            if (ob !== b) document.getElementById('wf-en-' + ob).checked = false;
          });
        } else {
          const e2 = document.getElementById('wf-en-2g').checked;
          const e5 = document.getElementById('wf-en-5g').checked;
          const e6 = document.getElementById('wf-en-6g').checked;
          if (e2 && e5 && e6) {
            if (b === '6g') document.getElementById('wf-en-5g').checked = false;
            else document.getElementById('wf-en-6g').checked = false;
          }
        }
        if (b === '6g' && en && document.getElementById('wf-country').value === 'CN') {
          document.getElementById('wf-country').value = 'US';
        }
        ev.target.disabled = true;
        try {
          const res = await api('wifi_toggle', { band: b, enabled: en });
          if (res && res.ok) {
            if (state) state.wifi = res;
            toast((b === '2g' ? '2.4G' : b.toUpperCase()) + ' 已设为' + (en ? '开启' : '关闭') + '，后台正在同步射频');
          } else {
            revertToggleUi();
            toast('切换失败: ' + ((res && res.error) || '未知错误'), true);
          }
        } catch (err) {
          revertToggleUi();
          if (!err || err.message !== 'AUTH') toast('切换失败: 网络连接异常', true);
        } finally {
          ev.target.disabled = false;
        }
      };
    });

    const ch5 = document.getElementById('wf-ch-5g');
    const bw5 = document.getElementById('wf-bw-5g');
    ch5.onchange = () => {
      if (Number(ch5.value) >= 149 && bw5.value === 'EHT160') {
        bw5.value = 'EHT80';
        toast('149 及以上高频信道不支持 160MHz，已自动切为 EHT80');
      }
    };
    bw5.onchange = (ev) => {
      if (ev.target.value === 'EHT160' && Number(ch5.value) >= 132) {
        ch5.value = '36';
        toast('5G 160MHz 已自动切至 36 信道');
      }
    };

    const mloChk = document.getElementById('wf-mlo');
    if (mloChk) {
      mloChk.onchange = async (ev) => {
        const en = ev.target.checked;
        ev.target.disabled = true;
        try {
          const res = await api('wifi_mlo_toggle', { enabled: en });
          if (res && res.ok) {
            if (state) state.wifi = res;
            toast(en ? 'Wi‑Fi 7 MLO 双频聚合已开启，正在同步射频' : '已切换为独立双频模式');
          } else {
            ev.target.checked = !en;
            toast('切换失败: ' + ((res && res.error) || '未知错误'), true);
          }
        } catch (err) {
          ev.target.checked = !en;
          if (!err || err.message !== 'AUTH') toast('切换失败: 网络连接异常', true);
        } finally {
          ev.target.disabled = false;
        }
      };
    }

    document.getElementById('wf-apply-btn').onclick = async (ev) => {
      const btn = ev.currentTarget;
      const e2 = document.getElementById('wf-en-2g').checked;
      const e5 = document.getElementById('wf-en-5g').checked;
      const e6 = document.getElementById('wf-en-6g').checked;
      const ccSel = document.getElementById('wf-country');
      const mloEl = document.getElementById('wf-mlo');
      if (e6 && ccSel && ccSel.value === 'CN') ccSel.value = 'US';
      const payload = {
        country_code: ccSel ? ccSel.value : 'US',
        prefer_pair: (e5 && e6) ? '5g_6g' : ((e2 && e6) ? '2g_6g' : '2g_5g'),
        radios: {}
      };
      if (mloEl) payload.mlo = !!mloEl.checked;
      const origRadios = { '2g': r2, '5g': r5, '6g': r6 };
      const bandNames = { '2g': '2.4 GHz', '5g': '5 GHz', '6g': '6 GHz' };
      for (const k of ['2g', '5g', '6g']) {
        const orig = origRadios[k] || {};
        const enabled = document.getElementById('wf-en-' + k).checked;
        const ssid = document.getElementById('wf-ssid-' + k).value.trim();
        const key = document.getElementById('wf-key-' + k).value;
        const channel = Number(document.getElementById('wf-ch-' + k).value);
        const htmode = document.getElementById('wf-bw-' + k).value;
        const txRaw = document.getElementById('wf-tx-' + k).value.trim();
        const txpower = Number(txRaw);
        let encryption = k === '6g' ? 'sae' : (orig.encryption || 'sae-mixed');
        if (encryption === 'none' && key.length > 0) encryption = 'sae-mixed';

        const origCh = (Number.isFinite(Number(orig.channel)) && Number(orig.channel) > 0) ? Number(orig.channel) : (k === '2g' ? 11 : (k === '5g' ? 36 : 37));
        const origBw = String(orig.htmode || '').trim();
        const isEdited = ssid !== String(orig.ssid || '').trim() ||
          key !== String(orig.key || '') ||
          channel !== origCh ||
          (origBw && htmode !== origBw) ||
          txpower !== Number(orig.txpower || 30);

        if (enabled || isEdited) {
          const ssidBytes = (typeof TextEncoder === 'function')
            ? new TextEncoder().encode(ssid).length
            : unescape(encodeURIComponent(ssid)).length;
          if (ssidBytes < 1 || ssidBytes > 32) {
            return toast(`${bandNames[k]} SSID 长度须为 1~32 UTF-8 字节`, true);
          }
          if (encryption !== 'none' && (key.length < 8 || key.length > 63)) {
            return toast(`${bandNames[k]} 密码长度须为 8~63 位字符`, true);
          }
          if (txRaw === '' || !Number.isFinite(txpower) || txpower < 8 || txpower > 30) {
            return toast(`${bandNames[k]} 发射功率须在 8~30 dBm 之间`, true);
          }
        }

        payload.radios[k] = { enabled, ssid, key, encryption, channel, htmode, txpower };
      }

      btn.disabled = true;
      try {
        const res = await api('wifi_set', payload);
        if (res && res.ok) {
          if (state) state.wifi = res;
          toast(res.rolled_back ? (res.warning || '已自动回滚') : 'Wi-Fi 7 设置已保存，后台正在应用射频', !!res.rolled_back);
          if (curTab === 'wifi') renderWifi();
        } else {
          if (curTab === 'wifi') renderWifi();
          toast('保存无线设置失败: ' + ((res && res.error) || '参数无效'), true);
        }
      } catch (err) {
        if (curTab === 'wifi') renderWifi();
        if (!err || err.message !== 'AUTH') toast('保存无线设置失败: 网络连接异常', true);
      } finally {
        btn.disabled = false;
      }
    };
  }

  // ---------- TAB 4: VOICE CALL & SMS ----------
  let lastVoiceCallState = 'idle';
  let lastVoiceInCall = false;
  let lastVoiceVmActive = false;
  let lastVmUnread = -1;

  function isVmAudioPlaying() {
    const els = document.querySelectorAll('.vm-audio-el');
    for (let i = 0; i < els.length; i++) {
      if (!els[i].paused && !els[i].ended) return true;
    }
    return false;
  }

  function getMergedVoice() {
    const sv = (state && state.voice) || {};
    const vd = voiceData || {};
    const now = Date.now();
    const useSvLive = !!(sv.call_state && stateVoiceTs > voiceDataTs && (stateVoiceTs - voiceDataTs) >= 1800);
    const useSvUnread = useSvLive && now >= vmReadOptimisticUntil && (stateVoiceTs - voiceDataTs) >= 4500;
    return Object.assign({
      enabled: true,
      ims_registered: false,
      ims_voice_full: false,
      ims_tech: '检测中',
      own_number: '',
      call_state: 'idle',
      call_dir: '',
      remote_number: '',
      call_rat: '',
      call_duration: 0,
      last_error: '',
      muted: false,
      volume: 85,
      sip_enabled: true,
      sip_port: 5060,
      rtp_port: 16384,
      sip_user: '1001',
      sip_pass: '',
      sip_lan_trust: false,
      sip_registered: false,
      sip_peer: '',
      bark_incoming: true,
      bark_missed: true,
      bark_voicemail: true,
      vm_enabled: false,
      vm_ring_sec: 20,
      vm_carrier_num: '',
      vm_active: false,
      vm_phase: 0,
      vm_unread: 0,
      voicemails: [],
      history: []
    }, sv, vd, (useSvLive ? {
      call_state: sv.call_state,
      call_dir: sv.call_dir,
      remote_number: sv.remote_number,
      call_rat: sv.call_rat,
      call_duration: sv.call_duration,
      muted: sv.muted,
      ims_registered: sv.ims_registered,
      ims_voice_full: sv.ims_voice_full,
      ims_tech: sv.ims_tech,
      sip_registered: sv.sip_registered,
      sip_peer: sv.sip_peer,
      vm_active: sv.vm_active != null ? sv.vm_active : vd.vm_active,
      vm_phase: sv.vm_phase != null ? sv.vm_phase : vd.vm_phase,
      vm_unread: (useSvUnread && sv.vm_unread != null) ? sv.vm_unread : (vd.vm_unread != null ? vd.vm_unread : sv.vm_unread),
      last_error: sv.last_error != null ? sv.last_error : vd.last_error
    } : {}));
  }

  function patchVoiceLive(v) {
    if (!v) return;
    const setTxt = (id, t) => { const e = document.getElementById(id); if (e) e.textContent = t; };
    const cst = v.call_state || 'idle';
    const inCall = ['incoming', 'dialing', 'alerting', 'active', 'holding', 'ending'].includes(cst);
    const vmAct = !!v.vm_active;
    const vmUnread = Number(v.vm_unread || 0);
    if (inCall) voiceAudio.sawInCall = true;

    setTxt('vc-ims-badge', !v.enabled ? '已关闭' : (v.ims_voice_full ? 'VoNR / VoLTE 已就绪' : (v.ims_registered ? 'IMS 已注册' : '待机/CS')));
    setTxt('vc-sip-badge', v.sip_registered ? ('SIP 在线 · ' + (v.sip_peer || '')) : 'SIP 话机未注册');
    setTxt('vc-call-title', inCall ? ((v.remote_number || '未知号码') + (v.call_rat ? ' · ' + v.call_rat : '')) : '拨号盘与实时通话');
    setTxt('vc-call-sub', inCall
      ? (callStateLabel(cst, vmAct) + (cst === 'active' ? (' · ' + fmtCallDur(v.call_duration)) : ''))
      : (v.own_number ? ('本机号码：' + v.own_number) : '支持网页直接通话、语音信箱答录、SIP 分机与小屏接听'));

    if (!inCall && cst === 'idle' && voiceAudio.active && voiceAudio.sawInCall && Date.now() > (voiceAudio.dialGuardUntil || 0)) {
      stopWebVoiceAudio(true);
    }

    if (curTab === 'hub' && hubSub === 'voice') {
      const ae = document.activeElement;
      const isEditingVoiceCfg = !!(ae && ae.id && (ae.id === 'vc-vm-cnum' || ae.id.startsWith('vc-sip-')));
      if (lastVmUnread >= 0 && vmUnread !== lastVmUnread && !isVmAudioPlaying() && !isEditingVoiceCfg) {
        lastVmUnread = vmUnread;
        loadHubData();
        return;
      }
      if ((cst !== lastVoiceCallState || inCall !== lastVoiceInCall || vmAct !== lastVoiceVmActive) && !isVmAudioPlaying() && !isEditingVoiceCfg) {
        lastVoiceCallState = cst;
        lastVoiceInCall = inCall;
        lastVoiceVmActive = vmAct;
        loadHubData();
      }
    }
  }

  function updateCallFloat() {
    const box = document.getElementById('call-float');
    if (!box) return;
    const v = getMergedVoice();
    const cst = v.call_state || 'idle';
    const vmAct = !!v.vm_active;
    const inCall = ['incoming', 'dialing', 'alerting', 'active', 'holding'].includes(cst);
    if (!inCall || (curTab === 'hub' && hubSub === 'voice')) {
      box.classList.add('hidden');
      box.innerHTML = '';
      return;
    }
    box.classList.remove('hidden');
    box.style.borderColor = cst === 'incoming' ? 'rgba(245, 158, 11, 0.7)' : (vmAct ? 'rgba(139, 92, 246, 0.75)' : 'rgba(16, 185, 129, 0.6)');
    box.innerHTML = `
      <div class="row-between" style="margin-bottom:8px;">
        <div>
          <div style="display:flex;align-items:center;gap:6px;flex-wrap:wrap;">
            <span class="badge ${cst === 'incoming' ? 'b-amber' : (vmAct ? 'b-purp' : 'b-green')}">${esc(callStateLabel(cst, vmAct))}</span>
            ${v.call_rat ? `<span class="badge b-blue">${esc(v.call_rat)}</span>` : ''}
            ${cst === 'active' ? `<b style="font-family:monospace;color:var(--c-ok);">${fmtCallDur(v.call_duration)}</b>` : ''}
          </div>
          <div style="font-size:18px;font-weight:800;margin-top:4px;">${esc(v.remote_number || '未知号码')}</div>
        </div>
        <button class="icon-btn" id="cf-goto-btn">拨号盘</button>
      </div>
      <div class="grid-3">
        ${cst === 'incoming'
          ? `<button class="btn-call-green" id="cf-ans-btn" style="padding:9px 8px;font-size:13px;">接听</button>
             <button class="btn-soft" id="cf-vm-btn" style="padding:9px 8px;font-size:13px;">转信箱</button>
             <button class="btn-call-red" id="cf-hup-btn" style="padding:9px 8px;font-size:13px;">拒接</button>`
          : (vmAct
            ? `<button class="btn-call-green" id="cf-ans-btn" style="padding:9px 8px;font-size:13px;">中途接起</button>
               <button class="btn-soft" id="cf-aud-btn" style="padding:9px 8px;font-size:13px;">${voiceAudio.active ? '网页麦已开' : '开网页语音'}</button>
               <button class="btn-call-red" id="cf-hup-btn" style="padding:9px 8px;font-size:13px;">结束留言</button>`
            : `<button class="btn-soft" id="cf-mute-btn" style="padding:9px 8px;font-size:13px;">${v.muted ? '取消静音' : '静音'}</button>
               <button class="btn-soft" id="cf-aud-btn" style="padding:9px 8px;font-size:13px;">${voiceAudio.active ? '网页麦已开' : '开网页语音'}</button>
               <button class="btn-call-red" id="cf-hup-btn" style="padding:9px 8px;font-size:13px;">挂断</button>`)}
      </div>
    `;
    const gotoBtn = document.getElementById('cf-goto-btn');
    if (gotoBtn) gotoBtn.onclick = () => {
      curTab = 'hub';
      hubSub = 'voice';
      document.querySelectorAll('.tab-item').forEach(b => b.classList.toggle('active', b.dataset.tab === 'hub'));
      updateCallFloat();
      renderHub();
      loadHubData();
    };
    const ansBtn = document.getElementById('cf-ans-btn');
    if (ansBtn) ansBtn.onclick = async () => {
      voiceAudio.dialGuardUntil = Date.now() + 10000;
      await startWebVoiceAudio();
      voiceAudio.dialGuardUntil = Date.now() + 10000;
      const r = await api('voice_answer', {});
      applyFreshVoiceData(r);
      const vr = await api('voice_status').catch(() => null);
      if (vr) applyFreshVoiceData(vr);
      updateCallFloat();
      pollStatus(false);
    };
    const vmBtn = document.getElementById('cf-vm-btn');
    if (vmBtn) vmBtn.onclick = async () => {
      const r = await api('voice_divert_vm', {});
      applyFreshVoiceData(r);
      const vr = await api('voice_status').catch(() => null);
      if (vr) applyFreshVoiceData(vr);
      toast('已转入语音信箱自动答录');
      updateCallFloat();
      pollStatus(false);
    };
    const muteBtn = document.getElementById('cf-mute-btn');
    if (muteBtn) muteBtn.onclick = async () => {
      const r = await api('voice_mute', { muted: !v.muted });
      applyFreshVoiceData(r);
      const vr = await api('voice_status').catch(() => null);
      if (vr) applyFreshVoiceData(vr);
      updateCallFloat();
      pollStatus(false);
    };
    const audBtn = document.getElementById('cf-aud-btn');
    if (audBtn) audBtn.onclick = () => {
      if (voiceAudio.active) stopWebVoiceAudio(false);
      else startWebVoiceAudio();
    };
    const hupBtn = document.getElementById('cf-hup-btn');
    if (hupBtn) hupBtn.onclick = async () => {
      const r = await api('voice_hangup', {});
      applyFreshVoiceData(r);
      stopWebVoiceAudio(true);
      const vr = await api('voice_status').catch(() => null);
      if (vr) applyFreshVoiceData(vr);
      updateCallFloat();
      pollStatus(false);
    };
  }

  function getSmsUnreadCount() {
    if (smsData && smsData.unread_count != null) return Number(smsData.unread_count || 0);
    if (state && state.sms_unread != null) return Number(state.sms_unread || 0);
    if (state && state.modem && state.modem.sms_unread != null) return Number(state.modem.sms_unread || 0);
    return 0;
  }

  function updateHubBadgesLive() {
    const mv = getMergedVoice();
    const vmU = Number(mv.vm_unread || 0);
    const smsU = getSmsUnreadCount();
    const totalU = vmU + smsU;
    const tabBtn = document.querySelector('.tab-item[data-tab="hub"]');
    if (tabBtn) {
      tabBtn.style.position = 'relative';
      let b = document.getElementById('hub-tab-unread');
      if (totalU > 0) {
        if (!b) {
          b = document.createElement('span');
          b.id = 'hub-tab-unread';
          b.style.cssText = 'position:absolute;top:2px;right:14px;padding:0 5px;min-width:16px;height:16px;line-height:16px;border-radius:8px;background:#ef4444;color:#fff;font-size:10px;font-weight:700;text-align:center;';
          tabBtn.appendChild(b);
        }
        b.textContent = totalU > 99 ? '99+' : String(totalU);
      } else if (b) {
        b.remove();
      }
    }
    const voiceSeg = document.querySelector('[data-hsub="voice"]');
    if (voiceSeg) {
      voiceSeg.innerHTML = `语音通话${vmU > 0 ? `<span style="display:inline-block;margin-left:5px;padding:0 6px;min-width:16px;height:16px;line-height:16px;border-radius:8px;background:#ef4444;color:#fff;font-size:11px;font-weight:700;vertical-align:middle;">${vmU > 99 ? '99+' : vmU}</span>` : ''}`;
    }
    const smsSeg = document.querySelector('[data-hsub="sms"]');
    if (smsSeg) {
      smsSeg.innerHTML = `短信收发${smsU > 0 ? `<span style="display:inline-block;margin-left:5px;padding:0 6px;min-width:16px;height:16px;line-height:16px;border-radius:8px;background:#ef4444;color:#fff;font-size:11px;font-weight:700;vertical-align:middle;">${smsU > 99 ? '99+' : smsU}</span>` : ''}`;
    }
  }

  async function loadHubData() {
    if (hubSub === 'voice') {
      const vr = await api('voice_status').catch(() => null);
      if (vr) applyFreshVoiceData(vr);
    } else {
      smsPendingReload = false;
      const [smRes, bkRes] = await Promise.all([
        api('sms_list').catch(() => ({})),
        api('bark_status').catch(() => (barkData || {}))
      ]);
      smsData = smRes;
      if (bkRes && bkRes.ok) barkData = bkRes;
      if (smsData && smsData.unread_count != null && state) {
        state.sms_unread = Number(smsData.unread_count || 0);
        lastPolledSmsUnread = state.sms_unread;
      }
    }
    updateHubBadgesLive();
    if (curTab === 'hub' && !(hubSub === 'voice' && isVmAudioPlaying())) renderHub();
  }

  function renderHub() {
    const main = document.getElementById('main-view');
    const mv = getMergedVoice();
    const vmUnreadBadge = Number(mv.vm_unread || 0);
    const smsUnreadBadge = getSmsUnreadCount();
    const seg = `
      <div class="seg-bar">
        <button class="seg-btn ${hubSub === 'voice' ? 'active' : ''}" data-hsub="voice">语音通话${vmUnreadBadge > 0 ? `<span style="display:inline-block;margin-left:5px;padding:0 6px;min-width:16px;height:16px;line-height:16px;border-radius:8px;background:#ef4444;color:#fff;font-size:11px;font-weight:700;vertical-align:middle;">${vmUnreadBadge > 99 ? '99+' : vmUnreadBadge}</span>` : ''}</button>
        <button class="seg-btn ${hubSub === 'sms' ? 'active' : ''}" data-hsub="sms">短信收发${smsUnreadBadge > 0 ? `<span style="display:inline-block;margin-left:5px;padding:0 6px;min-width:16px;height:16px;line-height:16px;border-radius:8px;background:#ef4444;color:#fff;font-size:11px;font-weight:700;vertical-align:middle;">${smsUnreadBadge > 99 ? '99+' : smsUnreadBadge}</span>` : ''}</button>
      </div>
    `;

    if (hubSub === 'voice') {
      const v = mv;
      const cst = v.call_state || 'idle';
      const vmAct = !!v.vm_active;
      const inCall = ['incoming', 'dialing', 'alerting', 'active', 'holding', 'ending'].includes(cst);
      lastVoiceCallState = cst;
      lastVoiceInCall = inCall;
      lastVoiceVmActive = vmAct;
      lastVmUnread = vmUnreadBadge;
      const secOk = !!window.isSecureContext;
      const host = location.hostname || '192.168.0.1';
      const hist = Array.isArray(v.history) ? v.history : [];
      const vms = Array.isArray(v.voicemails) ? v.voicemails : [];
      const ringSec = (v.vm_ring_sec != null) ? Number(v.vm_ring_sec) : 20;
      const keys = [
        ['1', ''], ['2', 'ABC'], ['3', 'DEF'],
        ['4', 'GHI'], ['5', 'JKL'], ['6', 'MNO'],
        ['7', 'PQRS'], ['8', 'TUV'], ['9', 'WXYZ'],
        ['*', '+'], ['0', ' '], ['#', '']
      ];

      main.innerHTML = seg + `
        <section class="card">
          <div class="row-between" style="margin-bottom:8px;">
            <div>
              <div style="display:flex;align-items:center;gap:6px;flex-wrap:wrap;">
                <b style="font-size:15px;">5G VoNR / VoLTE 语音总开关</b>
                <span class="badge ${!v.enabled ? 'b-gray' : (v.ims_voice_full ? 'b-green' : 'b-amber')}" id="vc-ims-badge">${!v.enabled ? '已关闭' : (v.ims_voice_full ? 'VoNR / VoLTE 已就绪' : (v.ims_registered ? 'IMS 已注册' : '待机/CS'))}</span>
              </div>
              <div class="muted">若插入纯流量物联卡，建议关闭此开关以保持纯数据/仅短信模式</div>
            </div>
            <label class="ios-switch">
              <input type="checkbox" id="vc-master-sw" ${v.enabled ? 'checked' : ''}>
              <span class="ios-slider"></span>
            </label>
          </div>
          <div style="display:flex;gap:6px;flex-wrap:wrap;align-items:center;">
            <span class="badge ${v.sip_registered ? 'b-blue' : 'b-gray'}" id="vc-sip-badge">${v.sip_registered ? ('SIP 在线 · ' + esc(v.sip_peer || '')) : 'SIP 话机未注册'}</span>
            ${v.own_number ? `<span class="badge b-purp">本机 ${esc(v.own_number)}</span>` : ''}
            <span class="badge ${voiceAudio.active ? 'b-green' : 'b-gray'}">${voiceAudio.active ? (voiceAudio.micReady ? '网页双向语音通话中' : '网页扬声器收听中') : '网页音频待机'}</span>
            <span class="badge ${v.vm_enabled ? 'b-green' : 'b-gray'}">${v.vm_enabled ? (ringSec === 0 ? '语音信箱：免打扰直转' : ('语音信箱：' + ringSec + 's 未接自动答录')) : '语音信箱未开启'}</span>
          </div>
          ${!secOk ? `
            <div style="margin-top:10px;padding:10px 12px;border-radius:12px;background:rgba(217,119,6,0.11);border:1px solid rgba(217,119,6,0.30);">
              <div style="font-size:12.5px;color:var(--c-warn);margin-bottom:6px;font-weight:600;">当前为 HTTP 连接：拨号可直接收听对方声音与按键；如需启用手机麦克风双向对讲，请切换至 HTTPS。</div>
              <button class="btn-primary full" id="vc-go-https" style="padding:8px 12px;font-size:12.5px;">切换至 HTTPS 安全连接（启用手机麦克风对讲）</button>
            </div>
          ` : ''}
        </section>

        <section class="card ${inCall ? 'hero-card' : ''}" id="vc-live-banner">
          <div class="row-between" style="margin-bottom:8px;">
            <div>
              <div style="font-size:17px;font-weight:800;" id="vc-call-title">${inCall ? (esc(v.remote_number || '未知号码') + (v.call_rat ? ' · ' + esc(v.call_rat) : '')) : '拨号盘与实时通话'}</div>
              <div class="muted" id="vc-call-sub">${inCall
                ? (esc(callStateLabel(cst, vmAct)) + (cst === 'active' ? (' · ' + fmtCallDur(v.call_duration)) : ''))
                : (v.own_number ? ('本机号码：' + esc(v.own_number)) : '支持网页直接通话、语音信箱答录、SIP 分机与小屏接听')}</div>
            </div>
            <div style="display:flex;gap:6px;flex-shrink:0;">
              <button class="icon-btn" id="vc-spk-test-btn">测试声音</button>
              <button class="icon-btn" id="vc-ws-aud-btn">${voiceAudio.active ? '关闭音频' : (secOk ? '开启网页麦' : '开启扬声器')}</button>
            </div>
          </div>

          ${!inCall && v.last_error ? `
            <div style="margin-bottom:8px;padding:8px 11px;border-radius:10px;background:rgba(229,57,53,0.11);border:1px solid rgba(229,57,53,0.28);color:var(--c-err);font-size:12px;font-weight:600;">
              上次呼叫提示：${esc(v.last_error)}
            </div>
          ` : ''}

          ${inCall ? (vmAct ? `
            <div style="margin-bottom:10px;padding:10px 12px;border-radius:12px;background:rgba(124,58,237,0.11);border:1px solid rgba(124,58,237,0.30);">
              <div style="font-size:13px;font-weight:700;color:var(--c-purp);margin-bottom:6px;">语音信箱正在自动接听并录制对方留言...</div>
              <div class="grid-2">
                <button class="btn-call-green" id="vc-ans-btn">中途接起通话</button>
                <button class="btn-call-red" id="vc-hup-btn">结束留言并挂断</button>
              </div>
            </div>
          ` : (cst === 'incoming' ? `
            <div class="grid-2" style="margin-bottom:8px;">
              <button class="btn-call-green" id="vc-ans-btn">接听来电</button>
              <button class="btn-soft" id="vc-divert-vm-btn">转入语音信箱</button>
            </div>
            <div class="grid-2" style="margin-bottom:10px;">
              <button class="btn-soft" id="vc-vol-btn">音量 ${v.volume || 85}%</button>
              <button class="btn-call-red" id="vc-hup-btn">拒接来电</button>
            </div>
          ` : `
            <div class="grid-3" style="margin-bottom:10px;">
              <button class="btn-soft" id="vc-mute-btn">${v.muted ? '取消静音' : '静音麦克风'}</button>
              <button class="btn-soft" id="vc-vol-btn">音量 ${v.volume || 85}%</button>
              <button class="btn-call-red" id="vc-hup-btn">挂断</button>
            </div>
          `)) : ''}

          <div style="display:flex;gap:8px;margin-bottom:6px;">
            <input id="vc-dial-in" class="ios-input" type="tel" value="${esc(dialInput)}" placeholder="输入电话号码 (如 10086)" style="font-size:19px;font-weight:700;letter-spacing:0.5px;text-align:center;">
            <button class="btn-soft" id="vc-bksp-btn" style="flex-shrink:0;padding:10px 14px;">⌫</button>
          </div>

          <div class="dial-grid">
            ${keys.map(([d, sub]) => `
              <button class="dial-key" data-digit="${d}">
                <b>${d}</b>
                <small>${sub || '&nbsp;'}</small>
              </button>
            `).join('')}
          </div>

          ${!inCall ? `
            <div class="grid-2">
              <button class="btn-call-green full" id="vc-dial-web-btn">${secOk ? '网页语音呼叫' : '发起呼叫 (扬声器收听)'}</button>
              <button class="btn-soft full" id="vc-dial-sip-btn">仅呼叫 (SIP 话机)</button>
            </div>
          ` : ''}
        </section>

        <section class="card">
          <div class="row-between" style="margin-bottom:8px;">
            <div style="display:flex;align-items:center;gap:6px;flex-wrap:wrap;">
              <h3 class="sec-title" style="margin:0;">网页语音信箱 (无人接听自动答录)</h3>
              ${vmUnreadBadge > 0
                ? `<span class="badge b-red">${vmUnreadBadge} 条未读</span>`
                : `<span class="badge ${v.vm_enabled ? 'b-green' : 'b-gray'}">${v.vm_enabled ? '自动答录已开启' : '未开启'}</span>`}
            </div>
            <label class="ios-switch">
              <input type="checkbox" id="vc-vm-en" ${v.vm_enabled ? 'checked' : ''}>
              <span class="ios-slider"></span>
            </label>
          </div>
          <div class="muted" style="margin-bottom:10px;">
            来电超时未接（或点击「转入语音信箱」）时自动接起、播放提示音并在本地录制留言（最长 120 秒，最多保留 30 条）；正常接听或主动拨出的通话不会录音。
          </div>
          <div class="grid-2" style="margin-bottom:8px;">
            <div>
              <div class="mini-lbl" style="margin-bottom:4px;">无人接听转信箱时间</div>
              <select id="vc-vm-ring" class="ios-input" style="font-size:13.5px;">
                <option value="0" ${ringSec === 0 ? 'selected' : ''}>0 秒 (免打扰立即转信箱)</option>
                <option value="15" ${ringSec === 15 ? 'selected' : ''}>响铃 15 秒后转入</option>
                <option value="20" ${ringSec === 20 ? 'selected' : ''}>响铃 20 秒后转入 (推荐)</option>
                <option value="30" ${ringSec === 30 ? 'selected' : ''}>响铃 30 秒后转入</option>
                <option value="45" ${ringSec === 45 ? 'selected' : ''}>响铃 45 秒后转入</option>
              </select>
            </div>
            <div>
              <div class="mini-lbl" style="margin-bottom:4px;">运营商语音信箱号 (选填)</div>
              <div style="display:flex;gap:6px;">
                <input id="vc-vm-cnum" class="ios-input" placeholder="如 10086 / 10016" value="${esc(v.vm_carrier_num || '')}" style="font-size:13.5px;">
                <button class="btn-soft" id="vc-vm-cdial" style="flex-shrink:0;padding:8px 10px;">拨打</button>
              </div>
            </div>
          </div>
          <div class="row-between" style="margin-bottom:10px;">
            <span>收到新语音留言实时推送通知</span>
            <label class="ios-switch"><input type="checkbox" id="vc-bark-vm" ${v.bark_voicemail !== false ? 'checked' : ''}><span class="ios-slider"></span></label>
          </div>
          <button class="btn-primary full" id="vc-save-vm-btn" style="margin-bottom:14px;">保存语音信箱设置</button>

          <div class="row-between" style="padding-top:10px;border-top:1px solid rgba(148,163,184,0.14);margin-bottom:8px;">
            <b style="font-size:14px;">留言收件箱 (${vms.length})</b>
            <div style="display:flex;gap:6px;">
              ${vmUnreadBadge > 0 ? `<button class="icon-btn" id="vc-vm-readall">全部已读</button>` : ''}
              ${vms.length > 0 ? `<button class="icon-btn" id="vc-vm-clear">清空留言</button>` : ''}
            </div>
          </div>
          ${vms.length === 0
            ? `<div class="muted" style="text-align:center;padding:12px 0;">暂无语音留言</div>`
            : vms.map(m => {
                const isUnread = (m.unread != null) ? !!m.unread : !m.read;
                const wavUrl = `${API}?action=voicemail_wav&id=${encodeURIComponent(m.id)}&token=${encodeURIComponent(token)}`;
                const dlUrl = `${wavUrl}&dl=1`;
                return `
                  <div class="vm-card-el" data-vmid="${esc(m.id)}" style="padding:10px 12px;margin-bottom:8px;border-radius:13px;background:var(--card-sub);border:1px solid ${isUnread ? 'rgba(229,57,53,0.38)' : 'var(--border)'};">
                    <div class="row-between" style="gap:8px;flex-wrap:wrap;">
                      <div>
                        <div style="display:flex;align-items:center;gap:6px;flex-wrap:wrap;">
                          <span class="badge ${isUnread ? 'b-red' : 'b-gray'} vm-badge-el" data-vmid="${esc(m.id)}">${isUnread ? '新留言' : '已读'}</span>
                          <b style="font-size:14.5px;">${esc(m.number || '未知号码')}</b>
                          ${m.rat ? `<span class="badge b-blue">${esc(m.rat)}</span>` : ''}
                        </div>
                        <div class="muted" style="font-size:11.5px;margin-top:3px;">${esc(m.time || '')} · 时长 ${fmtCallDur(m.duration_sec || 0)}</div>
                      </div>
                      <div style="display:flex;gap:6px;align-items:center;">
                        <button class="icon-btn vc-redial-btn" data-num="${esc(m.number || '')}">回拨</button>
                        <a class="icon-btn" href="${dlUrl}" download style="text-decoration:none;">下载</a>
                        <button class="icon-btn vc-vm-del-btn" data-vmid="${esc(m.id)}" style="color:var(--c-err);border-color:rgba(229,57,53,0.28);background:rgba(229,57,53,0.09);">删除</button>
                      </div>
                    </div>
                    <audio class="vm-audio-el" data-vmid="${esc(m.id)}" data-unread="${isUnread ? '1' : '0'}" controls preload="metadata" src="${wavUrl}" style="width:100%;height:36px;margin-top:8px;"></audio>
                  </div>
                `;
              }).join('')}
        </section>

        <section class="card">
          <div class="row-between" style="margin-bottom:10px;">
            <h3 class="sec-title" style="margin:0;">SIP 标准分机服务 & 来电推送</h3>
            <label class="ios-switch">
              <input type="checkbox" id="vc-sip-en" ${v.sip_enabled ? 'checked' : ''}>
              <span class="ios-slider"></span>
            </label>
          </div>
          <div class="muted" style="margin-bottom:10px;">
            手机安装 <b>Linphone / Groundwire / Zoiper</b> 或电脑 <b>MicroSIP</b> 注册下方分机，即可在局域网或异地组网内像原生电话一样收发来电。
          </div>
          <div class="grid-2" style="margin-bottom:8px;">
            <div>
              <div class="mini-lbl" style="margin-bottom:4px;">SIP 服务器 : 端口</div>
              <input id="vc-sip-srv" class="ios-input" readonly value="${esc(host + ':' + (v.sip_port || 5060))}" style="font-family:monospace;font-size:13.5px;">
            </div>
            <div>
              <div class="mini-lbl" style="margin-bottom:4px;">分机账号 (Username)</div>
              <input id="vc-sip-user" class="ios-input" value="${esc(v.sip_user || '1001')}" style="font-family:monospace;font-size:13.5px;">
            </div>
          </div>
          <div style="margin-bottom:10px;">
            <div class="mini-lbl" style="margin-bottom:4px;">分机密码 (Digest Password)</div>
            <div style="display:flex;gap:6px;">
              <input id="vc-sip-pass" class="ios-input" type="${showSipPass ? 'text' : 'password'}" value="${esc(v.sip_pass || '')}" style="font-family:monospace;font-size:13.5px;">
              <button class="btn-soft" id="vc-pass-eye" style="flex-shrink:0;padding:8px 11px;">${showSipPass ? '隐藏' : '显示'}</button>
              <button class="btn-soft" id="vc-pass-copy" style="flex-shrink:0;padding:8px 11px;">复制</button>
            </div>
          </div>
          <div class="row-between" style="margin-bottom:8px;">
            <span>局域网免密直连 (调试/内网软电话)</span>
            <label class="ios-switch"><input type="checkbox" id="vc-lan-trust" ${v.sip_lan_trust ? 'checked' : ''}><span class="ios-slider"></span></label>
          </div>
          <div class="row-between" style="margin-bottom:8px;">
            <span>来电振铃实时推送通知</span>
            <label class="ios-switch"><input type="checkbox" id="vc-bark-in" ${v.bark_incoming ? 'checked' : ''}><span class="ios-slider"></span></label>
          </div>
          <div class="row-between" style="margin-bottom:12px;">
            <span>未接来电实时推送通知</span>
            <label class="ios-switch"><input type="checkbox" id="vc-bark-miss" ${v.bark_missed ? 'checked' : ''}><span class="ios-slider"></span></label>
          </div>
          <button class="btn-primary full" id="vc-save-cfg-btn">保存 SIP 与通话通知设置</button>
        </section>

        <section class="card">
          <div class="row-between" style="margin-bottom:10px;">
            <h3 class="sec-title" style="margin:0;">最近通话记录 (${hist.length})</h3>
            ${hist.length ? `<button class="icon-btn" id="vc-clr-hist">清空记录</button>` : ''}
          </div>
          ${hist.length === 0
            ? `<div class="muted" style="text-align:center;padding:12px 0;">暂无通话记录</div>`
            : hist.slice(0, 25).map(h => `
                <div class="row-between" style="padding:9px 0;border-bottom:1px solid rgba(148,163,184,0.1);">
                  <div>
                    <div style="display:flex;align-items:center;gap:6px;">
                      <span class="badge ${h.voicemail ? 'b-purp' : (h.missed ? 'b-red' : (h.dir === 'in' ? 'b-green' : 'b-blue'))}">${h.voicemail ? '留言' : (h.missed ? '未接' : (h.dir === 'in' ? '呼入' : '呼出'))}</span>
                      <b>${esc(h.number)}</b>
                      ${h.rat ? `<span class="muted" style="font-size:11px;">${esc(h.rat)}</span>` : ''}
                    </div>
                    <div class="muted" style="font-size:11.5px;margin-top:2px;">${esc(h.time || '')}${h.duration_sec > 0 ? (' · 通话 ' + fmtCallDur(h.duration_sec)) : ''}</div>
                  </div>
                  <button class="icon-btn vc-redial-btn" data-num="${esc(h.number)}">回拨</button>
                </div>
              `).join('')}
        </section>
      `;

      const goHttps = document.getElementById('vc-go-https');
      if (goHttps) goHttps.onclick = () => {
        location.href = 'https://' + location.hostname + location.pathname + location.search + location.hash;
      };

      const dialEl = document.getElementById('vc-dial-in');
      if (dialEl) dialEl.oninput = () => { dialInput = dialEl.value; };
      const bksp = document.getElementById('vc-bksp-btn');
      if (bksp) bksp.onclick = () => {
        dialInput = dialInput.slice(0, -1);
        if (dialEl) dialEl.value = dialInput;
      };
      document.querySelectorAll('.dial-key').forEach(k => {
        k.onclick = async () => {
          const d = k.dataset.digit;
          dialInput += d;
          if (dialEl) dialEl.value = dialInput;
          if (inCall && !vmAct) await api('voice_dtmf', { digit: d });
        };
      });

      const doDial = async (withWebMic, overrideNum) => {
        const num = (overrideNum != null ? overrideNum : (dialInput || (dialEl && dialEl.value) || '')).trim();
        if (!num) return toast('请先输入电话号码', true);
        if (!v.enabled) return toast('请先打开上方语音总开关', true);
        voiceAudio.dialGuardUntil = Date.now() + 10000;
        if (withWebMic) {
          const micOk = await startWebVoiceAudio();
          if (!micOk) {
            voiceAudio.dialGuardUntil = 0;
            return;
          }
        }
        toast('正在呼叫 ' + num + '...');
        const r = await api('voice_dial', { number: num });
        if (!r || !r.ok) {
          voiceAudio.dialGuardUntil = 0;
          if (withWebMic) stopWebVoiceAudio(true);
          toast((r && (r.last_error || r.error)) || '呼叫失败', true);
          await loadHubData();
        } else {
          applyFreshVoiceData(r);
          voiceAudio.dialGuardUntil = Date.now() + 10000;
          if (voiceAudio.ctx && voiceAudio.ctx.state !== 'running' && voiceAudio.ctx.resume) {
            try { voiceAudio.ctx.resume().catch(() => {}); } catch (e) {}
          }
          await loadHubData();
          pollStatus(false);
        }
      };

      const dwBtn = document.getElementById('vc-dial-web-btn');
      if (dwBtn) dwBtn.onclick = () => doDial(true);
      const dsBtn = document.getElementById('vc-dial-sip-btn');
      if (dsBtn) dsBtn.onclick = () => doDial(false);

      const spkTestBtn = document.getElementById('vc-spk-test-btn');
      if (spkTestBtn) spkTestBtn.onclick = () => playAppSpeakerTestTone();
      const wsAudBtn = document.getElementById('vc-ws-aud-btn');
      if (wsAudBtn) wsAudBtn.onclick = () => {
        if (voiceAudio.active) stopWebVoiceAudio(false);
        else startWebVoiceAudio();
      };

      const ansBtn = document.getElementById('vc-ans-btn');
      if (ansBtn) ansBtn.onclick = async () => {
        voiceAudio.dialGuardUntil = Date.now() + 10000;
        await startWebVoiceAudio();
        voiceAudio.dialGuardUntil = Date.now() + 10000;
        const r = await api('voice_answer', {});
        applyFreshVoiceData(r);
        await loadHubData();
      };
      const divVmBtn = document.getElementById('vc-divert-vm-btn');
      if (divVmBtn) divVmBtn.onclick = async () => {
        const r = await api('voice_divert_vm', {});
        applyFreshVoiceData(r);
        toast('已将来电转入语音信箱自动答录');
        await loadHubData();
      };
      const hupBtn = document.getElementById('vc-hup-btn');
      if (hupBtn) hupBtn.onclick = async () => {
        const r = await api('voice_hangup', {});
        applyFreshVoiceData(r);
        stopWebVoiceAudio(true);
        setTimeout(() => {
          if (curTab === 'hub' && hubSub === 'voice') loadHubData();
        }, 400);
      };
      const muteBtn = document.getElementById('vc-mute-btn');
      if (muteBtn) muteBtn.onclick = async () => {
        const r = await api('voice_mute', { muted: !v.muted });
        applyFreshVoiceData(r);
        await loadHubData();
      };
      const volBtn = document.getElementById('vc-vol-btn');
      if (volBtn) volBtn.onclick = async () => {
        const nextVol = (v.volume >= 100) ? 50 : Math.min(100, (v.volume || 85) + 15);
        const r = await api('voice_volume', { volume: nextVol });
        applyFreshVoiceData(r);
        await loadHubData();
      };

      document.getElementById('vc-master-sw').onchange = async (ev) => {
        const en = ev.target.checked;
        toast(en ? '正在启用 VoNR/VoLTE 语音与 DSP 引擎 (首次切换约需 5-10 秒)...' : '正在关闭语音总开关并恢复纯数据模式...');
        const r = await api('voice_set', { enabled: en }).catch(() => ({ ok: false }));
        if (r && r.ok) {
          applyFreshVoiceData(r);
          await pollStatus(false);
          if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub();
          toast(en ? '语音通话模块已开启' : '已切换为纯流量/仅短信模式');
        } else {
          ev.target.checked = !en;
          toast((r && r.error) || '切换语音总开关失败', true);
        }
      };

      const saveVmCfg = async (showMsg) => {
        const r = await api('voice_set', {
          vm_enabled: document.getElementById('vc-vm-en').checked,
          vm_ring_sec: Number(document.getElementById('vc-vm-ring').value),
          vm_carrier_num: document.getElementById('vc-vm-cnum').value.trim(),
          bark_voicemail: document.getElementById('vc-bark-vm').checked
        });
        if (r && r.ok) {
          applyFreshVoiceData(r);
          if (showMsg) toast('语音信箱设置已保存');
          if (!isVmAudioPlaying()) renderHub();
        } else if (showMsg) {
          toast('保存语音信箱设置失败', true);
        }
      };
      document.getElementById('vc-vm-en').onchange = () => saveVmCfg(true);
      document.getElementById('vc-save-vm-btn').onclick = () => saveVmCfg(true);
      const vmCdial = document.getElementById('vc-vm-cdial');
      if (vmCdial) vmCdial.onclick = () => {
        const cnum = document.getElementById('vc-vm-cnum').value.trim();
        if (!cnum) return toast('请先填写运营商语音信箱号码', true);
        dialInput = cnum;
        doDial(true, cnum);
      };

      const vmReadAll = document.getElementById('vc-vm-readall');
      if (vmReadAll) vmReadAll.onclick = async () => {
        vmReadOptimisticUntil = Date.now() + 5000;
        const r = await api('voice_vm_read', { id: 'all' });
        if (r && r.ok) applyFreshVoiceData(r);
        lastVmUnread = 0;
        updateHubBadgesLive();
        if (isVmAudioPlaying()) {
          document.querySelectorAll('.vm-audio-el').forEach(a => { a.dataset.unread = '0'; });
          document.querySelectorAll('.vm-card-el').forEach(c => { c.style.borderColor = 'rgba(148,163,184,0.14)'; });
          document.querySelectorAll('.vm-badge-el').forEach(b => {
            b.className = 'badge b-gray vm-badge-el';
            b.textContent = '已读';
          });
          vmReadAll.remove();
        }
        await pollStatus(false);
        if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub();
      };
      const vmClear = document.getElementById('vc-vm-clear');
      if (vmClear) vmClear.onclick = async () => {
        vmReadOptimisticUntil = Date.now() + 5000;
        const r = await api('voice_vm_delete', { id: 'all' });
        if (r && r.ok) applyFreshVoiceData(r);
        lastVmUnread = 0;
        updateHubBadgesLive();
        toast('已清空全部语音留言');
        await pollStatus(false);
        if (curTab === 'hub' && hubSub === 'voice') renderHub();
      };
      document.querySelectorAll('.vc-vm-del-btn').forEach(btn => {
        btn.onclick = async () => {
          vmReadOptimisticUntil = Date.now() + 5000;
          const r = await api('voice_vm_delete', { id: btn.dataset.vmid });
          if (r && r.ok) {
            applyFreshVoiceData(r);
            lastVmUnread = Number(r.vm_unread || 0);
          }
          updateHubBadgesLive();
          toast('已删除该条留言');
          await pollStatus(false);
          if (curTab === 'hub' && hubSub === 'voice') renderHub();
        };
      });
      document.querySelectorAll('.vm-audio-el').forEach(aud => {
        aud.addEventListener('play', async () => {
          document.querySelectorAll('.vm-audio-el').forEach(other => {
            if (other !== aud && !other.paused) other.pause();
          });
          if (aud.dataset.unread === '1') {
            aud.dataset.unread = '0';
            const id = aud.dataset.vmid;
            const selId = CSS.escape ? CSS.escape(id) : id;
            const card = aud.closest('.vm-card-el') || document.querySelector(`.vm-card-el[data-vmid="${selId}"]`);
            if (card) card.style.borderColor = 'rgba(148,163,184,0.14)';
            const b = document.querySelector(`.vm-badge-el[data-vmid="${selId}"]`);
            if (b) {
              b.className = 'badge b-gray vm-badge-el';
              b.textContent = '已读';
            }
            const markItemRead = (arr) => {
              if (!Array.isArray(arr)) return;
              for (let i = 0; i < arr.length; i++) {
                if (arr[i] && arr[i].id === id) {
                  arr[i].read = true;
                  if ('unread' in arr[i]) arr[i].unread = false;
                }
              }
            };
            if (voiceData) markItemRead(voiceData.voicemails);
            if (state && state.voice) markItemRead(state.voice.voicemails);
            const nextUnread = Math.max(0, Number(getMergedVoice().vm_unread || 1) - 1);
            if (voiceData) voiceData.vm_unread = nextUnread;
            if (state && state.voice) state.voice.vm_unread = nextUnread;
            voiceDataTs = Date.now();
            vmReadOptimisticUntil = voiceDataTs + 5000;
            lastVmUnread = nextUnread;
            if (nextUnread === 0) {
              const raBtn = document.getElementById('vc-vm-readall');
              if (raBtn) raBtn.remove();
            }
            updateHubBadgesLive();
            const r = await api('voice_vm_read', { id }).catch(() => null);
            if (r && r.ok) {
              vmReadOptimisticUntil = Date.now() + 5000;
              applyFreshVoiceData(r);
              lastVmUnread = Number(r.vm_unread || 0);
              if (lastVmUnread === 0) {
                const raBtn = document.getElementById('vc-vm-readall');
                if (raBtn) raBtn.remove();
              }
              updateHubBadgesLive();
            }
          }
        });
      });

      const passEyeBtn = document.getElementById('vc-pass-eye');
      if (passEyeBtn) {
        passEyeBtn.onclick = () => {
          showSipPass = !showSipPass;
          const passEl = document.getElementById('vc-sip-pass');
          if (passEl) passEl.type = showSipPass ? 'text' : 'password';
          passEyeBtn.textContent = showSipPass ? '隐藏' : '显示';
        };
      }
      document.getElementById('vc-pass-copy').onclick = async () => {
        const passEl = document.getElementById('vc-sip-pass');
        const livePass = (passEl && passEl.value) ? passEl.value : (v.sip_pass || '');
        const ok = await copyText(livePass);
        toast(ok ? '已复制 SIP 分机密码' : '复制失败，请长按手动复制', !ok);
      };
      document.getElementById('vc-save-cfg-btn').onclick = async () => {
        const r = await api('voice_set', {
          enabled: document.getElementById('vc-master-sw').checked,
          sip_enabled: document.getElementById('vc-sip-en').checked,
          sip_user: document.getElementById('vc-sip-user').value.trim() || '1001',
          sip_pass: document.getElementById('vc-sip-pass').value.trim(),
          sip_lan_trust: document.getElementById('vc-lan-trust').checked,
          bark_incoming: document.getElementById('vc-bark-in').checked,
          bark_missed: document.getElementById('vc-bark-miss').checked
        });
        if (r && r.ok) {
          applyFreshVoiceData(r);
          toast('SIP 分机与通话推送设置已保存');
          if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub();
        } else {
          toast('保存设置失败', true);
        }
      };

      const clrBtn = document.getElementById('vc-clr-hist');
      if (clrBtn) clrBtn.onclick = async () => {
        const r = await api('voice_clear_history', {});
        if (r && r.ok !== false) applyFreshVoiceData(r);
        toast('通话记录已清空');
        if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub();
      };
      document.querySelectorAll('.vc-redial-btn').forEach(b => {
        b.onclick = () => {
          dialInput = b.dataset.num || '';
          renderHub();
          main.scrollTo({ top: 0, behavior: 'smooth' });
        };
      });
    } else {
      const msgs = (smsData && smsData.messages) || [];
      const unreadCnt = msgs.filter(m => !m.read).length;
      const getMsgKey = (m) => m.key || (m.time ? `sms:${m.id || '0'}:${m.time}` : `sms:${m.id || '0'}`);
      const fmtShortSmsTime = (raw) => {
        if (!raw) return '';
        const s = String(raw).trim();
        if (s.length >= 16 && s[4] === '-') return s.slice(5, 16);
        return s;
      };
      const flatSmsPreview = (raw) => String(raw || '(空短信)').replace(/[\r\n\t]+/g, ' ').replace(/\s{2,}/g, ' ').trim();

      const applySmsReadResp = (r, msgToast) => {
        if (r && Array.isArray(r.messages)) {
          smsData = r;
          if (state) state.sms_unread = Number(r.unread_count || 0);
          lastPolledSmsUnread = Number(r.unread_count || 0);
          updateHubBadgesLive();
          renderHub();
        } else {
          loadHubData();
        }
        if (msgToast) toast(msgToast);
      };

      const selMsg = smsSelKey ? msgs.find(m => getMsgKey(m) === smsSelKey) : null;
      if (smsSelKey && !selMsg && smsData) {
        smsSelKey = null;
      }

      if (selMsg) {
        // ---------- SMS DETAIL + REPLY VIEW ----------
        const m = selMsg;
        const unread = !m.read;
        const mkey = getMsgKey(m);
        const sdr = m.sender || '';
        const draftKey = sdr || mkey;
        const savedReply = smsReplyDrafts[draftKey] || '';
        const savedReplyTo = (smsReplyDrafts['__to__:' + draftKey] != null) ? smsReplyDrafts['__to__:' + draftKey] : sdr;

        main.innerHTML = seg + `
          <section class="card" style="padding:13px 15px;">
            <div class="row-between" style="flex-wrap:wrap;gap:8px;">
              <button class="btn-soft" id="sms-back-btn" style="padding:6px 12px;font-size:12.5px;">‹ 返回列表</button>
              <div style="display:flex;gap:7px;align-items:center;">
                <button class="icon-btn" id="sms-detail-toggle-read">${unread ? '标为已读' : '标为未读'}</button>
                <button class="btn-danger" id="sms-detail-del" style="padding:5px 11px;font-size:12px;">删除</button>
              </div>
            </div>
          </section>

          <section class="card" style="${unread ? 'border-left:3.5px solid var(--accent);' : ''}">
            <div class="row-between" style="align-items:flex-start;margin-bottom:10px;gap:8px;">
              <div style="min-width:0;">
                <div style="display:flex;align-items:center;gap:7px;flex-wrap:wrap;">
                  <b style="font-size:16px;word-break:break-all;">${esc(sdr || '未知号码')}</b>
                  <span style="padding:2px 8px;border-radius:999px;font-size:11px;font-weight:700;${unread ? 'background:var(--accent);color:#fff;' : 'background:var(--card-sub);color:var(--sub);border:1px solid var(--border);'}">${unread ? '未读' : '已读'}</span>
                </div>
                <div class="muted" style="margin-top:3px;font-size:12px;">${esc(m.time || '--')}</div>
              </div>
              <button class="icon-btn" id="sms-copy-full-btn" style="flex-shrink:0;">复制全文</button>
            </div>

            ${m.code ? `
              <div style="margin-bottom:11px;">
                <button class="sms-otp-pill" id="sms-detail-copy-code" data-code="${esc(m.code)}">
                  <span>验证码 ${esc(m.code)}</span>
                  <span style="opacity:0.75;font-weight:600;">· 点击复制</span>
                </button>
              </div>
            ` : ''}

            <div style="padding-top:10px;border-top:1px solid var(--divider);font-size:14.5px;line-height:1.65;white-space:pre-wrap;word-break:break-word;color:var(--txt);">${esc(m.text || '(空短信)')}</div>
          </section>

          <section class="card">
            <div class="row-between" style="margin-bottom:9px;">
              <h3 class="sec-title" style="margin:0;">回复短信</h3>
              <span class="muted" id="sms-reply-cnt" style="margin:0;font-size:11.5px;">${savedReply.length > 0 ? `已输入 ${savedReply.length} 字` : '支持中文与长短信自动分段'}</span>
            </div>
            <div style="display:flex;align-items:center;gap:8px;margin-bottom:8px;">
              <span class="muted" style="margin:0;white-space:nowrap;font-size:12.5px;">收件人</span>
              <input id="sms-reply-to" class="ios-input" style="padding:8px 11px;font-size:15px;" value="${esc(savedReplyTo)}" placeholder="收件号码">
            </div>
            <textarea id="sms-reply-txt" class="ios-input sms-textarea" rows="3" placeholder="输入回复给 ${esc(sdr || '对方')} 的内容...">${esc(savedReply)}</textarea>
            <div style="display:flex;justify-content:flex-end;margin-top:10px;">
              <button class="btn-primary full" id="sms-reply-send-btn">发送回复</button>
            </div>
          </section>
        `;

        document.getElementById('sms-back-btn').onclick = () => {
          smsSelKey = null;
          renderHub();
          main.scrollTop = smsListScrollTop || 0;
        };
        document.getElementById('sms-detail-toggle-read').onclick = async () => {
          const r = await api(unread ? 'sms_read' : 'sms_unread', { target: mkey });
          applySmsReadResp(r, unread ? '已标为已读' : '已标为未读');
        };
        document.getElementById('sms-detail-del').onclick = async () => {
          const ids = (m.ids || [m.id]).join(',');
          smsSelKey = null;
          await api('sms_delete', { ids });
          toast('短信已删除');
          loadHubData();
        };
        document.getElementById('sms-copy-full-btn').onclick = async () => {
          const ok = await copyText(m.text || '');
          toast(ok ? '已复制短信全文' : '复制失败，请长按手动复制', !ok);
        };
        const otpBtn = document.getElementById('sms-detail-copy-code');
        if (otpBtn) {
          otpBtn.onclick = async () => {
            const ok = await copyText(otpBtn.dataset.code || '');
            toast(ok ? ('已复制验证码 ' + otpBtn.dataset.code) : '复制失败，请长按手动复制', !ok);
          };
        }
        const replyToEl = document.getElementById('sms-reply-to');
        const replyTxtEl = document.getElementById('sms-reply-txt');
        const replyCntEl = document.getElementById('sms-reply-cnt');
        replyToEl.oninput = () => {
          smsReplyDrafts['__to__:' + draftKey] = replyToEl.value;
        };
        replyTxtEl.oninput = () => {
          smsReplyDrafts[draftKey] = replyTxtEl.value;
          const n = replyTxtEl.value.length;
          replyCntEl.textContent = n > 0 ? `已输入 ${n} 字` : '支持中文与长短信自动分段';
        };
        document.getElementById('sms-reply-send-btn').onclick = async () => {
          const number = replyToEl.value.trim();
          const text = replyTxtEl.value.trim();
          if (!number || !text) return toast('请输入收件号码和回复内容');
          const btn = document.getElementById('sms-reply-send-btn');
          btn.disabled = true;
          btn.textContent = '正在发送...';
          const r = await api('sms_send', { number, text });
          btn.disabled = false;
          btn.textContent = '发送回复';
          if (r && r.ok) {
            delete smsReplyDrafts[draftKey];
            replyTxtEl.value = '';
            replyCntEl.textContent = '支持中文与长短信自动分段';
            toast('回复已发送至 ' + number);
          } else {
            toast((r && r.error) ? r.error : '发送失败', true);
          }
        };
      } else {
        // ---------- COMPACT SMS INBOX LIST VIEW ----------
        const bcfg = (barkData && barkData.config) || {};
        const bChs = Array.isArray(barkData && barkData.active_channels) ? barkData.active_channels : [];
        const bLbl = (barkData && barkData.channel_label) || (state && state.bark_channels) || '未配置';
        const pushActive = !!(bcfg.enabled && bChs.length > 0);
        if (!smsPushTab) {
          if (bcfg.wecom_enabled && bcfg.wecom_webhook) smsPushTab = 'wecom';
          else if (bcfg.tg_enabled && bcfg.tg_bot_token) smsPushTab = 'tg';
          else if (bcfg.email_enabled && bcfg.email_to) smsPushTab = 'email';
          else if (bcfg.webhook_enabled && bcfg.webhook_url) smsPushTab = 'webhook';
          else if (bcfg.device_key) smsPushTab = 'bark';
          else smsPushTab = 'wecom';
        }

        main.innerHTML = seg + `
          <section class="card" style="padding:13px 15px;">
            <div class="row-between" style="flex-wrap:wrap;gap:8px;">
              <div style="display:flex;align-items:center;gap:8px;flex-wrap:wrap;">
                <h3 class="sec-title" style="margin:0;">短信收件箱</h3>
                <span class="badge ${unreadCnt > 0 ? 'b-red' : 'b-green'}" style="${unreadCnt > 0 ? 'background:#ef4444;color:#fff;' : ''}">${unreadCnt > 0 ? `${unreadCnt} 条未读` : (msgs.length > 0 ? `共 ${msgs.length} 条` : '0 条')}</span>
              </div>
              <div style="display:flex;gap:6px;align-items:center;flex-wrap:wrap;">
                <button class="icon-btn" id="sms-compose-toggle">${smsComposeOpen ? '收起发信' : '写短信'}</button>
                <button class="icon-btn" id="sms-pushcfg-toggle" style="${pushActive ? 'border-color:rgba(22,163,74,0.34);color:var(--c-ok);background:rgba(22,163,74,0.11);' : ''}">${smsPushCfgOpen ? '收起推送' : (pushActive ? `推送·${esc(bLbl)}` : '消息推送')}</button>
                ${unreadCnt > 0 ? `<button class="icon-btn" id="sms-readall-btn" style="background:rgba(22,163,74,0.13);border-color:rgba(22,163,74,0.32);color:var(--c-ok);">一键全读</button>` : ''}
                <button class="btn-soft" id="sms-reload-btn" style="padding:5px 11px;font-size:12px;">刷新</button>
              </div>
            </div>

            ${smsComposeOpen ? `
              <div style="margin-top:12px;padding-top:12px;border-top:1px solid var(--divider);">
                <input id="sms-to" class="ios-input" style="margin-bottom:8px;padding:9px 12px;" value="${esc(smsDraftTo)}" placeholder="收件人号码（如 10086）">
                <textarea id="sms-txt" class="ios-input sms-textarea" rows="3" placeholder="输入短信内容（支持中文与长短信）">${esc(smsDraftBody)}</textarea>
                <div style="display:flex;justify-content:flex-end;margin-top:8px;">
                  <button class="btn-primary full" id="sms-send-btn">发送短信</button>
                </div>
              </div>
            ` : ''}

            ${smsPushCfgOpen ? `
              <div style="margin-top:12px;padding-top:12px;border-top:1px solid var(--divider);">
                <div class="row-between" style="margin-bottom:10px;">
                  <div>
                    <b style="font-size:14px;">多通道消息推送</b>
                    <div class="muted" style="font-size:11.5px;">支持企业微信、TG、SMTP 邮件、Webhook 与 Bark</div>
                  </div>
                  <label class="ios-switch"><input type="checkbox" id="mp-en" ${bcfg.enabled ? 'checked' : ''}><span class="ios-slider"></span></label>
                </div>
                <div class="seg-bar" style="margin-bottom:10px;">
                  ${[['wecom','企微'],['tg','TG'],['email','邮件'],['webhook','Webhook'],['bark','Bark']].map(([k, l]) =>
                    `<button class="seg-btn ${smsPushTab === k ? 'active' : ''} mp-tab-btn" data-ptab="${k}">${l}</button>`
                  ).join('')}
                </div>

                <div style="display:${smsPushTab === 'wecom' ? 'block' : 'none'};margin-bottom:10px;">
                  <div class="row-between" style="margin-bottom:6px;font-size:13px;">
                    <span>启用企业微信机器人</span>
                    <label class="ios-switch"><input type="checkbox" id="mp-wecom-en" ${bcfg.wecom_enabled ? 'checked' : ''}><span class="ios-slider"></span></label>
                  </div>
                  <input id="mp-wecom-url" class="ios-input" style="font-family:monospace;font-size:12.5px;" value="${esc(bcfg.wecom_webhook || '')}" placeholder="粘贴企微机器人 Webhook 链接、Key 或 curl 命令">
                </div>

                <div style="display:${smsPushTab === 'tg' ? 'block' : 'none'};margin-bottom:10px;">
                  <div class="row-between" style="margin-bottom:6px;font-size:13px;">
                    <span>启用 Telegram 机器人</span>
                    <label class="ios-switch"><input type="checkbox" id="mp-tg-en" ${bcfg.tg_enabled ? 'checked' : ''}><span class="ios-slider"></span></label>
                  </div>
                  <input id="mp-tg-token" class="ios-input" style="font-family:monospace;font-size:12.5px;margin-bottom:6px;" value="${esc(bcfg.tg_bot_token || '')}" placeholder="Bot Token (如 123456:ABC...)">
                  <input id="mp-tg-chatid" class="ios-input" style="font-family:monospace;font-size:12.5px;margin-bottom:6px;" value="${esc(bcfg.tg_chat_id || '')}" placeholder="Chat ID (个人或群组 -100...)">
                  <input id="mp-tg-api" class="ios-input" style="font-family:monospace;font-size:12.5px;" value="${esc(bcfg.tg_api_base || 'https://api.telegram.org')}" placeholder="API 地址 (默认 https://api.telegram.org)">
                </div>

                <div style="display:${smsPushTab === 'email' ? 'block' : 'none'};margin-bottom:10px;">
                  <div class="row-between" style="margin-bottom:6px;font-size:13px;">
                    <span>启用 SMTP 邮件推送</span>
                    <label class="ios-switch"><input type="checkbox" id="mp-email-en" ${bcfg.email_enabled ? 'checked' : ''}><span class="ios-slider"></span></label>
                  </div>
                  <input id="mp-email-user" class="ios-input" style="font-family:monospace;font-size:12.5px;margin-bottom:6px;" value="${esc(bcfg.email_user || '')}" placeholder="发件邮箱账号 (如 xxx@qq.com / @163.com)">
                  <input id="mp-email-pass" type="password" class="ios-input" style="font-family:monospace;font-size:12.5px;margin-bottom:6px;" value="${esc(bcfg.email_pass || '')}" placeholder="SMTP 授权码 / 密码">
                  <input id="mp-email-to" class="ios-input" style="font-family:monospace;font-size:12.5px;margin-bottom:6px;" value="${esc(bcfg.email_to || '')}" placeholder="收件人邮箱 (多个以逗号分隔)">
                  <div style="display:flex;gap:6px;">
                    <input id="mp-email-host" class="ios-input" style="font-family:monospace;font-size:12px;flex:1;" value="${esc(bcfg.email_smtp_host || '')}" placeholder="SMTP 服务器 (留空自动识别)">
                    <input id="mp-email-port" type="number" class="ios-input" style="font-family:monospace;font-size:12px;width:72px;" value="${esc(String(bcfg.email_smtp_port || 465))}" placeholder="465">
                    <select id="mp-email-sec" class="ios-select" style="width:104px;padding:7px 8px;font-size:12px;">
                      <option value="ssl" ${(!bcfg.email_security || bcfg.email_security === 'ssl') ? 'selected' : ''}>SSL 465</option>
                      <option value="starttls" ${bcfg.email_security === 'starttls' ? 'selected' : ''}>STARTTLS</option>
                      <option value="none" ${bcfg.email_security === 'none' ? 'selected' : ''}>无加密</option>
                    </select>
                  </div>
                </div>

                <div style="display:${smsPushTab === 'webhook' ? 'block' : 'none'};margin-bottom:10px;">
                  <div class="row-between" style="margin-bottom:6px;font-size:13px;">
                    <span>启用自定义 curl / Webhook</span>
                    <label class="ios-switch"><input type="checkbox" id="mp-wh-en" ${bcfg.webhook_enabled ? 'checked' : ''}><span class="ios-slider"></span></label>
                  </div>
                  <input id="mp-wh-url" class="ios-input" style="font-family:monospace;font-size:12.5px;margin-bottom:6px;" value="${esc(bcfg.webhook_url || '')}" placeholder="请求 URL 或直接粘贴完整 curl 命令 (兼容钉钉/飞书等)">
                  <div style="display:flex;gap:6px;margin-bottom:6px;">
                    <select id="mp-wh-method" class="ios-select" style="width:92px;padding:7px 8px;">
                      <option value="POST" ${(!bcfg.webhook_method || bcfg.webhook_method === 'POST') ? 'selected' : ''}>POST</option>
                      <option value="GET" ${bcfg.webhook_method === 'GET' ? 'selected' : ''}>GET</option>
                    </select>
                    <input id="mp-wh-headers" class="ios-input" style="font-family:monospace;font-size:12px;flex:1;" value="${esc(bcfg.webhook_headers || '')}" placeholder="可选请求头 Authorization: Bearer ...">
                  </div>
                  <input id="mp-wh-body" class="ios-input" style="font-family:monospace;font-size:12px;" value="${esc(bcfg.webhook_body || '')}" placeholder="请求体模板 (留空自动适配；可用 {text} {title} {body} {code})">
                </div>

                <div style="display:${smsPushTab === 'bark' ? 'block' : 'none'};margin-bottom:10px;">
                  <div class="row-between" style="margin-bottom:6px;font-size:13px;">
                    <span>启用 iOS Bark</span>
                    <label class="ios-switch"><input type="checkbox" id="mp-bark-en" ${bcfg.bark_enabled !== false ? 'checked' : ''}><span class="ios-slider"></span></label>
                  </div>
                  <input id="mp-bark-key" class="ios-input" style="font-family:monospace;font-size:12.5px;margin-bottom:6px;" value="${esc(bcfg.device_key || '')}" placeholder="Bark Device Key 或完整链接">
                  <input id="mp-bark-server" class="ios-input" style="font-family:monospace;font-size:12.5px;" value="${esc(bcfg.server || 'https://api.day.app')}" placeholder="https://api.day.app">
                </div>

                <div class="row-between" style="margin-bottom:7px;font-size:12.5px;">
                  <span>短信转发成功后本机自动已读</span>
                  <label class="ios-switch"><input type="checkbox" id="mp-read-sms" ${bcfg.auto_read_sms ? 'checked' : ''}><span class="ios-slider"></span></label>
                </div>
                <div class="row-between" style="margin-bottom:10px;font-size:12.5px;">
                  <span>未接来电转发成功后不再提示未读</span>
                  <label class="ios-switch"><input type="checkbox" id="mp-read-mc" ${bcfg.auto_read_missed_call ? 'checked' : ''}><span class="ios-slider"></span></label>
                </div>
                <div class="grid-2">
                  <button class="btn-soft" id="mp-test-btn">发送测试通知</button>
                  <button class="btn-primary" id="mp-save-btn">保存推送配置</button>
                </div>
              </div>
            ` : ''}
          </section>

          ${msgs.length === 0 ? `<div class="card muted" style="text-align:center;padding:22px 16px;">收件箱暂无短信</div>` : `
            <div class="sms-compact-list">
              ${msgs.map(m => {
                const unread = !m.read;
                const mkey = getMsgKey(m);
                return `
                  <div class="sms-row-card ${unread ? 'unread' : ''}" data-key="${esc(mkey)}" data-unread="${unread ? '1' : '0'}">
                    <div class="sms-row-top">
                      <div class="sms-row-sender">
                        ${unread ? `<span class="sms-unread-dot"></span>` : ''}
                        <span class="sms-sender-txt">${esc(m.sender || '未知号码')}</span>
                      </div>
                      <div class="sms-row-meta">
                        <span class="sms-time-short">${esc(fmtShortSmsTime(m.time))}</span>
                        ${unread ? `<button class="sms-mark-btn sms-row-mark-read" data-key="${esc(mkey)}">标为已读</button>` : ''}
                        <span class="sms-chev">›</span>
                      </div>
                    </div>
                    <div class="sms-snip">${esc(flatSmsPreview(m.text))}</div>
                  </div>
                `;
              }).join('')}
            </div>
          `}
        `;

        document.getElementById('sms-compose-toggle').onclick = () => {
          smsComposeOpen = !smsComposeOpen;
          if (smsComposeOpen) smsPushCfgOpen = false;
          renderHub();
        };
        document.getElementById('sms-pushcfg-toggle').onclick = async () => {
          smsPushCfgOpen = !smsPushCfgOpen;
          if (smsPushCfgOpen) {
            smsComposeOpen = false;
            if (!barkData) barkData = await api('bark_status').catch(() => ({}));
          } else if (smsPendingReload) {
            smsPendingReload = false;
            await loadHubData();
            return;
          }
          renderHub();
        };
        if (smsPushCfgOpen) {
          const collectMp = () => {
            const g = (id) => document.getElementById(id);
            const wcUrl = ((g('mp-wecom-url') && g('mp-wecom-url').value) || '').trim();
            const tgTok = ((g('mp-tg-token') && g('mp-tg-token').value) || '').trim();
            const tgCid = ((g('mp-tg-chatid') && g('mp-tg-chatid').value) || '').trim();
            const whUrl = ((g('mp-wh-url') && g('mp-wh-url').value) || '').trim();
            const bkKey = ((g('mp-bark-key') && g('mp-bark-key').value) || '').trim();
            return {
              enabled: !!(g('mp-en') && g('mp-en').checked),
              wecom_enabled: !!(g('mp-wecom-en') && g('mp-wecom-en').checked),
              wecom_webhook: wcUrl,
              tg_enabled: !!(g('mp-tg-en') && g('mp-tg-en').checked),
              tg_bot_token: tgTok,
              tg_chat_id: tgCid,
              tg_api_base: ((g('mp-tg-api') && g('mp-tg-api').value) || 'https://api.telegram.org').trim(),
              email_enabled: !!(g('mp-email-en') && g('mp-email-en').checked),
              email_user: ((g('mp-email-user') && g('mp-email-user').value) || '').trim(),
              email_pass: ((g('mp-email-pass') && g('mp-email-pass').value) || '').trim(),
              email_to: ((g('mp-email-to') && g('mp-email-to').value) || '').trim(),
              email_smtp_host: ((g('mp-email-host') && g('mp-email-host').value) || '').trim(),
              email_smtp_port: parseInt((g('mp-email-port') && g('mp-email-port').value) || '465', 10) || 465,
              email_security: (g('mp-email-sec') && g('mp-email-sec').value) || 'ssl',
              webhook_enabled: !!(g('mp-wh-en') && g('mp-wh-en').checked),
              webhook_url: whUrl,
              webhook_method: (g('mp-wh-method') && g('mp-wh-method').value) || 'POST',
              webhook_headers: ((g('mp-wh-headers') && g('mp-wh-headers').value) || '').trim(),
              webhook_body: ((g('mp-wh-body') && g('mp-wh-body').value) || '').trim(),
              bark_enabled: !!(g('mp-bark-en') && g('mp-bark-en').checked),
              device_key: bkKey,
              server: ((g('mp-bark-server') && g('mp-bark-server').value) || 'https://api.day.app').trim(),
              auto_read_sms: !!(g('mp-read-sms') && g('mp-read-sms').checked),
              auto_read_missed_call: !!(g('mp-read-mc') && g('mp-read-mc').checked)
            };
          };
          const mpSecEl = document.getElementById('mp-email-sec');
          if (mpSecEl) {
            mpSecEl.onchange = () => {
              const pEl = document.getElementById('mp-email-port');
              if (pEl) {
                if (mpSecEl.value === 'ssl' && (pEl.value === '587' || pEl.value === '25')) pEl.value = '465';
                else if (mpSecEl.value === 'starttls' && (pEl.value === '465' || pEl.value === '25')) pEl.value = '587';
                else if (mpSecEl.value === 'none' && (pEl.value === '465' || pEl.value === '587')) pEl.value = '25';
              }
            };
          }
          document.querySelectorAll('.mp-tab-btn').forEach(tb => {
            tb.onclick = () => {
              if (!barkData) barkData = { ok: true, config: {} };
              barkData.config = Object.assign({}, barkData.config || {}, collectMp());
              smsPushTab = tb.dataset.ptab;
              renderHub();
            };
          });
          document.getElementById('mp-test-btn').onclick = async () => {
            const payload = collectMp();
            const btn = document.getElementById('mp-test-btn');
            btn.disabled = true;
            btn.textContent = '发送中...';
            const r = await api('bark_test', payload).catch(() => ({}));
            btn.disabled = false;
            btn.textContent = '发送测试通知';
            if (r && r.ok) toast('测试通知发送成功 (' + (r.channel || 'OK') + ')');
            else toast('测试失败：' + ((r && (r.message || r.error)) || '请检查参数'), true);
          };
          document.getElementById('mp-save-btn').onclick = async () => {
            const payload = collectMp();
            const r = await api('bark_set', payload).catch(() => ({}));
            if (r && r.ok) {
              barkData = r;
              if (state && r.channel_label != null) state.bark_channels = r.channel_label;
              toast(payload.enabled ? ('推送已保存并启用 (' + (r.channel_label || '') + ')') : '推送配置已保存');
              await pollStatus(false);
              if (curTab === 'hub' && hubSub === 'sms') renderHub();
            } else {
              toast('保存失败：' + ((r && r.error) || '未知错误'), true);
            }
          };
        }
        const raBtn = document.getElementById('sms-readall-btn');
        if (raBtn) {
          raBtn.onclick = async () => {
            const r = await api('sms_read', { target: 'all' });
            applySmsReadResp(r, '已将全部短信标为已读');
          };
        }
        document.getElementById('sms-reload-btn').onclick = () => loadHubData();

        if (smsComposeOpen) {
          const toEl = document.getElementById('sms-to');
          const txtEl = document.getElementById('sms-txt');
          toEl.oninput = () => { smsDraftTo = toEl.value; };
          txtEl.oninput = () => { smsDraftBody = txtEl.value; };
          document.getElementById('sms-send-btn').onclick = async () => {
            const number = toEl.value.trim();
            const text = txtEl.value.trim();
            if (!number || !text) return toast('请输入收件号码和短信内容');
            const sbtn = document.getElementById('sms-send-btn');
            sbtn.disabled = true;
            sbtn.textContent = '正在发送...';
            const r = await api('sms_send', { number, text });
            sbtn.disabled = false;
            sbtn.textContent = '发送短信';
            if (r && r.ok) {
              smsDraftBody = '';
              smsComposeOpen = false;
              toast('短信发送成功');
              renderHub();
            } else {
              toast((r && r.error) ? r.error : '发送失败', true);
            }
          };
        }

        document.querySelectorAll('.sms-row-mark-read').forEach(b => {
          b.onclick = async (ev) => {
            ev.stopPropagation();
            smsListScrollTop = main.scrollTop;
            const r = await api('sms_read', { target: b.dataset.key });
            applySmsReadResp(r, '已标为已读');
            main.scrollTop = smsListScrollTop;
          };
        });

        document.querySelectorAll('.sms-row-card').forEach(card => {
          card.onclick = async (ev) => {
            if (ev.target && ev.target.closest && ev.target.closest('button')) return;
            smsListScrollTop = main.scrollTop;
            smsSelKey = card.dataset.key;
            if (card.dataset.unread === '1') {
              // Optimistically mark read in local view immediately and sync backend
              const found = msgs.find(it => getMsgKey(it) === card.dataset.key);
              if (found) found.read = true;
              if (smsData) smsData.unread_count = Math.max(0, Number(smsData.unread_count || 1) - 1);
              if (state) state.sms_unread = smsData ? smsData.unread_count : 0;
              lastPolledSmsUnread = state ? state.sms_unread : 0;
              updateHubBadgesLive();
              renderHub();
              main.scrollTop = 0;
              const r = await api('sms_read', { target: card.dataset.key }).catch(() => null);
              if (r && Array.isArray(r.messages)) {
                smsData = r;
                if (state) state.sms_unread = Number(r.unread_count || 0);
                lastPolledSmsUnread = Number(r.unread_count || 0);
                updateHubBadgesLive();
              }
            } else {
              renderHub();
              main.scrollTop = 0;
            }
          };
        });
      }
    }

    document.querySelectorAll('[data-hsub]').forEach(b => {
      b.onclick = () => {
        if (b.dataset.hsub === 'sms' && hubSub === 'sms' && smsSelKey) {
          smsSelKey = null;
          renderHub();
          main.scrollTop = smsListScrollTop || 0;
          return;
        }
        hubSub = b.dataset.hsub;
        renderHub();
        loadHubData();
      };
    });
  }

  // ---------- TAB 5: SCREEN, POWER & SYSTEM ----------
  let cachedCustomThemes = null;
  let themeListLoading = false;

  function buildThemeOptionsHtml(selectedTheme) {
    const sel = Number(selectedTheme || 0);
    const baseThemes = [
      [0, '地球 · 深空'],
      [1, '极光 · 星云'],
      [2, '曜石 · 纯黑'],
      [3, '凝霜 · 浅色']
    ];
    const allThemes = baseThemes.concat(
      Array.isArray(cachedCustomThemes)
        ? cachedCustomThemes.map((ct, idx) => [4 + idx, `${ct.name || ('自制 ' + (idx + 1))} (自制)`])
        : []
    );
    if (sel >= 4 && !allThemes.some(([v]) => v === sel)) {
      allThemes.push([sel, `自定义主题 #${sel}`]);
    }
    return allThemes.map(([v, l]) =>
      `<option value="${v}" ${sel === v ? 'selected' : ''}>${esc(l)}</option>`
    ).join('');
  }

  function fmtSysPowerLive(p) {
    p = p || {};
    const pct = (p.battery_pct != null) ? (p.battery_pct + '%') : '--%';
    const rcm = Number((p.rev_chg_mode ?? p.reverse_charge_mode) || 0);
    const cpol = Number((p.chg_policy ?? p.charge_policy) ?? ((p.chg_suspend ?? p.charge_suspend) ? 2 : 0));
    const vStr = p.voltage_mv ? ((p.voltage_mv / 1000).toFixed(2) + 'V') : '--';
    const curMa = Number(p.current_ma || 0);
    const pwStr = Number(p.power_w || 0).toFixed(1) + 'W';
    if (p.mode === 'otg') {
      return `${pct} · ${rcm === 2 ? '18W 快充输出' : '反向供电'} · ${pwStr}`;
    }
    if (p.mode === 'direct') {
      const dTag = cpol === 2
        ? '旁路直供 (0mA 停充)'
        : ((cpol === 1 || Number(p.zte_customer_mode || 1) === 2)
            ? '旁路直供 (80% 保护)'
            : (Number(p.battery_pct || 0) >= 100 ? '已充满直供' : '旁路直供'));
      return `${pct} · ${dTag} · ${vStr} · ${pwStr}`;
    }
    if (p.charging || p.mode === 'charging') {
      const iStr = curMa > 0 ? `+${curMa}mA` : `${curMa}mA`;
      return `${pct} · 正在充电 (${iStr}) · ${vStr} · ${pwStr}`;
    }
    return `${pct} · 电池供电 · ${vStr} · ${pwStr}`;
  }


  function renderSys() {
    const sys = (state && state.system) || {};
    const ipa = sys.ipa_accel || { supported: false, enabled: true, active: false, hw_rx_bytes: 0, hw_tx_bytes: 0 };
    const p = (state && state.power) || {};
    const scr = sys.screen || { brightness: 65, timeout_sec: 60, lock_enabled: false, dt2w: true, theme: 0 };
    const rcm = Number((p.rev_chg_mode ?? p.reverse_charge_mode) || 0);
    const cpol = Number((p.chg_policy ?? p.charge_policy) ?? ((p.chg_suspend ?? p.charge_suspend) ? 2 : 0));
    const curTheme = Number(scr.theme || 0);
    let prevTheme = curTheme;
    const curMwPref = document.documentElement.getAttribute('data-mwrt-pref') || 'dawn';
    const isNativeIpa = !!(ipa.kernel_native || String(sys.kernel || '').indexOf('7.') === 0 || String(sys.kernel || '').indexOf('6.') === 0);

    if (cachedCustomThemes === null && !themeListLoading) {
      themeListLoading = true;
      api('theme_list').then(r => {
        if (r && r.ok) {
          cachedCustomThemes = Array.isArray(r.custom_themes) ? r.custom_themes : [];
          const selEl = document.getElementById('sc-theme');
          if (selEl) {
            const liveTheme = Number(selEl.value || ((state && state.system && state.system.screen && state.system.screen.theme) ?? 0));
            selEl.innerHTML = buildThemeOptionsHtml(liveTheme);
            selEl.value = String(liveTheme);
          }
        }
      }).catch(() => {}).finally(() => {
        themeListLoading = false;
      });
    }

    document.getElementById('main-view').innerHTML = `
      <section class="card">
        <div class="row-between" style="margin-bottom:8px;">
          <h3 class="sec-title" style="margin:0;">界面外观风格</h3>
          <span class="badge b-blue" id="mw-app-badge">${{ dawn: '晨曦 · 轻拟物', silver: '银雾 · 轻拟物', night: '夜幕 · 暗色玻璃', auto: '跟随系统' }[curMwPref] || '晨曦 · 轻拟物'}</span>
        </div>
        <div class="seg-bar">
          ${[['dawn', '晨曦'], ['silver', '银雾'], ['night', '夜幕'], ['auto', '自动']].map(([k, l]) =>
            `<button type="button" class="seg-btn mwrt-sys-theme-btn ${curMwPref === k ? 'active' : ''}" data-mwtheme="${k}">${l}</button>`
          ).join('')}
        </div>
      </section>

      <section class="card">
        <div class="row-between" style="margin-bottom:8px;">
          <h3 class="sec-title" style="margin:0;">充电保护策略</h3>
          <span class="badge ${cpol === 2 ? 'b-amber' : (cpol === 1 ? 'b-green' : 'b-blue')}" id="cp-mode-badge">${cpol === 2 ? '旁路直供' : (cpol === 1 ? '80% 保护' : '100% 满充')}</span>
        </div>
        <div class="seg-bar" style="margin-bottom:8px;">
          ${[[0, '100% 满充'], [1, '80% 保护'], [2, '旁路直供']].map(([v, l]) =>
            `<button class="seg-btn ${cpol === v ? 'active' : ''} cp-mode-btn" data-cpol="${v}">${l}</button>`
          ).join('')}
        </div>
        <div class="muted" style="margin-bottom:14px;" id="cp-mode-desc">
          ${cpol === 2
            ? '启用硬件级零电流旁路直供，立即停止电池充放电并由 USB 直接供电'
            : (cpol === 1
                ? '充至或回落至 80% 后自动切入 USB 旁路直供，兼顾续航与寿命'
                : '充至 100% 满电并维持直供保电（已关闭原厂 16 小时自动降电）')}
        </div>

        <div class="row-between" style="margin-bottom:8px;padding-top:12px;border-top:1px solid rgba(148,163,184,0.12);">
          <h3 class="sec-title" style="margin:0;">反向供电模式</h3>
          <span class="badge ${rcm > 0 ? 'b-amber' : 'b-gray'}" id="rc-mode-badge">${rcm === 2 ? '18W 快充' : (rcm === 1 ? '供电+供网' : '反向供电关闭')}</span>
        </div>
        <div class="seg-bar" style="margin-bottom:8px;">
          ${[[0, '关闭'], [1, '供电+供网'], [2, '18W 快充']].map(([v, l]) =>
            `<button class="seg-btn ${rcm === v ? 'active' : ''} rc-mode-btn" data-rcm="${v}">${l}</button>`
          ).join('')}
        </div>
        <div class="muted" style="margin-bottom:12px;" id="rc-mode-desc">
          ${rcm === 2
            ? '启用 18W 快充芯片供电（仅对外充电，暂停 USB 有线网络）'
            : (rcm === 1
                ? '为外部设备供电，同时提供 USB 有线网络共享'
                : '仅受电并提供 USB 有线网络，不对外供电')}
        </div>
        <div class="row-between" style="margin-bottom:8px;">
          <span>当前供电状态</span>
          <b style="font-size:12.5px;" id="sys-pwr-live">${esc(fmtSysPowerLive(p))}</b>
        </div>
        <div class="row-between">
          <span>电池健康度 / 循环次数</span>
          <b style="font-size:13px;" id="sys-pwr-soh">${p.soh_pct ?? 100}% · ${p.cycle_count ?? 0} 次</b>
        </div>
      </section>

      <section class="card">
        <div class="row-between" style="margin-bottom:10px;">
          <h3 class="sec-title" style="margin:0;">机身触控屏设置 (320×480)</h3>
          <a href="/cgi-bin/luci/admin/modem/screen?ui=desktop" style="font-size:12px;color:var(--accent);font-weight:600;text-decoration:none;">主题制作工作台 ›</a>
        </div>
        <div class="row-between" style="margin-bottom:12px;">
          <span>机身小屏幕主题</span>
          <select id="sc-theme" class="ios-select" style="width:168px;padding:6px 10px;">
            ${buildThemeOptionsHtml(curTheme)}
          </select>
        </div>
        <div class="row-between" style="margin-bottom:6px;">
          <span>屏幕背光亮度</span>
          <b id="sc-br-lbl">${scr.brightness}%</b>
        </div>
        <input id="sc-br" type="range" min="5" max="100" value="${scr.brightness}" style="width:100%;margin-bottom:12px;">
        <div class="row-between" style="margin-bottom:12px;">
          <span>自动息屏时间</span>
          <select id="sc-to" class="ios-select" style="width:140px;padding:6px 10px;">
            ${[[15,'15 秒'],[30,'30 秒'],[60,'1 分钟'],[120,'2 分钟'],[0,'保持常亮']].map(([v,l]) =>
              `<option value="${v}" ${Number(scr.timeout_sec) === v ? 'selected' : ''}>${l}</option>`
            ).join('')}
          </select>
        </div>
        <div class="row-between" style="margin-bottom:10px;">
          <span>启用 4 位数字锁屏密码</span>
          <label class="ios-switch"><input type="checkbox" id="sc-lk" ${scr.lock_enabled ? 'checked' : ''}><span class="ios-slider"></span></label>
        </div>
        <div class="row-between" style="margin-bottom:10px;">
          <span>锁屏密码 (PIN)</span>
          <input id="sc-pin" class="ios-input" type="text" inputmode="numeric" maxlength="4" value="${esc(scr.pin || '0000')}" style="width:110px;text-align:center;font-family:monospace;letter-spacing:3px;font-weight:700;">
        </div>
        <div class="row-between" style="margin-bottom:12px;">
          <span>息屏双击唤醒</span>
          <label class="ios-switch"><input type="checkbox" id="sc-dt" ${scr.dt2w ? 'checked' : ''}><span class="ios-slider"></span></label>
        </div>
        <button class="btn-primary full" id="sc-save-btn">保存屏幕设置</button>
      </section>

      <section class="card">
        <div class="row-between" style="margin-bottom:8px;">
          <h3 class="sec-title" style="margin:0;">Qualcomm SDX75 IPAv5.5 + WCN7850 WDI3 硬件加速</h3>
          <span class="badge ${!ipa.supported ? 'b-gray' : (ipa.active ? 'b-green' : (ipa.enabled ? 'b-amber' : 'b-gray'))}" id="ipa-acc-badge">${!ipa.supported ? '当前内核不支持' : (ipa.active ? 'IPAv5.5 + WDI3 运行中' : (ipa.enabled ? '待就绪' : '软件转发'))}</span>
        </div>
        <div class="seg-bar" style="margin-bottom:8px;">
          <button class="seg-btn ${ipa.enabled !== false ? 'active' : ''} ipa-acc-btn" data-ipa="1" ${!ipa.supported ? 'disabled' : ''}>IPA 硬件加速</button>
          <button class="seg-btn ${ipa.enabled === false ? 'active' : ''} ipa-acc-btn" data-ipa="0" ${!ipa.supported ? 'disabled' : ''}>纯软件转发</button>
        </div>
        <div class="muted" style="line-height:1.65;" id="ipa-acc-desc">
          ${!ipa.supported
            ? '当前运行内核未启用 IPA 硬件卸载接口，系统自动运行于标准 Linux 软件转发模式。'
            : (ipa.active
                ? 'IPv4 DDR-NAT 与 IPv6 路由流量由 SDX75 IPAv5.5 内核原生协处理器与 WCN7850 WDI3 环形队列零拷贝硬件卸载。'
                : '已切换至 Linux 内核纯软件网桥转发模式。')}
        </div>
        ${ipa.supported ? `
        <div class="row-between" style="margin-top:10px;padding-top:10px;border-top:1px solid var(--divider);font-size:12.5px;">
          <span class="muted">硬件直通累计流量 (${esc(ipa.wan_iface || 'rmnet_data0')})</span>
          <b id="ipa-hw-bytes">↓ ${fmtBytes(ipa.hw_rx_bytes || 0)} · ↑ ${fmtBytes(ipa.hw_tx_bytes || 0)}</b>
        </div>
        <div class="row-between" style="margin-top:6px;font-size:12px;">
          <span class="muted">硬件直通数据包</span>
          <span class="muted" style="margin:0;font-weight:600;color:var(--txt-2);" id="ipa-hw-pkts">↓ ${Number(ipa.hw_rx_pkts || 0).toLocaleString()} / ↑ ${Number(ipa.hw_tx_pkts || 0).toLocaleString()} 包</span>
        </div>` : ''}
      </section>

      <section class="card">
        <h3 class="sec-title">系统状态与快捷服务</h3>
        <div class="muted" style="line-height:1.8;">
          系统版本：<b>${esc(sys.openwrt_version || 'Mwrt 25.12.6 (U60 Pro)')}</b><br>
          内核版本：<b>${esc(sys.kernel || '7.3.9-u60pro')}</b> (${esc(sys.boot_mode || 'persistent')})<br>
          运行时长：<b>${fmtUptime(sys.uptime_sec)}</b> · CPU 负载 <b>${sys.cpu_pct ?? 0}%</b><br>
          可用内存：<b>${sys.mem_avail_mb ?? '--'} MB</b> / ${sys.mem_total_mb ?? '--'} MB
        </div>
        <div class="grid-2" style="margin-top:12px;">
          <a href="/cgi-bin/luci/admin/services/speedtest?ui=desktop" class="btn-soft" style="text-decoration:none;">服务 · 网络测速</a>
          <a href="/cgi-bin/luci/?ui=desktop" class="btn-soft" style="text-decoration:none;">打开桌面版后台</a>
        </div>
        <div class="grid-2" style="margin-top:9px;">
          <button class="btn-soft" id="sys-logout-btn">退出当前登录</button>
          <button class="btn-danger" id="sys-reboot-btn">重启设备</button>
        </div>
        <div class="mwrt-foot-links">
          <a href="https://github.com/Jack-bin183/Mwrt-Mu5250" target="_blank" rel="noopener noreferrer">GitHub</a>
          <span>·</span>
          <a href="https://mwrt.me" target="_blank" rel="noopener noreferrer">mwrt.me 官网</a>
        </div>
      </section>

      <section class="card">
        <h3 class="sec-title">基带 AT 命令终端</h3>
        <div style="display:flex;gap:8px;margin-bottom:8px;">
          <input id="sys-at-in" class="ios-input" style="font-family:monospace;" value="ATI">
          <button class="btn-primary" id="sys-at-btn" style="flex-shrink:0;">发送</button>
        </div>
        <pre id="sys-at-out" style="margin:0;padding:10px;border-radius:10px;background:var(--c-code-bg);border:1px solid var(--border);font-size:12px;overflow-x:auto;color:var(--c-code-fg);">输入 AT 命令后点击发送执行...</pre>
      </section>
    `;

    document.querySelectorAll('.mwrt-sys-theme-btn').forEach(btn => {
      btn.onclick = () => {
        const nextPref = btn.dataset.mwtheme || 'dawn';
        if (window.__setMwrtAppearance) window.__setMwrtAppearance(nextPref, true);
      };
    });

    const applyRcModeDom = (mVal) => {
      document.querySelectorAll('.rc-mode-btn').forEach(b => {
        b.classList.toggle('active', Number(b.dataset.rcm) === mVal);
      });
      const badgeEl = document.getElementById('rc-mode-badge');
      if (badgeEl) {
        badgeEl.className = 'badge ' + (mVal > 0 ? 'b-amber' : 'b-gray');
        badgeEl.textContent = mVal === 2 ? '18W 快充' : (mVal === 1 ? '供电+供网' : '反向供电关闭');
      }
      const descEl = document.getElementById('rc-mode-desc');
      if (descEl) {
        descEl.textContent = mVal === 2
          ? '启用 18W 快充芯片供电（仅对外充电，暂停 USB 有线网络）'
          : (mVal === 1
              ? '为外部设备供电，同时提供 USB 有线网络共享'
              : '仅受电并提供 USB 有线网络，不对外供电');
      }
    };
    document.querySelectorAll('.rc-mode-btn').forEach(btn => {
      btn.onclick = async () => {
        const mode = Number(btn.dataset.rcm);
        const prevMode = Number(((state && state.power) && (state.power.rev_chg_mode ?? state.power.reverse_charge_mode)) || 0);
        applyRcModeDom(mode);
        document.querySelectorAll('.rc-mode-btn').forEach(b => { b.disabled = true; });
        try {
          const r = await api('reverse_charge', { mode });
          if (r && r.ok !== false) {
            if (state) {
              if (!state.power) state.power = {};
              state.power.rev_chg_mode = mode;
              state.power.reverse_charge_mode = mode;
            }
            revChgOptimistic = mode;
            revChgOptimisticUntil = Date.now() + 2500;
            updateHeader(state);
            toast(mode === 2 ? '反向供电：18W 快充模式' : (mode === 1 ? '反向供电：供电与 USB 网络' : '反向供电：已关闭'));
            setTimeout(() => pollStatus(false), 2200);
          } else {
            applyRcModeDom(prevMode);
            toast((r && r.error) || '切换反向供电模式失败', true);
          }
        } catch (e) {
          applyRcModeDom(prevMode);
          if (!e || e.message !== 'AUTH') toast('切换反向供电模式失败', true);
        } finally {
          document.querySelectorAll('.rc-mode-btn').forEach(b => { b.disabled = false; });
        }
      };
    });
    const applyCpModeDom = (polVal) => {
      document.querySelectorAll('.cp-mode-btn').forEach(b => {
        b.classList.toggle('active', Number(b.dataset.cpol) === polVal);
      });
      const badgeEl = document.getElementById('cp-mode-badge');
      if (badgeEl) {
        badgeEl.className = 'badge ' + (polVal === 2 ? 'b-amber' : (polVal === 1 ? 'b-green' : 'b-blue'));
        badgeEl.textContent = polVal === 2 ? '旁路直供' : (polVal === 1 ? '80% 保护' : '100% 满充');
      }
      const descEl = document.getElementById('cp-mode-desc');
      if (descEl) {
        descEl.textContent = polVal === 2
          ? '启用硬件级零电流旁路直供，立即停止电池充放电并由 USB 直接供电'
          : (polVal === 1
              ? '充至或回落至 80% 后自动切入 USB 旁路直供，兼顾续航与寿命'
              : '充至 100% 满电并维持直供保电（已关闭原厂 16 小时自动降电）');
      }
    };
    document.querySelectorAll('.cp-mode-btn').forEach(btn => {
      btn.onclick = async () => {
        const policy = Number(btn.dataset.cpol);
        const curP = (state && state.power) || {};
        const prevPol = Number((curP.chg_policy ?? curP.charge_policy) ?? ((curP.chg_suspend ?? curP.charge_suspend) ? 2 : 0));
        applyCpModeDom(policy);
        document.querySelectorAll('.cp-mode-btn').forEach(b => { b.disabled = true; });
        try {
          const r = await api('charge_policy', { policy });
          if (r && r.ok !== false) {
            if (state) {
              if (!state.power) state.power = {};
              state.power.chg_policy = policy;
              state.power.charge_policy = policy;
              state.power.chg_suspend = (policy === 2);
              state.power.charge_suspend = (policy === 2);
              if (policy === 2 && state.power.usb_online && !state.power.otg_out) {
                state.power.charging = false;
                state.power.mode = 'direct';
                state.power.current_ma = 0;
              }
            }
            chgPolOptimistic = policy;
            chgPolOptimisticUntil = Date.now() + 2800;
            updateHeader(state);
            const liveEl = document.getElementById('sys-pwr-live');
            if (liveEl && state && state.power) liveEl.textContent = fmtSysPowerLive(state.power);
            toast(policy === 2 ? '已开启硬件旁路直供（停止电池充电）' : (policy === 1 ? '已启用 80% 充电保护' : '已切换至 100% 标准满充'));
            setTimeout(() => pollStatus(false), 1800);
          } else {
            applyCpModeDom(prevPol);
            toast((r && r.error) || '切换充电策略失败', true);
          }
        } catch (e) {
          applyCpModeDom(prevPol);
          if (!e || e.message !== 'AUTH') toast('切换充电策略失败', true);
        } finally {
          document.querySelectorAll('.cp-mode-btn').forEach(b => { b.disabled = false; });
        }
      };
    });

    const brEl = document.getElementById('sc-br');
    brEl.oninput = () => { document.getElementById('sc-br-lbl').textContent = brEl.value + '%'; };
    const thEl = document.getElementById('sc-theme');
    if (thEl) {
      thEl.onchange = async () => {
        const nextTheme = Number(thEl.value);
        thEl.disabled = true;
        try {
          const r = await api('screen_set', { theme: nextTheme });
          if (r && r.ok !== false) {
            prevTheme = nextTheme;
            if (state) {
              if (!state.system) state.system = {};
              state.system.screen = Object.assign({}, state.system.screen || scr, { theme: nextTheme });
            }
            screenOptimistic = Object.assign({}, screenOptimistic || {}, { theme: nextTheme });
            screenOptimisticUntil = Date.now() + 2500;
            toast('已切换机身小屏幕主题');
            setTimeout(() => pollStatus(false), 2200);
          } else {
            thEl.value = String(prevTheme);
            toast((r && r.error) || '切换屏幕主题失败', true);
          }
        } catch (e) {
          thEl.value = String(prevTheme);
          if (!e || e.message !== 'AUTH') toast('切换屏幕主题失败', true);
        } finally {
          thEl.disabled = false;
        }
      };
    }
    document.getElementById('sc-save-btn').onclick = async (ev) => {
      const saveBtn = ev.currentTarget;
      const pinVal = (document.getElementById('sc-pin').value || '').trim();
      if (!/^\d{4}$/.test(pinVal)) {
        toast('锁屏密码必须为 4 位数字', true);
        return;
      }
      const prevScr = Object.assign({}, (state && state.system && state.system.screen) || scr);
      const nextScr = {
        theme: Number(document.getElementById('sc-theme').value),
        brightness: Number(brEl.value),
        timeout_sec: Number(document.getElementById('sc-to').value),
        lock_enabled: document.getElementById('sc-lk').checked,
        dt2w: document.getElementById('sc-dt').checked,
        pin: pinVal
      };
      const revertScreenForm = () => {
        if (thEl && prevScr.theme != null) thEl.value = String(prevScr.theme);
        if (brEl && prevScr.brightness != null) {
          brEl.value = String(prevScr.brightness);
          const lbl = document.getElementById('sc-br-lbl');
          if (lbl) lbl.textContent = prevScr.brightness + '%';
        }
        const toEl = document.getElementById('sc-to');
        if (toEl && prevScr.timeout_sec != null) toEl.value = String(prevScr.timeout_sec);
        const lkEl = document.getElementById('sc-lk');
        if (lkEl) lkEl.checked = !!prevScr.lock_enabled;
        const dtEl = document.getElementById('sc-dt');
        if (dtEl) dtEl.checked = !!prevScr.dt2w;
        const pinEl = document.getElementById('sc-pin');
        if (pinEl && prevScr.pin != null) pinEl.value = String(prevScr.pin);
      };
      saveBtn.disabled = true;
      try {
        const r = await api('screen_set', nextScr);
        if (r && r.ok !== false) {
          prevTheme = nextScr.theme;
          if (state) {
            if (!state.system) state.system = {};
            state.system.screen = Object.assign({}, state.system.screen || {}, nextScr);
          }
          screenOptimistic = Object.assign({}, nextScr);
          screenOptimisticUntil = Date.now() + 2500;
          toast('机身屏幕与锁屏密码已生效');
          setTimeout(() => pollStatus(false), 2200);
        } else {
          revertScreenForm();
          toast((r && r.error) || '保存屏幕设置失败', true);
        }
      } catch (e) {
        revertScreenForm();
        if (!e || e.message !== 'AUTH') toast('保存屏幕设置失败', true);
      } finally {
        saveBtn.disabled = false;
      }
    };
    document.querySelectorAll('.ipa-acc-btn').forEach(btn => {
      btn.onclick = async () => {
        const want = btn.dataset.ipa === '1';
        const curIpa = ((state && state.system && state.system.ipa_accel) || {});
        if (!curIpa.supported) return;
        document.querySelectorAll('.ipa-acc-btn').forEach(b => { b.disabled = true; });
        toast(want ? '正在启用 IPAv5.5 + WDI3 硬件加速并重载无线管道...' : '正在切换至软件转发模式...');
        try {
          const r = await api('ipa_accel_set', { enabled: want });
          if (r && r.ok !== false) {
            if (state) {
              if (!state.system) state.system = {};
              state.system.ipa_accel = r;
            }
            toast(want ? '已启用 Qualcomm IPAv5.5 硬件转发加速' : '已切换至纯软件网桥转发');
            renderSys();
            setTimeout(() => pollStatus(false), 1800);
          } else {
            toast((r && r.error) || '切换 IPA 硬件加速失败', true);
            document.querySelectorAll('.ipa-acc-btn').forEach(b => { b.disabled = false; });
          }
        } catch (e) {
          if (!e || e.message !== 'AUTH') toast('切换 IPA 硬件加速失败', true);
          document.querySelectorAll('.ipa-acc-btn').forEach(b => { b.disabled = false; });
        }
      };
    });
    document.getElementById('sys-at-btn').onclick = async () => {
      const cmd = document.getElementById('sys-at-in').value.trim();
      const pre = document.getElementById('sys-at-out');
      pre.textContent = '执行中...';
      const r = await api('at', { cmd });
      pre.textContent = r.response || r.error || '无返回';
    };
    document.getElementById('sys-reboot-btn').onclick = () => {
      sigDetailReqId++;
      sigDetailBusy = false;
      const sh = document.getElementById('sheet-modal');
      const body = document.getElementById('sheet-body');
      body.className = 'sheet';
      body.innerHTML = `
        <h3 style="margin-top:0;">确认重启 U60 Pro？</h3>
        <p class="muted">设备将在约 20 秒内重启回到 Mwrt 25.12.6 并自动恢复 5G 蜂窝与 Wi-Fi 7 网络服务。</p>
        <div class="grid-2" style="margin-top:14px;">
          <button class="btn-soft" id="rb-cancel">取消</button>
          <button class="btn-danger" id="rb-ok">确认重启</button>
        </div>
      `;
      sh.classList.remove('hidden');
      document.getElementById('rb-cancel').onclick = () => sh.classList.add('hidden');
      document.getElementById('rb-ok').onclick = async () => {
        sh.classList.add('hidden');
        await api('reboot', {});
        toast('正在重启设备...');
      };
    };
    const loBtn = document.getElementById('sys-logout-btn');
    if (loBtn) {
      loBtn.onclick = async () => {
        loBtn.disabled = true;
        try {
          const curTok = token;
          const hdrs = { 'Content-Type': 'application/json', 'X-U60-API': '1' };
          if (curTok) hdrs['Authorization'] = 'Bearer ' + curTok;
          await fetch(API + '?action=logout', {
            method: 'POST',
            headers: hdrs,
            credentials: 'same-origin',
            body: JSON.stringify({ action: 'logout', token: curTok })
          }).catch(() => {});
        } finally {
          token = '';
          sessionStorage.removeItem('u60_token');
          localStorage.removeItem('u60_token');
          const passEl = document.getElementById('login-pass');
          if (passEl) passEl.value = '';
          document.getElementById('login-modal').classList.remove('hidden');
          loBtn.disabled = false;
          toast('已退出当前登录');
        }
      };
    }
  }

  // ---------- QR SHEET ----------
  document.getElementById('btn-qr-open').onclick = async () => {
    const q = await api('wifi_qr').catch(() => null);
    if (!q || !q.rows) return;
    const n = q.rows.length;
    const px = 6;
    const pad = 3 * px;
    const sz = n * px + pad * 2;
    let paths = '';
    for (let y = 0; y < n; y++) {
      for (let x = 0; x < n; x++) {
        if (q.rows[y][x] === '1') {
          paths += `M${pad + x * px},${pad + y * px}h${px}v${px}h-${px}z`;
        }
      }
    }
    const svg = `<svg xmlns="http://www.w3.org/2000/svg" width="${sz}" height="${sz}" style="border-radius:14px;"><rect width="${sz}" height="${sz}" fill="#fff"/><path fill="#0f172a" d="${paths}"/></svg>`;
    sigDetailReqId++;
    sigDetailBusy = false;
    const modal = document.getElementById('sheet-modal');
    const body = document.getElementById('sheet-body');
    body.className = 'sheet';
    body.innerHTML = `
      <h3 style="margin:0 0 6px;">扫码连接 Wi-Fi 7</h3>
      <div class="muted" style="margin-bottom:12px;">SSID: <b style="color:var(--txt);">${esc(q.ssid)}</b></div>
      <div style="display:flex;justify-content:center;margin-bottom:14px;">${svg}</div>
      <button class="btn-primary full" id="qr-close-btn">完成</button>
    `;
    modal.classList.remove('hidden');
    document.getElementById('qr-close-btn').onclick = () => modal.classList.add('hidden');
  };

  // ---------- POLLING & NAVIGATION ----------
  async function pollStatus(forceRender) {
    try {
      const st = await api('status');
      const now = Date.now();
      if (now < modePrefOptimisticUntil && modePrefOptimistic != null && st.modem) {
        st.modem.mode_pref = modePrefOptimistic;
      }
      if (now < cellLockOptimisticUntil && cellLockOptimistic != null && st.modem) {
        st.modem.cell_lock = Object.assign({}, st.modem.cell_lock || {}, cellLockOptimistic);
      }
      if (now < bandsResetOptimisticUntil && st.modem) {
        st.modem.lte_bands = '';
        st.modem.nr_sa_bands = '';
      }
      if (now < simSlotOptimisticUntil && simSlotOptimistic != null) {
        st.current_sim = simSlotOptimistic;
        if (st.modem) st.modem.current_sim = simSlotOptimistic;
      }
      if (now < revChgOptimisticUntil && revChgOptimistic != null && st.power) {
        st.power.rev_chg_mode = revChgOptimistic;
        st.power.reverse_charge_mode = revChgOptimistic;
      }
      if (now < chgPolOptimisticUntil && chgPolOptimistic != null && st.power) {
        st.power.chg_policy = chgPolOptimistic;
        st.power.charge_policy = chgPolOptimistic;
        st.power.chg_suspend = (chgPolOptimistic === 2);
        st.power.charge_suspend = (chgPolOptimistic === 2);
        if (chgPolOptimistic === 2 && st.power.usb_online && !st.power.otg_out) {
          st.power.charging = false;
          st.power.mode = 'direct';
        }
      }
      if (now < screenOptimisticUntil && screenOptimistic != null && st.system) {
        st.system.screen = Object.assign({}, st.system.screen || {}, screenOptimistic);
      }
      if (st.voice) stateVoiceTs = now;

      const first = !state;
      state = st;
      if (!initialVoiceFetched) {
        initialVoiceFetched = true;
        api('voice_status').then(vr => {
          if (vr && vr.ok !== false) {
            applyFreshVoiceData(vr);
            updateHubBadgesLive();
            updateCallFloat();
            if (curTab === 'hub' && hubSub === 'voice' && !isVmAudioPlaying()) renderHub();
          }
        }).catch(() => { initialVoiceFetched = false; });
      }

      const curSmsUnread = Number((st.sms_unread ?? (st.modem && st.modem.sms_unread)) || 0);
      const curSmsCount = Number((st.modem && st.modem.sms_count) || 0);
      const curSmsTime = st.sms_latest_time || '';
      const smsChanged = (!first && (curSmsUnread !== lastPolledSmsUnread || curSmsCount !== lastPolledSmsCount || curSmsTime !== lastPolledSmsTime));
      lastPolledSmsUnread = curSmsUnread;
      lastPolledSmsCount = curSmsCount;
      lastPolledSmsTime = curSmsTime;
      if (smsChanged) {
        if (smsData) smsData.unread_count = curSmsUnread;
        smsPendingReload = true;
      }

      updateHeader(st);
      updateCallFloat();
      updateHubBadgesLive();
      if (first || forceRender) {
        renderActiveTab();
      } else if (curTab === 'home') {
        patchHomeLive(st);
      } else if (curTab === 'sys') {
        const pLive = document.getElementById('sys-pwr-live');
        if (pLive) pLive.textContent = fmtSysPowerLive(st.power);
        const pSoh = document.getElementById('sys-pwr-soh');
        if (pSoh && st.power) pSoh.textContent = `${st.power.soh_pct ?? 100}% · ${st.power.cycle_count ?? 0} 次`;
        const ipaLive = st.system && st.system.ipa_accel;
        if (ipaLive) {
          const hwB = document.getElementById('ipa-hw-bytes');
          if (hwB) hwB.textContent = `↓ ${fmtBytes(ipaLive.hw_rx_bytes || 0)} · ↑ ${fmtBytes(ipaLive.hw_tx_bytes || 0)}`;
          const hwP = document.getElementById('ipa-hw-pkts');
          if (hwP) hwP.textContent = `↓ ${Number(ipaLive.hw_rx_pkts || 0).toLocaleString()} / ↑ ${Number(ipaLive.hw_tx_pkts || 0).toLocaleString()} 包`;
        }
      } else if (curTab === 'cell' && cellSub === 'nbr') {
        patchNbrLockBanner();
      } else if (curTab === 'hub' && hubSub === 'voice') {
        patchVoiceLive(getMergedVoice());
      } else if (curTab === 'hub' && hubSub === 'sms' && (smsChanged || smsPendingReload)) {
        const ae = document.activeElement;
        const isTypingSms = !!(ae && (['sms-reply-txt', 'sms-reply-to', 'sms-txt', 'sms-to'].includes(ae.id) || /^mp-/.test(ae.id || '')));
        if (!isTypingSms && !smsPushCfgOpen) {
          smsPendingReload = false;
          loadHubData();
        } else {
          smsPendingReload = true;
        }
      }
    } catch (e) {}
  }

  async function pollNeighborsOnce() {
    if (nbrPollBusy) return;
    if (document.visibilityState === 'hidden' || isLoginModalOpen()) return;
    if (curTab !== 'cell' || cellSub !== 'nbr' || !nbrStreaming) return;
    nbrPollBusy = true;
    try {
      nbrData = await api('neighbors');
      if (curTab !== 'cell' || cellSub !== 'nbr') return;
      const blocked = nbrBlockedText(nbrData);
      if (blocked || (nbrData && nbrData.sweeping)) nbrSweepOptimisticUntil = 0;
      const isSw = !blocked && (!!(nbrData && nbrData.sweeping) || (Date.now() < nbrSweepOptimisticUntil));
      const box = document.getElementById('nbr-list');
      const meta = document.getElementById('nbr-meta');
      if (box && Date.now() >= nbrHoldUntil) {
        box.innerHTML = renderNbrListHtml(nbrData);
        bindNbrLockBtns();
      }
      if (meta && nbrData) {
        if (blocked) {
          meta.textContent = blocked;
        } else if (isSw) {
          meta.textContent = (nbrData && nbrData.sweep_step) || '正在启动全频段深度扫频...';
        } else {
          const ic = nbrData.inter_count ?? 0;
          const ib = nbrData.intra_band_count ?? 0;
          const sc = nbrData.scc_count ?? 0;
          const nc = nbrData.intra_count ?? 0;
          meta.textContent = `异频段 ${ic} · 异频点 ${ib} · 辅载波 ${sc} · 同频 ${nc}`;
        }
      }
      const sbtn = document.getElementById('nbr-sweep-btn');
      const toggle = document.getElementById('nbr-toggle-btn');
      if (toggle && nbrData) toggle.disabled = nbrStreaming && !!nbrData.busy;
      if (sbtn && nbrData) {
        sbtn.disabled = isSw || !!blocked;
        sbtn.textContent = isSw ? '扫描中...' : '全频扫描';
      }
      patchNbrLockBanner();
    } catch (e) {
    } finally {
      nbrPollBusy = false;
    }
  }

  function renderActiveTab() {
    if (curTab === 'home') renderHome();
    else if (curTab === 'cell') renderCell();
    else if (curTab === 'wifi') renderWifi();
    else if (curTab === 'hub') { renderHub(); loadHubData(); }
    else if (curTab === 'sys') renderSys();
  }

  document.querySelectorAll('.tab-item').forEach(btn => {
    btn.onclick = () => {
      document.querySelectorAll('.tab-item').forEach(b => b.classList.remove('active'));
      btn.classList.add('active');
      curTab = btn.dataset.tab;
      renderActiveTab();
    };
  });

  (function initMwrtThemeControls() {
    const ORDER = ['dawn', 'silver', 'night', 'auto'];
    const LABELS = { dawn: '晨曦', silver: '银雾', night: '夜幕', auto: '自动' };
    const BADGES = { dawn: '晨曦 · 轻拟物', silver: '银雾 · 轻拟物', night: '夜幕 · 暗色玻璃', auto: '跟随系统' };

    function syncThemeControls() {
      const pref = document.documentElement.getAttribute('data-mwrt-pref') || 'dawn';
      const cycBtn = document.getElementById('btn-theme-cycle');
      if (cycBtn) cycBtn.textContent = LABELS[pref] || '晨曦';
      const sysBadge = document.getElementById('mw-app-badge');
      if (sysBadge) sysBadge.textContent = BADGES[pref] || '晨曦 · 轻拟物';
      document.querySelectorAll('.mwrt-app-btn, .mwrt-sys-theme-btn').forEach(b => {
        b.classList.toggle('active', b.dataset.mwtheme === pref);
      });
    }

    const cycBtn = document.getElementById('btn-theme-cycle');
    if (cycBtn) {
      cycBtn.onclick = () => {
        const cur = document.documentElement.getAttribute('data-mwrt-pref') || 'dawn';
        const next = ORDER[(ORDER.indexOf(cur) + 1) % ORDER.length];
        if (window.__setMwrtAppearance) window.__setMwrtAppearance(next, true);
      };
    }
    document.querySelectorAll('.mwrt-app-btn').forEach(b => {
      b.onclick = () => {
        if (window.__setMwrtAppearance) window.__setMwrtAppearance(b.dataset.mwtheme || 'dawn', true);
      };
    });
    window.addEventListener('mwrt-theme-change', syncThemeControls);
    syncThemeControls();
  })();

  (function initRememberPref() {
    const remEl = document.getElementById('login-remember');
    if (!remEl) return;
    try {
      if (localStorage.getItem('u60_remember_pref') === '1') remEl.checked = true;
      remEl.addEventListener('change', () => {
        try { localStorage.setItem('u60_remember_pref', remEl.checked ? '1' : '0'); } catch (e) {}
      });
    } catch (e) {}
  })();

  document.getElementById('login-form').onsubmit = async (ev) => {
    ev.preventDefault();
    const username = document.getElementById('login-user').value.trim() || 'admin';
    const password = document.getElementById('login-pass').value;
    const remember = !!(document.getElementById('login-remember') && document.getElementById('login-remember').checked);
    const errEl = document.getElementById('login-err');
    errEl.textContent = '';
    try {
      const r = await fetch(API + '?action=login', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        credentials: 'same-origin',
        body: JSON.stringify({ action: 'login', username, password, remember })
      });
      const j = await r.json();
      if (!r.ok || !j.ok) {
        errEl.textContent = j.error || '密码错误';
        return;
      }
      token = j.token || '';
      try {
        localStorage.setItem('u60_remember_pref', remember ? '1' : '0');
        if (token) {
          if (remember) {
            localStorage.setItem('u60_token', token);
            sessionStorage.removeItem('u60_token');
          } else {
            sessionStorage.setItem('u60_token', token);
            localStorage.removeItem('u60_token');
          }
        }
      } catch (e) {}
      document.getElementById('login-modal').classList.add('hidden');
      await pollStatus(true);
    } catch (e) {
      errEl.textContent = '网络连接异常';
    }
  };

  let statusPollTimer = null;
  let statusPolling = false;
  async function runStatusLoop(forceRender) {
    if (statusPolling) return;
    statusPolling = true;
    const t0 = Date.now();
    try {
      if (forceRender || (document.visibilityState !== 'hidden' && !isLoginModalOpen())) {
        await pollStatus(!!forceRender);
      }
    } finally {
      statusPolling = false;
      if (statusPollTimer) clearTimeout(statusPollTimer);
      const delay = (document.visibilityState === 'hidden' || isLoginModalOpen())
        ? 3000
        : Math.max(150, 1000 - (Date.now() - t0));
      statusPollTimer = setTimeout(() => runStatusLoop(false), delay);
    }
  }

  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible' && !isLoginModalOpen()) {
      if (statusPollTimer) clearTimeout(statusPollTimer);
      runStatusLoop(false);
      if (curTab === 'cell' && cellSub === 'sig') pollSignalingOnce(false);
      if (curTab === 'cell' && cellSub === 'nbr' && nbrStreaming) pollNeighborsOnce();
    }
  });

  setInterval(() => {
    if (document.visibilityState === 'hidden' || isLoginModalOpen()) return;
    if (curTab === 'cell' && cellSub === 'sig') pollSignalingOnce(false);
  }, 1500);

  setInterval(() => {
    if (document.visibilityState === 'hidden' || isLoginModalOpen()) return;
    pollNeighborsOnce();
  }, 1000);
  runStatusLoop(true);
})();
