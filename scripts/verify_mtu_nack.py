"""Non-intrusive automated WebRTC MTU + decode verification harness.

Drives a real headless browser entirely through the Chrome DevTools Protocol
(DOM clicks / JS only, zero OS mouse or keyboard events) against a local
signaling server and the real host binary, then verifies connection, decode,
loss counters, and the host-side outgoing RTP packet-size bound logged in
logs/host_diag.log.

Run with the project venv:
    .venv\\Scripts\\python.exe scripts\\verify_mtu_nack.py
"""

from __future__ import annotations

import asyncio
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from collections import deque
from pathlib import Path

from websockets.asyncio.client import connect as ws_connect

ROOT = Path(__file__).resolve().parent.parent
HOST_EXE = ROOT / "host" / "build" / "campusdesk_host.exe"
HOST_DIAG = ROOT / "logs" / "host_diag.log"

TOKEN = "verify_mtu_token"
HOST_ID = "verify-mtu"
HOST_NAME = "verify-mtu"

MAX_RTP_BYTES_LIMIT = 1170
SRTP_TAG_BYTES = 10
UDP_HEADER_BYTES = 8
IPV6_HEADER_BYTES = 40
IPV6_MTU = 1280

INJECT_PC_HOOK = r"""
(() => {
  if (window.__cdPcHookInstalled) return;
  window.__cdPcHookInstalled = true;
  const Orig = window.RTCPeerConnection;
  if (typeof Orig !== 'function') return;
  const Wrapped = function (...args) {
    const pc = new Orig(...args);
    window.__cdPc = pc;
    try { (window.__cdPcAll = window.__cdPcAll || []).push(pc); } catch (e) {}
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
  let target = btns.find((b) => {
    const item = b.closest('.host-item');
    const txt = item ? item.innerText : '';
    return txt.includes('verify-mtu');
  });
  if (!target) target = btns[0];
  const item = target.closest('.host-item');
  const label = item ? item.innerText : '';
  target.click();
  return { status: 'clicked', label: label };
})()
"""

CLICK_KEYFRAME_JS = r"""
(() => {
  const btn = document.getElementById('btnKeyframe');
  if (!btn) return 'no-keyframe-btn';
  btn.click();
  return 'clicked';
})()
"""

STATS_JS = r"""
(async () => {
  const pc = window.__cdPc || null;
  const video = document.getElementById('remoteVideo');
  const out = {
    hasPc: !!pc,
    connectionState: pc ? pc.connectionState : null,
    iceConnectionState: pc ? pc.iceConnectionState : null,
    videoWidth: video ? video.videoWidth : 0,
    videoHeight: video ? video.videoHeight : 0,
    hasStream: !!(video && video.srcObject),
    inbound: null,
    selectedPair: null,
  };
  if (!pc) return out;
  let report;
  try {
    report = await pc.getStats();
  } catch (e) {
    out.statsError = String(e);
    return out;
  }
  const byId = new Map();
  let inbound = null;
  let pair = null;
  let transport = null;
  report.forEach((r) => {
    byId.set(r.id, r);
    if (r.type === 'inbound-rtp' && (r.kind === 'video' || r.mediaType === 'video')) {
      inbound = r;
    }
    if (r.type === 'transport') transport = r;
  });
  report.forEach((r) => {
    if (r.type === 'candidate-pair' && r.state === 'succeeded' &&
        (r.nominated || (transport && transport.selectedCandidatePairId === r.id))) {
      pair = r;
    }
  });
  if (!pair) {
    report.forEach((r) => {
      if (!pair && r.type === 'candidate-pair' && r.state === 'succeeded') pair = r;
    });
  }
  if (inbound) {
    out.inbound = {
      packetsReceived: inbound.packetsReceived ?? 0,
      packetsLost: inbound.packetsLost ?? 0,
      framesReceived: inbound.framesReceived ?? 0,
      framesDecoded: inbound.framesDecoded ?? 0,
      keyFramesDecoded: inbound.keyFramesDecoded ?? 0,
      framesDropped: inbound.framesDropped ?? 0,
      bytesReceived: inbound.bytesReceived ?? 0,
      pliCount: inbound.pliCount ?? 0,
      nackCount: inbound.nackCount ?? 0,
      jitter: inbound.jitter ?? null,
      decoderImplementation: inbound.decoderImplementation || '',
    };
  }
  if (pair) {
    const lc = byId.get(pair.localCandidateId);
    const rc = byId.get(pair.remoteCandidateId);
    const fmt = (c) => {
      if (!c) return null;
      return {
        candidateType: c.candidateType || '',
        protocol: c.protocol || '',
        address: c.address || c.ip || '',
        port: c.port || 0,
        relayProtocol: c.relayProtocol || null,
      };
    };
    out.selectedPair = {
      rtt: pair.currentRoundTripTime ?? null,
      availableOutgoingBitrate: pair.availableOutgoingBitrate ?? null,
      local: fmt(lc),
      remote: fmt(rc),
    };
  }
  return out;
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
        except Exception as exc:  # noqa: BLE001 - polling retries transient startup errors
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
        except Exception as exc:  # noqa: BLE001 - polling retries transient startup errors
            last_error = str(exc)
        time.sleep(0.25)
    raise TimeoutError(f"CDP endpoint did not become ready at {url} ({last_error})")


def current_diag_offset(path: Path) -> int:
    try:
        return int(path.stat().st_size)
    except OSError:
        return 0


def read_new_diag_lines(path: Path, offset: int) -> list[str]:
    try:
        size = path.stat().st_size
    except OSError:
        return []
    start = offset if offset <= size else 0
    try:
        with path.open("rb") as handle:
            handle.seek(start)
            data = handle.read()
    except OSError:
        return []
    return data.decode("utf-8", errors="replace").splitlines()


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
        except Exception as exc:  # noqa: BLE001 - propagate to pending callers
            for fut in self._pending.values():
                if not fut.done():
                    fut.set_exception(RuntimeError(f"CDP connection closed: {exc}"))
            self._pending.clear()

    async def send(self, method: str, params: dict | None = None, timeout: float = 10.0):
        self._next_id += 1
        call_id = self._next_id
        fut = asyncio.get_running_loop().create_future()
        self._pending[call_id] = fut
        await self._ws.send(json.dumps({"id": call_id, "method": method, "params": params or {}}))
        try:
            return await asyncio.wait_for(fut, timeout)
        finally:
            self._pending.pop(call_id, None)

    async def evaluate(self, expression: str, await_promise: bool = False):
        res = await self.send(
            "Runtime.evaluate",
            {
                "expression": expression,
                "returnByValue": True,
                "awaitPromise": await_promise,
            },
        )
        if "exceptionDetails" in res:
            raise RuntimeError(f"JS exception: {json.dumps(res['exceptionDetails'])[:500]}")
        return res.get("result", {}).get("value")

    async def close(self) -> None:
        self._reader.cancel()
        try:
            await self._reader
        except (asyncio.CancelledError, Exception):  # noqa: B014
            pass
        try:
            await self._ws.close()
        except Exception:  # noqa: BLE001 - best-effort cleanup
            pass


async def wait_js(
    cdp: CdpClient,
    expression: str,
    predicate,
    timeout: float,
    interval: float = 0.2,
):
    deadline = time.monotonic() + timeout
    last_value = None
    while time.monotonic() < deadline:
        try:
            last_value = await cdp.evaluate(expression)
            if predicate(last_value):
                return last_value
        except Exception as exc:  # noqa: BLE001 - retry while page transitions
            last_value = f"eval error: {exc}"
        await asyncio.sleep(interval)
    raise TimeoutError(f"timed out waiting for page condition (last={last_value!r})")


def parse_diag(lines: list[str]) -> tuple[list[str], int, int]:
    selected_pair_lines = [line for line in lines if "SelectedPair" in line]
    max_rtp_bytes = 0
    kf_cmd_total = 0
    sec_re = re.compile(r"\bSEC\b")
    rtp_re = re.compile(r"maxRtpBytes=(\d+)")
    kf_re = re.compile(r"\bkfCmdRecv=(\d+)")
    for line in lines:
        if not sec_re.search(line):
            continue
        for match in rtp_re.finditer(line):
            max_rtp_bytes = max(max_rtp_bytes, int(match.group(1)))
        for match in kf_re.finditer(line):
            kf_cmd_total += int(match.group(1))
    return selected_pair_lines, max_rtp_bytes, kf_cmd_total


async def run_verification() -> int:
    if not HOST_EXE.is_file():
        print(f"ERROR: host executable not found: {HOST_EXE}")
        return 1

    offset = current_diag_offset(HOST_DIAG)
    server_port, cdp_port = pick_free_ports(2)
    page_url = f"http://127.0.0.1:{server_port}/"

    server_proc: subprocess.Popen | None = None
    host_proc: subprocess.Popen | None = None
    browser_proc: subprocess.Popen | None = None
    server_tail: ProcTail | None = None
    host_tail: ProcTail | None = None
    cdp: CdpClient | None = None
    temp_dir: Path | None = None

    samples: list[dict] = []
    error: str | None = None
    keyframe_clicked = False

    try:
        print(f"[*] diag offset={offset} server_port={server_port} cdp_port={cdp_port}")
        print(f"[*] page url: {page_url}")

        env = os.environ.copy()
        env["CAMPUSDESK_TOKEN"] = TOKEN
        server_proc = subprocess.Popen(
            [
                sys.executable,
                str(ROOT / "server" / "main.py"),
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
        wait_for_server_health(server_port, server_proc, server_tail)
        print("[+] server healthy")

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
            "--no-tray",
            "--verbose",
        ]
        host_proc = launch(host_cmd)
        host_tail = ProcTail(host_proc)
        wait_for_host_registered(server_port, host_proc, host_tail)
        print("[+] host registered")

        browser = find_browser()
        temp_dir = Path(tempfile.mkdtemp(prefix="campusdesk_edge_verify_"))
        browser_cmd = [
            str(browser),
            "--headless=new",
            f"--remote-debugging-port={cdp_port}",
            f"--user-data-dir={temp_dir}",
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
        browser_proc = subprocess.Popen(
            browser_cmd,
            cwd=str(ROOT),
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            stdin=subprocess.DEVNULL,
        )
        print(f"[+] launched headless browser: {browser}")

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
        await cdp.send("Page.addScriptToEvaluateOnNewDocument", {"source": INJECT_PC_HOOK})
        await cdp.send("Page.reload", {"ignoreCache": True})
        await wait_js(
            cdp,
            "document.readyState === 'complete' && !!document.getElementById('tokenInput') && (window.__cdPcHookInstalled === true)",
            lambda v: v is True,
            timeout=20.0,
        )
        print("[+] injected RTCPeerConnection capture hook")

        fill_result = await cdp.evaluate(FILL_AND_CONNECT_JS)
        if fill_result != "ok":
            raise RuntimeError(f"failed to fill token / click connect: {fill_result}")
        print("[+] token filled and #btnConnect clicked (DOM only)")

        await wait_js(
            cdp,
            "document.querySelectorAll('.host-connect-btn').length",
            lambda v: isinstance(v, (int, float)) and v >= 1,
            timeout=20.0,
        )
        click_host = await cdp.evaluate(CLICK_HOST_JS)
        print(f"[+] host connect click: {click_host}")

        await wait_js(
            cdp,
            "(() => { const pc = window.__cdPc; return pc ? { hasPc: true, conn: pc.connectionState, ice: pc.iceConnectionState } : { hasPc: false }; })()",
            lambda v: isinstance(v, dict) and v.get("conn") == "connected",
            timeout=25.0,
        )
        print("[+] PeerConnection reached state=connected")

        for tick in range(1, 7):
            await asyncio.sleep(1.0)
            if tick == 2:
                kf_result = await cdp.evaluate(CLICK_KEYFRAME_JS)
                keyframe_clicked = kf_result == "clicked"
                print(f"[*] t={tick}s clicked #btnKeyframe in DOM: {kf_result}")
            sample = await cdp.evaluate(STATS_JS, await_promise=True)
            if not isinstance(sample, dict):
                raise RuntimeError(f"unexpected stats sample: {sample!r}")
            sample["t"] = tick
            samples.append(sample)
            inbound = sample.get("inbound") or {}
            print(
                "    t={t}s conn={conn} video={w}x{h} pkts={pkts} lost={lost} "
                "fDec={fdec} kfDec={kf} drop={drop}".format(
                    t=tick,
                    conn=sample.get("connectionState"),
                    w=sample.get("videoWidth"),
                    h=sample.get("videoHeight"),
                    pkts=inbound.get("packetsReceived", 0),
                    lost=inbound.get("packetsLost", 0),
                    fdec=inbound.get("framesDecoded", 0),
                    kf=inbound.get("keyFramesDecoded", 0),
                    drop=inbound.get("framesDropped", 0),
                )
            )
    except Exception as exc:  # noqa: BLE001 - report verification failure honestly
        error = f"{type(exc).__name__}: {exc}"
    finally:
        if cdp is not None:
            await cdp.close()
        stop_process_tree(browser_proc)
        stop_process_tree(host_proc)
        stop_process_tree(server_proc)
        if temp_dir is not None:
            for _ in range(12):
                shutil.rmtree(temp_dir, ignore_errors=True)
                if not temp_dir.exists():
                    break
                time.sleep(0.3)

    new_lines = read_new_diag_lines(HOST_DIAG, offset)
    selected_pair_lines, max_rtp_bytes, kf_cmd_total = parse_diag(new_lines)

    print()
    if error:
        print(f"[!] harness error: {error}")
    if server_tail and error and server_proc and server_proc.returncode not in (None, 0):
        print("--- server tail ---")
        for line in server_tail.tail(15):
            print(f"    {line}")
    if host_tail and error and host_proc and host_proc.returncode not in (None, 0):
        print("--- host tail ---")
        for line in host_tail.tail(15):
            print(f"    {line}")

    final = samples[-1] if samples else {}
    inbound = final.get("inbound") or {}
    conn_state = final.get("connectionState")
    video_w = int(final.get("videoWidth") or 0)
    video_h = int(final.get("videoHeight") or 0)
    frames_decoded = int(inbound.get("framesDecoded") or 0)
    keyframes_decoded = int(inbound.get("keyFramesDecoded") or 0)
    packets_lost = int(inbound.get("packetsLost") or 0)
    frames_dropped = int(inbound.get("framesDropped") or 0)

    if selected_pair_lines:
        print("[diag] " + selected_pair_lines[-1].strip())
    else:
        print("[diag] no SelectedPair line found in new host_diag.log lines")
    print(
        f"[diag] new diag lines={len(new_lines)} maxRtpBytes={max_rtp_bytes} "
        f"kfCmdRecv(sum)={kf_cmd_total} keyframe_click_ok={keyframe_clicked}"
    )
    if final.get("selectedPair"):
        print(f"[stats] selectedPair={json.dumps(final['selectedPair'])}")
    if inbound.get("decoderImplementation"):
        print(f"[stats] decoder={inbound.get('decoderImplementation')}")

    checks: list[tuple[str, bool, str]] = []
    checks.append(
        (
            "connectionState == 'connected'",
            conn_state == "connected",
            f"actual={conn_state!r}",
        )
    )
    checks.append(
        (
            "videoWidth > 0 and videoHeight > 0",
            video_w > 0 and video_h > 0,
            f"actual={video_w}x{video_h}",
        )
    )
    checks.append(
        (
            "keyFramesDecoded >= 2 and framesDecoded >= 2",
            keyframes_decoded >= 2 and frames_decoded >= 2,
            f"keyFramesDecoded={keyframes_decoded} framesDecoded={frames_decoded}",
        )
    )
    checks.append(
        (
            "packetsLost == 0 and framesDropped == 0",
            packets_lost == 0 and frames_dropped == 0,
            f"packetsLost={packets_lost} framesDropped={frames_dropped}",
        )
    )
    wire_bytes = max_rtp_bytes + SRTP_TAG_BYTES + UDP_HEADER_BYTES + IPV6_HEADER_BYTES
    checks.append(
        (
            f"maxRtpBytes > 0 and maxRtpBytes <= {MAX_RTP_BYTES_LIMIT}",
            0 < max_rtp_bytes <= MAX_RTP_BYTES_LIMIT,
            f"maxRtpBytes={max_rtp_bytes}, max IPv6 wire bytes={wire_bytes} "
            f"({max_rtp_bytes}+{SRTP_TAG_BYTES} SRTP+{UDP_HEADER_BYTES} UDP+"
            f"{IPV6_HEADER_BYTES} IPv6) <= {IPV6_MTU}",
        )
    )

    print()
    print("=== Verification Checks ===")
    all_passed = True
    for name, ok, detail in checks:
        status = "PASS" if ok else "FAIL"
        if not ok:
            all_passed = False
        print(f"  [{status}] {name} ({detail})")

    if max_rtp_bytes > 0:
        print()
        print(
            f"[*] MTU math: maxRtpBytes={max_rtp_bytes} + {SRTP_TAG_BYTES} SRTP + "
            f"{UDP_HEADER_BYTES} UDP + {IPV6_HEADER_BYTES} IPv6 = {wire_bytes} bytes "
            f"<= {IPV6_MTU} bytes MTU -> no IPv6/Tailscale fragmentation blackholing"
        )

    print()
    print(
        "Scope note: this run verified local (127.0.0.1) headless-browser H.264 decode and "
        "the host-side RTP packet-size bound (maxRtpBytes + 10B SRTP + 8B UDP + 40B IPv6 "
        "<= 1228B <= 1280B MTU) entirely through CDP/DOM automation with zero OS mouse or "
        "keyboard input. It does not exercise the real campus Wi-Fi or Tailscale transit "
        "path; final confirmation still requires running on the physical laptop over the "
        "real network."
    )

    if error:
        print()
        print("RESULT: FAIL (harness error)")
        return 1
    print()
    print("RESULT: PASS" if all_passed else "RESULT: FAIL")
    return 0 if all_passed else 1


def main() -> int:
    return asyncio.run(run_verification())


if __name__ == "__main__":
    raise SystemExit(main())
