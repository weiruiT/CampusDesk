"""Real end-to-end integration harness for server/main.py + host/build/campusdesk_host.exe.

Run with the project venv:
    .venv\\Scripts\\python.exe scripts\\e2e_verify.py

Flow:
  1. Pick a free local TCP port.
  2. Start the Python signaling server on 127.0.0.1:<port> with token e2e-secret.
  3. Wait for GET /api/health -> 200.
  4. Start the real C++ host connected to ws://127.0.0.1:<port>/ws.
  5. Authenticate a WebSocket client, discover "e2e-host" with a valid screen size.
  6. Request a session and validate the real SDP offer (H.264/90000 sendonly video,
     WebRTC data channel, DTLS fingerprint) and at least one trickle ICE candidate.
  7. Disconnect and clean up both subprocesses.
"""

from __future__ import annotations

import asyncio
import json
import re
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from collections import deque
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SERVER_SCRIPT = ROOT / "server" / "main.py"
HOST_EXE = ROOT / "host" / "build" / "campusdesk_host.exe"
TOKEN = "e2e-secret"
HOST_ID = "e2e-host"
HOST_NAME = "E2E-Host"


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


def launch(cmd: list[str], label: str) -> tuple[subprocess.Popen, ProcTail]:
    proc = subprocess.Popen(
        cmd,
        cwd=str(ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        stdin=subprocess.DEVNULL,
        text=True,
        encoding="utf-8",
        errors="replace",
        bufsize=1,
    )
    return proc, ProcTail(proc)


def stop_process(proc: subprocess.Popen | None) -> None:
    if proc is None or proc.poll() is not None:
        return
    try:
        proc.terminate()
    except OSError:
        pass
    try:
        proc.wait(timeout=3)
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


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def wait_for_health(port: int, server_proc: subprocess.Popen, timeout: float = 15.0) -> None:
    url = f"http://127.0.0.1:{port}/api/health"
    deadline = time.monotonic() + timeout
    last_error = "no response"
    while time.monotonic() < deadline:
        if server_proc.poll() is not None:
            raise RuntimeError(
                f"signaling server exited early with code {server_proc.returncode}"
            )
        try:
            with urllib.request.urlopen(url, timeout=1.0) as resp:
                if resp.status == 200:
                    data = json.loads(resp.read().decode("utf-8"))
                    if data.get("status") == "ok":
                        return
                    last_error = f"unexpected health payload: {data!r}"
        except (urllib.error.URLError, OSError, ValueError) as exc:
            last_error = str(exc)
        time.sleep(0.15)
    raise RuntimeError(f"GET {url} did not return 200 OK within {timeout:.0f}s ({last_error})")


def add_check(checks: list[dict], name: str, ok: bool, detail: str = "") -> bool:
    checks.append({"name": name, "ok": bool(ok), "detail": detail})
    return bool(ok)


def split_sdp_sections(sdp: str) -> list[tuple[str, list[str]]]:
    sections: list[tuple[str, list[str]]] = []
    for raw_line in sdp.replace("\r\n", "\n").split("\n"):
        line = raw_line.strip()
        if not line:
            continue
        if line.startswith("m="):
            sections.append((line, []))
        elif sections:
            sections[-1][1].append(line)
    return sections


def validate_offer_sdp(sdp: str, checks: list[dict]) -> None:
    sections = split_sdp_sections(sdp)
    video_sections = [(m, body) for m, body in sections if m.startswith("m=video")]
    app_sections = [(m, body) for m, body in sections if m.startswith("m=application")]

    video_lines = [line for m, body in video_sections for line in [m] + body]
    add_check(
        checks,
        "SDP: m=video section present",
        bool(video_sections),
        video_sections[0][0] if video_sections else "no m=video line",
    )

    h264_line = next(
        (line for line in video_lines if re.search(r"a=rtpmap:\d+\s+H264/90000\b", line)),
        "",
    )
    add_check(
        checks,
        "SDP: H.264/90000 video codec",
        bool(h264_line),
        h264_line or "a=rtpmap:<pt> H264/90000 not found in video section",
    )

    video_body = video_sections[0][1] if video_sections else []
    sendonly_line = next((line for line in video_body if line == "a=sendonly"), "")
    add_check(
        checks,
        "SDP: video track is a=sendonly",
        bool(sendonly_line),
        sendonly_line or "a=sendonly not found in m=video section",
    )

    app_lines = [line for m, body in app_sections for line in [m] + body]
    dc_line = next(
        (line for line in app_lines if "webrtc-datachannel" in line.lower()), ""
    )
    add_check(
        checks,
        "SDP: m=application with webrtc-datachannel",
        bool(app_sections) and bool(dc_line),
        dc_line or "m=application / webrtc-datachannel not found",
    )

    fp_line = next(
        (
            line.strip()
            for line in sdp.replace("\r\n", "\n").split("\n")
            if line.strip().startswith("a=fingerprint:")
        ),
        "",
    )
    add_check(
        checks,
        "SDP: DTLS a=fingerprint present",
        bool(fp_line),
        fp_line or "a=fingerprint: not found",
    )


async def run_ws_flow(port: int, checks: list[dict]) -> None:
    import websockets

    ws_url = f"ws://127.0.0.1:{port}/ws"

    async def recv_json(ws, timeout: float) -> dict:
        raw = await asyncio.wait_for(ws.recv(), timeout=timeout)
        if isinstance(raw, bytes):
            raw = raw.decode("utf-8", errors="replace")
        data = json.loads(raw)
        if not isinstance(data, dict):
            raise ValueError(f"signaling message is not a JSON object: {data!r}")
        return data

    async with websockets.connect(ws_url, open_timeout=5, close_timeout=2) as ws:
        # ---- 1. Authenticate as a client ----
        await ws.send(json.dumps({"type": "auth", "role": "client", "token": TOKEN}))
        auth_msg: dict | None = None
        auth_deadline = time.monotonic() + 5.0
        while time.monotonic() < auth_deadline:
            remaining = auth_deadline - time.monotonic()
            try:
                msg = await recv_json(ws, remaining)
            except asyncio.TimeoutError:
                break
            if msg.get("type") == "auth_ok":
                auth_msg = msg
                break
            if msg.get("type") == "error":
                raise RuntimeError(f"client auth rejected: {msg}")
        add_check(
            checks,
            "Client authenticates (auth -> auth_ok)",
            auth_msg is not None,
            f"clientId={auth_msg.get('clientId')}" if auth_msg else "no auth_ok within 5s",
        )
        if auth_msg is None:
            return

        # ---- 2. Discover the real C++ host ----
        def pick_host(entries: object) -> dict | None:
            if not isinstance(entries, list):
                return None
            for entry in entries:
                if not isinstance(entry, dict) or entry.get("hostId") != HOST_ID:
                    continue
                screen = entry.get("screen")
                if not isinstance(screen, dict):
                    continue
                width = screen.get("width")
                height = screen.get("height")
                if (
                    isinstance(width, (int, float))
                    and not isinstance(width, bool)
                    and isinstance(height, (int, float))
                    and not isinstance(height, bool)
                    and width > 0
                    and height > 0
                ):
                    return entry
            return None

        hosts = auth_msg.get("hosts") or []
        host_entry = pick_host(hosts)
        host_deadline = time.monotonic() + 10.0
        while host_entry is None and time.monotonic() < host_deadline:
            remaining = host_deadline - time.monotonic()
            try:
                msg = await recv_json(ws, remaining)
            except asyncio.TimeoutError:
                break
            if msg.get("type") == "host_list":
                hosts = msg.get("hosts") or []
                host_entry = pick_host(hosts)
            elif msg.get("type") == "error":
                raise RuntimeError(f"signaling error while waiting for host: {msg}")

        if host_entry is None:
            seen = []
            if isinstance(hosts, list):
                seen = [h.get("hostId") for h in hosts if isinstance(h, dict)]
            add_check(
                checks,
                "Real C++ host registered with valid screen size",
                False,
                f"{HOST_ID!r} with width>0,height>0 not seen within 10s (hosts seen: {seen})",
            )
            return
        screen = host_entry["screen"]
        add_check(
            checks,
            "Real C++ host registered with valid screen size",
            True,
            f"hostName={host_entry.get('hostName')!r} screen={screen.get('width')}x{screen.get('height')}",
        )

        # ---- 3. Request connection and wait for the host-initiated offer ----
        await ws.send(json.dumps({"type": "connect", "hostId": HOST_ID}))

        offer_sdp = ""
        ice_messages: list[dict] = []
        offer_deadline = time.monotonic() + 10.0
        while time.monotonic() < offer_deadline:
            remaining = offer_deadline - time.monotonic()
            try:
                msg = await recv_json(ws, remaining)
            except asyncio.TimeoutError:
                break
            mtype = msg.get("type")
            if mtype == "ice":
                candidate = msg.get("candidate")
                if isinstance(candidate, str) and candidate.strip():
                    ice_messages.append(msg)
            elif mtype == "offer":
                sdp = msg.get("sdp")
                if msg.get("hostId") == HOST_ID and isinstance(sdp, str) and sdp.strip():
                    offer_sdp = sdp
                    break
            elif mtype == "error":
                raise RuntimeError(f"signaling error after connect: {msg}")

        add_check(
            checks,
            "Real C++ host sends SDP offer after connect",
            bool(offer_sdp),
            f"{len(offer_sdp)} bytes" if offer_sdp else "no offer within 10s",
        )
        if offer_sdp:
            validate_offer_sdp(offer_sdp, checks)
        else:
            for name in (
                "SDP: m=video section present",
                "SDP: H.264/90000 video codec",
                "SDP: video track is a=sendonly",
                "SDP: m=application with webrtc-datachannel",
                "SDP: DTLS a=fingerprint present",
            ):
                add_check(checks, name, False, "skipped: no SDP offer received")

        # ---- 4. Wait for at least one trickle ICE candidate from the host ----
        ice_deadline = time.monotonic() + 3.0
        while not ice_messages and time.monotonic() < ice_deadline:
            remaining = ice_deadline - time.monotonic()
            try:
                msg = await recv_json(ws, remaining)
            except asyncio.TimeoutError:
                break
            if msg.get("type") == "ice":
                candidate = msg.get("candidate")
                if isinstance(candidate, str) and candidate.strip():
                    ice_messages.append(msg)

        if ice_messages:
            first = ice_messages[0]
            cand = str(first.get("candidate", ""))
            add_check(
                checks,
                "Host sends trickle ICE candidate within 3s",
                True,
                f"{len(ice_messages)} candidate(s), mid={first.get('mid')!r}, first={cand[:80]}",
            )
        else:
            add_check(
                checks,
                "Host sends trickle ICE candidate within 3s",
                False,
                "no type=ice message received within 3s",
            )

        # ---- 5. Disconnect the session ----
        await ws.send(json.dumps({"type": "disconnect", "hostId": HOST_ID}))
        await asyncio.sleep(0.2)


def print_tail(label: str, tail: list[str]) -> None:
    if not tail:
        return
    print(f"--- {label} (last {len(tail)} lines) ---")
    for line in tail:
        print(f"  {line}")
    print(f"--- end {label} ---")


def main() -> int:
    print("=" * 64)
    print(" CampusDesk E2E Verification")
    print(" server/main.py  +  host/build/campusdesk_host.exe")
    print("=" * 64)

    if not SERVER_SCRIPT.is_file():
        print(f"[FAIL] Server script not found: {SERVER_SCRIPT}")
        return 2
    if not HOST_EXE.is_file():
        print(f"[FAIL] Host binary not found: {HOST_EXE}")
        print("       Build it first with host\\build.cmd (requires Visual Studio 2022 C++).")
        return 2

    port = pick_free_port()
    print(f" Python      : {sys.executable}")
    print(f" Free port   : {port}")
    print(f" Token       : {TOKEN}")
    print(f" Host binary : {HOST_EXE}")
    print()

    checks: list[dict] = []
    server_proc: subprocess.Popen | None = None
    server_tail: ProcTail | None = None
    host_proc: subprocess.Popen | None = None
    host_tail: ProcTail | None = None

    try:
        server_cmd = [
            sys.executable,
            str(SERVER_SCRIPT),
            "--host",
            "127.0.0.1",
            "--port",
            str(port),
            "--token",
            TOKEN,
        ]
        print("[1/4] Starting signaling server ...")
        server_proc, server_tail = launch(server_cmd, "server")

        try:
            wait_for_health(port, server_proc, timeout=15.0)
            add_check(checks, "Signaling server health (/api/health -> 200)", True, f"port {port}")
            print("      server is healthy")
        except Exception as exc:
            add_check(checks, "Signaling server health (/api/health -> 200)", False, str(exc))
            raise

        host_cmd = [
            str(HOST_EXE),
            "--server",
            f"ws://127.0.0.1:{port}/ws",
            "--token",
            TOKEN,
            "--host-id",
            HOST_ID,
            "--name",
            HOST_NAME,
        ]
        print("[2/4] Starting real C++ host ...")
        host_proc, host_tail = launch(host_cmd, "host")

        print("[3/4] Running WebSocket auth / discovery / connect / offer / ICE flow ...")
        try:
            asyncio.run(run_ws_flow(port, checks))
        except Exception as exc:
            add_check(checks, "Signaling + WebRTC offer/ICE flow", False, f"{type(exc).__name__}: {exc}")

        if host_proc.poll() is not None:
            add_check(
                checks,
                "Host process stayed alive during test",
                False,
                f"exited early with code {host_proc.returncode}",
            )
        else:
            add_check(checks, "Host process stayed alive during test", True, f"pid={host_proc.pid}")
    finally:
        print("[4/4] Cleaning up subprocesses ...")
        stop_process(host_proc)
        stop_process(server_proc)

    print()
    print("-" * 64)
    print(" Report")
    print("-" * 64)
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

    if not all_ok:
        if server_tail is not None:
            print_tail("server output", server_tail.tail(30))
        if host_tail is not None:
            print_tail("host output", host_tail.tail(40))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
