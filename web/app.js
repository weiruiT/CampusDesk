'use strict';

/* =========================================================================
 * CampusDesk Web / iPad PWA client
 * Zero-build vanilla JS. Protocol: docs/PROTOCOL.md
 * ========================================================================= */

const $ = (id) => document.getElementById(id);

const els = {
  themeColorMeta: $('themeColorMeta'),
  overlay: $('connectOverlay'),
  btnThemeConnect: $('btnThemeConnect'),
  tokenInput: $('tokenInput'),
  btnTokenToggle: $('btnTokenToggle'),
  saveToken: $('saveToken'),
  btnConnect: $('btnConnect'),
  connectDot: $('connectDot'),
  connectStatus: $('connectStatus'),
  hostCount: $('hostCount'),
  hostList: $('hostList'),

  stage: $('remoteStage'),
  remoteVideo: $('remoteVideo'),
  placeholder: $('videoPlaceholder'),
  placeholderText: $('placeholderText'),
  inputLayer: $('inputLayer'),

  hud: $('hud'),
  hudStatusDot: $('hudStatusDot'),
  hudTitle: $('hudTitle'),
  hudStatus: $('hudStatus'),
  btnThemeHud: $('btnThemeHud'),
  btnHudToggle: $('btnHudToggle'),
  hudIce: $('hudIce'),
  hudRtt: $('hudRtt'),
  hudFps: $('hudFps'),
  hudKbps: $('hudKbps'),
  hudEncoder: $('hudEncoder'),
  hudMode: $('hudMode'),
  hudMonitorK: $('hudMonitorK'),
  hudMonitor: $('hudMonitor'),
  btnMode: $('btnMode'),
  btnMonitor: $('btnMonitor'),
  btnKeyframe: $('btnKeyframe'),
  btnFullscreen: $('btnFullscreen'),
  btnLiveKeyboard: $('btnLiveKeyboard'),
  btnShortcutsToggle: $('btnShortcutsToggle'),
  btnDisconnect: $('btnDisconnect'),

  btnFiles: $('btnFiles'),
  filePanel: $('filePanel'),
  fileDirLabel: $('fileDirLabel'),
  btnFileOpenDir: $('btnFileOpenDir'),
  btnFileRefresh: $('btnFileRefresh'),
  btnFileClose: $('btnFileClose'),
  fileDropZone: $('fileDropZone'),
  filePicker: $('filePicker'),
  fileLimitHint: $('fileLimitHint'),
  fileTransferBar: $('fileTransferBar'),
  fileTransferName: $('fileTransferName'),
  fileTransferFill: $('fileTransferFill'),
  fileTransferMeta: $('fileTransferMeta'),
  btnFileCancel: $('btnFileCancel'),
  fileListCount: $('fileListCount'),
  fileList: $('fileList'),

  kbDock: $('kbDock'),
  btnKeyboardDone: $('btnKeyboardDone'),
  liveKeyInput: $('liveKeyInput'),
  pasteCatcher: $('pasteCatcher'),

  clipBanner: $('clipBanner'),
  clipBannerText: $('clipBannerText'),
  btnClipCopy: $('btnClipCopy'),
  btnClipDismiss: $('btnClipDismiss'),

  shortcutPanel: $('shortcutPanel'),
  btnShortcutsHide: $('btnShortcutsHide'),
  textInput: $('textInput'),
  btnTextSend: $('btnTextSend'),
  clipInput: $('clipInput'),
  btnClipSend: $('btnClipSend'),
  btnClipRead: $('btnClipRead'),

  toast: $('toast'),
};

const TOUCH_DEVICE =
  (navigator.maxTouchPoints || 0) > 0 ||
  window.matchMedia('(pointer: coarse)').matches;

const DOUBLE_TAP_MS = 320;
const TAP_MAX_MS = 260;
const TAP_MAX_MOVE = 12;
const TRACKPAD_SENSITIVITY = 1.4;
const DIRECT_PRESS_DELAY = 70;
const DIRECT_MOVE_THRESHOLD = 10;
const TOUCH_WHEEL_SCALE = 6.0;
const WHEEL_DETENT = 120;
const WHEEL_ACCUM_STEP = 60;

const state = {
  ws: null,
  wsReady: false,
  authed: false,
  clientId: null,
  token: '',
  hosts: [],
  hostId: null,
  hostName: '',

  inSession: false,
  pc: null,
  mouseDC: null,
  ctrlDC: null,
  fileDC: null,
  pendingCandidates: [],
  iceServers: [],
  configLoaded: false,
  media: { w: 0, h: 0 },
  monitor: null,
  monitors: [],

  touchMode: TOUCH_DEVICE ? 'trackpad' : 'direct',
  stickyMods: new Set(),
  liveKeyboard: false,
  keyboardLocked: false,
  remoteAltTabActive: false,

  rtt: null,
  fps: 0,
  kbps: 0,
  encoder: '',
  statFps: 0,
  statKbps: 0,
  codecName: '',
  pairInfo: null,
  statsPrev: null,
  inputSentTick: 0,
  telemetryUaSent: false,
  stallTicks: 0,
  lastKfRequestAt: 0,
  packetsLost: 0,
  packetsReceived: 0,
  framesDecoded: 0,
  framesDropped: 0,
  jitterMs: 0,
  freezeCount: 0,
  decoderImpl: '',
  zeroWidthSince: 0,
  lastClip: '',
  lastLocalClipSig: '',
  lastRemoteClipText: '',
  clipSyncBusy: false,
  pendingClipAcks: new Map(),
  pendingClipImg: null,
  ctrlHeldPhysical: false,
  pendingCtrlVPaste: null,

  pingTimer: null,
  statsTimer: null,
  initialKfTimer: null,
  wsPingTimer: null,
  wsPongTimer: null,
  wsConnectTimer: null,
  offerTimeoutTimer: null,
  webrtcConnectTimer: null,

  filePanelOpen: false,
  fileMaxBytes: 524288000,
  fileDir: '',
  fileList: [],
  activeUpload: null,
  activeDownload: null,
  uploadQueue: [],
};

/* =========================================================================
 * Utilities
 * ========================================================================= */

function round4(n) {
  return Math.round(n * 10000) / 10000;
}

function clamp01(n) {
  return n < 0 ? 0 : n > 1 ? 1 : n;
}

let toastTimer = null;
function showToast(text, kind = '', ms = 2600) {
  if (!els.toast) return;
  els.toast.textContent = text;
  els.toast.className = 'toast' + (kind ? ' ' + kind : '');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => els.toast.classList.add('hidden'), ms);
}

function setConnectStatus(text, kind = 'off') {
  els.connectStatus.textContent = text;
  els.connectDot.className = 'dot ' + kind;
}

function setHudConn(status) {
  els.hudStatus.textContent = status;
  const map = {
    connected: 'ok',
    connecting: 'warn',
    new: 'warn',
    disconnected: 'warn',
    failed: 'err',
    closed: 'err',
  };
  els.hudStatusDot.className = 'dot ' + (map[status] || '');
}

/* =========================================================================
 * Signaling (WebSocket)
 * ========================================================================= */

function wsUrl() {
  const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
  return `${proto}//${location.host}/ws`;
}

async function loadConfig() {
  try {
    const res = await fetch('/api/config', { cache: 'no-store' });
    if (res.ok) {
      const data = await res.json();
      if (Array.isArray(data.iceServers)) state.iceServers = data.iceServers;
    }
  } catch (err) {
    console.warn('Failed to load /api/config', err);
  } finally {
    state.configLoaded = true;
  }
}

function sendSignal(obj) {
  if (state.ws && state.ws.readyState === WebSocket.OPEN) {
    try {
      state.ws.send(JSON.stringify(obj));
      return true;
    } catch (err) {
      return false;
    }
  }
  return false;
}

function clearWsTimers() {
  if (state.wsPingTimer) {
    clearInterval(state.wsPingTimer);
    state.wsPingTimer = null;
  }
  if (state.wsPongTimer) {
    clearTimeout(state.wsPongTimer);
    state.wsPongTimer = null;
  }
  if (state.wsConnectTimer) {
    clearTimeout(state.wsConnectTimer);
    state.wsConnectTimer = null;
  }
}

function clearSessionConnectTimers() {
  if (state.offerTimeoutTimer) {
    clearTimeout(state.offerTimeoutTimer);
    state.offerTimeoutTimer = null;
  }
  if (state.webrtcConnectTimer) {
    clearTimeout(state.webrtcConnectTimer);
    state.webrtcConnectTimer = null;
  }
}

function isRateLimited() {
  return typeof state.rateLimitedUntil === 'number' && Date.now() < state.rateLimitedUntil;
}

function reconnectSignalingFallback(statusText) {
  resetConnectButton('Reconnect');
  setConnectStatus(statusText || 'Signaling timed out — tap Reconnect', 'err');
}

function discardWs(ws) {
  if (!ws) return;
  try {
    ws.onopen = null;
    ws.onmessage = null;
    ws.onerror = null;
    ws.onclose = null;
    ws.close();
  } catch (err) {
    /* ignore */
  }
  if (state.ws === ws) state.ws = null;
  state.wsReady = false;
  state.authed = false;
  state.clientId = null;
}

function sendWsProbe(timeoutMs = 5000) {
  const ws = state.ws;
  if (!ws || ws.readyState !== WebSocket.OPEN) return;
  sendSignal({ type: 'ws_ping' });
  if (!state.wsPongTimer) {
    state.wsPongTimer = setTimeout(() => {
      state.wsPongTimer = null;
      if (state.ws !== ws) return;
      if (ws.readyState !== WebSocket.OPEN) return;
      showToast('Signaling connection went stale — reconnecting…', 'error', 3200);
      if (state.inSession && (!state.ctrlDC || state.ctrlDC.readyState !== 'open')) {
        endSession('Signaling timed out — reconnecting…', false);
      }
      clearWsTimers();
      discardWs(ws);
      const token = els.tokenInput ? els.tokenInput.value.trim() : '';
      if (token && !isRateLimited()) {
        connectToServer();
      } else {
        reconnectSignalingFallback('Signaling timed out — tap Reconnect');
      }
    }, timeoutMs);
  }
}

function startWsHeartbeat() {
  if (state.wsPingTimer) return;
  state.wsPingTimer = setInterval(() => sendWsProbe(5000), 15000);
}

function startWebrtcConnectTimer() {
  if (state.webrtcConnectTimer) {
    clearTimeout(state.webrtcConnectTimer);
    state.webrtcConnectTimer = null;
  }
  state.webrtcConnectTimer = setTimeout(() => {
    state.webrtcConnectTimer = null;
    if (!state.inSession) return;
    const ctrlOpen = state.ctrlDC && state.ctrlDC.readyState === 'open';
    if (!ctrlOpen && els.remoteVideo.videoWidth === 0) {
      endSession('WebRTC connection timed out — tap Connect to retry', true);
    }
  }, 12000);
}

function connectToServer() {
  const token = els.tokenInput.value.trim();
  if (!token) {
    setConnectStatus('Please enter the server token', 'err');
    return;
  }

  if (isRateLimited()) {
    const waitSec = Math.ceil((state.rateLimitedUntil - Date.now()) / 1000);
    setConnectStatus(`Too many failed attempts — try again in ${waitSec}s`, 'err');
    resetConnectButton('Connect to Server');
    return;
  }

  state.token = token;
  try {
    if (els.saveToken.checked) {
      localStorage.setItem('campusdesk.token', token);
      localStorage.setItem('campusdesk.saveToken', '1');
    } else {
      localStorage.removeItem('campusdesk.token');
      localStorage.setItem('campusdesk.saveToken', '0');
    }
  } catch (err) {
    /* storage may be unavailable in private mode */
  }

  if (state.ws) {
    try {
      state.ws.onclose = null;
      state.ws.onmessage = null;
      state.ws.close();
    } catch (err) {
      /* ignore */
    }
    state.ws = null;
  }
  clearWsTimers();

  state.authed = false;
  state.clientId = null;
  state.wsReady = false;
  state.hosts = [];
  renderHosts();
  els.btnConnect.disabled = true;
  els.btnConnect.classList.remove('secondary');
  els.btnConnect.textContent = 'Connecting…';
  setConnectStatus('Connecting to signaling server…', 'warn');
  loadConfig();

  let ws;
  try {
    ws = new WebSocket(wsUrl());
  } catch (err) {
    resetConnectButton('Reconnect');
    setConnectStatus('Unable to open WebSocket', 'err');
    return;
  }
  state.ws = ws;

  if (state.wsConnectTimer) {
    clearTimeout(state.wsConnectTimer);
    state.wsConnectTimer = null;
  }
  state.wsConnectTimer = setTimeout(() => {
    state.wsConnectTimer = null;
    if (state.ws !== ws || state.authed) return;
    clearWsTimers();
    discardWs(ws);
    resetConnectButton('Reconnect');
    setConnectStatus('Signaling connection timed out — tap Reconnect', 'err');
    showToast('Signaling connection timed out — tap Reconnect', 'error', 3200);
  }, 8000);

  ws.onopen = () => {
    if (state.ws !== ws) return;
    state.wsReady = true;
    try {
      ws.send(JSON.stringify({ type: 'auth', role: 'client', token }));
    } catch (err) {
      /* ignore */
    }
  };

  ws.onmessage = (ev) => {
    if (state.ws !== ws) return;
    if (state.wsPongTimer) {
      clearTimeout(state.wsPongTimer);
      state.wsPongTimer = null;
    }
    handleSignal(ev.data);
  };

  ws.onerror = () => {
    if (state.ws !== ws) return;
    setConnectStatus('Signaling connection error', 'err');
  };

  ws.onclose = (ev) => {
    if (state.ws !== ws) return;
    clearWsTimers();
    state.ws = null;
    state.wsReady = false;
    state.authed = false;
    state.clientId = null;
    resetConnectButton('Reconnect');
    if (state.inSession) {
      endSession('Signaling connection closed', false);
    }
    const rateLimited =
      (ev && ev.code === 4429) ||
      (typeof state.rateLimitedUntil === 'number' && Date.now() < state.rateLimitedUntil);
    if (rateLimited) {
      setConnectStatus('Too many failed attempts — please wait', 'err');
    } else {
      setConnectStatus('Signaling disconnected — reconnect to continue', 'err');
    }
    updateHosts([]);
  };
}

function resetConnectButton(label) {
  els.btnConnect.disabled = false;
  els.btnConnect.classList.remove('secondary');
  els.btnConnect.textContent = label || 'Connect to Server';
}

function handleSignal(raw) {
  let msg;
  try {
    msg = JSON.parse(raw);
  } catch (err) {
    return;
  }
  if (!msg || typeof msg.type !== 'string') return;

  switch (msg.type) {
    case 'auth_ok':
      state.authed = true;
      state.clientId = msg.clientId || null;
      clearWsTimers();
      startWsHeartbeat();
      els.btnConnect.disabled = false;
      els.btnConnect.classList.add('secondary');
      els.btnConnect.textContent = 'Connected · Reconnect';
      setConnectStatus('Connected — tap Connect on a host below', 'ok');
      updateHosts(msg.hosts || []);
      break;

    case 'host_list':
      updateHosts(msg.hosts || []);
      break;

    case 'offer':
      handleOffer(msg);
      break;

    case 'answer':
      handleAnswer(msg);
      break;

    case 'ice':
      handleRemoteIce(msg);
      break;

    case 'host_disconnect':
      if (state.inSession && (!msg.hostId || msg.hostId === state.hostId)) {
        if (msg.reason === 'max_clients_reached') {
          endSession('Host is full (max concurrent devices reached)', false);
          showToast('Host is full (max concurrent devices reached)', 'error', 3600);
        } else {
          endSession('Host closed the session', false);
        }
      }
      break;

    case 'ws_pong':
      break;

    case 'error':
      handleServerError(msg);
      break;

    default:
      break;
  }
}

function handleServerError(msg) {
  if (state.wsConnectTimer) {
    clearTimeout(state.wsConnectTimer);
    state.wsConnectTimer = null;
  }
  const code = msg.code || 'error';
  const text = msg.message || '';
  if (code === 'unauthorized') {
    state.authed = false;
    state.clientId = null;
    state.hosts = [];
    resetConnectButton('Connect to Server');
    updateHosts([]);
    setConnectStatus('Unauthorized — invalid token', 'err');
  } else if (code === 'rate_limited') {
    const retryAfter = Math.max(1, Number(msg.retryAfter || msg.retry_after) || 10);
    state.authed = false;
    state.clientId = null;
    state.hosts = [];
    state.rateLimitedUntil = Date.now() + retryAfter * 1000;
    if (state.ws) {
      const ws = state.ws;
      state.ws = null;
      try {
        ws.onclose = null;
        ws.onmessage = null;
        ws.close(4429, 'rate_limited');
      } catch (err) {
        /* ignore */
      }
    }
    resetConnectButton('Connect to Server');
    updateHosts([]);
    setConnectStatus(text || 'Too many failed attempts — please wait', 'err');
    showToast(text || 'Too many failed attempts — please wait', 'error', 3600);
    return;
  }
  showToast(`${code}: ${text || 'server error'}`, 'error', 3200);
}

/* =========================================================================
 * Host discovery UI
 * ========================================================================= */

function renderHosts() {
  els.hostCount.textContent = String(state.hosts.length);
  const list = els.hostList;
  if (!state.authed) {
    list.innerHTML = '<div class="empty">Connect to the server to discover hosts.</div>';
    return;
  }
  if (!state.hosts.length) {
    list.innerHTML =
      '<div class="empty">No hosts online yet.<br>Start CampusDesk Host on the Windows PC.</div>';
    return;
  }
  list.innerHTML = '';
  for (const host of state.hosts) {
    const item = document.createElement('div');
    item.className = 'host-item';

    const info = document.createElement('div');
    info.className = 'host-info';

    const name = document.createElement('div');
    name.className = 'host-name';
    name.textContent = host.hostName || host.hostId;

    const meta = document.createElement('div');
    meta.className = 'host-meta';
    const screen = host.screen || {};
    const res =
      screen.width && screen.height
        ? `${screen.width}x${screen.height}`
        : 'resolution unknown';
    meta.textContent = `${host.hostId} · ${res}`;

    info.appendChild(name);
    info.appendChild(meta);

    const btn = document.createElement('button');
    btn.className = 'host-connect-btn';
    btn.type = 'button';
    btn.textContent = 'Connect';
    btn.addEventListener('click', () => connectToHost(host));

    item.appendChild(info);
    item.appendChild(btn);
    list.appendChild(item);
  }
}

function updateHosts(hosts) {
  state.hosts = Array.isArray(hosts) ? hosts : [];
  renderHosts();
  if (
    state.inSession &&
    state.hostId &&
    !state.hosts.some((h) => h.hostId === state.hostId)
  ) {
    endSession('Host went offline', false);
  }
}

/* =========================================================================
 * Session lifecycle
 * ========================================================================= */

function connectToHost(host) {
  if (!state.authed) {
    showToast('Not connected to server', 'error');
    return;
  }
  if (state.inSession) {
    endSession('', true);
  }
  if (state.liveKeyboard) closeLiveKeyboard();
  clearSessionConnectTimers();

  state.hostId = host.hostId;
  state.hostName = host.hostName || host.hostId;
  state.media =
    host.screen && host.screen.width && host.screen.height
      ? { w: host.screen.width, h: host.screen.height }
      : { w: 0, h: 0 };
  state.monitor = null;
  state.monitors = [];
  state.inSession = true;
  state.rtt = null;
  state.fps = 0;
  state.kbps = 0;
  state.encoder = '';
  state.statFps = 0;
  state.statKbps = 0;
  state.codecName = '';
  state.pairInfo = null;
  state.statsPrev = null;
  state.inputSentTick = 0;
  state.telemetryUaSent = false;
  state.stallTicks = 0;
  state.lastKfRequestAt = 0;
  state.packetsLost = 0;
  state.packetsReceived = 0;
  state.framesDecoded = 0;
  state.framesDropped = 0;
  state.jitterMs = 0;
  state.freezeCount = 0;
  state.decoderImpl = '';
  state.zeroWidthSince = 0;
  state.pendingCandidates = [];
  resetClipboardSyncState();
  state.lastLocalClipSig = '';
  state.lastRemoteClipText = '';

  els.overlay.classList.add('hidden');
  els.stage.classList.remove('hidden');
  els.clipBanner.classList.add('hidden');
  els.placeholder.classList.remove('hidden');
  els.placeholderText.textContent = `Connecting to ${state.hostName}…`;
  els.remoteVideo.srcObject = null;
  els.hudTitle.textContent = state.hostName;
  setHudConn('connecting');
  updateHud();

  if (!state.configLoaded) loadConfig();
  sendSignal({ type: 'connect', hostId: host.hostId });

  state.offerTimeoutTimer = setTimeout(() => {
    state.offerTimeoutTimer = null;
    if (!state.inSession || state.hostId !== host.hostId || state.pc) return;
    showToast('No response from host — reconnecting signaling…', 'error', 3200);
    const ws = state.ws;
    endSession('No response from host — reconnecting signaling…', false);
    clearWsTimers();
    if (ws) discardWs(ws);
    const token = els.tokenInput ? els.tokenInput.value.trim() : '';
    if (token && !isRateLimited()) {
      connectToServer();
    } else {
      reconnectSignalingFallback('Signaling timed out — tap Reconnect');
    }
  }, 5000);
  startWebrtcConnectTimer();

  setTimeout(() => {
    try {
      els.inputLayer.focus({ preventScroll: true });
    } catch (err) {
      /* ignore */
    }
  }, 60);
}

function closePeer() {
  const pc = state.pc;
  const mdc = state.mouseDC;
  const cdc = state.ctrlDC;
  const fdc = state.fileDC;
  state.pc = null;
  state.mouseDC = null;
  state.ctrlDC = null;
  state.fileDC = null;
  state.statsPrev = null;
  state.pendingCandidates = [];
  state.keyboardLocked = false;
  state.remoteAltTabActive = false;
  stopTimers();
  clearSessionConnectTimers();
  resetFileTransferState();
  resetClipboardSyncState();

  for (const dc of [mdc, cdc, fdc]) {
    if (!dc) continue;
    try {
      dc.onmessage = null;
      dc.onopen = null;
      dc.onclose = null;
      dc.onerror = null;
      dc.close();
    } catch (err) {
      /* ignore */
    }
  }
  if (pc) {
    try {
      pc.ontrack = null;
      pc.ondatachannel = null;
      pc.onicecandidate = null;
      pc.onconnectionstatechange = null;
      pc.oniceconnectionstatechange = null;
      pc.close();
    } catch (err) {
      /* ignore */
    }
  }
  moveQueue.abs = null;
  moveQueue.relDx = 0;
  moveQueue.relDy = 0;
  pressedButtons.clear();
  wheelAccum.x = 0;
  wheelAccum.y = 0;
  cancelDirectTimer();
  if (state.initialKfTimer) {
    clearTimeout(state.initialKfTimer);
    state.initialKfTimer = null;
  }
  touch.pointers.clear();
  touch.mode = 'idle';
  touch.centroid = null;
  touch.directId = null;
  touch.directPending = false;
  touch.directPressed = false;
  touch.scrollAccumX = 0;
  touch.scrollAccumY = 0;
}

function endSession(reason, notifyServer = true) {
  if (!state.inSession && !state.pc) return;

  sendControl({ t: 'reset' });
  unlockFullscreenKeyboard();
  if (notifyServer && state.hostId) {
    sendSignal({ type: 'disconnect', hostId: state.hostId });
  }
  closePeer();
  clearSessionConnectTimers();
  resetFileTransferState();
  resetClipboardSyncState();
  state.lastLocalClipSig = '';
  state.lastRemoteClipText = '';
  clearStickyModifiers(false);
  closeLiveKeyboard();

  state.inSession = false;
  state.hostId = null;
  state.hostName = '';
  state.rtt = null;
  state.fps = 0;
  state.kbps = 0;
  state.encoder = '';
  state.statFps = 0;
  state.statKbps = 0;
  state.codecName = '';
  state.pairInfo = null;
  state.statsPrev = null;
  state.inputSentTick = 0;
  state.telemetryUaSent = false;
  state.stallTicks = 0;
  state.lastKfRequestAt = 0;
  state.packetsLost = 0;
  state.packetsReceived = 0;
  state.framesDecoded = 0;
  state.framesDropped = 0;
  state.jitterMs = 0;
  state.freezeCount = 0;
  state.decoderImpl = '';
  state.zeroWidthSince = 0;
  state.monitor = null;
  state.monitors = [];

  els.remoteVideo.srcObject = null;
  els.stage.classList.add('hidden');
  toggleShortcuts(false);
  els.clipBanner.classList.add('hidden');
  els.overlay.classList.remove('hidden');
  els.hudTitle.textContent = 'CampusDesk';
  renderHosts();
  updateHud();
  if (reason) showToast(reason);
}

/* =========================================================================
 * WebRTC peer connection (Host-initiated offer)
 * ========================================================================= */

function setupDataChannel(channel) {
  const name = channel.label;
  if (name === 'mouse-move') {
    state.mouseDC = channel;
    channel.onclose = () => {
      if (state.mouseDC === channel) state.mouseDC = null;
    };
    channel.onerror = () => {};
  } else if (name === 'control') {
    state.ctrlDC = channel;
    channel.onmessage = (ev) => handleControlMessage(ev.data);
    channel.onerror = () => {};
    channel.onclose = () => {
      if (state.ctrlDC === channel) state.ctrlDC = null;
    };
    let opened = false;
    const onOpen = () => {
      if (opened || state.ctrlDC !== channel) return;
      opened = true;
      clearSessionConnectTimers();
      sendControl({ t: 'ping', ts: Date.now() });
      startTimers();
      setHudConn('connected');
      els.placeholder.classList.add('hidden');
      if (state.pc) scheduleInitialKfRequest(state.pc);
    };
    channel.onopen = onOpen;
    if (channel.readyState === 'open') onOpen();
  } else if (name === 'file-transfer') {
    state.fileDC = channel;
    channel.binaryType = 'arraybuffer';
    channel.bufferedAmountLowThreshold = 256 * 1024;
    channel.onmessage = (ev) => handleFileMessage(ev.data);
    channel.onerror = () => {};
    channel.onclose = () => {
      if (state.fileDC !== channel) return;
      state.fileDC = null;
      resetFileTransferState();
      if (state.inSession) showToast('File channel closed', 'error', 3200);
    };
    let opened = false;
    const onOpen = () => {
      if (opened || state.fileDC !== channel) return;
      opened = true;
      if (state.filePanelOpen) requestFileList(false);
    };
    channel.onopen = onOpen;
    if (channel.readyState === 'open') onOpen();
  }
}

function scheduleInitialKfRequest(pc) {
  if (state.initialKfTimer) return;
  state.initialKfTimer = setTimeout(() => {
    state.initialKfTimer = null;
    if (state.pc === pc && !els.remoteVideo.videoWidth) {
      sendControl({ t: 'kf' });
    }
  }, 800);
}

async function handleOffer(msg) {
  if (!state.inSession || msg.hostId !== state.hostId) return;
  if (typeof msg.sdp !== 'string') return;
  if (state.offerTimeoutTimer) {
    clearTimeout(state.offerTimeoutTimer);
    state.offerTimeoutTimer = null;
  }

  if (!state.configLoaded) {
    await loadConfig();
  }

  if (state.pc) closePeer();

  const hostId = msg.hostId;
  let pc;
  try {
    pc = new RTCPeerConnection({ iceServers: state.iceServers });
  } catch (err) {
    showToast('RTCPeerConnection unavailable', 'error');
    return;
  }
  state.pc = pc;
  state.pendingCandidates = [];
  startWebrtcConnectTimer();

  pc.ontrack = (ev) => {
    if (state.pc !== pc) return;
    if (ev.receiver) {
      try {
        if ('playoutDelayHint' in ev.receiver) ev.receiver.playoutDelayHint = 0;
        if ('jitterBufferTarget' in ev.receiver) ev.receiver.jitterBufferTarget = 0;
      } catch (err) {}
    }
    els.remoteVideo.disablePictureInPicture = true;
    els.remoteVideo.muted = true;
    els.remoteVideo.playsInline = true;
    const stream =
      ev.streams && ev.streams[0] ? ev.streams[0] : new MediaStream([ev.track]);
    els.remoteVideo.srcObject = stream;
    els.placeholder.classList.add('hidden');
    const p = els.remoteVideo.play();
    if (p && typeof p.catch === 'function') p.catch(() => {});
    scheduleInitialKfRequest(pc);
  };

  pc.ondatachannel = (ev) => {
    if (state.pc === pc) setupDataChannel(ev.channel);
  };

  pc.onicecandidate = (ev) => {
    if (state.pc !== pc) return;
    if (ev.candidate && ev.candidate.candidate) {
      const c = ev.candidate;
      const mid =
        c.sdpMid != null
          ? c.sdpMid
          : c.sdpMLineIndex != null
            ? String(c.sdpMLineIndex)
            : '0';
      sendSignal({
        type: 'ice',
        hostId,
        candidate: c.candidate,
        mid,
      });
    }
  };

  pc.onconnectionstatechange = () => {
    if (state.pc !== pc) return;
    const st = pc.connectionState;
    setHudConn(st);
    if (st === 'connected') clearSessionConnectTimers();
    if (st === 'failed') {
      showToast('Peer connection failed', 'error', 3500);
    }
  };

  try {
    await pc.setRemoteDescription({ type: 'offer', sdp: msg.sdp });
    if (state.pc !== pc) return;

    const queued = state.pendingCandidates;
    state.pendingCandidates = [];
    for (const cand of queued) {
      try {
        await pc.addIceCandidate(cand);
      } catch (err) {
        /* ignore stale candidate */
      }
    }

    const answer = await pc.createAnswer();
    await pc.setLocalDescription(answer);
    if (state.pc !== pc) return;
    sendSignal({
      type: 'answer',
      hostId,
      sdp: pc.localDescription ? pc.localDescription.sdp : answer.sdp,
    });
  } catch (err) {
    console.error('WebRTC negotiation failed', err);
    showToast('WebRTC negotiation failed: ' + (err && err.message ? err.message : err), 'error', 4000);
  }
}

async function handleAnswer(msg) {
  const pc = state.pc;
  if (!pc || msg.hostId !== state.hostId) return;
  if (pc.signalingState !== 'have-local-offer') return;
  try {
    await pc.setRemoteDescription({ type: 'answer', sdp: msg.sdp });
  } catch (err) {
    console.warn('setRemoteDescription(answer) failed', err);
  }
}

function handleRemoteIce(msg) {
  const pc = state.pc;
  if (!pc || msg.hostId !== state.hostId) return;
  if (!msg.candidate) return;
  const mid = msg.mid != null ? String(msg.mid) : '0';
  const candidate = {
    candidate: msg.candidate,
    sdpMid: mid,
    sdpMLineIndex: null,
  };
  if (!pc.remoteDescription) {
    state.pendingCandidates.push(candidate);
    return;
  }
  pc.addIceCandidate(candidate).catch(() => {});
}

function handleControlMessage(data) {
  if (typeof data !== 'string') return;
  let msg;
  try {
    msg = JSON.parse(data);
  } catch (err) {
    return;
  }
  if (!msg || typeof msg.t !== 'string') return;

  switch (msg.t) {
    case 'pong':
      if (typeof msg.ts === 'number') {
        state.rtt = Math.max(0, Date.now() - msg.ts);
      }
      if (typeof msg.fps === 'number') state.fps = msg.fps;
      if (typeof msg.kbps === 'number') state.kbps = msg.kbps;
      if (typeof msg.encoder === 'string') state.encoder = msg.encoder;
      updateHud();
      break;

    case 'meta':
      handleMeta(msg);
      break;

    case 'clip':
      if (typeof msg.text === 'string') handleRemoteClip(msg.text);
      break;

    case 'clip_ack': {
      const pending = state.pendingClipAcks.get(msg.id);
      if (pending) {
        pending.resolve({ ok: msg.ok !== false, id: msg.id, msg });
      }
      break;
    }

    default:
      break;
  }
}

function handleMeta(msg) {
  if (
    typeof msg.w === 'number' &&
    msg.w > 0 &&
    typeof msg.h === 'number' &&
    msg.h > 0
  ) {
    state.media = { w: msg.w, h: msg.h };
  }

  if (Array.isArray(msg.monitors)) {
    const list = [];
    for (const raw of msg.monitors) {
      if (!raw || typeof raw !== 'object') continue;
      const id = Number(raw.id);
      if (!Number.isFinite(id)) continue;
      list.push({
        id,
        w: Number(raw.w) > 0 ? Number(raw.w) : 0,
        h: Number(raw.h) > 0 ? Number(raw.h) : 0,
        primary: Boolean(raw.primary),
      });
    }
    state.monitors = list;
  }

  if (msg.monitor != null && Number.isFinite(Number(msg.monitor))) {
    state.monitor = Number(msg.monitor);
  }

  if (state.monitors.length > 0) {
    const known = state.monitors.some((m) => m.id === state.monitor);
    if (!known) {
      const primary = state.monitors.find((m) => m.primary);
      state.monitor = primary ? primary.id : state.monitors[0].id;
    }
  }

  updateHud();
}

/* =========================================================================
 * DataChannel senders
 * ========================================================================= */

const INPUT_MESSAGE_TYPES = new Set([
  'mm',
  'mr',
  'mb',
  'mw',
  'kb',
  'text',
]);

function sendControl(obj) {
  const dc = state.ctrlDC;
  if (dc && dc.readyState === 'open') {
    try {
      dc.send(JSON.stringify(obj));
      if (obj && INPUT_MESSAGE_TYPES.has(obj.t)) {
        state.inputSentTick += 1;
      }
      return true;
    } catch (err) {
      return false;
    }
  }
  return false;
}

function sendMouse(obj) {
  const dc = state.mouseDC;
  if (dc && dc.readyState === 'open') {
    try {
      dc.send(JSON.stringify(obj));
      if (obj && INPUT_MESSAGE_TYPES.has(obj.t)) {
        state.inputSentTick += 1;
      }
      return true;
    } catch (err) {
      return false;
    }
  }
  return false;
}

const moveQueue = {
  abs: null,
  relDx: 0,
  relDy: 0,
  scheduled: false,
};
let lastFlushTime = 0;

function scheduleFlush() {
  if (moveQueue.scheduled) return;
  moveQueue.scheduled = true;
  requestAnimationFrame(flushMoves);
}

function queueAbsMove(x, y) {
  moveQueue.abs = { x, y };
  scheduleFlush();
}

function queueRelMove(dx, dy) {
  moveQueue.relDx += dx;
  moveQueue.relDy += dy;
  scheduleFlush();
}

function flushMoves(ts) {
  moveQueue.scheduled = false;
  const now = typeof ts === 'number' ? ts : performance.now();
  if (lastFlushTime && now - lastFlushTime < 8) {
    // Cap at roughly 120Hz even if rAF fires faster
    scheduleFlush();
    return;
  }
  lastFlushTime = now;

  const mouseOpen =
    state.mouseDC && state.mouseDC.readyState === 'open';

  if (moveQueue.abs) {
    if (mouseOpen) {
      const { x, y } = moveQueue.abs;
      moveQueue.abs = null;
      sendMouse({ t: 'mm', x: round4(x), y: round4(y) });
    } else {
      moveQueue.abs = null;
    }
  }

  if (!mouseOpen) {
    moveQueue.relDx = 0;
    moveQueue.relDy = 0;
    return;
  }

  if (moveQueue.relDx || moveQueue.relDy) {
    const dx = Math.round(moveQueue.relDx);
    const dy = Math.round(moveQueue.relDy);
    moveQueue.relDx -= dx;
    moveQueue.relDy -= dy;
    if (dx || dy) sendMouse({ t: 'mr', dx, dy });
  }
}

/* =========================================================================
 * HUD & statistics
 * ========================================================================= */

function startTimers() {
  stopTimers();
  state.pingTimer = setInterval(() => {
    if (state.inSession) sendControl({ t: 'ping', ts: Date.now() });
  }, 1000);
  state.statsTimer = setInterval(() => {
    collectStats();
  }, 1000);
  updateHud();
}

function stopTimers() {
  if (state.pingTimer) {
    clearInterval(state.pingTimer);
    state.pingTimer = null;
  }
  if (state.statsTimer) {
    clearInterval(state.statsTimer);
    state.statsTimer = null;
  }
}

function classifyRoute() {
  const info = state.pairInfo;
  if (!info || !info.local || !info.remote) return '—';
  const lt = info.local.candidateType || '';
  const rt = info.remote.candidateType || '';
  if (lt === 'relay' || rt === 'relay') return 'Relay (TURN)';
  if (lt === 'srflx' || rt === 'srflx') return 'STUN (P2P)';
  if (lt === 'host' && rt === 'host') return 'Direct LAN (P2P)';
  if (lt === 'prflx' || rt === 'prflx') return 'Direct P2P';
  return `${lt || '?'} → ${rt || '?'}`;
}

function formatCandidate(c) {
  if (!c) return null;
  const base = `${c.candidateType || '?'} ${c.address || c.ip || '?'}:${c.port || '?'}`;
  return c.protocol ? `${base} (${c.protocol})` : base;
}

function activeMonitorIndex() {
  const monitors = state.monitors;
  if (!Array.isArray(monitors) || !monitors.length) return -1;
  let idx = monitors.findIndex((m) => m.id === state.monitor);
  if (idx < 0) idx = monitors.findIndex((m) => m.primary);
  return idx < 0 ? 0 : idx;
}

function updateMonitorHud() {
  const monitors = state.monitors;
  const multiple = Array.isArray(monitors) && monitors.length > 1;
  if (els.btnMonitor) {
    els.btnMonitor.classList.toggle('hidden', !multiple);
    if (multiple) {
      const idx = activeMonitorIndex();
      els.btnMonitor.textContent = `Screen ${idx + 1}/${monitors.length}`;
      els.btnMonitor.title = 'Switch to next monitor';
      els.btnMonitor.disabled = !state.inSession;
    }
  }
  if (els.hudMonitorK) els.hudMonitorK.classList.toggle('hidden', !multiple);
  if (els.hudMonitor) {
    els.hudMonitor.classList.toggle('hidden', !multiple);
    if (multiple) {
      const idx = activeMonitorIndex();
      const m = monitors[idx];
      const dims = m && m.w && m.h ? ` · ${m.w}×${m.h}` : '';
      els.hudMonitor.textContent = `${idx + 1}/${monitors.length}${dims}`;
    }
  }
}

function switchToNextMonitor() {
  if (!state.inSession) return;
  const monitors = state.monitors;
  if (!Array.isArray(monitors) || monitors.length <= 1) return;
  const currentIdx = activeMonitorIndex();
  const nextIdx = (currentIdx + 1) % monitors.length;
  const next = monitors[nextIdx];
  if (!next) return;
  if (!sendControl({ t: 'mon', id: next.id })) {
    showToast('Not connected to host', 'error');
    return;
  }
  state.monitor = next.id;
  updateHud();
  const dims = next.w && next.h ? ` (${next.w}×${next.h})` : '';
  showToast(`Switching to Screen ${nextIdx + 1}${dims}…`, '', 2400);
  setTimeout(() => {
    if (state.inSession) sendControl({ t: 'kf' });
  }, 600);
}

function onRemoteVideoResize() {
  const vw = els.remoteVideo.videoWidth;
  const vh = els.remoteVideo.videoHeight;
  if (vw > 0 && vh > 0) {
    state.media = { w: vw, h: vh };
  }
  updateHud();
}

function updateHud() {
  els.hudIce.textContent = classifyRoute();
  els.hudRtt.textContent =
    state.rtt == null ? '—' : `${Math.round(state.rtt)} ms`;
  if (state.statsPrev) {
    const decFps = Math.max(0, Math.round(state.statFps || 0));
    let fpsText = state.fps
      ? `${decFps} / ${Math.round(state.fps)} fps`
      : `${decFps} fps`;
    if (state.framesDropped > 0) {
      fpsText = `${fpsText} · drop ${state.framesDropped}`;
    }
    els.hudFps.textContent = fpsText;
  } else {
    const fps = state.fps || state.statFps;
    els.hudFps.textContent = fps ? `${Math.round(fps)} fps` : '—';
  }
  const kbps = state.kbps || state.statKbps;
  let rateText = kbps ? `${Math.round(kbps)} kbps` : '';
  if (state.packetsLost > 0) {
    rateText = rateText
      ? `${rateText} · loss ${state.packetsLost}`
      : `loss ${state.packetsLost}`;
  }
  els.hudKbps.textContent = rateText || '—';
  const enc = state.encoder || state.codecName;
  els.hudEncoder.textContent = enc || state.decoderImpl || '—';
  els.hudEncoder.title = state.decoderImpl
    ? `Decoder: ${state.decoderImpl}`
    : '';
  els.hudRtt.title = state.jitterMs
    ? `Jitter: ${Math.round(state.jitterMs)} ms`
    : '';
  const modeLabel = state.touchMode === 'trackpad' ? 'Trackpad' : 'Direct';
  els.hudMode.textContent = modeLabel;
  els.btnMode.textContent = `Mode: ${modeLabel}`;
  if (isFullscreen()) {
    els.btnFullscreen.textContent = state.keyboardLocked
      ? 'Exit FS · Locked'
      : 'Exit Fullscreen';
    els.btnFullscreen.classList.add('active');
  } else {
    els.btnFullscreen.textContent = 'Fullscreen';
    els.btnFullscreen.classList.remove('active');
  }
  updateMonitorHud();
}

async function collectStats() {
  if (state.inSession && els.remoteVideo.srcObject && els.remoteVideo.paused) {
    els.remoteVideo.play().catch(() => {});
  }
  const pc = state.pc;
  if (!pc) return;
  let report;
  try {
    report = await pc.getStats();
  } catch (err) {
    return;
  }
  if (state.pc !== pc) return;

  const byId = new Map();
  let inbound = null;
  let transport = null;
  report.forEach((r) => {
    byId.set(r.id, r);
    if (r.type === 'inbound-rtp' && (r.kind === 'video' || r.mediaType === 'video')) {
      inbound = r;
    } else if (r.type === 'transport') {
      transport = r;
    }
  });

  let inboundTelemetry = {
    pkts: null,
    dPkts: null,
    lost: null,
    dLost: null,
    bytes: null,
    fRecv: null,
    dFRecv: null,
    fDec: null,
    dFDec: null,
    fDrop: null,
    kfDec: null,
    pli: null,
    nack: null,
    fir: null,
    freezes: null,
    freezeDur: null,
    jitterMs: null,
    jbufMs: null,
    decImpl: '',
  };

  if (inbound) {
    if (inbound.codecId && byId.has(inbound.codecId)) {
      const codec = byId.get(inbound.codecId);
      if (codec && codec.mimeType) {
        state.codecName = codec.mimeType.replace('video/', '').toUpperCase();
      }
    }

    const now = performance.now();
    const prev = state.statsPrev;
    if (typeof inbound.framesDecoded === 'number') {
      state.framesDecoded = inbound.framesDecoded;
    }
    if (typeof inbound.packetsLost === 'number') {
      state.packetsLost = Math.max(0, Math.round(inbound.packetsLost));
    }
    if (typeof inbound.packetsReceived === 'number') {
      state.packetsReceived = inbound.packetsReceived;
    }
    if (typeof inbound.framesDropped === 'number') {
      state.framesDropped = inbound.framesDropped;
    }
    if (typeof inbound.jitter === 'number') {
      state.jitterMs = Math.max(0, inbound.jitter * 1000);
    }
    if (typeof inbound.freezeCount === 'number') {
      state.freezeCount = inbound.freezeCount;
    }
    if (typeof inbound.decoderImplementation === 'string') {
      state.decoderImpl = inbound.decoderImplementation;
    }

    let dFramesDecoded = 0;
    let dPackets = 0;
    let dFramesReceived = 0;
    let dLost = 0;
    let jbufMs = null;
    let haveFrameDelta = false;
    if (prev && prev.time != null) {
      const dt = (now - prev.time) / 1000;
      if (dt > 0.2) {
        if (typeof inbound.bytesReceived === 'number' && prev.bytes != null) {
          const dBytes = inbound.bytesReceived - prev.bytes;
          state.statKbps = Math.max(0, Math.round((dBytes * 8) / dt / 1000));
        }
        if (
          typeof inbound.framesDecoded === 'number' &&
          prev.frames != null
        ) {
          dFramesDecoded = Math.max(
            0,
            inbound.framesDecoded - prev.frames
          );
          haveFrameDelta = true;
          state.statFps = Math.max(0, Math.round(dFramesDecoded / dt));
        }
        if (
          typeof inbound.packetsReceived === 'number' &&
          prev.packetsReceived != null
        ) {
          dPackets = Math.max(
            0,
            inbound.packetsReceived - prev.packetsReceived
          );
        }
        if (
          typeof inbound.framesReceived === 'number' &&
          prev.framesReceived != null
        ) {
          dFramesReceived = Math.max(
            0,
            inbound.framesReceived - prev.framesReceived
          );
        }
        if (
          typeof inbound.packetsLost === 'number' &&
          prev.packetsLost != null
        ) {
          dLost = Math.max(0, inbound.packetsLost - prev.packetsLost);
        }
        if (
          typeof inbound.jitterBufferDelay === 'number' &&
          typeof inbound.jitterBufferEmittedCount === 'number' &&
          prev.jbufDelay != null &&
          prev.jbufEmitted != null
        ) {
          const dDelay = inbound.jitterBufferDelay - prev.jbufDelay;
          const dEmitted =
            inbound.jitterBufferEmittedCount - prev.jbufEmitted;
          if (dEmitted > 0) {
            jbufMs = Math.round((dDelay / dEmitted) * 10000) / 10;
          }
        }
      }
    }
    if (!haveFrameDelta && typeof inbound.framesPerSecond === 'number') {
      state.statFps = Math.max(0, Math.round(inbound.framesPerSecond));
    }

    state.statsPrev = {
      time: now,
      bytes: inbound.bytesReceived,
      frames: inbound.framesDecoded,
      packetsReceived: inbound.packetsReceived,
      framesReceived: inbound.framesReceived,
      packetsLost: inbound.packetsLost,
      jbufDelay: inbound.jitterBufferDelay,
      jbufEmitted: inbound.jitterBufferEmittedCount,
    };

    inboundTelemetry = {
      pkts:
        typeof inbound.packetsReceived === 'number'
          ? inbound.packetsReceived
          : 0,
      dPkts: dPackets,
      lost:
        typeof inbound.packetsLost === 'number' ? inbound.packetsLost : 0,
      dLost,
      bytes:
        typeof inbound.bytesReceived === 'number' ? inbound.bytesReceived : 0,
      fRecv:
        typeof inbound.framesReceived === 'number'
          ? inbound.framesReceived
          : 0,
      dFRecv: dFramesReceived,
      fDec:
        typeof inbound.framesDecoded === 'number' ? inbound.framesDecoded : 0,
      dFDec: dFramesDecoded,
      fDrop:
        typeof inbound.framesDropped === 'number' ? inbound.framesDropped : 0,
      kfDec:
        typeof inbound.keyFramesDecoded === 'number'
          ? inbound.keyFramesDecoded
          : 0,
      pli: typeof inbound.pliCount === 'number' ? inbound.pliCount : 0,
      nack: typeof inbound.nackCount === 'number' ? inbound.nackCount : 0,
      fir: typeof inbound.firCount === 'number' ? inbound.firCount : 0,
      freezes:
        typeof inbound.freezeCount === 'number' ? inbound.freezeCount : 0,
      freezeDur:
        typeof inbound.totalFreezesDuration === 'number'
          ? inbound.totalFreezesDuration
          : 0,
      jitterMs:
        inbound.jitter != null
          ? Math.round(inbound.jitter * 10000) / 10
          : null,
      jbufMs,
      decImpl: inbound.decoderImplementation || '',
    };

    if (
      state.inSession &&
      state.ctrlDC &&
      state.ctrlDC.readyState === 'open'
    ) {
      const nowMs = Date.now();
      const zeroWidth = els.remoteVideo.videoWidth === 0;
      if (zeroWidth) {
        if (!state.zeroWidthSince) state.zeroWidthSince = nowMs;
      } else {
        state.zeroWidthSince = 0;
      }
      if (dFramesDecoded > 0) {
        state.stallTicks = 0;
      } else if (dPackets > 0) {
        state.stallTicks += 1;
      }
      const zeroWidthStalled =
        zeroWidth && nowMs - state.zeroWidthSince >= 2000;
      const noFramesStalled = dPackets > 0 && dFramesDecoded === 0 && state.stallTicks >= 2;
      if (zeroWidthStalled || noFramesStalled) {
        if (els.remoteVideo.paused && els.remoteVideo.srcObject) {
          els.remoteVideo.play().catch(() => {});
        }
        if (
          !state.lastKfRequestAt ||
          nowMs - state.lastKfRequestAt >= 2000
        ) {
          state.lastKfRequestAt = nowMs;
          state.stallTicks = 0;
          sendControl({ t: 'kf' });
        }
      }
    }
  }

  let pair = null;
  const selectedPairId =
    transport && transport.selectedCandidatePairId
      ? transport.selectedCandidatePairId
      : null;
  report.forEach((r) => {
    if (
      r.type === 'candidate-pair' &&
      r.state === 'succeeded' &&
      (r.nominated || (selectedPairId && r.id === selectedPairId))
    ) {
      pair = r;
    }
  });
  if (!pair) {
    report.forEach((r) => {
      if (!pair && r.type === 'candidate-pair' && r.state === 'succeeded') {
        pair = r;
      }
    });
  }
  if (pair) {
    state.pairInfo = {
      local: byId.get(pair.localCandidateId) || null,
      remote: byId.get(pair.remoteCandidateId) || null,
    };
  }

  const inputSent = state.inputSentTick;
  state.inputSentTick = 0;
  if (state.inSession) {
    const video = els.remoteVideo;
    const telemetry = {
      type: 'telemetry',
      hostId: state.hostId,
      conn: pc.connectionState,
      ice: pc.iceConnectionState,
      route: classifyRoute(),
      localCand: state.pairInfo ? formatCandidate(state.pairInfo.local) : null,
      remoteCand: state.pairInfo ? formatCandidate(state.pairInfo.remote) : null,
      rttMs: state.rtt,
      w: video.videoWidth,
      h: video.videoHeight,
      paused: video.paused,
      readyState: video.readyState,
      ct: Math.round(video.currentTime * 100) / 100,
      inputSent,
      hostFps: state.fps,
      hostKbps: state.kbps,
      decFps: state.statFps,
      rxKbps: state.statKbps,
      ...inboundTelemetry,
    };
    if (!state.telemetryUaSent) {
      telemetry.ua = navigator.userAgent;
    }
    if (sendSignal(telemetry)) {
      state.telemetryUaSent = true;
    }
  }

  updateHud();
}

/* =========================================================================
 * Coordinate mapping (object-fit: contain aware)
 * ========================================================================= */

function getRenderedVideoRect() {
  const layerRect = els.inputLayer.getBoundingClientRect();
  let vw = els.remoteVideo.videoWidth || state.media.w || 0;
  let vh = els.remoteVideo.videoHeight || state.media.h || 0;
  if (!vw || !vh) {
    vw = 16;
    vh = 9;
  }
  const cw = layerRect.width;
  const ch = layerRect.height;
  if (!cw || !ch) return null;
  const scale = Math.min(cw / vw, ch / vh);
  const rw = vw * scale;
  const rh = vh * scale;
  return {
    left: layerRect.left + (cw - rw) / 2,
    top: layerRect.top + (ch - rh) / 2,
    width: rw,
    height: rh,
  };
}

function clientToNormalized(clientX, clientY) {
  const rect = getRenderedVideoRect();
  if (!rect) return { x: 0.5, y: 0.5 };
  return {
    x: clamp01((clientX - rect.left) / rect.width),
    y: clamp01((clientY - rect.top) / rect.height),
  };
}

/* =========================================================================
 * Mouse / wheel keyboard handling (Windows laptop browser)
 * ========================================================================= */

const pressedButtons = new Set();
const wheelAccum = { x: 0, y: 0 };

function mapMouseButton(button) {
  if (button === 0) return 0;
  if (button === 1) return 1;
  if (button === 2) return 2;
  return null;
}

function normalizeWheelDelta(delta, deltaMode) {
  if (deltaMode === 1) return delta * 40;
  if (deltaMode === 2) return delta * 800;
  return delta;
}

function onWheel(e) {
  if (!state.inSession) return;
  if (isFilePanelTarget(e.target)) return;
  e.preventDefault();
  const rawDx = normalizeWheelDelta(e.deltaX || 0, e.deltaMode);
  const rawDy = normalizeWheelDelta(e.deltaY || 0, e.deltaMode);
  if (!rawDx && !rawDy) return;
  // DOM deltaY > 0 = scroll down; Win32 wheel delta is +120 for scroll up.
  const inX = rawDx;
  const inY = -rawDy;

  const isNotch =
    e.deltaMode !== 0 ||
    Math.abs(inX) >= WHEEL_ACCUM_STEP ||
    Math.abs(inY) >= WHEEL_ACCUM_STEP;
  if (isNotch) {
    const dx = Math.round(inX);
    const dy = Math.round(inY);
    if (dx || dy) sendControl({ t: 'mw', dx, dy });
    wheelAccum.x = 0;
    wheelAccum.y = 0;
    return;
  }

  wheelAccum.x += inX;
  wheelAccum.y += inY;
  const stepX = Math.trunc(wheelAccum.x / WHEEL_ACCUM_STEP) * WHEEL_ACCUM_STEP;
  const stepY = Math.trunc(wheelAccum.y / WHEEL_ACCUM_STEP) * WHEEL_ACCUM_STEP;
  if (!stepX && !stepY) return;
  wheelAccum.x -= stepX;
  wheelAccum.y -= stepY;
  sendControl({ t: 'mw', dx: stepX, dy: stepY });
}

function onPointerDown(e) {
  if (!state.inSession) return;
  if (focusClipSyncPending) {
    focusClipSyncPending = false;
    tryAutoReadLocalClipboard(true);
  }
  if (els.remoteVideo.srcObject && els.remoteVideo.paused) {
    els.remoteVideo.play().catch(() => {});
  }
  els.inputLayer.focus({ preventScroll: true });

  if (e.pointerType === 'touch') {
    e.preventDefault();
    handleTouchDown(e);
    return;
  }

  e.preventDefault();
  try {
    els.inputLayer.setPointerCapture(e.pointerId);
  } catch (err) {
    /* ignore */
  }
  const { x, y } = clientToNormalized(e.clientX, e.clientY);
  queueAbsMove(x, y);
  const btn = mapMouseButton(e.button);
  if (btn != null) {
    pressedButtons.add(e.button);
    sendControl({ t: 'mb', b: btn, d: 1, x: round4(x), y: round4(y) });
  }
}

function onPointerMove(e) {
  if (!state.inSession) return;
  if (e.pointerType === 'touch') {
    e.preventDefault();
    handleTouchMove(e);
    return;
  }
  const { x, y } = clientToNormalized(e.clientX, e.clientY);
  queueAbsMove(x, y);
}

function onPointerUp(e) {
  if (e.pointerType === 'touch') {
    e.preventDefault();
    handleTouchUp(e);
    return;
  }
  try {
    els.inputLayer.releasePointerCapture(e.pointerId);
  } catch (err) {
    /* ignore */
  }
  const btn = mapMouseButton(e.button);
  if (btn != null && pressedButtons.has(e.button)) {
    e.preventDefault();
    pressedButtons.delete(e.button);
    const { x, y } = clientToNormalized(e.clientX, e.clientY);
    queueAbsMove(x, y);
    sendControl({ t: 'mb', b: btn, d: 0 });
  }
}

/* ---------- Keyboard ---------- */

const VK_MAP = {
  Escape: 27,
  Tab: 9,
  Enter: 13,
  NumpadEnter: 13,
  Backspace: 8,
  Delete: 46,
  Insert: 45,
  Home: 36,
  End: 35,
  PageUp: 33,
  PageDown: 34,
  ArrowLeft: 37,
  ArrowUp: 38,
  ArrowRight: 39,
  ArrowDown: 40,
  Space: 32,
  CapsLock: 20,
  ShiftLeft: 160,
  ShiftRight: 161,
  ControlLeft: 162,
  ControlRight: 163,
  AltLeft: 164,
  AltRight: 165,
  MetaLeft: 91,
  MetaRight: 92,
  ContextMenu: 93,
  Minus: 189,
  Equal: 187,
  BracketLeft: 219,
  BracketRight: 221,
  Backslash: 220,
  Semicolon: 186,
  Quote: 222,
  Backquote: 192,
  Comma: 188,
  Period: 190,
  Slash: 191,
  NumpadMultiply: 106,
  NumpadAdd: 107,
  NumpadSubtract: 109,
  NumpadDecimal: 110,
  NumpadDivide: 111,
};
for (let i = 0; i < 26; i++) {
  VK_MAP['Key' + String.fromCharCode(65 + i)] = 65 + i;
}
for (let i = 0; i < 10; i++) {
  VK_MAP['Digit' + i] = 48 + i;
  VK_MAP['Numpad' + i] = 96 + i;
}
for (let i = 1; i <= 12; i++) {
  VK_MAP['F' + i] = 111 + i;
}

function codeToVk(code, fallback) {
  if (code && VK_MAP[code] != null) return VK_MAP[code];
  if (fallback && fallback !== 229) return fallback;
  return 0;
}

function isEditableTarget(target) {
  if (!target) return false;
  const tag = target.tagName;
  return (
    tag === 'INPUT' ||
    tag === 'TEXTAREA' ||
    tag === 'SELECT' ||
    target.isContentEditable === true
  );
}

function isFilePanelTarget(target) {
  if (!els.filePanel) return false;
  if (target && els.filePanel.contains(target)) return true;
  const active = document.activeElement;
  return !!(active && els.filePanel.contains(active));
}

function isBrowserLocalShortcut(e, code) {
  if (code === 'F11') return true;
  if (
    (e.ctrlKey || e.metaKey) &&
    (code === 'KeyW' ||
      code === 'KeyT' ||
      code === 'KeyN' ||
      code === 'KeyL' ||
      code === 'Tab')
  ) {
    return true;
  }
  return false;
}

function onKeyDown(e) {
  if (!state.inSession) return;
  const code = e.code || e.key || '';
  if (code === 'ControlLeft' || code === 'ControlRight') state.ctrlHeldPhysical = true;
  if (e.target === els.pasteCatcher) return;
  if (isFilePanelTarget(e.target)) return;
  if (els.remoteVideo.srcObject && els.remoteVideo.paused) {
    els.remoteVideo.play().catch(() => {});
  }
  if (e.target === els.liveKeyInput) return;
  if (isEditableTarget(e.target)) return;
  if (e.isComposing || e.keyCode === 229) return;
  if (e.altKey && !e.ctrlKey && !e.metaKey && code === 'Backquote') {
    e.preventDefault();
    e.stopPropagation();
    state.remoteAltTabActive = true;
    sendControl({ t: 'kb', code: 'Tab', vk: 9, d: 1 });
    return;
  }
  if ((e.ctrlKey || e.metaKey) && !e.altKey && !e.shiftKey && code === 'KeyV') {
    if (navigator.clipboard && typeof navigator.clipboard.read === 'function') {
      e.preventDefault();
      e.stopPropagation();
      (async () => {
        try {
          await tryAutoReadLocalClipboard(true);
        } catch (err) {
          /* ignore */
        }
        sendRemotePasteCombo();
      })();
      return;
    }
    e.stopPropagation();
    beginHttpCtrlVPaste();
    return;
  }
  if (!state.keyboardLocked && !isFullscreen() && isBrowserLocalShortcut(e, code)) {
    return;
  }
  e.preventDefault();
  if (e.repeat) return;
  if (!code) return;
  const vk = codeToVk(code, e.keyCode);
  sendControl({ t: 'kb', code, vk, d: 1 });
}

function onKeyUp(e) {
  if (!state.inSession) return;
  const code = e.code || e.key || '';
  if (code === 'ControlLeft' || code === 'ControlRight') state.ctrlHeldPhysical = false;
  if (e.target === els.pasteCatcher) {
    if (code === 'ControlLeft' || code === 'ControlRight') {
      const vk = codeToVk(code, e.keyCode);
      sendControl({ t: 'kb', code, vk, d: 0 });
    }
    return;
  }
  if (isFilePanelTarget(e.target)) return;
  if (e.target === els.liveKeyInput) return;
  if (isEditableTarget(e.target)) return;
  if (e.isComposing || e.keyCode === 229) return;
  if (code === 'Backquote' && state.remoteAltTabActive) {
    e.preventDefault();
    e.stopPropagation();
    sendControl({ t: 'kb', code: 'Tab', vk: 9, d: 0 });
    return;
  }
  if (!state.keyboardLocked && !isFullscreen() && isBrowserLocalShortcut(e, code)) {
    return;
  }
  e.preventDefault();
  if (code === 'AltLeft' || code === 'AltRight') {
    state.remoteAltTabActive = false;
  }
  if (!code) return;
  const vk = codeToVk(code, e.keyCode);
  sendControl({ t: 'kb', code, vk, d: 0 });
}

/* =========================================================================
 * Touch handling (Trackpad + Direct modes)
 * ========================================================================= */

const touch = {
  pointers: new Map(),
  mode: 'idle', // idle | single | scroll | scroll-wait | drag | direct
  startT: 0,
  moved: 0,
  scrollMoved: 0,
  scrollAccumX: 0,
  scrollAccumY: 0,
  centroid: null,
  lastTapEnd: 0,
  pendingDrag: false,
  dragTimer: null,
  directId: null,
  directPending: false,
  directPressed: false,
  directTimer: null,
};

function twoFingerCentroid() {
  const pts = [];
  for (const p of touch.pointers.values()) {
    pts.push(p);
    if (pts.length === 2) break;
  }
  if (pts.length < 2) return null;
  return { x: (pts[0].x + pts[1].x) / 2, y: (pts[0].y + pts[1].y) / 2 };
}

function cancelDragTimer() {
  if (touch.dragTimer) {
    clearTimeout(touch.dragTimer);
    touch.dragTimer = null;
  }
}

function cancelDirectTimer() {
  if (touch.directTimer) {
    clearTimeout(touch.directTimer);
    touch.directTimer = null;
  }
}

function pressDirect() {
  if (!state.inSession || touch.mode !== 'direct' || !touch.directId) return;
  if (touch.directPressed) return;
  const p = touch.pointers.get(touch.directId);
  if (!p) return;
  cancelDirectTimer();
  touch.directPending = false;
  touch.directPressed = true;
  const { x, y } = clientToNormalized(p.x, p.y);
  queueAbsMove(x, y);
  sendControl({ t: 'mb', b: 0, d: 1, x: round4(x), y: round4(y) });
}

function flushTouchWheel() {
  const stepX = Math.trunc(touch.scrollAccumX / WHEEL_DETENT) * WHEEL_DETENT;
  const stepY = Math.trunc(touch.scrollAccumY / WHEEL_DETENT) * WHEEL_DETENT;
  if (!stepX && !stepY) return;
  touch.scrollAccumX -= stepX;
  touch.scrollAccumY -= stepY;
  sendControl({ t: 'mw', dx: stepX, dy: stepY });
}

function handleTouchDown(e) {
  const now = performance.now();
  const prevCount = touch.pointers.size;
  touch.pointers.set(e.pointerId, {
    x: e.clientX,
    y: e.clientY,
    startX: e.clientX,
    startY: e.clientY,
    startT: now,
  });
  try {
    els.inputLayer.setPointerCapture(e.pointerId);
  } catch (err) {
    /* ignore */
  }

  // A second finger always initiates two-finger scrolling (Trackpad and Direct).
  if (touch.pointers.size === 2) {
    if (touch.mode === 'drag') return; // ignore extra finger during drag
    if (touch.mode === 'direct') {
      cancelDirectTimer();
      if (touch.directPressed) {
        sendControl({ t: 'mb', b: 0, d: 0 });
      }
      touch.directPending = false;
      touch.directPressed = false;
      touch.directId = null;
    }
    touch.mode = 'scroll';
    touch.startT = now;
    touch.scrollMoved = 0;
    touch.scrollAccumX = 0;
    touch.scrollAccumY = 0;
    touch.pendingDrag = false;
    cancelDragTimer();
    touch.centroid = twoFingerCentroid();
    if (touch.centroid) {
      const { x, y } = clientToNormalized(touch.centroid.x, touch.centroid.y);
      queueAbsMove(x, y);
    }
    return;
  }

  if (touch.pointers.size > 2) return;

  if (state.touchMode === 'direct') {
    touch.mode = 'direct';
    touch.directId = e.pointerId;
    touch.moved = 0;
    touch.startT = now;
    touch.directPending = true;
    touch.directPressed = false;
    const { x, y } = clientToNormalized(e.clientX, e.clientY);
    queueAbsMove(x, y);
    cancelDirectTimer();
    touch.directTimer = setTimeout(() => {
      touch.directTimer = null;
      pressDirect();
    }, DIRECT_PRESS_DELAY);
    return;
  }

  // Trackpad mode
  if (prevCount === 0 && touch.pendingDrag && now - touch.lastTapEnd <= DOUBLE_TAP_MS) {
    // Double-tap-and-hold: start left-button drag
    cancelDragTimer();
    touch.pendingDrag = false;
    touch.mode = 'drag';
    touch.moved = 0;
    sendControl({ t: 'mb', b: 0, d: 1 });
    return;
  }

  if (touch.pointers.size === 1) {
    touch.mode = 'single';
    touch.moved = 0;
    touch.startT = now;
  }
}

function handleTouchMove(e) {
  const p = touch.pointers.get(e.pointerId);
  if (!p) return;
  const prevX = p.x;
  const prevY = p.y;
  p.x = e.clientX;
  p.y = e.clientY;
  const pdx = e.clientX - prevX;
  const pdy = e.clientY - prevY;

  if (touch.mode === 'direct') {
    if (e.pointerId === touch.directId) {
      touch.moved += Math.hypot(pdx, pdy);
      if (touch.directPending && touch.moved > DIRECT_MOVE_THRESHOLD) {
        pressDirect();
      }
      const { x, y } = clientToNormalized(e.clientX, e.clientY);
      queueAbsMove(x, y);
    }
    return;
  }

  if (touch.mode === 'single' || touch.mode === 'drag') {
    if (!pdx && !pdy) return;
    touch.moved += Math.hypot(pdx, pdy);
    queueRelMove(pdx * TRACKPAD_SENSITIVITY, pdy * TRACKPAD_SENSITIVITY);
    return;
  }

  if (touch.mode === 'scroll') {
    const c = twoFingerCentroid();
    if (c && touch.centroid) {
      const dx = c.x - touch.centroid.x;
      const dy = c.y - touch.centroid.y;
      if (dx || dy) {
        touch.scrollMoved += Math.hypot(dx, dy);
        // Natural touch scrolling: finger down => wheel up (+),
        // finger left => wheel right (+ on Win32 HWHEEL).
        touch.scrollAccumX -= dx * TOUCH_WHEEL_SCALE;
        touch.scrollAccumY += dy * TOUCH_WHEEL_SCALE;
        flushTouchWheel();
      }
    }
    touch.centroid = c;
  }
}

function handleTouchUp(e) {
  const p = touch.pointers.get(e.pointerId);
  if (!p) return;
  touch.pointers.delete(e.pointerId);
  const now = performance.now();
  const isCancel = e.type === 'pointercancel';

  if (touch.mode === 'direct') {
    if (e.pointerId !== touch.directId) return;
    cancelDirectTimer();
    if (!isCancel) {
      const { x, y } = clientToNormalized(e.clientX, e.clientY);
      queueAbsMove(x, y);
    }
    if (touch.directPending) {
      touch.directPending = false;
      if (!isCancel) {
        const { x, y } = clientToNormalized(e.clientX, e.clientY);
        sendControl({ t: 'mb', b: 0, d: 1, x: round4(x), y: round4(y) });
        sendControl({ t: 'mb', b: 0, d: 0 });
      }
    } else if (touch.directPressed) {
      sendControl({ t: 'mb', b: 0, d: 0 });
    }
    touch.directPressed = false;
    touch.directId = null;
    touch.mode = 'idle';
    return;
  }

  if (touch.mode === 'drag') {
    if (touch.pointers.size === 0) {
      sendControl({ t: 'mb', b: 0, d: 0 });
      touch.mode = 'idle';
      touch.pendingDrag = false;
      cancelDragTimer();
    }
    return;
  }

  if (touch.mode === 'single') {
    if (touch.pointers.size === 0) {
      const dur = now - p.startT;
      if (!isCancel && dur <= TAP_MAX_MS && touch.moved <= TAP_MAX_MOVE) {
        // Single-finger tap -> left click
        sendControl({ t: 'mb', b: 0, d: 1 });
        sendControl({ t: 'mb', b: 0, d: 0 });
        touch.lastTapEnd = now;
        touch.pendingDrag = true;
        cancelDragTimer();
        touch.dragTimer = setTimeout(() => {
          touch.pendingDrag = false;
          touch.dragTimer = null;
        }, DOUBLE_TAP_MS);
      }
      touch.mode = 'idle';
    }
    return;
  }

  if (touch.mode === 'scroll') {
    if (touch.pointers.size === 0) {
      const dur = now - touch.startT;
      if (!isCancel && dur <= TAP_MAX_MS && touch.scrollMoved <= TAP_MAX_MOVE) {
        // Two-finger tap -> right click
        sendControl({ t: 'mb', b: 2, d: 1 });
        sendControl({ t: 'mb', b: 2, d: 0 });
      }
      touch.mode = 'idle';
      touch.centroid = null;
      touch.pendingDrag = false;
      touch.scrollAccumX = 0;
      touch.scrollAccumY = 0;
      cancelDragTimer();
    } else if (touch.pointers.size === 1) {
      // One finger lifted mid-scroll; wait until all fingers are up
      touch.mode = 'scroll-wait';
      touch.centroid = null;
      touch.scrollAccumX = 0;
      touch.scrollAccumY = 0;
    } else {
      touch.centroid = twoFingerCentroid();
    }
    return;
  }

  if (touch.mode === 'scroll-wait' && touch.pointers.size === 0) {
    touch.mode = 'idle';
  }
}

/* =========================================================================
 * Shortcut bar (iPad coding productivity)
 * ========================================================================= */

const MOD_KEYS = {
  ctrl: { code: 'ControlLeft', vk: 162 },
  alt: { code: 'AltLeft', vk: 164 },
  shift: { code: 'ShiftLeft', vk: 160 },
  win: { code: 'MetaLeft', vk: 91 },
};

const COMBO_KEYS = {
  c: { code: 'KeyC', vk: 67 },
  v: { code: 'KeyV', vk: 86 },
  s: { code: 'KeyS', vk: 83 },
  z: { code: 'KeyZ', vk: 90 },
  x: { code: 'KeyX', vk: 88 },
  a: { code: 'KeyA', vk: 65 },
  tab: { code: 'Tab', vk: 9 },
};

function flashButton(btn) {
  btn.classList.add('flash');
  setTimeout(() => btn.classList.remove('flash'), 130);
}

function clearStickyModifiers(sendUp) {
  if (sendUp) {
    for (const mod of state.stickyMods) {
      const info = MOD_KEYS[mod];
      if (info) sendControl({ t: 'kb', code: info.code, vk: info.vk, d: 0 });
    }
  }
  state.stickyMods.clear();
  document
    .querySelectorAll('.mod-btn.active')
    .forEach((b) => b.classList.remove('active'));
}

function setModButtonsActive(mod, active) {
  document.querySelectorAll('.mod-btn[data-mod="' + mod + '"]').forEach((b) => {
    b.classList.toggle('active', active);
  });
}

function toggleShortcuts(show) {
  const panel = els.shortcutPanel;
  const willShow =
    show == null ? panel.classList.contains('hidden') : Boolean(show);
  if (willShow) {
    panel.classList.remove('hidden');
    els.btnShortcutsToggle.classList.add('active');
  } else {
    panel.classList.add('hidden');
    els.btnShortcutsToggle.classList.remove('active');
  }
}

function sendTextInput() {
  const text = els.textInput.value;
  if (!text || !state.inSession) return;
  sendControl({ t: 'text', s: text });
  els.textInput.value = '';
}

/* =========================================================================
 * Live virtual keyboard (iPadOS / mobile soft keyboard bridge)
 * ========================================================================= */

const LIVE_SENTINEL = '\u200B';

const CHAR_KEY_MAP = (() => {
  const map = {};
  for (let i = 0; i < 26; i++) {
    const upper = String.fromCharCode(65 + i);
    const code = 'Key' + upper;
    const vk = 65 + i;
    map[upper.toLowerCase()] = { code, vk, shift: false };
    map[upper] = { code, vk, shift: true };
  }
  for (let i = 0; i < 10; i++) {
    map[String(i)] = { code: 'Digit' + i, vk: 48 + i, shift: false };
  }
  const punct = {
    '-': ['Minus', 189, false],
    '=': ['Equal', 187, false],
    '[': ['BracketLeft', 219, false],
    ']': ['BracketRight', 221, false],
    '\\': ['Backslash', 220, false],
    ';': ['Semicolon', 186, false],
    "'": ['Quote', 222, false],
    '`': ['Backquote', 192, false],
    ',': ['Comma', 188, false],
    '.': ['Period', 190, false],
    '/': ['Slash', 191, false],
    '_': ['Minus', 189, true],
    '+': ['Equal', 187, true],
    '{': ['BracketLeft', 219, true],
    '}': ['BracketRight', 221, true],
    '|': ['Backslash', 220, true],
    ':': ['Semicolon', 186, true],
    '"': ['Quote', 222, true],
    '~': ['Backquote', 192, true],
    '<': ['Comma', 188, true],
    '>': ['Period', 190, true],
    '?': ['Slash', 191, true],
    '!': ['Digit1', 49, true],
    '@': ['Digit2', 50, true],
    '#': ['Digit3', 51, true],
    '$': ['Digit4', 52, true],
    '%': ['Digit5', 53, true],
    '^': ['Digit6', 54, true],
    '&': ['Digit7', 55, true],
    '*': ['Digit8', 56, true],
    '(': ['Digit9', 57, true],
    ')': ['Digit0', 48, true],
  };
  for (const ch of Object.keys(punct)) {
    const [code, vk, shift] = punct[ch];
    map[ch] = { code, vk, shift };
  }
  return map;
})();

const live = {
  composing: false,
  justComposed: false,
  handled: false,
  dockInteractAt: 0,
};

let liveBlurTimer = null;

function resetLiveInput() {
  const el = els.liveKeyInput;
  if (!el) return;
  if (el.value !== LIVE_SENTINEL) el.value = LIVE_SENTINEL;
  if (document.activeElement === el) {
    try {
      el.setSelectionRange(LIVE_SENTINEL.length, LIVE_SENTINEL.length);
    } catch (err) {
      /* ignore */
    }
  }
}

function keepLiveKeyboardFocus() {
  if (!state.liveKeyboard) return;
  const el = els.liveKeyInput;
  if (!el) return;
  if (document.activeElement === el) return;
  if (el.value !== LIVE_SENTINEL) el.value = LIVE_SENTINEL;
  try {
    el.focus({ preventScroll: true });
  } catch (err) {
    el.focus();
  }
  try {
    el.setSelectionRange(LIVE_SENTINEL.length, LIVE_SENTINEL.length);
  } catch (err) {
    /* ignore */
  }
}

function sendKeyTap(code, vkFallback) {
  if (!state.inSession) return;
  const vk = codeToVk(code, vkFallback);
  sendControl({ t: 'kb', code, vk, d: 1 });
  sendControl({ t: 'kb', code, vk, d: 0 });
}

function dispatchLiveText(text) {
  if (!state.inSession || !text) return;
  if (text.length === 1) {
    const hasChordMod =
      state.stickyMods.has('ctrl') ||
      state.stickyMods.has('alt') ||
      state.stickyMods.has('win');
    const key = CHAR_KEY_MAP[text];
    if (hasChordMod && key) {
      const needShift = key.shift && !state.stickyMods.has('shift');
      if (needShift) {
        sendControl({ t: 'kb', code: 'ShiftLeft', vk: 160, d: 1 });
      }
      sendControl({ t: 'kb', code: key.code, vk: key.vk, d: 1 });
      sendControl({ t: 'kb', code: key.code, vk: key.vk, d: 0 });
      if (needShift) {
        sendControl({ t: 'kb', code: 'ShiftLeft', vk: 160, d: 0 });
      }
      clearStickyModifiers(true);
      return;
    }
  }
  sendControl({ t: 'text', s: text });
}

function onLiveCompositionStart() {
  live.composing = true;
  live.justComposed = false;
}

function onLiveCompositionUpdate() {
  live.composing = true;
}

function onLiveCompositionEnd(e) {
  live.composing = false;
  const current = els.liveKeyInput.value.replace(/\u200B/g, '');
  const composed = typeof e.data === 'string' && e.data ? e.data : current;
  live.justComposed = true;
  setTimeout(() => {
    live.justComposed = false;
  }, 0);
  if (state.inSession && composed) {
    sendControl({ t: 'text', s: composed });
  }
  resetLiveInput();
}

function onLiveBeforeInput(e) {
  if (!state.inSession) return;
  if (live.composing || e.isComposing) return;
  const t = e.inputType || '';
  if (t.indexOf('Composition') !== -1) return;
  live.justComposed = false;

  const isBackspace =
    t === 'deleteContentBackward' ||
    t === 'deleteWordBackward' ||
    t === 'deleteSoftLineBackward' ||
    t === 'deleteHardLineBackward';
  const isDelete = t === 'deleteContentForward' || t === 'deleteWordForward';
  const isEnter = t === 'insertLineBreak' || t === 'insertParagraph';

  if (!isBackspace && !isDelete && !isEnter) return;
  e.preventDefault();
  live.handled = true;
  setTimeout(() => {
    live.handled = false;
  }, 0);
  if (isBackspace) sendKeyTap('Backspace');
  else if (isDelete) sendKeyTap('Delete');
  else sendKeyTap('Enter');
  resetLiveInput();
}

function onLiveInput(e) {
  if (!state.inSession) {
    resetLiveInput();
    return;
  }
  if (live.composing || e.isComposing) return;
  if (live.justComposed) {
    live.justComposed = false;
    resetLiveInput();
    return;
  }
  if (live.handled) {
    live.handled = false;
    resetLiveInput();
    return;
  }
  const type = e.inputType || '';
  const text = els.liveKeyInput.value.replace(/\u200B/g, '');

  if (type === 'insertLineBreak' || type === 'insertParagraph') {
    sendKeyTap('Enter');
    resetLiveInput();
    return;
  }
  if (type === 'deleteContentForward' || type === 'deleteWordForward') {
    sendKeyTap('Delete');
    resetLiveInput();
    return;
  }
  if (type.indexOf('delete') === 0 || (!type && !text)) {
    if (!text) sendKeyTap('Backspace');
    resetLiveInput();
    return;
  }
  if (!text) {
    resetLiveInput();
    return;
  }
  dispatchLiveText(text);
  resetLiveInput();
}

function onLiveKeyDown(e) {
  if (!state.inSession) return;
  if (live.composing || e.isComposing || e.keyCode === 229) return;
  const key = e.key || '';
  let code = '';
  if (
    key === 'Enter' ||
    key === 'Backspace' ||
    key === 'Escape' ||
    key === 'Tab' ||
    key === 'Delete' ||
    key === 'Insert' ||
    key === 'Home' ||
    key === 'End' ||
    key === 'PageUp' ||
    key === 'PageDown'
  ) {
    code = key;
  } else if (/^Arrow(Left|Up|Right|Down)$/.test(key)) {
    code = key;
  } else if (/^F([1-9]|1[0-2])$/.test(key)) {
    code = key;
  }
  if (!code) return;
  e.preventDefault();
  if (e.repeat) return;
  sendKeyTap(code, e.keyCode);
  resetLiveInput();
}

function onLiveBlur() {
  if (!state.liveKeyboard) return;
  clearTimeout(liveBlurTimer);
  liveBlurTimer = setTimeout(() => {
    if (!state.liveKeyboard) return;
    if (document.activeElement === els.liveKeyInput) return;
    if (performance.now() - live.dockInteractAt < 700) return;
    closeLiveKeyboard();
  }, 180);
}

function syncVisualViewport() {
  const vv = window.visualViewport;
  const app = $('app');
  if (!els.kbDock) return;
  if (!vv) {
    els.kbDock.style.bottom = '0px';
    return;
  }
  const layoutH =
    window.innerHeight || document.documentElement.clientHeight || vv.height;
  const vh = Math.max(0, Math.round(vv.height));
  const top = Math.max(0, Math.round(vv.offsetTop));
  const bottomInset = Math.max(
    0,
    Math.round(layoutH - vv.height - vv.offsetTop)
  );
  if (app && vh > 0) {
    app.style.top = top + 'px';
    app.style.height = vh + 'px';
    app.style.bottom = 'auto';
  }
  els.kbDock.style.bottom = bottomInset + 'px';
}

function openLiveKeyboard() {
  if (!state.inSession) return;
  clearTimeout(liveBlurTimer);
  liveBlurTimer = null;
  state.liveKeyboard = true;
  els.kbDock.classList.remove('hidden');
  els.btnLiveKeyboard.classList.add('active');
  const el = els.liveKeyInput;
  el.value = LIVE_SENTINEL;
  // Must focus synchronously inside the user gesture (iPadOS Safari requirement).
  try {
    el.focus({ preventScroll: true });
  } catch (err) {
    el.focus();
  }
  resetLiveInput();
  syncVisualViewport();
}

function closeLiveKeyboard() {
  if (!state.liveKeyboard) {
    els.kbDock.classList.add('hidden');
    els.btnLiveKeyboard.classList.remove('active');
    return;
  }
  clearTimeout(liveBlurTimer);
  liveBlurTimer = null;
  state.liveKeyboard = false;
  live.composing = false;
  live.justComposed = false;
  live.handled = false;
  els.kbDock.classList.add('hidden');
  els.btnLiveKeyboard.classList.remove('active');
  if (document.activeElement === els.liveKeyInput) {
    els.liveKeyInput.blur();
  }
  resetLiveInput();
  syncVisualViewport();
}

/* ---------- Clipboard ---------- */

function pushClipboardText(text) {
  if (!text) {
    showToast('Nothing to send');
    return;
  }
  if (!state.inSession) return;
  if (sendControl({ t: 'clip', text })) {
    showToast('Clipboard sent to host', 'ok');
  }
}

let clipBannerTimer = null;
let focusClipSyncPending = false;
let clipIdSeq = 0;

function nextClipId(prefix) {
  clipIdSeq += 1;
  return `${prefix}_${Date.now().toString(36)}_${clipIdSeq}`;
}

function fnv1a32(text) {
  let h = 0x811c9dc5;
  for (let i = 0; i < text.length; i++) {
    h ^= text.charCodeAt(i);
    h = Math.imul(h, 0x01000193);
  }
  return (h >>> 0).toString(16);
}

function fnv1a32Bytes(bytes) {
  const len = bytes.length;
  let h = 0x811c9dc5;
  if (len > 0) {
    h ^= len;
    h = Math.imul(h, 0x01000193);
  }
  const maxSamples = 65536;
  const step = len > maxSamples ? Math.ceil(len / maxSamples) : 1;
  for (let i = 0; i < len; i += step) {
    h ^= bytes[i];
    h = Math.imul(h, 0x01000193);
  }
  if (len > 1) {
    h ^= bytes[len - 1];
    h = Math.imul(h, 0x01000193);
  }
  return (h >>> 0).toString(16);
}

async function ensurePngBytes(blob) {
  if (!blob) return null;
  if (blob.type === 'image/png') {
    return new Uint8Array(await blob.arrayBuffer());
  }
  let bitmap = null;
  try {
    bitmap = await createImageBitmap(blob);
    const canvas = document.createElement('canvas');
    canvas.width = bitmap.width || 1;
    canvas.height = bitmap.height || 1;
    const ctx = canvas.getContext('2d');
    if (!ctx) throw new Error('canvas 2d unavailable');
    ctx.drawImage(bitmap, 0, 0);
    const pngBlob = await new Promise((resolve, reject) => {
      canvas.toBlob(
        (b) => (b ? resolve(b) : reject(new Error('PNG encoding failed'))),
        'image/png'
      );
    });
    return new Uint8Array(await pngBlob.arrayBuffer());
  } finally {
    if (bitmap && typeof bitmap.close === 'function') {
      try {
        bitmap.close();
      } catch (err) {
        /* ignore */
      }
    }
  }
}

function sendClipboardTextWithAck(text, timeoutMs = 600) {
  return new Promise((resolve) => {
    const dc = state.ctrlDC;
    if (!dc || dc.readyState !== 'open') {
      resolve({ ok: false, error: 'control channel not ready' });
      return;
    }
    const id = nextClipId('clip');
    let settled = false;
    const entry = {
      timer: null,
      resolve: (value) => {
        if (settled) return;
        settled = true;
        if (entry.timer) {
          clearTimeout(entry.timer);
          entry.timer = null;
        }
        const cur = state.pendingClipAcks.get(id);
        if (cur) state.pendingClipAcks.delete(id);
        resolve(value);
      },
    };
    entry.timer = setTimeout(() => {
      entry.resolve({ ok: false, error: 'clip_ack timeout' });
    }, timeoutMs);
    state.pendingClipAcks.set(id, entry);
    try {
      dc.send(JSON.stringify({ t: 'clip', text, id }));
    } catch (err) {
      entry.resolve({ ok: false, error: 'send failed' });
    }
  });
}

function sendClipboardImageToHost(pngBytes, timeoutMs = 4000) {
  return new Promise((resolve) => {
    const dc = state.fileDC;
    if (!dc || dc.readyState !== 'open') {
      resolve({ ok: false, error: 'file channel not ready' });
      return;
    }
    if (state.activeUpload || state.activeDownload) {
      resolve({ ok: false, error: 'transfer busy' });
      return;
    }
    if (state.pendingClipImg) {
      resolve({ ok: false, error: 'clipboard image busy' });
      return;
    }
    const bytes = pngBytes;
    const size = bytes ? bytes.length : 0;
    if (size <= 0 || size > 25 * 1024 * 1024) {
      resolve({ ok: false, error: 'image size out of range' });
      return;
    }

    const id = nextClipId('cimg');
    let settled = false;
    let timer = null;
    let ackMsg = null;
    let doneMsg = null;
    let ackResolve = null;
    let doneResolve = null;

    const pending = {
      id,
      onAck: (m) => {
        ackMsg = m;
        if (ackResolve) {
          const r = ackResolve;
          ackResolve = null;
          r(m);
        }
      },
      onDone: (m) => {
        doneMsg = m;
        if (!ackMsg && ackResolve) {
          const r = ackResolve;
          ackResolve = null;
          r(null);
        }
        if (doneResolve) {
          const r = doneResolve;
          doneResolve = null;
          r(m);
        }
      },
      fail: (err) => {
        finish({ ok: false, error: err || 'clipboard image failed' });
      },
    };

    const finish = (value) => {
      if (settled) return;
      settled = true;
      if (timer) {
        clearTimeout(timer);
        timer = null;
      }
      if (state.pendingClipImg === pending) state.pendingClipImg = null;
      resolve(value);
    };

    const armTimer = (ms) => {
      if (timer) clearTimeout(timer);
      timer = setTimeout(() => {
        finish({ ok: false, error: 'host did not acknowledge clipboard image' });
      }, ms);
    };

    const waitAck = new Promise((res) => {
      if (ackMsg) res(ackMsg);
      else ackResolve = res;
    });
    const waitDone = new Promise((res) => {
      if (doneMsg) res(doneMsg);
      else doneResolve = res;
    });

    state.pendingClipImg = pending;
    armTimer(timeoutMs);

    (async () => {
      try {
        if (!sendFileJSON({ t: 'clip_img_start', id, size, mime: 'image/png' })) {
          finish({ ok: false, error: 'file channel closed' });
          return;
        }
        const ack = await waitAck;
        if (settled) return;
        if (!ack) {
          finish({
            ok: false,
            message: (doneMsg && doneMsg.message) || 'host rejected clipboard image',
          });
          return;
        }
        armTimer(Math.max(timeoutMs, 4000 + Math.ceil(size / 65536) * 200));
        const rawChunk = Number(ack.chunkSize);
        const chunkSize =
          Number.isFinite(rawChunk) && rawChunk > 0
            ? Math.min(Math.floor(rawChunk), 65536)
            : FILE_CHUNK_FALLBACK;
        let offset = 0;
        while (offset < size) {
          if (settled) return;
          const cur = state.fileDC;
          if (!cur || cur.readyState !== 'open') {
            finish({ ok: false, error: 'file channel closed' });
            return;
          }
          if (cur.bufferedAmount > FILE_BUFFER_LIMIT) {
            await waitBufferedLow(cur, pending);
            continue;
          }
          const end = Math.min(offset + chunkSize, size);
          const chunk = bytes.slice(offset, end);
          cur.send(chunk.buffer);
          offset = end;
        }
        if (settled) return;
        if (!sendFileJSON({ t: 'clip_img_end', id })) {
          finish({ ok: false, error: 'file channel closed' });
          return;
        }
        const done = await waitDone;
        if (settled) return;
        if (done && done.ok === true) {
          finish({
            ok: true,
            w: Number(done.w) || 0,
            h: Number(done.h) || 0,
          });
        } else {
          finish({
            ok: false,
            message: (done && done.message) || 'host failed to place image',
          });
        }
      } catch (err) {
        finish({
          ok: false,
          error: err && err.message ? err.message : String(err),
        });
      }
    })();
  });
}

async function syncClipboardPayload(payload, options = {}) {
  const silent = Boolean(options && options.silent);
  const text = payload && typeof payload.text === 'string' ? payload.text : '';
  const imageBlob = payload && payload.imageBlob ? payload.imageBlob : null;

  if (imageBlob) {
    if (state.clipSyncBusy) return { synced: false };
    if (!state.inSession || !state.ctrlDC || state.ctrlDC.readyState !== 'open') {
      return { synced: false };
    }
    state.clipSyncBusy = true;
    try {
      let pngBytes = null;
      try {
        pngBytes = await ensurePngBytes(imageBlob);
      } catch (err) {
        return { synced: false };
      }
      if (!pngBytes || !pngBytes.length) return { synced: false };
      const sig = 'i:' + pngBytes.length + ':' + fnv1a32Bytes(pngBytes);
      if (sig === state.lastLocalClipSig) return { synced: false };
      const res = await sendClipboardImageToHost(pngBytes);
      if (res && res.ok) {
        state.lastLocalClipSig = sig;
        if (!silent) {
          showToast(`已同步本机截图 → 被控端 (${res.w}×${res.h})`, 'ok', 2000);
        }
        return { synced: true };
      }
      return { synced: false };
    } finally {
      state.clipSyncBusy = false;
    }
  }

  if (typeof text === 'string' && text.length > 0) {
    if (text === state.lastRemoteClipText) return { synced: false };
    const sig = 't:' + text.length + ':' + fnv1a32(text);
    if (sig === state.lastLocalClipSig) return { synced: false };
    if (!state.inSession || !state.ctrlDC || state.ctrlDC.readyState !== 'open') {
      return { synced: false };
    }
    state.clipSyncBusy = true;
    try {
      const res = await sendClipboardTextWithAck(text);
      state.lastLocalClipSig = sig;
      if (!silent && res && res.ok) {
        showToast('已同步本机文字 → 被控端', 'ok', 1500);
      }
      return { synced: true };
    } finally {
      state.clipSyncBusy = false;
    }
  }

  return { synced: false };
}

async function tryAutoReadLocalClipboard(silent = true) {
  if (!state.inSession || !state.ctrlDC || state.ctrlDC.readyState !== 'open') {
    return { synced: false };
  }
  if (state.clipSyncBusy) return { synced: false };
  if (!navigator.clipboard) return { synced: false };

  let text = '';
  let imageBlob = null;
  try {
    if (typeof navigator.clipboard.read === 'function') {
      const items = await navigator.clipboard.read();
      for (const item of items || []) {
        if (!item || !Array.isArray(item.types)) continue;
        const imageType = item.types.find(
          (t) => typeof t === 'string' && t.startsWith('image/')
        );
        if (!imageType) continue;
        let blob = null;
        try {
          blob = await item.getType(imageType);
          if (imageType !== 'image/png' && item.types.includes('image/png')) {
            const pngBlob = await item.getType('image/png');
            if (pngBlob) blob = pngBlob;
          }
        } catch (err) {
          blob = null;
        }
        if (blob) {
          imageBlob = blob;
          break;
        }
      }
      if (!imageBlob) {
        for (const item of items || []) {
          if (!item || !Array.isArray(item.types)) continue;
          if (!item.types.includes('text/plain')) continue;
          try {
            const blob = await item.getType('text/plain');
            text = await blob.text();
          } catch (err) {
            text = '';
          }
          if (text) break;
        }
      }
    }
    if (!imageBlob && !text && typeof navigator.clipboard.readText === 'function') {
      text = await navigator.clipboard.readText();
    }
  } catch (err) {
    return { synced: false };
  }

  if (!imageBlob && (!text || !text.length)) return { synced: false };
  return syncClipboardPayload({ text, imageBlob }, { silent });
}

function sendRemotePasteCombo() {
  if (!state.inSession || !state.ctrlDC || state.ctrlDC.readyState !== 'open') return;
  const vk = codeToVk('KeyV');
  if (state.ctrlHeldPhysical) {
    sendControl({ t: 'kb', code: 'KeyV', vk, d: 1 });
    sendControl({ t: 'kb', code: 'KeyV', vk, d: 0 });
  } else {
    sendControl({ t: 'kb', code: 'ControlLeft', vk: 162, d: 1 });
    sendControl({ t: 'kb', code: 'KeyV', vk, d: 1 });
    sendControl({ t: 'kb', code: 'KeyV', vk, d: 0 });
    sendControl({ t: 'kb', code: 'ControlLeft', vk: 162, d: 0 });
  }
}

function beginHttpCtrlVPaste() {
  if (state.pendingCtrlVPaste) {
    clearTimeout(state.pendingCtrlVPaste.timer);
    state.pendingCtrlVPaste = null;
  }
  const pending = { timer: null };
  pending.timer = setTimeout(() => {
    if (state.pendingCtrlVPaste !== pending) return;
    state.pendingCtrlVPaste = null;
    if (els.pasteCatcher) els.pasteCatcher.innerHTML = '';
    try {
      els.inputLayer.focus({ preventScroll: true });
    } catch (err) {
      /* ignore */
    }
    sendRemotePasteCombo();
  }, 150);
  state.pendingCtrlVPaste = pending;
  try {
    if (els.pasteCatcher) {
      els.pasteCatcher.innerHTML = '';
      els.pasteCatcher.focus({ preventScroll: true });
    }
  } catch (err) {
    /* ignore */
  }
}

function resetClipboardSyncState() {
  for (const [id, entry] of Array.from(state.pendingClipAcks.entries())) {
    state.pendingClipAcks.delete(id);
    try {
      if (entry.timer) clearTimeout(entry.timer);
      entry.resolve({ ok: false, error: 'session closed' });
    } catch (err) {
      /* ignore */
    }
  }
  state.pendingClipAcks.clear();
  if (state.pendingClipImg) {
    const pending = state.pendingClipImg;
    state.pendingClipImg = null;
    try {
      pending.fail('session closed');
    } catch (err) {
      /* ignore */
    }
  }
  if (state.pendingCtrlVPaste) {
    clearTimeout(state.pendingCtrlVPaste.timer);
    state.pendingCtrlVPaste = null;
  }
  if (els.pasteCatcher) els.pasteCatcher.innerHTML = '';
  state.clipSyncBusy = false;
  state.ctrlHeldPhysical = false;
  focusClipSyncPending = false;
}

async function handleRemoteClip(text) {
  if (typeof text !== 'string' || !text) return;
  state.lastClip = text;
  state.lastRemoteClipText = text;
  const preview = text.length > 140 ? text.slice(0, 140) + '…' : text;
  els.clipBannerText.textContent = preview;
  els.clipBanner.classList.remove('hidden');
  clearTimeout(clipBannerTimer);
  clipBannerTimer = setTimeout(() => {
    els.clipBanner.classList.add('hidden');
  }, 15000);

  try {
    if (navigator.clipboard && navigator.clipboard.writeText) {
      await navigator.clipboard.writeText(text);
      state.lastLocalClipSig = 't:' + text.length + ':' + fnv1a32(text);
      showToast('Remote clipboard copied', 'ok');
      return;
    }
  } catch (err) {
    /* Safari requires a user gesture; fall back to the Copy banner button */
  }
  showToast('Clipboard received — tap Copy to save', 'ok', 3500);
}

/* =========================================================================
 * P2P file transfer (DataChannel "file-transfer")
 * ========================================================================= */

const FILE_CHUNK_FALLBACK = 16384;
const FILE_BUFFER_LIMIT = 1024 * 1024;
const filePending = new Map();
let fileIdSeq = 0;

function nextFileId(prefix) {
  fileIdSeq += 1;
  return `${prefix}_${Date.now().toString(36)}_${fileIdSeq}`;
}

function formatBytes(bytes) {
  const n = Number(bytes);
  if (!Number.isFinite(n) || n < 0) return '0 B';
  if (n < 1024) return `${Math.round(n)} B`;
  const units = ['KB', 'MB', 'GB', 'TB'];
  let value = n / 1024;
  let idx = 0;
  while (value >= 1024 && idx < units.length - 1) {
    value /= 1024;
    idx += 1;
  }
  const text = value >= 100 ? String(Math.round(value)) : value.toFixed(1);
  return `${text} ${units[idx]}`;
}

function makeCancelledError() {
  const err = new Error('cancelled');
  err.cancelled = true;
  return err;
}

function sendFileJSON(obj) {
  const dc = state.fileDC;
  if (dc && dc.readyState === 'open') {
    try {
      dc.send(JSON.stringify(obj));
      return true;
    } catch (err) {
      return false;
    }
  }
  return false;
}

function waitForFileMessage(id, type, timeoutMs) {
  const key = `${id}:${type}`;
  return new Promise((resolve, reject) => {
    let timer = null;
    const entry = {
      resolve: (value) => {
        if (timer) {
          clearTimeout(timer);
          timer = null;
        }
        if (filePending.get(key) === entry) filePending.delete(key);
        resolve(value);
      },
      reject: (err) => {
        if (timer) {
          clearTimeout(timer);
          timer = null;
        }
        if (filePending.get(key) === entry) filePending.delete(key);
        reject(err);
      },
    };
    if (timeoutMs > 0) {
      timer = setTimeout(() => {
        entry.reject(new Error(`Timed out waiting for host (${type})`));
      }, timeoutMs);
    }
    filePending.set(key, entry);
  });
}

function resolveFileWaiter(id, type, value) {
  const entry = filePending.get(`${id}:${type}`);
  if (entry) entry.resolve(value);
}

function rejectFileWaiters(id, err) {
  let count = 0;
  const prefix = `${id}:`;
  for (const key of Array.from(filePending.keys())) {
    if (key.indexOf(prefix) !== 0) continue;
    const entry = filePending.get(key);
    filePending.delete(key);
    try {
      entry.reject(err);
    } catch (e) {
      /* ignore */
    }
    count += 1;
  }
  return count > 0;
}

function renderFilePanelMeta() {
  if (els.fileDirLabel) {
    els.fileDirLabel.textContent = state.fileDir || 'Shared folder';
  }
  if (els.fileLimitHint) {
    const dir = state.fileDir || 'host shared folder';
    const limit =
      state.fileMaxBytes > 0
        ? `max ${formatBytes(state.fileMaxBytes)} per file`
        : 'direct P2P';
    els.fileLimitHint.textContent = `Sent directly P2P to ${dir} · ${limit}`;
  }
}

function renderFileList() {
  if (!els.fileList) return;
  const files = Array.isArray(state.fileList) ? state.fileList : [];
  if (els.fileListCount) els.fileListCount.textContent = String(files.length);
  els.fileList.innerHTML = '';
  if (!files.length) {
    const empty = document.createElement('div');
    empty.className = 'fp-empty';
    empty.textContent =
      state.fileDC && state.fileDC.readyState === 'open'
        ? 'No files in shared folder yet.'
        : 'Connecting file channel…';
    els.fileList.appendChild(empty);
    return;
  }
  for (const f of files) {
    const row = document.createElement('div');
    row.className = 'fp-row';

    const info = document.createElement('div');
    info.className = 'fp-info';

    const nameEl = document.createElement('div');
    nameEl.className = 'fp-name';
    nameEl.textContent = f.name;
    nameEl.title = f.name;

    const metaEl = document.createElement('div');
    metaEl.className = 'fp-meta';
    const parts = [formatBytes(Number(f.size))];
    const mtime = Number(f.mtime);
    if (Number.isFinite(mtime) && mtime > 0) {
      try {
        parts.push(new Date(mtime * 1000).toLocaleString());
      } catch (err) {
        /* ignore */
      }
    }
    metaEl.textContent = parts.join(' · ');

    info.appendChild(nameEl);
    info.appendChild(metaEl);

    const btn = document.createElement('button');
    btn.className = 'fp-dl-btn';
    btn.type = 'button';
    btn.textContent = 'Download';
    btn.addEventListener('click', () => startDownload(f.name));

    row.appendChild(info);
    row.appendChild(btn);
    els.fileList.appendChild(row);
  }
}

function requestFileList(notify) {
  if (!state.fileDC || state.fileDC.readyState !== 'open') {
    if (notify) showToast('File channel not ready', 'error', 3000);
    return false;
  }
  return sendFileJSON({ t: 'f_list' });
}

function setFilePanelOpen(open) {
  if (!els.filePanel || !els.btnFiles) return;
  const willOpen = Boolean(open);
  state.filePanelOpen = willOpen;
  els.filePanel.classList.toggle('hidden', !willOpen);
  els.btnFiles.classList.toggle('active', willOpen);
  if (willOpen) {
    renderFileList();
    requestFileList(false);
  } else if (els.fileDropZone) {
    els.fileDropZone.classList.remove('drag-over');
  }
}

function toggleFilePanel() {
  setFilePanelOpen(!state.filePanelOpen);
}

function showFileTransferBar(name) {
  if (!els.fileTransferBar) return;
  els.fileTransferBar.classList.remove('hidden');
  if (els.fileTransferName) els.fileTransferName.textContent = name || '';
  if (els.fileTransferFill) els.fileTransferFill.style.width = '0%';
  if (els.fileTransferMeta) els.fileTransferMeta.textContent = '';
}

function hideFileTransferBar() {
  if (!els.fileTransferBar) return;
  els.fileTransferBar.classList.add('hidden');
  if (els.fileTransferFill) els.fileTransferFill.style.width = '0%';
  if (els.fileTransferName) els.fileTransferName.textContent = '';
  if (els.fileTransferMeta) els.fileTransferMeta.textContent = '';
}

function updateTransferProgress(name, done, total, rateBps, verb) {
  if (!els.fileTransferBar) return;
  els.fileTransferBar.classList.remove('hidden');
  if (els.fileTransferName) els.fileTransferName.textContent = name || '';
  const pct =
    total > 0 ? Math.min(100, Math.max(0, Math.floor((done / total) * 100))) : 0;
  if (els.fileTransferFill) els.fileTransferFill.style.width = `${pct}%`;
  if (els.fileTransferMeta) {
    const rate = formatBytes(Math.max(0, rateBps || 0));
    els.fileTransferMeta.textContent = `${verb || 'Transferring'} ${pct}% · ${formatBytes(
      done
    )} / ${formatBytes(total)} · ${rate}/s`;
  }
}

function updateTransferRate(transfer, done) {
  const now = performance.now();
  const dt = (now - transfer.lastTickAt) / 1000;
  if (dt >= 0.2) {
    const delta = done - transfer.lastTickBytes;
    if (delta >= 0) {
      const inst = delta / dt;
      transfer.rateBps = transfer.rateBps
        ? transfer.rateBps * 0.65 + inst * 0.35
        : inst;
    }
    transfer.lastTickAt = now;
    transfer.lastTickBytes = done;
  }
  return transfer.rateBps || 0;
}

function updateUploadProgress(upload) {
  const rate = updateTransferRate(upload, upload.sent);
  updateTransferProgress(upload.name, upload.sent, upload.size, rate, 'Uploading');
}

function updateDownloadProgress(dl) {
  const rate = updateTransferRate(dl, dl.received);
  updateTransferProgress(dl.name, dl.received, dl.size, rate, 'Downloading');
}

function waitBufferedLow(dc, transfer) {
  return new Promise((resolve) => {
    if (!dc || dc.readyState !== 'open' || dc.bufferedAmount <= FILE_BUFFER_LIMIT) {
      resolve();
      return;
    }
    let settled = false;
    let poll = null;
    const onLow = () => {
      if (!dc || dc.readyState !== 'open' || dc.bufferedAmount <= FILE_BUFFER_LIMIT) {
        finish();
      }
    };
    const finish = () => {
      if (settled) return;
      settled = true;
      if (poll) clearInterval(poll);
      try {
        dc.removeEventListener('bufferedamountlow', onLow);
      } catch (err) {
        /* ignore */
      }
      resolve();
    };
    try {
      dc.addEventListener('bufferedamountlow', onLow);
    } catch (err) {
      /* ignore */
    }
    poll = setInterval(() => {
      if (
        (transfer && (transfer.cancelled || transfer.aborted)) ||
        !dc ||
        dc.readyState !== 'open' ||
        dc.bufferedAmount <= FILE_BUFFER_LIMIT
      ) {
        finish();
      }
    }, 100);
  });
}

function checkUploadAbort(upload) {
  if (upload.cancelled) throw makeCancelledError();
  if (upload.aborted) throw new Error(upload.error || 'host rejected transfer');
}

function processUploadQueue() {
  if (state.activeUpload || state.activeDownload) return;
  if (!state.uploadQueue.length) return;
  if (!state.fileDC || state.fileDC.readyState !== 'open') {
    state.uploadQueue = [];
    hideFileTransferBar();
    showToast('File channel not ready', 'error', 3200);
    return;
  }
  const file = state.uploadQueue.shift();
  startUpload(file).catch((err) => {
    console.warn('Upload task failed', err);
  });
}

async function startUpload(file) {
  const dc = state.fileDC;
  if (!dc || dc.readyState !== 'open') {
    throw new Error('File channel not ready');
  }
  const id = nextFileId('up');
  const upload = {
    id,
    file,
    name: file.name || 'file',
    size: Number(file.size) || 0,
    sent: 0,
    chunkSize: FILE_CHUNK_FALLBACK,
    savedAs: '',
    cancelled: false,
    aborted: false,
    error: '',
    finished: false,
    rateBps: 0,
    startedAt: performance.now(),
    lastTickAt: performance.now(),
    lastTickBytes: 0,
  };
  state.activeUpload = upload;
  showFileTransferBar(upload.name);
  updateTransferProgress(upload.name, 0, upload.size, 0, 'Uploading');

  try {
    const ackPromise = waitForFileMessage(id, 'f_put_ack', 20000);
    if (
      !sendFileJSON({
        t: 'f_put_start',
        id,
        name: upload.name,
        size: upload.size,
      })
    ) {
      throw new Error('File channel closed');
    }
    const ack = await ackPromise;
    checkUploadAbort(upload);
    const chunkSize = Number(ack && ack.chunkSize);
    upload.chunkSize =
      Number.isFinite(chunkSize) && chunkSize > 0
        ? Math.min(chunkSize, 65536)
        : FILE_CHUNK_FALLBACK;
    upload.savedAs =
      ack && typeof ack.savedAs === 'string' ? ack.savedAs : upload.name;

    let offset = 0;
    while (offset < upload.size) {
      checkUploadAbort(upload);
      const cur = state.fileDC;
      if (!cur || cur.readyState !== 'open') {
        throw new Error('File channel closed');
      }
      if (cur.bufferedAmount > FILE_BUFFER_LIMIT) {
        await waitBufferedLow(cur, upload);
        checkUploadAbort(upload);
        continue;
      }
      const end = Math.min(offset + upload.chunkSize, upload.size);
      let buf;
      try {
        buf = await upload.file.slice(offset, end).arrayBuffer();
      } catch (err) {
        throw new Error('Failed to read local file');
      }
      checkUploadAbort(upload);
      const cur2 = state.fileDC;
      if (!cur2 || cur2.readyState !== 'open') {
        throw new Error('File channel closed');
      }
      if (cur2.bufferedAmount > FILE_BUFFER_LIMIT) {
        await waitBufferedLow(cur2, upload);
        checkUploadAbort(upload);
        continue;
      }
      cur2.send(buf);
      offset = end;
      upload.sent = offset;
      updateUploadProgress(upload);
    }
    checkUploadAbort(upload);

    const donePromise = waitForFileMessage(id, 'f_put_done', 120000);
    if (!sendFileJSON({ t: 'f_put_end', id })) {
      throw new Error('File channel closed');
    }
    const done = await donePromise;
    checkUploadAbort(upload);
    upload.finished = true;
    const finalName =
      (done && typeof done.name === 'string' && done.name) ||
      upload.savedAs ||
      upload.name;
    showToast(`Uploaded ${finalName}`, 'ok');
  } catch (err) {
    if (upload.cancelled || (err && err.cancelled)) {
      /* user cancelled */
    } else if (upload.aborted) {
      showToast(`Upload failed: ${upload.error || 'host error'}`, 'error', 4200);
    } else {
      showToast(
        `Upload failed: ${err && err.message ? err.message : err}`,
        'error',
        4200
      );
    }
  } finally {
    if (state.activeUpload === upload) state.activeUpload = null;
    if (upload.finished && state.filePanelOpen) requestFileList(false);
    if (!state.activeUpload && !state.activeDownload) {
      if (state.uploadQueue.length) processUploadQueue();
      else hideFileTransferBar();
    }
  }
}

function queueFileUploads(fileList) {
  const files = Array.from(fileList || []).filter(
    (f) => f && typeof f.name === 'string'
  );
  if (!files.length) return;
  if (!state.fileDC || state.fileDC.readyState !== 'open') {
    showToast('File channel not ready', 'error', 3200);
    return;
  }
  const maxBytes = Number(state.fileMaxBytes) || 0;
  let queued = 0;
  for (const file of files) {
    if (maxBytes > 0 && file.size > maxBytes) {
      showToast(
        `${file.name} exceeds ${formatBytes(maxBytes)} limit`,
        'error',
        3600
      );
      continue;
    }
    state.uploadQueue.push(file);
    queued += 1;
  }
  if (!queued) return;
  if (!state.activeUpload && !state.activeDownload) {
    processUploadQueue();
  } else {
    showToast(`Queued ${queued} file${queued === 1 ? '' : 's'}`);
  }
}

function clearDownloadTimer(dl) {
  if (dl && dl.timer) {
    clearTimeout(dl.timer);
    dl.timer = null;
  }
}

function startDownload(name) {
  if (!state.fileDC || state.fileDC.readyState !== 'open') {
    showToast('File channel not ready', 'error', 3200);
    return;
  }
  if (state.activeUpload || state.activeDownload) {
    showToast('Another transfer is already in progress', 'error', 3200);
    return;
  }
  const id = nextFileId('dl');
  const dl = {
    id,
    name: typeof name === 'string' && name ? name : 'download',
    size: 0,
    received: 0,
    chunkSize: FILE_CHUNK_FALLBACK,
    chunks: [],
    cancelled: false,
    timer: null,
    rateBps: 0,
    startedAt: performance.now(),
    lastTickAt: performance.now(),
    lastTickBytes: 0,
  };
  state.activeDownload = dl;
  showFileTransferBar(dl.name);
  updateTransferProgress(dl.name, 0, 0, 0, 'Downloading');
  dl.timer = setTimeout(() => {
    if (state.activeDownload !== dl || dl.cancelled) return;
    dl.timer = null;
    dl.cancelled = true;
    state.activeDownload = null;
    dl.chunks = [];
    hideFileTransferBar();
    showToast(`Download timed out: ${dl.name}`, 'error', 4200);
    processUploadQueue();
  }, 20000);
  if (!sendFileJSON({ t: 'f_get', id, name: dl.name })) {
    clearDownloadTimer(dl);
    state.activeDownload = null;
    hideFileTransferBar();
    showToast('Failed to start download', 'error', 3200);
  }
}

function finishDownload(dl) {
  clearDownloadTimer(dl);
  const name = dl.name || 'download';
  const chunks = dl.chunks;
  dl.chunks = [];
  state.activeDownload = null;
  hideFileTransferBar();
  try {
    const blob = new Blob(chunks, { type: 'application/octet-stream' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = name;
    a.style.display = 'none';
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => {
      try {
        URL.revokeObjectURL(url);
      } catch (err) {
        /* ignore */
      }
    }, 1500);
  } catch (err) {
    showToast('Failed to save downloaded file', 'error', 3600);
    processUploadQueue();
    return;
  }
  showToast(`Downloaded ${name}`, 'ok');
  processUploadQueue();
}

function handleFileBinaryChunk(data) {
  const dl = state.activeDownload;
  if (!dl || dl.cancelled) return;
  const view = new Uint8Array(data);
  dl.chunks.push(view);
  dl.received += view.byteLength;
  updateDownloadProgress(dl);
}

function handleFileMessage(data) {
  if (data instanceof ArrayBuffer) {
    handleFileBinaryChunk(data);
    return;
  }
  if (ArrayBuffer.isView(data)) {
    const view = data;
    const copy = view.buffer.slice(
      view.byteOffset || 0,
      (view.byteOffset || 0) + view.byteLength
    );
    handleFileBinaryChunk(copy);
    return;
  }
  if (typeof data !== 'string') return;
  let msg;
  try {
    msg = JSON.parse(data);
  } catch (err) {
    return;
  }
  if (!msg || typeof msg.t !== 'string') return;

  switch (msg.t) {
    case 'f_list_res': {
      const maxBytes = Number(msg.maxBytes);
      if (Number.isFinite(maxBytes) && maxBytes > 0) {
        state.fileMaxBytes = maxBytes;
      }
      if (typeof msg.dir === 'string') state.fileDir = msg.dir;
      state.fileList = Array.isArray(msg.files)
        ? msg.files.filter((f) => f && typeof f.name === 'string')
        : [];
      renderFilePanelMeta();
      renderFileList();
      break;
    }

    case 'f_put_ack':
      resolveFileWaiter(msg.id, 'f_put_ack', msg);
      break;

    case 'f_put_done':
      resolveFileWaiter(msg.id, 'f_put_done', msg);
      break;

    case 'clip_img_ack': {
      const pending = state.pendingClipImg;
      if (pending && msg.id === pending.id) pending.onAck(msg);
      break;
    }

    case 'clip_img_done': {
      const pending = state.pendingClipImg;
      if (pending && msg.id === pending.id) pending.onDone(msg);
      break;
    }

    case 'f_get_start': {
      const dl = state.activeDownload;
      if (!dl || msg.id !== dl.id) break;
      clearDownloadTimer(dl);
      if (typeof msg.name === 'string' && msg.name) dl.name = msg.name;
      const size = Number(msg.size);
      dl.size = Number.isFinite(size) && size > 0 ? size : 0;
      const chunkSize = Number(msg.chunkSize);
      dl.chunkSize =
        Number.isFinite(chunkSize) && chunkSize > 0
          ? Math.min(chunkSize, 65536)
          : FILE_CHUNK_FALLBACK;
      dl.received = 0;
      dl.chunks = [];
      dl.lastTickAt = performance.now();
      dl.lastTickBytes = 0;
      dl.rateBps = 0;
      updateDownloadProgress(dl);
      break;
    }

    case 'f_get_end': {
      const dl = state.activeDownload;
      if (!dl || msg.id !== dl.id) break;
      clearDownloadTimer(dl);
      const endSize = Number(msg.size);
      const expected =
        dl.size > 0
          ? dl.size
          : Number.isFinite(endSize) && endSize > 0
            ? endSize
            : dl.received;
      if (expected > 0 && dl.received !== expected) {
        dl.cancelled = true;
        state.activeDownload = null;
        dl.chunks = [];
        hideFileTransferBar();
        showToast(
          `Download incomplete (${dl.received}/${expected} bytes)`,
          'error',
          4200
        );
        processUploadQueue();
        break;
      }
      finishDownload(dl);
      break;
    }

    case 'f_err': {
      const errId = typeof msg.id === 'string' ? msg.id : '';
      const code = typeof msg.code === 'string' ? msg.code : '';
      const text =
        typeof msg.message === 'string' && msg.message
          ? msg.message
          : code || 'transfer error';
      const err = new Error(text);
      err.code = code;
      let matched = false;
      if (errId) {
        if (rejectFileWaiters(errId, err)) matched = true;
        if (state.pendingClipImg && state.pendingClipImg.id === errId) {
          state.pendingClipImg.fail(text);
          matched = true;
        }
        const up = state.activeUpload;
        if (up && up.id === errId) {
          matched = true;
          up.aborted = true;
          up.error = text;
        }
        const dl = state.activeDownload;
        if (dl && dl.id === errId) {
          matched = true;
          clearDownloadTimer(dl);
          dl.cancelled = true;
          state.activeDownload = null;
          dl.chunks = [];
          hideFileTransferBar();
          showToast(`Download failed: ${text}`, 'error', 4200);
          processUploadQueue();
        }
      }
      if (!matched) {
        showToast(
          `Transfer error${code ? ` (${code})` : ''}: ${text}`,
          'error',
          4200
        );
      }
      break;
    }

    default:
      break;
  }
}

function cancelActiveTransfer() {
  if (state.activeUpload) {
    const up = state.activeUpload;
    up.cancelled = true;
    state.activeUpload = null;
    state.uploadQueue = [];
    rejectFileWaiters(up.id, makeCancelledError());
    sendFileJSON({ t: 'f_cancel', id: up.id });
    hideFileTransferBar();
    showToast('Upload cancelled');
    processUploadQueue();
    return;
  }
  if (state.activeDownload) {
    const dl = state.activeDownload;
    dl.cancelled = true;
    clearDownloadTimer(dl);
    state.activeDownload = null;
    dl.chunks = [];
    sendFileJSON({ t: 'f_cancel', id: dl.id });
    hideFileTransferBar();
    showToast('Download cancelled');
    processUploadQueue();
    return;
  }
  hideFileTransferBar();
}

function resetFileTransferState() {
  for (const key of Array.from(filePending.keys())) {
    const entry = filePending.get(key);
    filePending.delete(key);
    try {
      entry.reject(makeCancelledError());
    } catch (err) {
      /* ignore */
    }
  }
  filePending.clear();
  if (state.activeUpload) {
    state.activeUpload.cancelled = true;
  }
  if (state.activeDownload) {
    clearDownloadTimer(state.activeDownload);
    state.activeDownload.cancelled = true;
  }
  state.activeUpload = null;
  state.activeDownload = null;
  state.uploadQueue = [];
  state.fileList = [];
  state.fileMaxBytes = 524288000;
  state.fileDir = '';
  state.filePanelOpen = false;
  hideFileTransferBar();
  if (els.fileDropZone) els.fileDropZone.classList.remove('drag-over');
  if (els.filePanel) els.filePanel.classList.add('hidden');
  if (els.btnFiles) els.btnFiles.classList.remove('active');
  if (els.fileDirLabel) els.fileDirLabel.textContent = 'Shared folder';
  if (els.fileLimitHint) {
    els.fileLimitHint.textContent = 'Sent directly P2P to host shared folder';
  }
  if (els.fileListCount) els.fileListCount.textContent = '0';
  if (els.fileList) {
    els.fileList.innerHTML = '<div class="fp-empty">No files in shared folder yet.</div>';
  }
}

/* =========================================================================
 * Event wiring
 * ========================================================================= */

const THEME_KEY = 'campusdesk.theme';
const THEME_META = { light: '#FAF9F7', dark: '#15181D' };

function isDarkTheme() {
  return document.documentElement.dataset.theme === 'dark';
}

function applyTheme(dark, persist) {
  document.documentElement.dataset.theme = dark ? 'dark' : '';
  if (els.themeColorMeta) {
    els.themeColorMeta.setAttribute('content', dark ? THEME_META.dark : THEME_META.light);
  }
  if (els.btnThemeConnect) {
    els.btnThemeConnect.textContent = dark ? 'Warm Paper' : 'Ink Dark';
  }
  if (persist) {
    try {
      localStorage.setItem(THEME_KEY, dark ? 'dark' : 'light');
    } catch (err) {
      /* storage unavailable */
    }
  }
}

function initTheme() {
  let dark = isDarkTheme();
  try {
    dark = localStorage.getItem(THEME_KEY) === 'dark';
  } catch (err) {
    /* storage unavailable */
  }
  applyTheme(dark, false);
}

function toggleTheme() {
  applyTheme(!isDarkTheme(), true);
}

function onAppResume() {
  if (document.visibilityState === 'hidden') return;
  if (state.ws && state.ws.readyState === WebSocket.OPEN) {
    sendWsProbe(2500);
    return;
  }
  if (
    !state.ws &&
    !state.inSession &&
    els.tokenInput &&
    els.tokenInput.value.trim() &&
    !isRateLimited()
  ) {
    connectToServer();
  }
}

function wireEvents() {
  /* Theme */
  els.btnThemeConnect.addEventListener('click', () => {
    toggleTheme();
    els.btnThemeConnect.blur();
  });
  els.btnThemeHud.addEventListener('click', () => {
    toggleTheme();
    if (state.liveKeyboard) keepLiveKeyboardFocus();
    else els.btnThemeHud.blur();
  });

  /* Overlay */
  els.btnConnect.addEventListener('click', connectToServer);
  els.tokenInput.addEventListener('keydown', (e) => {
    if (e.key === 'Enter') {
      e.preventDefault();
      connectToServer();
    }
  });
  els.btnTokenToggle.addEventListener('click', () => {
    const isPassword = els.tokenInput.type === 'password';
    els.tokenInput.type = isPassword ? 'text' : 'password';
    els.btnTokenToggle.textContent = isPassword ? 'Hide' : 'Show';
  });

  /* Remote input layer */
  els.inputLayer.addEventListener('pointerdown', onPointerDown);
  els.inputLayer.addEventListener('pointermove', onPointerMove);
  els.inputLayer.addEventListener('pointerup', onPointerUp);
  els.inputLayer.addEventListener('pointercancel', onPointerUp);
  els.inputLayer.addEventListener(
    'touchstart',
    (e) => {
      if (state.inSession) e.preventDefault();
    },
    { passive: false }
  );
  els.inputLayer.addEventListener(
    'touchmove',
    (e) => {
      if (state.inSession) e.preventDefault();
    },
    { passive: false }
  );
  els.inputLayer.addEventListener('contextmenu', (e) => e.preventDefault());
  els.inputLayer.addEventListener('wheel', onWheel, { passive: false });
  els.inputLayer.addEventListener('dblclick', (e) => e.preventDefault());

  window.addEventListener('keydown', onKeyDown, true);
  window.addEventListener('keyup', onKeyUp, true);
  window.addEventListener('focus', () => {
    if (!state.inSession) return;
    focusClipSyncPending = true;
    tryAutoReadLocalClipboard(true);
  });
  document.addEventListener('paste', async (ev) => {
    const pending = state.pendingCtrlVPaste;
    if (!pending) return;
    ev.preventDefault();
    if (pending.timer) clearTimeout(pending.timer);
    state.pendingCtrlVPaste = null;
    try {
      if (els.pasteCatcher) els.pasteCatcher.innerHTML = '';
      els.inputLayer.focus({ preventScroll: true });
    } catch (err) {
      /* ignore */
    }
    let text = '';
    let imageBlob = null;
    try {
      const cd = ev.clipboardData;
      if (cd && cd.items && cd.items.length) {
        for (const item of cd.items) {
          if (item && typeof item.type === 'string' && item.type.startsWith('image/')) {
            const f = item.getAsFile();
            if (f) {
              imageBlob = f;
              break;
            }
          }
        }
      }
      if (!imageBlob) {
        text = (cd && cd.getData('text/plain')) || '';
      }
    } catch (err) {
      /* ignore */
    }
    try {
      if (imageBlob || text) {
        await syncClipboardPayload({ text, imageBlob }, { silent: true });
      }
    } catch (err) {
      /* ignore */
    }
    sendRemotePasteCombo();
  });
  document.addEventListener('fullscreenchange', onFullscreenChange);
  document.addEventListener('webkitfullscreenchange', onFullscreenChange);

  els.remoteVideo.addEventListener('resize', onRemoteVideoResize);
  els.remoteVideo.addEventListener('loadedmetadata', onRemoteVideoResize);

  window.addEventListener('blur', () => {
    if (state.inSession) {
      sendControl({ t: 'reset' });
      clearStickyModifiers(false);
      pressedButtons.clear();
    }
  });
  document.addEventListener('visibilitychange', () => {
    if (document.hidden && state.inSession) {
      sendControl({ t: 'reset' });
      clearStickyModifiers(false);
      pressedButtons.clear();
    } else if (document.visibilityState === 'visible') {
      onAppResume();
      if (state.inSession) {
        focusClipSyncPending = true;
        tryAutoReadLocalClipboard(true);
      }
    }
  });
  window.addEventListener('pageshow', (ev) => {
    if (ev && ev.persisted) onAppResume();
  });
  window.addEventListener('online', () => {
    onAppResume();
  });

  /* HUD controls */
  els.btnHudToggle.addEventListener('click', () => {
    els.hud.classList.toggle('collapsed');
  });
  els.btnMode.addEventListener('click', () => {
    state.touchMode = state.touchMode === 'trackpad' ? 'direct' : 'trackpad';
    touch.mode = 'idle';
    touch.pointers.clear();
    updateHud();
    showToast(
      state.touchMode === 'trackpad' ? 'Trackpad mode' : 'Direct touch mode'
    );
    els.btnMode.blur();
  });
  els.btnMonitor.addEventListener('click', () => {
    switchToNextMonitor();
    if (state.liveKeyboard) keepLiveKeyboardFocus();
    else els.btnMonitor.blur();
  });
  els.btnKeyframe.addEventListener('click', () => {
    if (sendControl({ t: 'kf' })) showToast('Keyframe requested', 'ok', 1200);
    els.btnKeyframe.blur();
  });
  els.btnFullscreen.addEventListener('click', () => {
    toggleFullscreen();
    els.btnFullscreen.blur();
  });
  els.btnShortcutsToggle.addEventListener('click', () => {
    toggleShortcuts();
    els.btnShortcutsToggle.blur();
  });
  els.btnShortcutsHide.addEventListener('click', () => {
    toggleShortcuts(false);
  });
  els.btnLiveKeyboard.addEventListener('click', () => {
    if (!state.inSession) return;
    if (state.liveKeyboard) closeLiveKeyboard();
    else openLiveKeyboard();
  });
  els.btnKeyboardDone.addEventListener('click', (e) => {
    e.preventDefault();
    closeLiveKeyboard();
  });
  els.kbDock.addEventListener('mousedown', (e) => e.preventDefault());
  els.kbDock.addEventListener('pointerdown', () => {
    live.dockInteractAt = performance.now();
  });
  els.liveKeyInput.addEventListener('compositionstart', onLiveCompositionStart);
  els.liveKeyInput.addEventListener('compositionupdate', onLiveCompositionUpdate);
  els.liveKeyInput.addEventListener('compositionend', onLiveCompositionEnd);
  els.liveKeyInput.addEventListener('beforeinput', onLiveBeforeInput);
  els.liveKeyInput.addEventListener('input', onLiveInput);
  els.liveKeyInput.addEventListener('keydown', onLiveKeyDown);
  els.liveKeyInput.addEventListener('blur', onLiveBlur);
  els.btnDisconnect.addEventListener('click', () => {
    endSession('Disconnected', true);
  });

  /* File transfer panel */
  if (els.btnFiles) {
    els.btnFiles.addEventListener('click', () => {
      toggleFilePanel();
      els.btnFiles.blur();
    });
  }
  if (els.filePanel) {
    const stopPanelEvent = (e) => e.stopPropagation();
    for (const type of [
      'pointerdown',
      'pointerup',
      'pointermove',
      'pointercancel',
      'mousedown',
      'mouseup',
      'mousemove',
      'click',
      'dblclick',
      'contextmenu',
      'wheel',
      'touchstart',
      'touchmove',
      'touchend',
      'keydown',
      'keyup',
      'keypress',
    ]) {
      els.filePanel.addEventListener(type, stopPanelEvent, {
        passive: type !== 'wheel' && type !== 'touchstart' && type !== 'touchmove',
      });
    }
    els.filePanel.addEventListener('wheel', (e) => e.preventDefault(), {
      passive: false,
    });
    els.filePanel.addEventListener('dragover', (e) => e.preventDefault());
    els.filePanel.addEventListener('drop', (e) => {
      e.preventDefault();
      e.stopPropagation();
      if (els.fileDropZone) els.fileDropZone.classList.remove('drag-over');
    });
  }
  if (els.btnFileClose) {
    els.btnFileClose.addEventListener('click', () => setFilePanelOpen(false));
  }
  if (els.btnFileRefresh) {
    els.btnFileRefresh.addEventListener('click', () => {
      requestFileList(true);
      els.btnFileRefresh.blur();
    });
  }
  if (els.btnFileOpenDir) {
    els.btnFileOpenDir.addEventListener('click', () => {
      if (sendFileJSON({ t: 'f_open_dir' })) {
        showToast('Opening host folder…', 'ok', 1800);
      } else {
        showToast('File channel not ready', 'error', 3000);
      }
      els.btnFileOpenDir.blur();
    });
  }
  if (els.btnFileCancel) {
    els.btnFileCancel.addEventListener('click', () => {
      cancelActiveTransfer();
    });
  }
  if (els.fileDropZone) {
    els.fileDropZone.addEventListener('click', (e) => {
      if (e.target === els.filePicker) return;
      if (els.filePicker) els.filePicker.click();
    });
    els.fileDropZone.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' || e.key === ' ') {
        e.preventDefault();
        if (els.filePicker) els.filePicker.click();
      }
    });
    const onDragOver = (e) => {
      e.preventDefault();
      e.stopPropagation();
      try {
        if (e.dataTransfer) e.dataTransfer.dropEffect = 'copy';
      } catch (err) {
        /* ignore */
      }
      els.fileDropZone.classList.add('drag-over');
    };
    els.fileDropZone.addEventListener('dragenter', onDragOver);
    els.fileDropZone.addEventListener('dragover', onDragOver);
    els.fileDropZone.addEventListener('dragleave', (e) => {
      e.preventDefault();
      if (!e.relatedTarget || !els.fileDropZone.contains(e.relatedTarget)) {
        els.fileDropZone.classList.remove('drag-over');
      }
    });
    els.fileDropZone.addEventListener('drop', (e) => {
      e.preventDefault();
      e.stopPropagation();
      els.fileDropZone.classList.remove('drag-over');
      const dt = e.dataTransfer;
      if (dt && dt.files && dt.files.length) {
        queueFileUploads(dt.files);
      }
    });
  }
  if (els.filePicker) {
    els.filePicker.addEventListener('click', (e) => e.stopPropagation());
    els.filePicker.addEventListener('change', () => {
      const picked = els.filePicker.files
        ? Array.from(els.filePicker.files)
        : [];
      els.filePicker.value = '';
      if (picked.length) queueFileUploads(picked);
    });
  }

  /* Clipboard banner */
  els.btnClipCopy.addEventListener('click', async () => {
    const text = state.lastClip || els.clipBannerText.textContent || '';
    try {
      await navigator.clipboard.writeText(text);
      state.lastRemoteClipText = text;
      state.lastLocalClipSig = 't:' + text.length + ':' + fnv1a32(text);
      showToast('Copied to clipboard', 'ok');
      els.clipBanner.classList.add('hidden');
    } catch (err) {
      showToast('Copy blocked — long-press the text to copy', 'error');
    }
  });
  els.btnClipDismiss.addEventListener('click', () => {
    els.clipBanner.classList.add('hidden');
  });

  /* Modifier toggles */
  document.querySelectorAll('.mod-btn').forEach((btn) => {
    btn.addEventListener('click', () => {
      if (!state.inSession) return;
      const mod = btn.dataset.mod;
      const info = MOD_KEYS[mod];
      if (!info) return;
      if (state.stickyMods.has(mod)) {
        state.stickyMods.delete(mod);
        sendControl({ t: 'kb', code: info.code, vk: info.vk, d: 0 });
        setModButtonsActive(mod, false);
      } else {
        state.stickyMods.add(mod);
        sendControl({ t: 'kb', code: info.code, vk: info.vk, d: 1 });
        setModButtonsActive(mod, true);
      }
      if (state.liveKeyboard) keepLiveKeyboardFocus();
      else btn.blur();
    });
  });

  /* Quick keys */
  document.querySelectorAll('.key-btn[data-code]').forEach((btn) => {
    btn.addEventListener('click', () => {
      if (!state.inSession) return;
      const code = btn.dataset.code;
      const vk = codeToVk(code);
      sendControl({ t: 'kb', code, vk, d: 1 });
      sendControl({ t: 'kb', code, vk, d: 0 });
      flashButton(btn);
      if (state.liveKeyboard) keepLiveKeyboardFocus();
      else btn.blur();
    });
  });

  /* Quick combos */
  document.querySelectorAll('.combo-btn').forEach((btn) => {
    btn.addEventListener('click', () => {
      if (!state.inSession) return;
      const parts = (btn.dataset.combo || '').split('+').filter(Boolean);
      if (!parts.length) return;
      const keyName = parts.pop();
      const key =
        COMBO_KEYS[keyName] || {
          code: 'Key' + keyName.toUpperCase(),
          vk: keyName.toUpperCase().charCodeAt(0),
        };
      const mods = parts
        .map((p) => {
          const info = MOD_KEYS[p];
          return info ? { name: p, ...info } : null;
        })
        .filter(Boolean);
      // Sticky modifiers are already held down on the host; only chord the rest.
      const tempMods = mods.filter((m) => !state.stickyMods.has(m.name));
      for (const m of tempMods) {
        sendControl({ t: 'kb', code: m.code, vk: m.vk, d: 1 });
      }
      sendControl({ t: 'kb', code: key.code, vk: key.vk, d: 1 });
      sendControl({ t: 'kb', code: key.code, vk: key.vk, d: 0 });
      for (const m of tempMods.slice().reverse()) {
        sendControl({ t: 'kb', code: m.code, vk: m.vk, d: 0 });
      }
      flashButton(btn);
      if (state.liveKeyboard) keepLiveKeyboardFocus();
      else btn.blur();
    });
  });

  /* Soft keyboard / IME input */
  els.btnTextSend.addEventListener('click', () => {
    sendTextInput();
    els.btnTextSend.blur();
  });
  els.textInput.addEventListener('keydown', (e) => {
    if (e.key === 'Enter' && !e.isComposing) {
      e.preventDefault();
      sendTextInput();
    }
  });

  /* Clipboard push */
  els.btnClipSend.addEventListener('click', () => {
    pushClipboardText(els.clipInput.value);
    els.clipInput.value = '';
    els.btnClipSend.blur();
  });
  els.clipInput.addEventListener('keydown', (e) => {
    if (e.key === 'Enter') {
      e.preventDefault();
      pushClipboardText(els.clipInput.value);
      els.clipInput.value = '';
    }
  });
  els.btnClipRead.addEventListener('click', async () => {
    try {
      if (!navigator.clipboard || !navigator.clipboard.readText) {
        throw new Error('unsupported');
      }
      const text = await navigator.clipboard.readText();
      els.clipInput.value = text || '';
      if (text) {
        pushClipboardText(text);
        els.clipInput.value = '';
      } else {
        showToast('Local clipboard is empty');
      }
    } catch (err) {
      showToast('Clipboard read blocked — paste manually', 'error');
      els.clipInput.focus();
    }
    els.btnClipRead.blur();
  });

  /* Prevent iOS pinch / double-tap zoom on the app chrome */
  document.addEventListener('gesturestart', (e) => e.preventDefault());
  document.addEventListener('gesturechange', (e) => e.preventDefault());
  document.addEventListener('gestureend', (e) => e.preventDefault());
}

/* =========================================================================
 * Fullscreen & init
 * ========================================================================= */

function isFullscreen() {
  return Boolean(document.fullscreenElement || document.webkitFullscreenElement);
}

function lockFullscreenKeyboard() {
  if (navigator.keyboard && typeof navigator.keyboard.lock === 'function') {
    let lockPromise;
    try {
      lockPromise = Promise.resolve(navigator.keyboard.lock());
    } catch (err) {
      lockPromise = Promise.reject(err);
    }
    lockPromise.then(
      () => {
        state.keyboardLocked = true;
        updateHud();
        showToast(
          '全屏键盘已锁定（长按 Esc 退全屏 · Alt+~ 切远程窗口）',
          'ok',
          3200
        );
      },
      () => {
        state.keyboardLocked = false;
        updateHud();
        showToast(
          '全屏已开启（Alt+~ 切远程窗口；加 -Https 可锁定 Ctrl+W/Win）',
          '',
          3400
        );
      }
    );
  } else {
    state.keyboardLocked = false;
    updateHud();
    showToast('全屏已开启（Alt+~ 可切换远程窗口）', '', 2600);
  }
}

function unlockFullscreenKeyboard() {
  if (navigator.keyboard && typeof navigator.keyboard.unlock === 'function') {
    try {
      navigator.keyboard.unlock();
    } catch (err) {
      /* ignore */
    }
  }
  state.keyboardLocked = false;
  state.remoteAltTabActive = false;
  if (state.inSession) sendControl({ t: 'reset' });
  updateHud();
}

function onFullscreenChange() {
  if (isFullscreen()) {
    if (state.inSession) lockFullscreenKeyboard();
  } else {
    unlockFullscreenKeyboard();
  }
}

function toggleFullscreen() {
  const doc = document;
  const fsEl = doc.fullscreenElement || doc.webkitFullscreenElement;
  if (!fsEl) {
    const target = $('app') || document.documentElement;
    const req = target.requestFullscreen || target.webkitRequestFullscreen;
    if (req) {
      try {
        const p = req.call(target);
        if (p && typeof p.catch === 'function') {
          p.catch(() => {
            if (els.remoteVideo.webkitEnterFullscreen) {
              els.remoteVideo.webkitEnterFullscreen();
            } else {
              showToast('Fullscreen unavailable', 'error');
            }
          });
        }
      } catch (err) {
        showToast('Fullscreen unavailable', 'error');
      }
    } else if (els.remoteVideo.webkitEnterFullscreen) {
      els.remoteVideo.webkitEnterFullscreen();
    } else {
      showToast('Fullscreen unavailable', 'error');
    }
  } else {
    const exit = doc.exitFullscreen || doc.webkitExitFullscreen;
    if (exit) {
      try {
        exit.call(doc);
      } catch (err) {
        /* ignore */
      }
    }
  }
}

function consumePairingHash() {
  let hash = '';
  try {
    hash = window.location.hash || '';
  } catch (err) {
    return false;
  }
  if (!hash || hash.length < 2) return false;
  const raw = hash[0] === '#' ? hash.slice(1) : hash;
  if (!raw) return false;

  let hashToken = '';
  try {
    const params = new URLSearchParams(raw);
    hashToken = (params.get('token') || '').trim();
  } catch (err) {
    hashToken = '';
  }
  if (!hashToken) {
    const fallback = /(?:^|&)token=([^&]+)/.exec(raw);
    if (fallback) {
      try {
        hashToken = decodeURIComponent(fallback[1].replace(/\+/g, ' ')).trim();
      } catch (err) {
        hashToken = fallback[1].trim();
      }
    }
  }
  if (!hashToken) return false;

  els.tokenInput.value = hashToken;
  els.saveToken.checked = true;
  try {
    localStorage.setItem('campusdesk.token', hashToken);
    localStorage.setItem('campusdesk.saveToken', '1');
  } catch (err) {
    /* storage may be unavailable in private mode */
  }
  try {
    window.history.replaceState(
      null,
      '',
      window.location.pathname + window.location.search
    );
  } catch (err) {
    /* history may be unavailable */
  }
  return true;
}

function init() {
  let savedTokenLoaded = false;
  try {
    const flag = localStorage.getItem('campusdesk.saveToken');
    const saved = localStorage.getItem('campusdesk.token');
    if (flag === '0') {
      els.saveToken.checked = false;
    } else if (saved) {
      els.tokenInput.value = saved;
      els.saveToken.checked = true;
      savedTokenLoaded = true;
    }
  } catch (err) {
    /* storage unavailable */
  }

  const pairedFromHash = consumePairingHash();

  state.touchMode = TOUCH_DEVICE ? 'trackpad' : 'direct';
  state.iceServers = [];
  initTheme();
  updateHud();
  renderHosts();
  setConnectStatus(
    pairedFromHash
      ? 'Paired — connecting…'
      : savedTokenLoaded
        ? 'Saved token loaded — tap Connect to Server'
        : 'Not connected',
    pairedFromHash ? 'warn' : 'off'
  );
  wireEvents();
  loadConfig();

  if (pairedFromHash) {
    showToast('Paired token saved — connecting…', 'ok', 2400);
    connectToServer();
  }

  if (els.liveKeyInput) els.liveKeyInput.value = LIVE_SENTINEL;

  if (window.visualViewport) {
    window.visualViewport.addEventListener('resize', syncVisualViewport);
    window.visualViewport.addEventListener('scroll', syncVisualViewport);
  }
  window.addEventListener('resize', syncVisualViewport);
  window.addEventListener('orientationchange', () => {
    setTimeout(syncVisualViewport, 150);
  });
  syncVisualViewport();

  // Keep the video element muted for autoplay policies
  els.remoteVideo.muted = true;
  els.remoteVideo.playsInline = true;
}

init();
