"""Non-intrusive automated E2E verification for clipboard sync (text + PNG).

Drives a real headless browser entirely through the Chrome DevTools Protocol
(CDP DOM / JS only, zero OS mouse or keyboard events) against a local
signaling server and the real host binary, then exercises the clipboard sync
protocol end to end over the live WebRTC DataChannels:

  1. Text  : {"t":"clip","text":...,"id":"ack-1"} on the "control" channel
             -> {"t":"clip_ack","id":"ack-1","ok":true} within 2s, and the
             Windows clipboard on the host actually receives the text.
  2. Image : a valid 4x4 PNG generated with zlib + struct (stdlib only) is
             streamed over "file-transfer" via clip_img_start ->
             clip_img_ack -> 16 KiB binary chunks -> clip_img_end and must
             yield {"t":"clip_img_done","id":...,"ok":true,"w":4,"h":4}
             within 4s.
  3. Host Windows clipboard actually contains a real CF_DIB bitmap
     (IsClipboardFormatAvailable(8) == true, dimensions 4x4).
  4. The user's pre-existing Windows clipboard text is saved before the test
     and restored in ``finally``; Edge, host, and server are terminated.

Run with the project venv (after the host binary is rebuilt):
    .venv\\Scripts\\python.exe scripts\\verify_clipboard_sync.py
"""

from __future__ import annotations

import asyncio
import base64
import ctypes
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import zlib
from collections import deque
from pathlib import Path

from websockets.asyncio.client import connect as ws_connect

ROOT = Path(__file__).resolve().parent.parent
SERVER_SCRIPT = ROOT / "server" / "main.py"
HOST_EXE = ROOT / "host" / "build" / "campusdesk_host.exe"

TOKEN = "verify_clip_token"
HOST_ID = "verify-clip"
HOST_NAME = "verify-clip"

CLIP_TEXT = "CampusDesk-Clip-Test-中文123"
CLIP_TEXT_ID = "ack-1"
CLIP_IMG_ID = "cimg-verify-1"
PNG_W = 4
PNG_H = 4

CF_DIB = 8
CF_UNICODETEXT = 13
GMEM_MOVEABLE = 0x0002

_U32_K32 = None


def win32():
    """Configure and return (user32, kernel32) with 64-bit-safe prototypes."""
    global _U32_K32
    if _U32_K32 is not None:
        return _U32_K32
    from ctypes import wintypes

    user32 = ctypes.windll.user32
    kernel32 = ctypes.windll.kernel32

    user32.OpenClipboard.argtypes = [wintypes.HWND]
    user32.OpenClipboard.restype = wintypes.BOOL
    user32.CloseClipboard.argtypes = []
    user32.CloseClipboard.restype = wintypes.BOOL
    user32.EmptyClipboard.argtypes = []
    user32.EmptyClipboard.restype = wintypes.BOOL
    user32.GetClipboardData.argtypes = [wintypes.UINT]
    user32.GetClipboardData.restype = wintypes.HANDLE
    user32.SetClipboardData.argtypes = [wintypes.UINT, wintypes.HANDLE]
    user32.SetClipboardData.restype = wintypes.HANDLE
    user32.IsClipboardFormatAvailable.argtypes = [wintypes.UINT]
    user32.IsClipboardFormatAvailable.restype = wintypes.BOOL

    kernel32.GlobalLock.argtypes = [wintypes.HGLOBAL]
    kernel32.GlobalLock.restype = wintypes.LPVOID
    kernel32.GlobalUnlock.argtypes = [wintypes.HGLOBAL]
    kernel32.GlobalUnlock.restype = wintypes.BOOL
    kernel32.GlobalAlloc.argtypes = [wintypes.UINT, ctypes.c_size_t]
    kernel32.GlobalAlloc.restype = wintypes.HGLOBAL
    kernel32.GlobalFree.argtypes = [wintypes.HGLOBAL]
    kernel32.GlobalFree.restype = wintypes.HGLOBAL

    _U32_K32 = (user32, kernel32)
    return _U32_K32


def _open_clipboard(user32, retries: int = 24) -> bool:
    for _ in range(retries):
        if user32.OpenClipboard(None):
            return True
        time.sleep(0.05)
    return False


def get_clipboard_text():
    """Return the current CF_UNICODETEXT clipboard string, or None if absent."""
    if os.name != "nt":
        return None
    user32, kernel32 = win32()
    if not _open_clipboard(user32):
        return None
    try:
        if not user32.IsClipboardFormatAvailable(CF_UNICODETEXT):
            return None
        handle = user32.GetClipboardData(CF_UNICODETEXT)
        if not handle:
            return None
        ptr = kernel32.GlobalLock(handle)
        if not ptr:
            return None
        try:
            return ctypes.wstring_at(ptr)
        finally:
            kernel32.GlobalUnlock(handle)
    finally:
        user32.CloseClipboard()


def set_clipboard_text(text: str) -> bool:
    """Replace the Windows clipboard with the given unicode text."""
    if os.name != "nt":
        return False
    user32, kernel32 = win32()
    if not _open_clipboard(user32):
        return False
    try:
        user32.EmptyClipboard()
        data = (text + "\x00").encode("utf-16-le")
        hmem = kernel32.GlobalAlloc(GMEM_MOVEABLE, len(data))
        if not hmem:
            return False
        ptr = kernel32.GlobalLock(hmem)
        if not ptr:
            kernel32.GlobalFree(hmem)
            return False
        try:
            ctypes.memmove(ptr, data, len(data))
        finally:
            kernel32.GlobalUnlock(hmem)
        if not user32.SetClipboardData(CF_UNICODETEXT, hmem):
            kernel32.GlobalFree(hmem)
            return False
        return True
    finally:
        user32.CloseClipboard()


def clear_clipboard() -> bool:
    if os.name != "nt":
        return False
    user32, _ = win32()
    if not _open_clipboard(user32):
        return False
    try:
        return bool(user32.EmptyClipboard())
    finally:
        user32.CloseClipboard()


def is_cf_dib_available() -> bool:
    if os.name != "nt":
        return False
    user32, _ = win32()
    return bool(user32.IsClipboardFormatAvailable(CF_DIB))


def get_cf_dib_size():
    """Return (width, height) from the current CF_DIB BITMAPINFOHEADER, or None."""
    if os.name != "nt":
        return None
    user32, kernel32 = win32()
    if not _open_clipboard(user32):
        return None
    try:
        if not user32.IsClipboardFormatAvailable(CF_DIB):
            return None
        handle = user32.GetClipboardData(CF_DIB)
        if not handle:
            return None
        ptr = kernel32.GlobalLock(handle)
        if not ptr:
            return None
        try:
            header = ctypes.string_at(ptr, 12)
        finally:
            kernel32.GlobalUnlock(handle)
        if len(header) < 12:
            return None
        _bi_size, bi_width, bi_height = struct.unpack("<Iii", header)
        return (int(bi_width), abs(int(bi_height)))
    finally:
        user32.CloseClipboard()


def make_test_png(width: int = PNG_W, height: int = PNG_H) -> bytes:
    """Build a valid 4x4 RGBA PNG using only the Python standard library."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)  # filter type 0 (None)
        for x in range(width):
            rows.extend((((x * 64 + 16) & 0xFF), ((y * 64 + 16) & 0xFF), 0x80, 0xFF))

    def chunk(tag: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data))
            + tag
            + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
        )

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(bytes(rows), 9))
        + chunk(b"IEND", b"")
    )


INJECT_HOOK_JS = r"""
(() => {
  if (window.__cdClipHookInstalled) return;
  window.__cdClipHookInstalled = true;
  window.__cdPc = null;
  window.__cdCtrlDc = null;
  window.__cdFileDc = null;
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
          try { ch.binaryType = 'arraybuffer'; } catch (e) {}
          window.__cdCtrlDc = ch;
        } else if (ch.label === 'file-transfer') {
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
  const target = btns.find((b) => {
    const item = b.closest('.host-item');
    const txt = item ? item.innerText : '';
    return txt.includes('verify-clip');
  }) || btns[0];
  const item = target.closest('.host-item');
  target.click();
  return { status: 'clicked', label: item ? item.innerText : '' };
})()
"""

CHANNEL_STATE_JS = r"""
(() => {
  const pc = window.__cdPc || null;
  const cdc = window.__cdCtrlDc || null;
  const fdc = window.__cdFileDc || null;
  return {
    hasPc: !!pc,
    conn: pc ? pc.connectionState : null,
    ctrlLabel: cdc ? cdc.label : null,
    ctrlState: cdc ? cdc.readyState : null,
    fileLabel: fdc ? fdc.label : null,
    fileState: fdc ? fdc.readyState : null,
  };
})()
"""

CLIP_TEXT_TEST_JS = r"""
(async () => {
  const dc = window.__cdCtrlDc;
  if (!dc || dc.readyState !== 'open') {
    return { ok: false, error: 'control channel not open', state: dc ? dc.readyState : null };
  }
  const id = 'ack-1';
  const text = 'CampusDesk-Clip-Test-中文123';
  const started = performance.now();
  return await new Promise((resolve) => {
    let done = false;
    const timer = setTimeout(() => {
      finish({ ok: false, error: 'timeout waiting clip_ack', elapsedMs: Math.round(performance.now() - started) });
    }, 2000);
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
      if (!m || m.id !== id) return;
      if (m.t === 'clip_ack') {
        finish({ ok: true, ack: m, elapsedMs: Math.round(performance.now() - started) });
      }
    };
    dc.addEventListener('message', onMsg);
    dc.send(JSON.stringify({ t: 'clip', text, id }));
  });
})()
"""

CLIP_IMG_TEST_JS = r"""
(async () => {
  const dc = window.__cdFileDc;
  if (!dc || dc.readyState !== 'open') {
    return { ok: false, error: 'file channel not open', state: dc ? dc.readyState : null };
  }
  const b64 = "__PNG_B64__";
  const bin = atob(b64);
  const bytes = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
  const id = 'cimg-verify-1';
  const size = bytes.length;
  const started = performance.now();
  return await new Promise((resolve) => {
    let done = false;
    let ack = null;
    let chunksSent = 0;
    let maxBuffered = 0;
    const timer = setTimeout(() => {
      finish({ ok: false, error: 'timeout waiting clip_img_done', ack, chunksSent, elapsedMs: Math.round(performance.now() - started) });
    }, 4500);
    const cleanup = () => {
      clearTimeout(timer);
      dc.removeEventListener('message', onMsg);
    };
    const finish = (out) => {
      if (done) return;
      done = true;
      cleanup();
      out.elapsedMs = Math.round(performance.now() - started);
      resolve(out);
    };
    const waitLow = () => new Promise((res) => {
      if (dc.readyState !== 'open' || dc.bufferedAmount <= 1024 * 1024) { res(); return; }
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
      if (m.t === 'clip_img_done' && !ack) {
        finish({ ok: false, error: 'clip_img_done before clip_img_ack', done: m, chunksSent });
        return;
      }
      if (m.t === 'clip_img_ack' && !ack) {
        ack = m;
        const chunkSize = Number(m.chunkSize) > 0 ? Number(m.chunkSize) : 16384;
        (async () => {
          let off = 0;
          while (off < size) {
            if (done) return;
            if (dc.readyState !== 'open') {
              throw new Error('file channel closed during clipboard image');
            }
            if (dc.bufferedAmount > 1024 * 1024) {
              await waitLow();
              if (done) return;
              continue;
            }
            const end = Math.min(off + chunkSize, size);
            const chunk = bytes.slice(off, end);
            if (dc.bufferedAmount > maxBuffered) maxBuffered = dc.bufferedAmount;
            dc.send(chunk.buffer);
            chunksSent += 1;
            off = end;
            await new Promise((r) => setTimeout(r, 0));
          }
          if (done) return;
          dc.send(JSON.stringify({ t: 'clip_img_end', id }));
        })().catch((e) => {
          finish({ ok: false, error: String(e && e.message ? e.message : e), ack, chunksSent, maxBuffered });
        });
        return;
      }
      if (m.t === 'clip_img_done') {
        finish({ ok: true, ack, done: m, chunksSent, size, maxBuffered });
      }
    };
    dc.addEventListener('message', onMsg);
    dc.send(JSON.stringify({ t: 'clip_img_start', id, size, mime: 'image/png' }));
  });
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
        "Scope note: this run verified local (127.0.0.1) clipboard sync over the live "
        "WebRTC control and file-transfer DataChannels, entirely through CDP/JS "
        "automation with zero OS mouse or keyboard input. The prior clipboard text "
        "was restored afterwards."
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

    png_bytes = make_test_png(PNG_W, PNG_H)
    png_b64 = base64.b64encode(png_bytes).decode("ascii")
    clip_img_js = CLIP_IMG_TEST_JS.replace("__PNG_B64__", png_b64)

    saved_clipboard = get_clipboard_text()
    had_saved_text = saved_clipboard is not None

    tmp_transfer_dir = Path(tempfile.mkdtemp(prefix="campusdesk_verify_clip_transfer_"))
    temp_profile_dir = Path(tempfile.mkdtemp(prefix="campusdesk_verify_clip_profile_"))
    server_port, cdp_port = pick_free_ports(2)
    page_url = f"http://127.0.0.1:{server_port}/"

    server_proc: subprocess.Popen | None = None
    host_proc: subprocess.Popen | None = None
    browser_proc: subprocess.Popen | None = None
    server_tail: ProcTail | None = None
    host_tail: ProcTail | None = None
    cdp: CdpClient | None = None

    print("=" * 64)
    print(" CampusDesk Clipboard Sync (Text + PNG) E2E Verification")
    print("=" * 64)
    print(f" Python          : {sys.executable}")
    print(f" Free ports      : server={server_port} cdp={cdp_port}")
    print(f" Token           : {TOKEN}")
    print(f" Host binary     : {HOST_EXE}")
    print(f" Test PNG        : {len(png_bytes)} bytes ({PNG_W}x{PNG_H})")
    print(
        " Saved clipboard : "
        + (f"{len(saved_clipboard)} chars (will restore)" if had_saved_text else "no text (will clear)")
    )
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
        print("[1/5] Starting signaling server ...")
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
            "--allow-multiple",
        ]
        print("[2/5] Starting real C++ host ...")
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
        print("[3/5] Launching headless browser via CDP ...")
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
            "document.readyState === 'complete' && !!document.getElementById('tokenInput') && (window.__cdClipHookInstalled === true)",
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
                and v.get("ctrlLabel") == "control"
                and v.get("ctrlState") == "open"
                and v.get("fileLabel") == "file-transfer"
                and v.get("fileState") == "open",
                timeout=30.0,
            )
            add_check(
                checks,
                "control + file-transfer DataChannels both open",
                True,
                "label=control open, label=file-transfer open",
            )
            print("[4/5] control and file-transfer DataChannels are open")
        except Exception as exc:  # noqa: BLE001
            state = None
            try:
                state = await cdp.evaluate(CHANNEL_STATE_JS)
            except Exception:  # noqa: BLE001
                pass
            add_check(
                checks,
                "control + file-transfer DataChannels both open",
                False,
                f"{exc} state={state!r}",
            )
            raise
        await asyncio.sleep(0.2)

        # ---- Test 1: text clipboard sync over control DataChannel ----
        print("[5/5] Running clipboard sync tests ...")
        text_res = await cdp.evaluate(CLIP_TEXT_TEST_JS, await_promise=True, timeout=10.0)
        if isinstance(text_res, dict) and text_res.get("ok") and text_res.get("ack"):
            ack = text_res.get("ack") or {}
            elapsed_ms = text_res.get("elapsedMs")
            ok = (
                ack.get("t") == "clip_ack"
                and ack.get("id") == CLIP_TEXT_ID
                and ack.get("ok") is True
                and isinstance(elapsed_ms, (int, float))
                and elapsed_ms <= 2000
            )
            add_check(
                checks,
                "Text sync: clip_ack {id:'ack-1', ok:true} within 2s",
                ok,
                f"ack={json.dumps(ack, ensure_ascii=False)} elapsedMs={elapsed_ms}",
            )
        else:
            add_check(
                checks,
                "Text sync: clip_ack {id:'ack-1', ok:true} within 2s",
                False,
                repr(text_res),
            )

        host_text = None
        text_deadline = time.monotonic() + 2.0
        while time.monotonic() < text_deadline:
            host_text = get_clipboard_text()
            if host_text == CLIP_TEXT:
                break
            await asyncio.sleep(0.05)
        add_check(
            checks,
            "Text sync: Windows host clipboard contains synced text",
            host_text == CLIP_TEXT,
            f"clipboard={host_text!r} expected={CLIP_TEXT!r}",
        )

        # ---- Test 2: PNG screenshot sync over file-transfer DataChannel ----
        img_res = await cdp.evaluate(clip_img_js, await_promise=True, timeout=15.0)
        if isinstance(img_res, dict) and img_res.get("ok"):
            ack = img_res.get("ack") or {}
            done = img_res.get("done") or {}
            elapsed_ms = img_res.get("elapsedMs")
            chunks_sent = img_res.get("chunksSent")
            ok = (
                done.get("t") == "clip_img_done"
                and done.get("id") == CLIP_IMG_ID
                and done.get("ok") is True
                and done.get("w") == PNG_W
                and done.get("h") == PNG_H
                and isinstance(elapsed_ms, (int, float))
                and elapsed_ms <= 4000
            )
            add_check(
                checks,
                "Image sync: clip_img_ack + PNG stream + clip_img_done {ok:true,w:4,h:4} within 4s",
                ok,
                f"ack={json.dumps(ack)} done={json.dumps(done)} "
                f"chunksSent={chunks_sent} size={img_res.get('size')} elapsedMs={elapsed_ms}",
            )
        else:
            add_check(
                checks,
                "Image sync: clip_img_ack + PNG stream + clip_img_done {ok:true,w:4,h:4} within 4s",
                False,
                repr(img_res),
            )

        # ---- Test 3: Windows host clipboard actually holds CF_DIB ----
        dib_ok = False
        dib_deadline = time.monotonic() + 2.0
        while time.monotonic() < dib_deadline:
            dib_ok = is_cf_dib_available()
            if dib_ok:
                break
            await asyncio.sleep(0.05)
        add_check(
            checks,
            "Windows host clipboard has real CF_DIB (IsClipboardFormatAvailable(8))",
            dib_ok,
            f"IsClipboardFormatAvailable(CF_DIB=8)={dib_ok}",
        )

        dib_size = get_cf_dib_size() if dib_ok else None
        add_check(
            checks,
            f"Windows host clipboard CF_DIB dimensions are {PNG_W}x{PNG_H}",
            dib_size == (PNG_W, PNG_H),
            f"dib_size={dib_size!r}",
        )

        print("[5/5] Clipboard sync tests complete")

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
        if had_saved_text:
            restored = set_clipboard_text(saved_clipboard or "")
            add_check(
                checks,
                "User's prior clipboard text restored",
                restored,
                f"restored_chars={len(saved_clipboard or '')}",
            )
        else:
            restored = clear_clipboard()
            add_check(
                checks,
                "Clipboard cleared (no prior text was present)",
                restored,
                f"cleared={restored}",
            )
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
