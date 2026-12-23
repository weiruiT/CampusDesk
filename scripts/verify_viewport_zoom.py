"""Non-intrusive CDP E2E verification for the viewport zoom / pan / follow engine.

Drives a real headless browser entirely through the Chrome DevTools Protocol
(CDP DOM / JS only, zero OS mouse or keyboard events) against a local
signaling server and the real host binary, then exercises the viewport engine
through the live UI and its ``window.__campusDeskView`` helper:

  1. Signaling server health and real host registration.
  2. DOM click connect; "control" and "mouse-move" DataChannels open; video
     stream has ``videoWidth > 0``.
  3. The host automatically emits at least one ``{"t":"cur",...}`` telemetry
     frame on "mouse-move"; the page applies it to ``state.view``.
  4. ``#btnViewMode`` cycles Fit -> 1:1 (``native``): ``#remoteVideo`` gains
     ``viewport-transformed``, ``#viewBar`` becomes visible, and the rendered
     video grows past Fit.
  5. ``#btnViewMode`` cycles again to Fill: rendered video overflows the
     viewport (``overflowY > 0``).
  6. ``#btnViewTop`` -> ``#btnViewMid`` -> ``#btnViewBot`` glides the rendered
     ``rect.top`` monotonically downward and ``clientToNormalized`` at the
     viewport centre maps to monotonically increasing remote Y.
  7. Auto-follow: ``handleCursorMsg(0.5, 0.96, true)`` pans toward the bottom
     (``targetPanY > 0.7``); ``handleCursorMsg(0.5, 0.04, true)`` pans back
     toward the top (``targetPanY < 0.3``).
  8. ``#btnViewFit`` returns to Fit, removes the transform class, and hides
     ``#viewBar``.

``--monitor N`` selects the host monitor index (default 0 so the script works
on any single-monitor Windows PC; pass ``--monitor 1`` on a dual-monitor PC to
exercise the real secondary screen, e.g. a portrait 1080x1920 display).

Run with the project venv (after the host binary is rebuilt):
    .venv\\Scripts\\python.exe scripts\\verify_viewport_zoom.py
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from collections import deque
from pathlib import Path

from websockets.asyncio.client import connect as ws_connect

ROOT = Path(__file__).resolve().parent.parent
SERVER_SCRIPT = ROOT / "server" / "main.py"
HOST_EXE = ROOT / "host" / "build" / "campusdesk_host.exe"

TOKEN = "verify_view_token"
HOST_ID = "verify-view"
HOST_NAME = "verify-view"


INJECT_HOOK_JS = r"""
(() => {
  if (window.__cdViewHookInstalled) return;
  window.__cdViewHookInstalled = true;
  window.__cdPc = null;
  window.__cdCtrlDc = null;
  window.__cdMouseDc = null;
  window.__cdCurMsgs = [];
  const Orig = window.RTCPeerConnection;
  if (typeof Orig !== 'function') return;
  const Wrapped = function (...args) {
    const pc = new Orig(...args);
    window.__cdPc = pc;
    try {
      pc.addEventListener('datachannel', (ev) => {
        const ch = ev.channel;
        if (!ch) return;
        if (ch.label === 'control') {
          window.__cdCtrlDc = ch;
        } else if (ch.label === 'mouse-move') {
          window.__cdMouseDc = ch;
          ch.addEventListener('message', (mev) => {
            if (typeof mev.data !== 'string') return;
            try {
              const m = JSON.parse(mev.data);
              if (m && m.t === 'cur') {
                window.__cdCurMsgs.push({
                  x: m.x,
                  y: m.y,
                  inside: m.in !== false,
                  at: Math.round(performance.now()),
                });
                if (window.__cdCurMsgs.length > 32) window.__cdCurMsgs.shift();
              }
            } catch (e) {}
          });
        }
      });
    } catch (e) {}
    return pc;
  };
  Wrapped.prototype = Orig.prototype;
  try { Object.setPrototypeOf(Wrapped, Orig); } catch (e) {}
  if (typeof Orig.generateCertificate === 'function') {
    Wrapped.generateCertificate = Orig.generateCertificate.bind(Orig);
  }
  window.RTCPeerConnection = Wrapped;
})();
"""

FILL_AND_CONNECT_JS = r"""
(() => {
  const el = document.getElementById('tokenInput');
  if (!el) return 'no-token-input';
  el.value = %s;
  el.dispatchEvent(new Event('input', { bubbles: true }));
  el.dispatchEvent(new Event('change', { bubbles: true }));
  const btn = document.getElementById('btnConnect');
  if (!btn) return 'no-connect-btn';
  btn.click();
  return 'ok';
})()
""" % json.dumps(TOKEN)

CLICK_HOST_JS = r"""
(() => {
  const btns = Array.from(document.querySelectorAll('.host-connect-btn'));
  if (!btns.length) return { status: 'none' };
  const target = btns.find((b) => {
    const item = b.closest('.host-item');
    const txt = item ? item.innerText : '';
    return txt.includes(%s);
  }) || btns[0];
  const item = target.closest('.host-item');
  target.click();
  return { status: 'clicked', label: item ? item.innerText : '' };
})()
""" % json.dumps(HOST_NAME)

CHANNEL_STATE_JS = r"""
(() => {
  const pc = window.__cdPc || null;
  const cdc = window.__cdCtrlDc || null;
  const mdc = window.__cdMouseDc || null;
  const vid = document.getElementById('remoteVideo');
  return {
    hasPc: !!pc,
    conn: pc ? pc.connectionState : null,
    ctrlLabel: cdc ? cdc.label : null,
    ctrlState: cdc ? cdc.readyState : null,
    mouseLabel: mdc ? mdc.label : null,
    mouseState: mdc ? mdc.readyState : null,
    videoWidth: vid ? vid.videoWidth : 0,
    videoHeight: vid ? vid.videoHeight : 0,
    hasHook: !!window.__campusDeskView,
    curCount: (window.__cdCurMsgs || []).length,
  };
})()
"""

CURSOR_CHECK_JS = r"""
(() => {
  const msgs = window.__cdCurMsgs || [];
  const last = msgs.length ? msgs[msgs.length - 1] : null;
  const v = window.__campusDeskView;
  const st = v ? v.getState() : null;
  return {
    count: msgs.length,
    last: last,
    remoteCurX: st ? st.view.remoteCurX : null,
    remoteCurY: st ? st.view.remoteCurY : null,
    remoteCurIn: st ? st.view.remoteCurIn : null,
  };
})()
"""

VIEW_STATE_JS = r"""
(() => {
  const v = window.__campusDeskView;
  if (!v) return null;
  const st = v.getState();
  const vid = document.getElementById('remoteVideo');
  const bar = document.getElementById('viewBar');
  const btnMode = document.getElementById('btnViewMode');
  const zoomLabel = document.getElementById('viewZoomLabel');
  const scrollY = document.getElementById('viewScrollY');
  const scrollX = document.getElementById('viewScrollX');
  const followBtn = document.getElementById('btnViewFollow');
  const vr = vid ? vid.getBoundingClientRect() : null;
  const settled = Math.abs(st.view.panX - st.view.targetPanX) < 0.002
    && Math.abs(st.view.panY - st.view.targetPanY) < 0.002;
  return {
    inSession: st.inSession,
    mode: st.mode,
    view: st.view,
    metrics: st.metrics,
    rect: st.rect,
    settled: settled,
    btnText: btnMode ? btnMode.textContent : null,
    btnActive: btnMode ? btnMode.classList.contains('active') : null,
    barHidden: bar ? bar.classList.contains('hidden') : null,
    transformed: vid ? vid.classList.contains('viewport-transformed') : null,
    zoomLabel: zoomLabel ? zoomLabel.textContent : null,
    scrollYHidden: scrollY ? scrollY.classList.contains('hidden') : null,
    scrollXHidden: scrollX ? scrollX.classList.contains('hidden') : null,
    followActive: followBtn ? followBtn.classList.contains('active') : null,
    videoRect: vr ? { left: vr.left, top: vr.top, width: vr.width, height: vr.height } : null,
    videoWidth: vid ? vid.videoWidth : 0,
    videoHeight: vid ? vid.videoHeight : 0,
  };
})()
"""

CENTER_MAPPING_JS = r"""
(() => {
  const v = window.__campusDeskView;
  const layer = document.getElementById('inputLayer');
  if (!v || !layer) return null;
  const lr = layer.getBoundingClientRect();
  const cx = lr.left + lr.width / 2;
  const cy = lr.top + lr.height / 2;
  const norm = v.clientToNormalized(cx, cy);
  const st = v.getState();
  const rect = v.getRenderedVideoRect();
  return {
    panX: st.view.panX,
    panY: st.view.panY,
    targetPanY: st.view.targetPanY,
    rect: rect,
    layer: { left: lr.left, top: lr.top, width: lr.width, height: lr.height },
    centerNorm: norm,
  };
})()
"""


class ProcTail:
    """Drain a subprocess pipe into a bounded line buffer for failure diagnostics."""

    def __init__(self, proc: subprocess.Popen, max_lines: int = 300):
        self.proc = proc
        self._lines: deque[str] = deque(maxlen=max_lines)
        self._lock = threading.Lock()
        self._thread = threading.Thread(target=self._reader, daemon=True)
        self._thread.start()

    def _reader(self) -> None:
        stream = self.proc.stdout
        if stream is None:
            return
        try:
            for line in stream:
                with self._lock:
                    self._lines.append(line.rstrip("\r\n"))
        except (OSError, ValueError):
            pass

    def tail(self, count: int = 40) -> list[str]:
        with self._lock:
            return list(self._lines)[-count:]


def launch(cmd: list[str]) -> subprocess.Popen:
    env = os.environ.copy()
    env["PYTHONUNBUFFERED"] = "1"
    env["PYTHONIOENCODING"] = "utf-8"
    return subprocess.Popen(
        cmd,
        cwd=str(ROOT),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        stdin=subprocess.DEVNULL,
        text=True,
        encoding="utf-8",
        errors="replace",
        bufsize=1,
    )


def stop_process_tree(proc: subprocess.Popen | None) -> None:
    if proc is None or proc.poll() is not None:
        return
    if os.name == "nt":
        try:
            subprocess.run(
                ["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=10,
                check=False,
            )
        except (OSError, subprocess.TimeoutExpired):
            pass
    else:
        try:
            proc.terminate()
        except OSError:
            pass
    try:
        proc.wait(timeout=5)
        return
    except subprocess.TimeoutExpired:
        pass
    try:
        proc.kill()
    except OSError:
        return
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        pass


def pick_free_ports(count: int = 2) -> list[int]:
    sockets: list[socket.socket] = []
    try:
        for _ in range(count):
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.bind(("127.0.0.1", 0))
            sockets.append(sock)
        return [int(sock.getsockname()[1]) for sock in sockets]
    finally:
        for sock in sockets:
            sock.close()


def _http_open(url: str, timeout: float):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    return opener.open(url, timeout=timeout)


def http_get_json(url: str, timeout: float = 1.0):
    with _http_open(url, timeout) as resp:
        if resp.status != 200:
            raise RuntimeError(f"GET {url} -> HTTP {resp.status}")
        return json.loads(resp.read().decode("utf-8", errors="replace"))


def wait_for_server_health(
    port: int, proc: subprocess.Popen, tail: ProcTail, timeout: float = 20.0
) -> None:
    url = f"http://127.0.0.1:{port}/api/health"
    deadline = time.monotonic() + timeout
    last_error = "no response"
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(
                f"signaling server exited early with code {proc.returncode}: "
                + " | ".join(tail.tail(10))
            )
        try:
            payload = http_get_json(url, timeout=1.0)
            if payload.get("status") == "ok":
                return
            last_error = f"unexpected health payload: {payload}"
        except Exception as exc:  # noqa: BLE001 - polling retries transient startup errors
            last_error = str(exc)
        time.sleep(0.2)
    raise TimeoutError(f"server did not become healthy at {url} ({last_error})")


def wait_for_host_registered(
    port: int, host_proc: subprocess.Popen, tail: ProcTail, timeout: float = 25.0
) -> None:
    url = f"http://127.0.0.1:{port}/api/health"
    deadline = time.monotonic() + timeout
    last_hosts = 0
    last_error = "no response"
    while time.monotonic() < deadline:
        if host_proc.poll() is not None:
            raise RuntimeError(
                f"host exited early with code {host_proc.returncode}: "
                + " | ".join(tail.tail(10))
            )
        try:
            payload = http_get_json(url, timeout=1.0)
            last_hosts = int(payload.get("hosts") or 0)
            if last_hosts >= 1:
                return
        except Exception as exc:  # noqa: BLE001
            last_hosts = -1
            last_error = str(exc)
        time.sleep(0.25)
    raise TimeoutError(
        f"host never registered (last hosts={last_hosts}, error={last_error})"
    )


def find_browser() -> Path:
    candidates: list[Path] = []
    pf = os.environ.get("ProgramFiles", r"C:\Program Files")
    pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    for base in (pf86, pf):
        candidates.append(Path(base) / "Microsoft" / "Edge" / "Application" / "msedge.exe")
    for base in (pf, pf86):
        candidates.append(Path(base) / "Google" / "Chrome" / "Application" / "chrome.exe")
    for which_name in ("msedge", "chrome"):
        found = shutil.which(which_name)
        if found:
            candidates.append(Path(found))
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(
        "Could not locate msedge.exe or chrome.exe in standard installation paths"
    )


def wait_for_cdp_target(cdp_port: int, page_prefix: str, timeout: float = 25.0) -> str:
    url = f"http://127.0.0.1:{cdp_port}/json"
    deadline = time.monotonic() + timeout
    last_error = "no response"
    while time.monotonic() < deadline:
        try:
            targets = http_get_json(url, timeout=1.0)
            if isinstance(targets, list):
                pages = [t for t in targets if t.get("type") == "page"]
                preferred = [
                    t
                    for t in pages
                    if isinstance(t.get("url"), str) and t["url"].startswith(page_prefix)
                ]
                for target in preferred + pages:
                    ws_url = target.get("webSocketDebuggerUrl")
                    if ws_url:
                        return str(ws_url)
                last_error = f"no page target with webSocketDebuggerUrl ({len(targets)} targets)"
            else:
                last_error = f"unexpected /json payload: {targets}"
        except Exception as exc:  # noqa: BLE001
            last_error = str(exc)
        time.sleep(0.25)
    raise TimeoutError(f"CDP endpoint did not become ready at {url} ({last_error})")


class CdpClient:
    def __init__(self, ws):
        self._ws = ws
        self._next_id = 0
        self._pending: dict[int, asyncio.Future] = {}
        self._reader = asyncio.create_task(self._read_loop())

    async def _read_loop(self) -> None:
        try:
            async for raw in self._ws:
                if isinstance(raw, bytes):
                    raw = raw.decode("utf-8", errors="replace")
                try:
                    msg = json.loads(raw)
                except json.JSONDecodeError:
                    continue
                msg_id = msg.get("id")
                if msg_id is None:
                    continue
                fut = self._pending.pop(msg_id, None)
                if fut is None or fut.done():
                    continue
                if "error" in msg:
                    fut.set_exception(
                        RuntimeError(f"CDP error: {json.dumps(msg.get('error'))}")
                    )
                else:
                    fut.set_result(msg.get("result", {}))
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001
            for fut in self._pending.values():
                if not fut.done():
                    fut.set_exception(RuntimeError(f"CDP connection closed: {exc}"))
            self._pending.clear()

    async def send(self, method: str, params: dict | None = None, timeout: float = 10.0):
        self._next_id += 1
        call_id = self._next_id
        fut = asyncio.get_running_loop().create_future()
        self._pending[call_id] = fut
        await self._ws.send(
            json.dumps({"id": call_id, "method": method, "params": params or {}})
        )
        try:
            return await asyncio.wait_for(fut, timeout)
        finally:
            self._pending.pop(call_id, None)

    async def evaluate(
        self, expression: str, await_promise: bool = False, timeout: float = 30.0
    ):
        res = await self.send(
            "Runtime.evaluate",
            {
                "expression": expression,
                "returnByValue": True,
                "awaitPromise": await_promise,
            },
            timeout=timeout,
        )
        if "exceptionDetails" in res:
            raise RuntimeError(
                f"JS exception: {json.dumps(res['exceptionDetails'])[:500]}"
            )
        return res.get("result", {}).get("value")

    async def close(self) -> None:
        self._reader.cancel()
        try:
            await self._reader
        except (asyncio.CancelledError, Exception):  # noqa: B014
            pass
        try:
            await self._ws.close()
        except Exception:  # noqa: BLE001
            pass


async def wait_js(
    cdp: CdpClient,
    expression: str,
    predicate,
    timeout: float,
    interval: float = 0.15,
):
    deadline = time.monotonic() + timeout
    last_value = None
    while time.monotonic() < deadline:
        try:
            last_value = await cdp.evaluate(expression)
            if predicate(last_value):
                return last_value
        except Exception as exc:  # noqa: BLE001
            last_value = f"eval error: {exc}"
        await asyncio.sleep(interval)
    raise TimeoutError(
        f"timed out waiting for page condition (last={last_value!r})"
    )


async def click_id(cdp: CdpClient, element_id: str) -> bool:
    expr = (
        "(() => { const el = document.getElementById("
        + json.dumps(element_id)
        + "); if (!el) return false; el.click(); return true; })()"
    )
    return await cdp.evaluate(expr) is True


async def read_view_state(cdp: CdpClient):
    return await cdp.evaluate(VIEW_STATE_JS)


async def click_and_settle(
    cdp: CdpClient,
    element_id: str,
    expect_pan_y: float | None = None,
    timeout: float = 5.0,
):
    clicked = await click_id(cdp, element_id)
    if not clicked:
        raise RuntimeError(f"could not click #{element_id}")

    def settled_pred(v) -> bool:
        if not isinstance(v, dict) or not v.get("settled"):
            return False
        if expect_pan_y is not None:
            view = v.get("view") or {}
            if abs(float(view.get("targetPanY", -1.0)) - expect_pan_y) > 0.02:
                return False
        return True

    await wait_js(cdp, VIEW_STATE_JS, settled_pred, timeout=timeout)
    return await read_view_state(cdp)


def add_check(checks: list[dict], name: str, ok: bool, detail: str = "") -> bool:
    checks.append({"name": name, "ok": bool(ok), "detail": detail})
    return bool(ok)


def print_report(checks: list[dict]) -> int:
    print()
    print("=" * 64)
    print(" Report")
    print("=" * 64)
    passed = 0
    for item in checks:
        status = "PASS" if item["ok"] else "FAIL"
        if item["ok"]:
            passed += 1
        print(f"[{status}] {item['name']}")
        if item["detail"]:
            print(f"       {item['detail']}")
    total = len(checks)
    all_ok = bool(checks) and passed == total
    print("-" * 64)
    print(f" Result: {passed}/{total} checks passed -> {'PASS' if all_ok else 'FAIL'}")
    print("=" * 64)
    print(
        "Scope note: this run verified local (127.0.0.1) viewport zoom/pan/cursor-"
        "follow geometry and transforms through the live page UI and "
        "window.__campusDeskView helper, entirely via CDP/JS automation with zero "
        "OS mouse or keyboard input. The host cursor telemetry path was exercised "
        "over the real mouse-move DataChannel."
    )
    return 0 if all_ok else 1


async def run_verification(monitor: int) -> int:
    checks: list[dict] = []
    if not SERVER_SCRIPT.is_file():
        print(f"ERROR: server script not found: {SERVER_SCRIPT}")
        return 2
    if not HOST_EXE.is_file():
        print(f"ERROR: host executable not found: {HOST_EXE}")
        return 2

    tmp_transfer_dir = Path(tempfile.mkdtemp(prefix="campusdesk_verify_view_transfer_"))
    temp_profile_dir = Path(tempfile.mkdtemp(prefix="campusdesk_verify_view_profile_"))
    server_port, cdp_port = pick_free_ports(2)
    page_url = f"http://127.0.0.1:{server_port}/"

    server_proc: subprocess.Popen | None = None
    host_proc: subprocess.Popen | None = None
    browser_proc: subprocess.Popen | None = None
    server_tail: ProcTail | None = None
    host_tail: ProcTail | None = None
    cdp: CdpClient | None = None

    print("=" * 64)
    print(" CampusDesk Viewport Zoom / Pan / Follow E2E Verification")
    print("=" * 64)
    print(f" Python          : {sys.executable}")
    print(f" Free ports      : server={server_port} cdp={cdp_port}")
    print(f" Token           : {TOKEN}")
    print(f" Host binary     : {HOST_EXE}")
    print(f" Host monitor    : {monitor}")
    print()

    try:
        env = os.environ.copy()
        env["CAMPUSDESK_TOKEN"] = TOKEN
        env["PYTHONUNBUFFERED"] = "1"
        env["PYTHONIOENCODING"] = "utf-8"
        server_proc = subprocess.Popen(
            [
                sys.executable,
                str(SERVER_SCRIPT),
                "--host",
                "127.0.0.1",
                "--port",
                str(server_port),
                "--token",
                TOKEN,
            ],
            cwd=str(ROOT),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            stdin=subprocess.DEVNULL,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
        )
        server_tail = ProcTail(server_proc)
        print("[1/6] Starting signaling server ...")
        try:
            wait_for_server_health(server_port, server_proc, server_tail)
            add_check(checks, "Signaling server healthy (/api/health)", True, f"port {server_port}")
        except Exception as exc:  # noqa: BLE001
            add_check(checks, "Signaling server healthy (/api/health)", False, str(exc))
            raise

        host_cmd = [
            str(HOST_EXE),
            "--server",
            f"ws://127.0.0.1:{server_port}/ws",
            "--token",
            TOKEN,
            "--host-id",
            HOST_ID,
            "--name",
            HOST_NAME,
            "--monitor",
            str(monitor),
            "--transfer-dir",
            str(tmp_transfer_dir),
            "--no-notify",
            "--no-tray",
            "--allow-multiple",
        ]
        print("[2/6] Starting real C++ host ...")
        host_proc = launch(host_cmd)
        host_tail = ProcTail(host_proc)
        try:
            wait_for_host_registered(server_port, host_proc, host_tail)
            add_check(checks, "Host registered with signaling server", True, f"host_id={HOST_ID}")
        except Exception as exc:  # noqa: BLE001
            add_check(checks, "Host registered with signaling server", False, str(exc))
            raise

        browser = find_browser()
        browser_cmd = [
            str(browser),
            "--headless=new",
            f"--remote-debugging-port={cdp_port}",
            f"--user-data-dir={temp_profile_dir}",
            "--autoplay-policy=no-user-gesture-required",
            "--no-first-run",
            "--no-default-browser-check",
            "--disable-gpu-sandbox",
            "--mute-audio",
            "--disable-background-timer-throttling",
            "--disable-renderer-backgrounding",
            "--disable-backgrounding-occluded-windows",
            "--window-size=1280,720",
            page_url,
        ]
        print("[3/6] Launching headless browser via CDP ...")
        browser_proc = subprocess.Popen(
            browser_cmd,
            cwd=str(ROOT),
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            stdin=subprocess.DEVNULL,
        )
        ws_url = wait_for_cdp_target(cdp_port, page_url)
        ws = await ws_connect(ws_url, max_size=None, open_timeout=10)
        cdp = CdpClient(ws)
        await cdp.send("Page.enable")
        await cdp.send("Runtime.enable")
        await wait_js(
            cdp,
            "document.readyState === 'complete' && !!document.getElementById('tokenInput')",
            lambda v: v is True,
            timeout=20.0,
        )
        await cdp.send(
            "Page.addScriptToEvaluateOnNewDocument", {"source": INJECT_HOOK_JS}
        )
        await cdp.send("Page.reload", {"ignoreCache": True})
        await wait_js(
            cdp,
            "document.readyState === 'complete' && !!document.getElementById('tokenInput') && (window.__cdViewHookInstalled === true)",
            lambda v: v is True,
            timeout=20.0,
        )

        fill_result = await cdp.evaluate(FILL_AND_CONNECT_JS)
        if fill_result != "ok":
            raise RuntimeError(f"failed to fill token / click connect: {fill_result}")
        await wait_js(
            cdp,
            "document.querySelectorAll('.host-connect-btn').length",
            lambda v: isinstance(v, (int, float)) and v >= 1,
            timeout=20.0,
        )
        click_host = await cdp.evaluate(CLICK_HOST_JS)
        print(f"      host click: {click_host}")

        print("[4/6] Waiting for DataChannels, video, and hook ...")
        try:
            chan_state = await wait_js(
                cdp,
                CHANNEL_STATE_JS,
                lambda v: isinstance(v, dict)
                and v.get("conn") == "connected"
                and v.get("ctrlLabel") == "control"
                and v.get("ctrlState") == "open"
                and v.get("mouseLabel") == "mouse-move"
                and v.get("mouseState") == "open"
                and v.get("hasHook") is True
                and isinstance(v.get("videoWidth"), (int, float))
                and v.get("videoWidth", 0) > 0,
                timeout=35.0,
            )
            add_check(
                checks,
                "control + mouse-move DataChannels open; videoWidth > 0",
                True,
                f"control=open mouse-move=open video={chan_state.get('videoWidth')}x{chan_state.get('videoHeight')}",
            )
        except Exception as exc:  # noqa: BLE001
            state = None
            try:
                state = await cdp.evaluate(CHANNEL_STATE_JS)
            except Exception:  # noqa: BLE001
                pass
            add_check(
                checks,
                "control + mouse-move DataChannels open; videoWidth > 0",
                False,
                f"{exc} state={state!r}",
            )
            raise

        # ---- Host cursor telemetry on mouse-move DataChannel ----
        print("[5/6] Verifying host cursor telemetry and viewport controls ...")
        try:
            cur_check = await wait_js(
                cdp,
                CURSOR_CHECK_JS,
                lambda v: isinstance(v, dict)
                and isinstance(v.get("count"), (int, float))
                and v.get("count", 0) >= 1
                and isinstance(v.get("last"), dict)
                and v.get("remoteCurIn") is v["last"].get("inside")
                and isinstance(v.get("remoteCurX"), (int, float))
                and isinstance(v.get("remoteCurY"), (int, float))
                and abs(v["remoteCurX"] - v["last"]["x"]) <= 0.002
                and abs(v["remoteCurY"] - v["last"]["y"]) <= 0.002,
                timeout=12.0,
            )
            add_check(
                checks,
                "Host sent {t:'cur'} telemetry; page applied it to state.view",
                True,
                f"count={cur_check.get('count')} last={json.dumps(cur_check.get('last'))} "
                f"view=({cur_check.get('remoteCurX'):.4f},{cur_check.get('remoteCurY'):.4f},in={cur_check.get('remoteCurIn')})",
            )
        except Exception as exc:  # noqa: BLE001
            state = None
            try:
                state = await cdp.evaluate(CURSOR_CHECK_JS)
            except Exception:  # noqa: BLE001
                pass
            add_check(
                checks,
                "Host sent {t:'cur'} telemetry; page applied it to state.view",
                False,
                f"{exc} state={state!r}",
            )

        # ---- Baseline Fit rect ----
        fit_state = await read_view_state(cdp)
        if not isinstance(fit_state, dict) or not isinstance(fit_state.get("rect"), dict):
            raise RuntimeError(f"unable to read initial view state: {fit_state!r}")
        fit_rect = fit_state["rect"]
        print(
            f"      baseline: mode={fit_state.get('mode')} video="
            f"{fit_state.get('videoWidth')}x{fit_state.get('videoHeight')} "
            f"fitRect={fit_rect['width']:.1f}x{fit_rect['height']:.1f}"
        )

        # ---- Cycle to native (1:1) ----
        await click_id(cdp, "btnViewMode")
        try:
            native_state = await wait_js(
                cdp,
                VIEW_STATE_JS,
                lambda v: isinstance(v, dict) and v.get("mode") == "native",
                timeout=5.0,
            )
            await asyncio.sleep(0.1)
            native_state = await read_view_state(cdp)
            nrect = native_state.get("rect") or {}
            nmetrics = native_state.get("metrics") or {}
            ok_native = (
                native_state.get("mode") == "native"
                and native_state.get("transformed") is True
                and native_state.get("barHidden") is False
                and native_state.get("btnText") == "View: 1:1"
                and native_state.get("zoomLabel") == "1:1"
                and float(nrect.get("width", 0)) > float(fit_rect["width"]) + 1.0
                and float(nrect.get("height", 0)) > float(fit_rect["height"]) + 1.0
                and float(nrect.get("width", 0)) > 0
                and abs(float((native_state.get("videoRect") or {}).get("width", 0)) - float(nrect.get("width", 0))) <= 1.5
            )
            add_check(
                checks,
                "ViewMode cycle Fit -> 1:1 (native): transformed + viewBar visible + larger than Fit",
                ok_native,
                f"mode={native_state.get('mode')} transformed={native_state.get('transformed')} "
                f"barHidden={native_state.get('barHidden')} btn={native_state.get('btnText')!r} "
                f"rect={nrect.get('width', 0):.1f}x{nrect.get('height', 0):.1f} "
                f"(fit {fit_rect['width']:.1f}x{fit_rect['height']:.1f}) "
                f"effScale={nmetrics.get('effScale')} fitScale={nmetrics.get('fitScale')}",
            )
        except Exception as exc:  # noqa: BLE001
            state = None
            try:
                state = await read_view_state(cdp)
            except Exception:  # noqa: BLE001
                pass
            add_check(
                checks,
                "ViewMode cycle Fit -> 1:1 (native): transformed + viewBar visible + larger than Fit",
                False,
                f"{exc} state={state!r}",
            )

        # ---- Cycle to fill ----
        await click_id(cdp, "btnViewMode")
        try:
            await wait_js(
                cdp,
                VIEW_STATE_JS,
                lambda v: isinstance(v, dict) and v.get("mode") == "fill",
                timeout=5.0,
            )
            await asyncio.sleep(0.1)
            fill_state = await read_view_state(cdp)
            fmetrics = fill_state.get("metrics") or {}
            frect = fill_state.get("rect") or {}
            ok_fill = (
                fill_state.get("mode") == "fill"
                and fill_state.get("transformed") is True
                and fill_state.get("barHidden") is False
                and fill_state.get("btnText") == "View: Fill"
                and float(fmetrics.get("overflowY", 0)) > 2.0
                and float(frect.get("height", 0)) > float(fit_rect["height"]) + 1.0
                and fill_state.get("scrollYHidden") is False
            )
            add_check(
                checks,
                "ViewMode cycle 1:1 -> Fill: rendered video overflows viewport (overflowY > 0)",
                ok_fill,
                f"mode={fill_state.get('mode')} overflowY={fmetrics.get('overflowY')} "
                f"overflowX={fmetrics.get('overflowX')} "
                f"rect={frect.get('width', 0):.1f}x{frect.get('height', 0):.1f} "
                f"btn={fill_state.get('btnText')!r} scrollYHidden={fill_state.get('scrollYHidden')}",
            )
        except Exception as exc:  # noqa: BLE001
            state = None
            try:
                state = await read_view_state(cdp)
            except Exception:  # noqa: BLE001
                pass
            add_check(
                checks,
                "ViewMode cycle 1:1 -> Fill: rendered video overflows viewport (overflowY > 0)",
                False,
                f"{exc} state={state!r}",
            )

        # ---- Top / Mid / Bot pan + clientToNormalized mapping ----
        print("[6/6] Testing Top / Mid / Bot pan, coordinate mapping, follow, Fit reset ...")
        try:
            await click_and_settle(cdp, "btnViewTop", expect_pan_y=0.0)
            top_map = await cdp.evaluate(CENTER_MAPPING_JS)
            await click_and_settle(cdp, "btnViewMid", expect_pan_y=0.5)
            mid_map = await cdp.evaluate(CENTER_MAPPING_JS)
            await click_and_settle(cdp, "btnViewBot", expect_pan_y=1.0)
            bot_map = await cdp.evaluate(CENTER_MAPPING_JS)
            if not all(isinstance(x, dict) for x in (top_map, mid_map, bot_map)):
                raise RuntimeError(
                    f"missing mapping data: top={top_map!r} mid={mid_map!r} bot={bot_map!r}"
                )
            top_rect_top = float(top_map["rect"]["top"])
            mid_rect_top = float(mid_map["rect"]["top"])
            bot_rect_top = float(bot_map["rect"]["top"])
            y_top = float(top_map["centerNorm"]["y"])
            y_mid = float(mid_map["centerNorm"]["y"])
            y_bot = float(bot_map["centerNorm"]["y"])
            ok_pan = (
                abs(float(top_map["panY"]) - 0.0) <= 0.03
                and abs(float(mid_map["panY"]) - 0.5) <= 0.05
                and abs(float(bot_map["panY"]) - 1.0) <= 0.03
                and top_rect_top > mid_rect_top + 5.0
                and mid_rect_top > bot_rect_top + 5.0
                and y_top < y_mid - 0.05
                and y_mid < y_bot - 0.05
                and abs(y_mid - 0.5) <= 0.03
            )
            add_check(
                checks,
                "Top/Mid/Bot pan: rect.top decreases monotonically; clientToNormalized center Y increases",
                ok_pan,
                f"panY={top_map['panY']:.3f}/{mid_map['panY']:.3f}/{bot_map['panY']:.3f} "
                f"rectTop={top_rect_top:.1f}>{mid_rect_top:.1f}>{bot_rect_top:.1f} "
                f"centerNormY={y_top:.3f}<{y_mid:.3f}<{y_bot:.3f}",
            )
        except Exception as exc:  # noqa: BLE001
            add_check(
                checks,
                "Top/Mid/Bot pan: rect.top decreases monotonically; clientToNormalized center Y increases",
                False,
                f"{type(exc).__name__}: {exc}",
            )

        # ---- Cursor auto-follow ----
        try:
            await cdp.evaluate(
                "(() => { const v = window.__campusDeskView; v.setPan(0.5, 0.5, false); v.resetManualPause(); return true; })()"
            )
            await cdp.evaluate(
                "window.__campusDeskView.handleCursorMsg(0.5, 0.96, true)"
            )
            down_target = await cdp.evaluate(VIEW_STATE_JS)
            down_done = await wait_js(
                cdp,
                VIEW_STATE_JS,
                lambda v: isinstance(v, dict)
                and v.get("settled")
                and float((v.get("view") or {}).get("targetPanY", 0.0)) > 0.7
                and float((v.get("view") or {}).get("panY", 0.0)) > 0.65,
                timeout=5.0,
            )
            await cdp.evaluate(
                "window.__campusDeskView.handleCursorMsg(0.5, 0.04, true)"
            )
            up_target = await cdp.evaluate(VIEW_STATE_JS)
            up_done = await wait_js(
                cdp,
                VIEW_STATE_JS,
                lambda v: isinstance(v, dict)
                and v.get("settled")
                and float((v.get("view") or {}).get("targetPanY", 1.0)) < 0.3
                and float((v.get("view") or {}).get("panY", 1.0)) < 0.35,
                timeout=5.0,
            )
            down_view = down_done.get("view") or {}
            up_view = up_done.get("view") or {}
            down_target_view = down_target.get("view") or {}
            up_target_view = up_target.get("view") or {}
            ok_follow = (
                float(down_target_view.get("targetPanY", 0.0)) > 0.7
                and float(down_view.get("targetPanY", 0.0)) > 0.7
                and float(up_target_view.get("targetPanY", 1.0)) < 0.3
                and float(up_view.get("targetPanY", 1.0)) < 0.3
            )
            add_check(
                checks,
                "Auto-follow: cursor at bottom pans targetPanY > 0.7; cursor at top pans back < 0.3",
                ok_follow,
                f"down target={down_target_view.get('targetPanY'):.3f} settled pan={down_view.get('panY'):.3f}; "
                f"up target={up_target_view.get('targetPanY'):.3f} settled pan={up_view.get('panY'):.3f}",
            )
        except Exception as exc:  # noqa: BLE001
            add_check(
                checks,
                "Auto-follow: cursor at bottom pans targetPanY > 0.7; cursor at top pans back < 0.3",
                False,
                f"{type(exc).__name__}: {exc}",
            )

        # ---- Fit reset via #btnViewFit ----
        try:
            clicked = await click_id(cdp, "btnViewFit")
            if not clicked:
                raise RuntimeError("could not click #btnViewFit")
            await wait_js(
                cdp,
                VIEW_STATE_JS,
                lambda v: isinstance(v, dict)
                and v.get("mode") == "fit"
                and v.get("transformed") is False,
                timeout=5.0,
            )
            await asyncio.sleep(0.15)
            reset_state = await read_view_state(cdp)
            rrect = reset_state.get("rect") or {}
            ok_reset = (
                reset_state.get("mode") == "fit"
                and reset_state.get("transformed") is False
                and reset_state.get("barHidden") is True
                and reset_state.get("btnText") == "View: Fit"
                and reset_state.get("scrollYHidden") is True
                and abs(float(rrect.get("width", 0)) - float(fit_rect["width"])) <= 2.0
                and abs(float(rrect.get("height", 0)) - float(fit_rect["height"])) <= 2.0
            )
            add_check(
                checks,
                "#btnViewFit resets to Fit: transform class removed, viewBar hidden, rect restored",
                ok_reset,
                f"mode={reset_state.get('mode')} transformed={reset_state.get('transformed')} "
                f"barHidden={reset_state.get('barHidden')} btn={reset_state.get('btnText')!r} "
                f"rect={rrect.get('width', 0):.1f}x{rrect.get('height', 0):.1f} "
                f"(fit {fit_rect['width']:.1f}x{fit_rect['height']:.1f})",
            )
        except Exception as exc:  # noqa: BLE001
            add_check(
                checks,
                "#btnViewFit resets to Fit: transform class removed, viewBar hidden, rect restored",
                False,
                f"{type(exc).__name__}: {exc}",
            )

        print("[6/6] Viewport zoom / pan / follow tests complete")

    except Exception as exc:  # noqa: BLE001 - report verification failure honestly
        add_check(checks, "Harness execution completed", False, f"{type(exc).__name__}: {exc}")
        print(f"[!] harness error: {type(exc).__name__}: {exc}")
        if server_tail is not None and server_proc is not None and server_proc.poll() not in (None, 0):
            print("--- server tail ---")
            for line in server_tail.tail(20):
                print(f"    {line}")
        if host_tail is not None and host_proc is not None and host_proc.poll() not in (None, 0):
            print("--- host tail ---")
            for line in host_tail.tail(25):
                print(f"    {line}")
    finally:
        if cdp is not None:
            await cdp.close()
        stop_process_tree(browser_proc)
        stop_process_tree(host_proc)
        stop_process_tree(server_proc)
        for directory in (temp_profile_dir, tmp_transfer_dir):
            for _ in range(12):
                shutil.rmtree(directory, ignore_errors=True)
                if not directory.exists():
                    break
                time.sleep(0.3)

    return print_report(checks)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Non-intrusive CDP E2E verification for viewport zoom/pan/follow."
    )
    parser.add_argument(
        "--monitor",
        type=int,
        default=0,
        help="Host monitor index to capture (default 0; pass 1 on dual-monitor PCs to test a portrait screen).",
    )
    args = parser.parse_args()
    return asyncio.run(run_verification(args.monitor))


if __name__ == "__main__":
    raise SystemExit(main())
