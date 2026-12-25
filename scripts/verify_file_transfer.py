"""Non-intrusive automated SHA-256 E2E verification for P2P file transfer.

Drives a real headless browser entirely through the Chrome DevTools Protocol
(DOM clicks / JS only, zero OS mouse or keyboard events) against a local
signaling server and the real host binary, then exercises the live
"file-transfer" WebRTC DataChannel end to end:

  1. Upload   : 2 MiB deterministic payload in 16 KiB chunks -> SHA-256 match.
  2. List     : f_list -> f_list_res contains test_payload.bin (2097152 bytes).
  3. Download : f_get -> f_get_start + chunks + f_get_end -> SHA-256 match
                computed in-browser with crypto.subtle.digest('SHA-256', ...).
  4. Security : path traversal f_get and f_put_start must be rejected or
                sanitized strictly inside the temporary transfer directory.

Run with the project venv (after the host binary is rebuilt):
    .venv\\Scripts\\python.exe scripts\\verify_file_transfer.py
"""

from __future__ import annotations

import asyncio
import hashlib
import json
import os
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
SERVER_SCRIPT = ROOT / "server" / "main.py"
HOST_EXE = ROOT / "host" / "build" / "campusdesk_host.exe"

TOKEN = "verify_ft_token"
HOST_ID = "verify-ft"
HOST_NAME = "verify-ft"

PAYLOAD_NAME = "test_payload.bin"
PAYLOAD_SIZE = 2 * 1024 * 1024  # 2097152 bytes (forces SCTP mSendQueue + backpressure)
EXPECTED_CHUNK_SIZE = 16384
EXPECTED_CHUNK_COUNT = PAYLOAD_SIZE // EXPECTED_CHUNK_SIZE  # 128

TRAVERSAL_GET_NAME = "..\\..\\Windows\\win.ini"
TRAVERSAL_PUT_NAME = "../../escape.txt"


def deterministic_payload() -> bytes:
    return bytes(((i * 31 + 17) & 0xFF) for i in range(PAYLOAD_SIZE))


INJECT_HOOK_JS = r"""
(() => {
  if (window.__cdFtHookInstalled) return;
  window.__cdFtHookInstalled = true;
  window.__cdPc = null;
  window.__cdFileDc = null;
  const Orig = window.RTCPeerConnection;
  if (typeof Orig !== 'function') return;
  const Wrapped = function (...args) {
    const pc = new Orig(...args);
    window.__cdPc = pc;
    try { (window.__cdPcAll = window.__cdPcAll || []).push(pc); } catch (e) {}
    try {
      pc.addEventListener('datachannel', (ev) => {
        const ch = ev.channel;
        if (ch && ch.label === 'file-transfer') {
          try { ch.binaryType = 'arraybuffer'; } catch (e) {}
          window.__cdFileDc = ch;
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
  let target = btns.find((b) => {
    const item = b.closest('.host-item');
    const txt = item ? item.innerText : '';
    return txt.includes('verify-ft');
  });
  if (!target) target = btns[0];
  const item = target.closest('.host-item');
  const label = item ? item.innerText : '';
  target.click();
  return { status: 'clicked', label: label };
})()
"""

CHANNEL_STATE_JS = r"""
(() => {
  const pc = window.__cdPc || null;
  const dc = window.__cdFileDc || null;
  return {
    hasPc: !!pc,
    conn: pc ? pc.connectionState : null,
    ice: pc ? pc.iceConnectionState : null,
    hasDc: !!dc,
    label: dc ? dc.label : null,
    dcState: dc ? dc.readyState : null,
    pcCount: (window.__cdPcAll || []).length,
  };
})()
"""

UPLOAD_TEST_JS = r"""
(async () => {
  const dc = window.__cdFileDc;
  if (!dc || dc.readyState !== 'open') {
    return { ok: false, error: 'file channel not open', state: dc ? dc.readyState : null };
  }
  const id = 'verify-up-1';
  const name = 'test_payload.bin';
  const total = 2097152;
  const payload = new Uint8Array(total);
  for (let i = 0; i < total; i++) payload[i] = (i * 31 + 17) & 0xff;
  return await new Promise((resolve) => {
    let done = false;
    let ack = null;
    let chunksSent = 0;
    let maxBuffered = 0;
    const timer = setTimeout(() => {
      finish({ ok: false, error: 'upload timeout', ack, chunksSent, maxBuffered });
    }, 45000);
    const cleanup = () => {
      clearTimeout(timer);
      dc.removeEventListener('message', onMsg);
    };
    const finish = (out) => {
      if (done) return;
      done = true;
      cleanup();
      resolve(out);
    };
    const waitLow = () => new Promise((res) => {
      if (dc.readyState !== 'open' || dc.bufferedAmount <= 1024 * 1024) {
        res();
        return;
      }
      let settled = false;
      let iv = null;
      const onLow = () => {
        if (dc.readyState !== 'open' || dc.bufferedAmount <= 1024 * 1024) fin();
      };
      const fin = () => {
        if (settled) return;
        settled = true;
        dc.removeEventListener('bufferedamountlow', onLow);
        if (iv) clearInterval(iv);
        res();
      };
      dc.addEventListener('bufferedamountlow', onLow);
      iv = setInterval(() => {
        if (dc.readyState !== 'open' || dc.bufferedAmount <= 1024 * 1024) fin();
      }, 100);
    });
    const onMsg = (ev) => {
      if (typeof ev.data !== 'string') return;
      let m;
      try { m = JSON.parse(ev.data); } catch (e) { return; }
      if (!m || m.id !== id) return;
      if (m.t === 'f_err') {
        finish({ ok: false, error: 'f_err', code: m.code || '', message: m.message || '', ack });
        return;
      }
      if (m.t === 'f_put_ack' && !ack) {
        ack = m;
        const chunkSize = Number(m.chunkSize) > 0 ? Number(m.chunkSize) : 16384;
        (async () => {
          let off = 0;
          while (off < total) {
            if (done) return;
            if (dc.readyState !== 'open') {
              throw new Error('file channel closed during upload');
            }
            if (dc.bufferedAmount > 1024 * 1024) {
              await waitLow();
              if (done) return;
              continue;
            }
            const end = Math.min(off + chunkSize, total);
            const chunk = payload.slice(off, end);
            if (dc.bufferedAmount > maxBuffered) maxBuffered = dc.bufferedAmount;
            dc.send(chunk.buffer);
            chunksSent += 1;
            off = end;
            await new Promise((r) => setTimeout(r, 0));
          }
          if (done) return;
          dc.send(JSON.stringify({ t: 'f_put_end', id }));
        })().catch((e) => {
          finish({ ok: false, error: String(e && e.message ? e.message : e), ack, chunksSent, maxBuffered });
        });
        return;
      }
      if (m.t === 'f_put_done') {
        finish({
          ok: true,
          ack,
          done: m,
          chunkSize: ack ? ack.chunkSize : null,
          chunksSent,
          maxBuffered,
        });
      }
    };
    dc.addEventListener('message', onMsg);
    dc.send(JSON.stringify({ t: 'f_put_start', id, name, size: total }));
  });
})()
"""

LIST_TEST_JS = r"""
(async () => {
  const dc = window.__cdFileDc;
  if (!dc || dc.readyState !== 'open') {
    return { ok: false, error: 'file channel not open' };
  }
  return await new Promise((resolve) => {
    let done = false;
    const timer = setTimeout(() => finish({ ok: false, error: 'list timeout' }), 10000);
    const cleanup = () => {
      clearTimeout(timer);
      dc.removeEventListener('message', onMsg);
    };
    const finish = (out) => {
      if (done) return;
      done = true;
      cleanup();
      resolve(out);
    };
    const onMsg = (ev) => {
      if (typeof ev.data !== 'string') return;
      let m;
      try { m = JSON.parse(ev.data); } catch (e) { return; }
      if (!m) return;
      if (m.t === 'f_list_res') finish({ ok: true, res: m });
      else if (m.t === 'f_err') finish({ ok: false, error: 'f_err', code: m.code || '', message: m.message || '' });
    };
    dc.addEventListener('message', onMsg);
    dc.send(JSON.stringify({ t: 'f_list' }));
  });
})()
"""

DOWNLOAD_TEST_JS = r"""
(async () => {
  const dc = window.__cdFileDc;
  if (!dc || dc.readyState !== 'open') {
    return { ok: false, error: 'file channel not open' };
  }
  const id = 'dl1';
  const name = 'test_payload.bin';
  return await new Promise((resolve) => {
    let done = false;
    let startMeta = null;
    let received = 0;
    const chunks = [];
    const timer = setTimeout(() => {
      finish({ ok: false, error: 'download timeout', received, start: startMeta });
    }, 30000);
    const cleanup = () => {
      clearTimeout(timer);
      dc.removeEventListener('message', onMsg);
    };
    const finish = (out) => {
      if (done) return;
      done = true;
      cleanup();
      resolve(out);
    };
    const onMsg = (ev) => {
      if (ev.data instanceof ArrayBuffer) {
        const view = new Uint8Array(ev.data);
        chunks.push(view);
        received += view.byteLength;
        return;
      }
      if (typeof ev.data !== 'string') return;
      let m;
      try { m = JSON.parse(ev.data); } catch (e) { return; }
      if (!m || m.id !== id) return;
      if (m.t === 'f_get_start') {
        startMeta = m;
        return;
      }
      if (m.t === 'f_err') {
        finish({ ok: false, error: 'f_err', code: m.code || '', message: m.message || '', start: startMeta });
        return;
      }
      if (m.t === 'f_get_end') {
        (async () => {
          const blob = new Blob(chunks, { type: 'application/octet-stream' });
          const buf = await blob.arrayBuffer();
          const digest = await crypto.subtle.digest('SHA-256', buf);
          const hex = Array.from(new Uint8Array(digest))
            .map((b) => b.toString(16).padStart(2, '0'))
            .join('');
          finish({
            ok: true,
            start: startMeta,
            end: m,
            received,
            blobSize: buf.byteLength,
            sha256: hex,
          });
        })().catch((e) => {
          finish({ ok: false, error: String(e && e.message ? e.message : e), received, start: startMeta });
        });
      }
    };
    dc.addEventListener('message', onMsg);
    dc.send(JSON.stringify({ t: 'f_get', id, name }));
  });
})()
"""

TRAVERSAL_GET_JS = r"""
(async () => {
  const dc = window.__cdFileDc;
  if (!dc || dc.readyState !== 'open') {
    return { ok: false, error: 'file channel not open' };
  }
  const id = 'bad1';
  const name = __TRAVERSAL_NAME__;
  return await new Promise((resolve) => {
    let done = false;
    const timer = setTimeout(() => finish({ ok: false, error: 'timeout' }), 10000);
    const cleanup = () => {
      clearTimeout(timer);
      dc.removeEventListener('message', onMsg);
    };
    const finish = (out) => {
      if (done) return;
      done = true;
      cleanup();
      resolve(out);
    };
    const onMsg = (ev) => {
      if (ev.data instanceof ArrayBuffer) {
        finish({ ok: false, error: 'unexpected binary data', bytes: ev.data.byteLength });
        return;
      }
      if (typeof ev.data !== 'string') return;
      let m;
      try { m = JSON.parse(ev.data); } catch (e) { return; }
      if (!m || m.id !== id) return;
      if (m.t === 'f_err') {
        finish({ ok: true, t: 'f_err', code: m.code || '', message: m.message || '' });
      } else if (m.t === 'f_get_start' || m.t === 'f_get_end') {
        finish({ ok: false, error: 'host returned ' + m.t, msg: m });
      }
    };
    dc.addEventListener('message', onMsg);
    dc.send(JSON.stringify({ t: 'f_get', id, name }));
  });
})()
"""

TRAVERSAL_PUT_JS = r"""
(async () => {
  const dc = window.__cdFileDc;
  if (!dc || dc.readyState !== 'open') {
    return { ok: false, error: 'file channel not open' };
  }
  const id = 'bad2';
  const name = __TRAVERSAL_NAME__;
  return await new Promise((resolve) => {
    let done = false;
    let ack = null;
    const timer = setTimeout(() => finish({ ok: false, error: 'timeout', ack }), 10000);
    const cleanup = () => {
      clearTimeout(timer);
      dc.removeEventListener('message', onMsg);
    };
    const finish = (out) => {
      if (done) return;
      done = true;
      cleanup();
      resolve(out);
    };
    const onMsg = (ev) => {
      if (ev.data instanceof ArrayBuffer) return;
      if (typeof ev.data !== 'string') return;
      let m;
      try { m = JSON.parse(ev.data); } catch (e) { return; }
      if (!m || m.id !== id) return;
      if (m.t === 'f_err') {
        finish({ ok: true, t: 'f_err', code: m.code || '', message: m.message || '' });
        return;
      }
      if (m.t === 'f_put_ack' && !ack) {
        ack = m;
        try {
          dc.send(new Uint8Array([69, 86, 73, 76]).buffer);
          dc.send(JSON.stringify({ t: 'f_put_end', id }));
        } catch (e) {
          finish({ ok: false, error: String(e && e.message ? e.message : e), ack });
        }
        return;
      }
      if (m.t === 'f_put_done') {
        finish({ ok: true, t: 'f_put_done', ack, done: m });
      }
    };
    dc.addEventListener('message', onMsg);
    dc.send(JSON.stringify({ t: 'f_put_start', id, name, size: 4 }));
  });
})()
""".replace("__TRAVERSAL_NAME__", json.dumps(TRAVERSAL_PUT_NAME))

TRAVERSAL_GET_JS = TRAVERSAL_GET_JS.replace(
    "__TRAVERSAL_NAME__", json.dumps(TRAVERSAL_GET_NAME)
)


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
    interval: float = 0.2,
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


def add_check(checks: list[dict], name: str, ok: bool, detail: str = "") -> bool:
    checks.append({"name": name, "ok": bool(ok), "detail": detail})
    return bool(ok)


def wait_for_file(path: Path, timeout: float = 4.0) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            if path.is_file():
                return True
        except OSError:
            pass
        time.sleep(0.05)
    try:
        return path.is_file()
    except OSError:
        return False


def is_within(child: Path, parent: Path) -> bool:
    try:
        child.resolve().relative_to(parent.resolve())
        return True
    except (ValueError, OSError):
        return False


def scan_escape_candidates(tmp_transfer_dir: Path) -> set[str]:
    found: set[str] = set()
    direct = [
        tmp_transfer_dir.parent / "escape.txt",
        tmp_transfer_dir.parent.parent / "escape.txt",
        ROOT / "escape.txt",
        ROOT.parent / "escape.txt",
        Path.home() / "escape.txt",
    ]
    for candidate in direct:
        try:
            if candidate.exists():
                found.add(str(candidate.resolve()))
        except OSError:
            pass
    for directory in (
        tmp_transfer_dir.parent,
        ROOT,
        ROOT.parent,
    ):
        try:
            for entry in directory.iterdir():
                if entry.name.lower() == "escape.txt":
                    found.add(str(entry.resolve()))
        except OSError:
            pass
    return found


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
        "Scope note: this run verified local (127.0.0.1) P2P file transfer over the live "
        "WebRTC 'file-transfer' DataChannel with SHA-256 checks, entirely through CDP/DOM "
        "automation with zero OS mouse or keyboard input."
    )
    return 0 if all_ok else 1


async def run_verification() -> int:
    checks: list[dict] = []
    if not SERVER_SCRIPT.is_file():
        print(f"ERROR: server script not found: {SERVER_SCRIPT}")
        return 2
    if not HOST_EXE.is_file():
        print(f"ERROR: host executable not found: {HOST_EXE}")
        return 2

    payload = deterministic_payload()
    expected_sha = hashlib.sha256(payload).hexdigest()

    tmp_transfer_dir = Path(tempfile.mkdtemp(prefix="campusdesk_verify_ft_transfer_"))
    temp_profile_dir = Path(tempfile.mkdtemp(prefix="campusdesk_verify_ft_profile_"))
    server_port, cdp_port = pick_free_ports(2)
    page_url = f"http://127.0.0.1:{server_port}/"

    server_proc: subprocess.Popen | None = None
    host_proc: subprocess.Popen | None = None
    browser_proc: subprocess.Popen | None = None
    server_tail: ProcTail | None = None
    host_tail: ProcTail | None = None
    cdp: CdpClient | None = None

    print("=" * 64)
    print(" CampusDesk P2P File Transfer E2E Verification")
    print("=" * 64)
    print(f" Python          : {sys.executable}")
    print(f" Free ports      : server={server_port} cdp={cdp_port}")
    print(f" Token           : {TOKEN}")
    print(f" Host binary     : {HOST_EXE}")
    print(f" Transfer dir    : {tmp_transfer_dir}")
    print(f" Expected SHA-256: {expected_sha}")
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
            "--transfer-dir",
            str(tmp_transfer_dir),
            "--no-notify",
            "--no-tray",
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
        await cdp.send("Page.addScriptToEvaluateOnNewDocument", {"source": INJECT_HOOK_JS})
        await cdp.send("Page.reload", {"ignoreCache": True})
        await wait_js(
            cdp,
            "document.readyState === 'complete' && !!document.getElementById('tokenInput') && (window.__cdFtHookInstalled === true)",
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
        try:
            await wait_js(
                cdp,
                CHANNEL_STATE_JS,
                lambda v: isinstance(v, dict)
                and v.get("conn") == "connected"
                and v.get("dcState") == "open"
                and v.get("label") == "file-transfer",
                timeout=30.0,
            )
            add_check(checks, "file-transfer DataChannel readyState == 'open'", True, "label=file-transfer")
            print("[4/6] file-transfer DataChannel is open")
        except Exception as exc:  # noqa: BLE001
            state = None
            try:
                state = await cdp.evaluate(CHANNEL_STATE_JS)
            except Exception:  # noqa: BLE001
                pass
            add_check(
                checks,
                "file-transfer DataChannel readyState == 'open'",
                False,
                f"{exc} state={state!r}",
            )
            raise
        await asyncio.sleep(0.3)

        # ---- Test 1: Upload 2 MiB deterministic payload ----
        print("[5/6] Running P2P transfer tests ...")
        upload_res = await cdp.evaluate(UPLOAD_TEST_JS, await_promise=True, timeout=60.0)
        target_path = tmp_transfer_dir / PAYLOAD_NAME
        if not isinstance(upload_res, dict) or not upload_res.get("ok"):
            add_check(checks, "Upload: host accepted 2 MiB upload", False, repr(upload_res))
            add_check(checks, "Upload: f_put_ack chunkSize == 16384", False, "skipped")
            add_check(checks, "Upload: sent 128 x 16 KiB chunks", False, "skipped")
            add_check(checks, "Upload: test_payload.bin exists on host disk", False, "skipped")
            add_check(checks, "Upload: SHA-256 matches byte-for-byte", False, "skipped")
        else:
            ack = upload_res.get("ack") or {}
            chunk_size = ack.get("chunkSize")
            chunks_sent = int(upload_res.get("chunksSent") or 0)
            add_check(
                checks,
                "Upload: host accepted 2 MiB upload",
                True,
                f"ack={json.dumps(ack)} chunksSent={chunks_sent} maxBuffered={upload_res.get('maxBuffered')}",
            )
            add_check(
                checks,
                "Upload: f_put_ack chunkSize == 16384",
                chunk_size == EXPECTED_CHUNK_SIZE,
                f"chunkSize={chunk_size!r}",
            )
            add_check(
                checks,
                "Upload: sent 128 x 16 KiB chunks",
                chunks_sent == EXPECTED_CHUNK_COUNT,
                f"chunksSent={chunks_sent} expected={EXPECTED_CHUNK_COUNT}",
            )
            exists = wait_for_file(target_path)
            add_check(
                checks,
                "Upload: test_payload.bin exists on host disk",
                exists,
                f"path={target_path} exists={exists}",
            )
            if exists:
                data = target_path.read_bytes()
                actual_sha = hashlib.sha256(data).hexdigest()
                add_check(
                    checks,
                    "Upload: SHA-256 matches byte-for-byte",
                    len(data) == PAYLOAD_SIZE and actual_sha == expected_sha,
                    f"size={len(data)} sha256={actual_sha} expected={expected_sha}",
                )
            else:
                add_check(
                    checks,
                    "Upload: SHA-256 matches byte-for-byte",
                    False,
                    "file missing on disk",
                )

        # ---- Test 2: List shared folder ----
        list_res = await cdp.evaluate(LIST_TEST_JS, await_promise=True, timeout=20.0)
        if isinstance(list_res, dict) and list_res.get("ok"):
            res_obj = list_res.get("res") or {}
            files = res_obj.get("files") if isinstance(res_obj.get("files"), list) else []
            match = next(
                (
                    f
                    for f in files
                    if isinstance(f, dict) and f.get("name") == PAYLOAD_NAME
                ),
                None,
            )
            ok = bool(match) and match.get("size") == PAYLOAD_SIZE
            add_check(
                checks,
                f"List: f_list_res includes test_payload.bin ({PAYLOAD_SIZE} bytes)",
                ok,
                f"dir={res_obj.get('dir')!r} maxBytes={res_obj.get('maxBytes')!r} "
                f"count={len(files)} match={match!r}",
            )
        else:
            add_check(
                checks,
                f"List: f_list_res includes test_payload.bin ({PAYLOAD_SIZE} bytes)",
                False,
                repr(list_res),
            )

        # ---- Test 3: Download + in-browser SHA-256 ----
        dl_res = await cdp.evaluate(DOWNLOAD_TEST_JS, await_promise=True, timeout=45.0)
        if isinstance(dl_res, dict) and dl_res.get("ok"):
            start = dl_res.get("start") or {}
            end = dl_res.get("end") or {}
            received = int(dl_res.get("received") or 0)
            blob_size = int(dl_res.get("blobSize") or 0)
            sha = str(dl_res.get("sha256") or "")
            add_check(
                checks,
                f"Download: f_get_start announces size {PAYLOAD_SIZE}",
                start.get("size") == PAYLOAD_SIZE,
                f"start={json.dumps(start)}",
            )
            add_check(
                checks,
                f"Download: received {PAYLOAD_SIZE} bytes (f_get_end size matches)",
                received == PAYLOAD_SIZE
                and blob_size == PAYLOAD_SIZE
                and end.get("size") in (None, PAYLOAD_SIZE),
                f"received={received} blobSize={blob_size} end={json.dumps(end)}",
            )
            add_check(
                checks,
                "Download: in-browser SHA-256 matches byte-for-byte",
                sha == expected_sha,
                f"browser_sha256={sha} expected={expected_sha}",
            )
        else:
            add_check(checks, f"Download: f_get_start announces size {PAYLOAD_SIZE}", False, repr(dl_res))
            add_check(checks, f"Download: received {PAYLOAD_SIZE} bytes (f_get_end size matches)", False, "skipped")
            add_check(checks, "Download: in-browser SHA-256 matches byte-for-byte", False, "skipped")

        # ---- Test 4: Path traversal security ----
        pre_escape = scan_escape_candidates(tmp_transfer_dir)

        trav_get = await cdp.evaluate(TRAVERSAL_GET_JS, await_promise=True, timeout=20.0)
        get_rejected = (
            isinstance(trav_get, dict)
            and trav_get.get("ok") is True
            and trav_get.get("t") == "f_err"
            and trav_get.get("code") in ("invalid_name", "not_found")
        )
        add_check(
            checks,
            "Security: traversal f_get rejected with f_err (invalid_name/not_found)",
            get_rejected,
            json.dumps(trav_get),
        )

        trav_put = await cdp.evaluate(TRAVERSAL_PUT_JS, await_promise=True, timeout=20.0)
        put_safe = False
        put_detail = json.dumps(trav_put)
        saved_target: Path | None = None
        if isinstance(trav_put, dict) and trav_put.get("ok"):
            kind = trav_put.get("t")
            if kind == "f_err":
                put_safe = True
                put_detail = f"rejected f_err code={trav_put.get('code')!r} message={trav_put.get('message')!r}"
            elif kind == "f_put_done":
                ack = trav_put.get("ack") or {}
                saved = ack.get("savedAs") or (trav_put.get("done") or {}).get("name") or ""
                if saved:
                    candidate = Path(str(saved))
                    if not candidate.is_absolute():
                        candidate = tmp_transfer_dir / candidate
                    saved_target = candidate
                    inside = is_within(candidate, tmp_transfer_dir)
                    put_safe = inside
                    put_detail = (
                        f"accepted savedAs={saved!r} resolved={str(candidate)!r} "
                        f"inside_tmp_transfer_dir={inside}"
                    )
                else:
                    put_detail = f"accepted but no savedAs in ack={ack!r}"
        add_check(
            checks,
            "Security: traversal f_put rejected or sanitized inside tmp_transfer_dir",
            put_safe,
            put_detail,
        )

        post_escape = scan_escape_candidates(tmp_transfer_dir)
        new_escape = sorted(post_escape - pre_escape)
        if saved_target is not None and not is_within(saved_target, tmp_transfer_dir):
            new_escape.append(str(saved_target))
        add_check(
            checks,
            "Security: no escape.txt written outside tmp_transfer_dir",
            len(new_escape) == 0,
            f"new_outside_paths={new_escape}",
        )
        print("[6/6] Transfer tests complete")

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
    return asyncio.run(run_verification())


if __name__ == "__main__":
    raise SystemExit(main())
