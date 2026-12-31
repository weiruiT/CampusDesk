"""CampusDesk signaling & static web server."""

from __future__ import annotations

import argparse
import asyncio
import hmac
import ipaddress
import json
import os
import socket
import sys
import time
import uuid
from contextlib import asynccontextmanager
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from fastapi import FastAPI, WebSocket, WebSocketDisconnect
from fastapi.responses import JSONResponse
from fastapi.staticfiles import StaticFiles

try:
    from server.turn_server import (
        DEFAULT_TURN_REALM,
        STUN_MAGIC_COOKIE,
        StunTurnServer,
        TurnCredentialFactory,
        build_stun_binding_response,
        normalize_ip,
    )
except ImportError:
    from turn_server import (
        DEFAULT_TURN_REALM,
        STUN_MAGIC_COOKIE,
        StunTurnServer,
        TurnCredentialFactory,
        build_stun_binding_response,
        normalize_ip,
    )

BASE_DIR = Path(__file__).resolve().parent.parent
WEB_DIR = BASE_DIR / "web"
LOG_DIR = BASE_DIR / "logs"
TELEMETRY_LOG = LOG_DIR / "client_telemetry.jsonl"
MAX_TELEMETRY_LOG_BYTES = 20 * 1024 * 1024  # 20 MiB single-backup rotation cap

DEFAULT_TOKEN = "campusdesk"


@dataclass
class Conn:
    ws: WebSocket
    role: str | None = None
    conn_id: str | None = None
    host_name: str = ""
    screen: dict[str, Any] = field(default_factory=dict)


def _client_ip(ws: WebSocket) -> str:
    return getattr(getattr(ws, "client", None), "host", None) or "unknown"


def _env_int(name: str, default: int) -> int:
    raw = os.environ.get(name)
    if raw is None:
        return default
    try:
        return int(raw)
    except ValueError:
        return default


class StunUdpProtocol(asyncio.DatagramProtocol):
    transport: asyncio.DatagramTransport | None = None

    def connection_made(self, transport: asyncio.BaseTransport) -> None:
        self.transport = transport  # type: ignore[assignment]

    def datagram_received(self, data: bytes, addr: tuple) -> None:
        resp = build_stun_binding_response(data, addr)
        if resp is None:
            return
        try:
            if self.transport is not None:
                self.transport.sendto(resp, addr)
        except Exception:
            pass

    def error_received(self, exc: Exception) -> None:
        pass


class AuthRateLimiter:
    def __init__(self, max_failures: int = 5, lockout_seconds: int = 300):
        self.max_auth_failures = max_failures
        self.lockout_seconds = lockout_seconds
        self._failures: dict[str, int] = {}
        self._lockouts: dict[str, float] = {}

    def _prune(self, now: float) -> None:
        expired = [ip for ip, until in self._lockouts.items() if until <= now]
        for ip in expired:
            del self._lockouts[ip]

    def retry_after(self, ip: str) -> int:
        now = time.monotonic()
        self._prune(now)
        until = self._lockouts.get(ip)
        if until is None:
            return 0
        remaining = until - now
        return max(1, int(remaining)) if remaining > 0 else 0

    def record_failure(self, ip: str) -> int:
        wait = self.retry_after(ip)
        if wait > 0:
            return wait
        count = self._failures.get(ip, 0) + 1
        if count >= self.max_auth_failures:
            self._failures.pop(ip, None)
            self._lockouts[ip] = time.monotonic() + self.lockout_seconds
            return self.lockout_seconds
        self._failures[ip] = count
        return 0

    def record_success(self, ip: str) -> None:
        self._failures.pop(ip, None)
        self._lockouts.pop(ip, None)


class SignalingHub:
    def __init__(
        self,
        token: str,
        ice_servers: list[dict[str, Any]] | None = None,
        telemetry_path: Path | str | None = None,
        rate_limiter: AuthRateLimiter | None = None,
        host_tokens: set[str] | list[str] | None = None,
        turn_server: StunTurnServer | None = None,
        turn_host: str | None = None,
    ):
        self.token = token
        self.ice_servers = ice_servers or []
        self.telemetry_path = Path(telemetry_path) if telemetry_path else TELEMETRY_LOG
        self.rate_limiter = rate_limiter or AuthRateLimiter()
        self.host_tokens: set[str] = {
            t.strip() for t in (host_tokens or []) if isinstance(t, str) and t.strip()
        }
        self.turn_server = turn_server
        self.turn_host = turn_host
        self.hosts: dict[str, Conn] = {}
        self.clients: dict[str, Conn] = {}
        self.host_clients: dict[str, set[str]] = {}
        self.client_hosts: dict[str, set[str]] = {}

    # ---------- helpers ----------

    def check_token(self, value: Any) -> bool:
        return isinstance(value, str) and hmac.compare_digest(value, self.token)

    def check_host_token(self, value: Any) -> bool:
        if not isinstance(value, str):
            return False
        matched = False
        for candidate in self.host_tokens:
            if hmac.compare_digest(value, candidate):
                matched = True
        return matched

    def allowed_turn_peer_ips(self) -> set[str]:
        ips: set[str] = set()
        for conn in list(self.hosts.values()) + list(self.clients.values()):
            norm = normalize_ip(_client_ip(conn.ws))
            if norm:
                ips.add(norm)
        return ips

    def is_turn_peer_allowed(
        self, client_ip: str, peer_ip: str, peer_port: int
    ) -> bool:
        client_norm = normalize_ip(client_ip)
        peer_norm = normalize_ip(peer_ip)
        if not client_norm or not peer_norm:
            return False
        if peer_port != 0 and peer_port < 1024:
            return False
        try:
            c_obj = ipaddress.ip_address(client_norm)
            p_obj = ipaddress.ip_address(peer_norm)
        except ValueError:
            return False
        if p_obj.is_multicast or p_obj.is_unspecified or p_obj.is_link_local:
            return False
        if p_obj.is_loopback:
            return c_obj.is_loopback
        turn = self.turn_server
        if turn is not None:
            adv = normalize_ip(getattr(turn, "relay_advertise_ip", None) or "")
            if adv and peer_norm == adv:
                if peer_port == 0:
                    return True
                port_range = getattr(turn, "relay_port_range", None)
                if not port_range:
                    return False
                min_p, max_p = port_range
                return min_p <= peer_port <= max_p
        return peer_norm in self.allowed_turn_peer_ips()

    def _include_ice_servers(self) -> bool:
        return self.turn_server is not None or bool(self.ice_servers)

    def ice_servers_for(
        self, identity: str, ws: WebSocket | None = None
    ) -> list[dict[str, Any]]:
        servers = [dict(item) for item in self.ice_servers]
        turn = self.turn_server
        if turn is None or not getattr(turn, "port_bound", None):
            return servers
        adv_host: str | None = None
        if ws is not None:
            headers = getattr(ws, "headers", None)
            host_hdr = headers.get("host") if headers is not None else None
            if isinstance(host_hdr, str) and host_hdr.strip():
                raw = host_hdr.strip()
                if raw.startswith("["):
                    end = raw.find("]")
                    host_part = raw[1:end] if end != -1 else ""
                elif raw.count(":") == 1:
                    host_part = raw.rsplit(":", 1)[0]
                else:
                    host_part = raw
                norm_host = normalize_ip(host_part)
                if norm_host and norm_host in _local_ips_cache():
                    adv_host = norm_host
        if not adv_host:
            adv_host = self.turn_host or getattr(turn, "relay_advertise_ip", None)
        if not adv_host:
            return servers
        username, credential = turn.credential_factory.issue(identity)
        url_host = f"[{adv_host}]" if ":" in adv_host else adv_host
        servers.append(
            {
                "urls": [f"turn:{url_host}:{turn.port_bound}?transport=udp"],
                "username": username,
                "credential": credential,
            }
        )
        return servers

    def host_list_payload(self) -> list[dict[str, Any]]:
        return [
            {
                "hostId": hid,
                "hostName": conn.host_name,
                "online": True,
                "screen": conn.screen,
            }
            for hid, conn in self.hosts.items()
        ]

    @staticmethod
    async def safe_send(conn: Conn | None, payload: dict[str, Any]) -> bool:
        if conn is None:
            return False
        try:
            await conn.ws.send_json(payload)
            return True
        except Exception:
            return False

    async def send_error(self, ws: WebSocket, code: str, message: str) -> None:
        try:
            await ws.send_json({"type": "error", "code": code, "message": message})
        except Exception:
            pass

    async def send_rate_limited(self, ws: WebSocket, retry_after: int) -> None:
        try:
            await ws.send_json(
                {
                    "type": "error",
                    "code": "rate_limited",
                    "message": f"Too many failed authentication attempts; retry in {retry_after}s",
                    "retryAfter": retry_after,
                }
            )
        except Exception:
            pass
        try:
            await ws.close(code=4429)
        except Exception:
            pass

    async def _check_auth(
        self, ws: WebSocket, msg: dict[str, Any], allow_host_token: bool = False
    ) -> bool:
        ip = _client_ip(ws)
        if wait := self.rate_limiter.retry_after(ip):
            await self.send_rate_limited(ws, wait)
            return False
        value = msg.get("token")
        ok = self.check_token(value)
        if not ok and allow_host_token and self.check_host_token(value):
            ok = True
        if not ok:
            locked = self.rate_limiter.record_failure(ip)
            if locked > 0:
                await self.send_rate_limited(ws, locked)
            else:
                await self.send_error(ws, "unauthorized", "Invalid token")
                try:
                    await ws.close(code=4003)
                except Exception:
                    pass
            return False
        self.rate_limiter.record_success(ip)
        return True

    async def broadcast_host_list(self) -> None:
        payload = {"type": "host_list", "hosts": self.host_list_payload()}
        for client in list(self.clients.values()):
            ok = await self.safe_send(client, payload)
            if not ok:
                # dead client; cleanup its links quietly
                self._drop_client_links(client.conn_id)

    def _drop_client_links(self, client_id: str | None) -> list[str]:
        if not client_id:
            return []
        host_ids = self.client_hosts.pop(client_id, set())
        for hid in host_ids:
            linked = self.host_clients.get(hid)
            if linked is not None:
                linked.discard(client_id)
        return list(host_ids)

    def _drop_host_links(self, host_id: str) -> None:
        client_ids = self.host_clients.pop(host_id, set())
        for cid in client_ids:
            linked = self.client_hosts.get(cid)
            if linked is not None:
                linked.discard(host_id)
                if not linked:
                    self.client_hosts.pop(cid, None)

    # ---------- message handlers ----------

    async def handle_register(self, ws: WebSocket, conn: Conn, msg: dict[str, Any]) -> bool:
        if not await self._check_auth(ws, msg, allow_host_token=True):
            return False

        host_id = msg.get("hostId")
        if not isinstance(host_id, str) or not host_id.strip():
            await self.send_error(ws, "invalid_message", "Missing hostId")
            return True

        host_name = msg.get("hostName")
        if not isinstance(host_name, str) or not host_name:
            host_name = host_id
        screen = msg.get("screen")
        if not isinstance(screen, dict):
            screen = {}

        old = self.hosts.get(host_id)
        if old is not None and old is not conn:
            # Replace stale connection with the same hostId cleanly.
            self._drop_host_links(host_id)
            try:
                await old.ws.close(code=4000)
            except Exception:
                pass

        conn.role = "host"
        conn.conn_id = host_id
        conn.host_name = host_name
        conn.screen = screen
        self.hosts[host_id] = conn
        self.host_clients.setdefault(host_id, set())

        await self.safe_send(
            conn,
            {
                "type": "registered",
                "role": "host",
                "hostId": host_id,
                "iceServers": self.ice_servers_for(f"h-{host_id}", ws),
            },
        )
        await self.broadcast_host_list()
        return True

    async def handle_auth(self, ws: WebSocket, conn: Conn, msg: dict[str, Any]) -> bool:
        if not await self._check_auth(ws, msg, allow_host_token=False):
            return False

        client_id = f"c-{uuid.uuid4()}"
        conn.role = "client"
        conn.conn_id = client_id
        self.clients[client_id] = conn
        payload: dict[str, Any] = {
            "type": "auth_ok",
            "clientId": client_id,
            "hosts": self.host_list_payload(),
        }
        if self._include_ice_servers():
            payload["iceServers"] = self.ice_servers_for(client_id, ws)
        await self.safe_send(conn, payload)
        return True

    async def handle_connect(self, conn: Conn, msg: dict[str, Any]) -> None:
        host_id = msg.get("hostId")
        host = self.hosts.get(host_id) if isinstance(host_id, str) else None
        if host is None:
            await self.send_error(
                conn.ws, "host_offline", f"Host '{host_id}' is not online"
            )
            return
        assert conn.conn_id is not None
        self.host_clients.setdefault(host_id, set()).add(conn.conn_id)
        self.client_hosts.setdefault(conn.conn_id, set()).add(host_id)
        payload: dict[str, Any] = {
            "type": "client_connect",
            "clientId": conn.conn_id,
            "clientIp": _client_ip(conn.ws),
        }
        if self._include_ice_servers():
            payload["iceServers"] = self.ice_servers_for(f"h-{host_id}", host.ws)
        await self.safe_send(host, payload)

    async def handle_offer(self, conn: Conn, msg: dict[str, Any]) -> None:
        target_id = msg.get("targetId")
        target = self.clients.get(target_id) if isinstance(target_id, str) else None
        if target is None:
            await self.send_error(
                conn.ws, "invalid_message", f"Unknown targetId '{target_id}'"
            )
            return
        payload: dict[str, Any] = {
            "type": "offer",
            "hostId": conn.conn_id,
            "sdp": msg.get("sdp"),
        }
        if self._include_ice_servers():
            payload["iceServers"] = self.ice_servers_for(target_id, target.ws)
        await self.safe_send(target, payload)

    async def handle_answer(self, conn: Conn, msg: dict[str, Any]) -> None:
        host_id = msg.get("hostId")
        host = self.hosts.get(host_id) if isinstance(host_id, str) else None
        if host is None:
            await self.send_error(
                conn.ws, "host_offline", f"Host '{host_id}' is not online"
            )
            return
        await self.safe_send(
            host,
            {"type": "answer", "clientId": conn.conn_id, "sdp": msg.get("sdp")},
        )

    async def handle_ice(self, conn: Conn, msg: dict[str, Any]) -> None:
        if conn.role == "host":
            target = (
                self.clients.get(msg.get("targetId"))
                if isinstance(msg.get("targetId"), str)
                else None
            )
            if target is None:
                return
            await self.safe_send(
                target,
                {
                    "type": "ice",
                    "hostId": conn.conn_id,
                    "candidate": msg.get("candidate"),
                    "mid": msg.get("mid"),
                },
            )
        elif conn.role == "client":
            host_id = msg.get("hostId")
            host = self.hosts.get(host_id) if isinstance(host_id, str) else None
            if host is None:
                return
            await self.safe_send(
                host,
                {
                    "type": "ice",
                    "clientId": conn.conn_id,
                    "candidate": msg.get("candidate"),
                    "mid": msg.get("mid"),
                },
            )

    def record_telemetry(self, ws: WebSocket, conn: Conn, msg: dict[str, Any]) -> None:
        client = getattr(ws, "client", None)
        client_ip = getattr(client, "host", None)
        entry = {
            "server_ts": datetime.now(timezone.utc).isoformat(timespec="milliseconds"),
            "client_ip": client_ip,
            "client_id": conn.conn_id,
            "data": {k: v for k, v in msg.items() if k != "type"},
        }
        try:
            self.telemetry_path.parent.mkdir(parents=True, exist_ok=True)
            if (
                self.telemetry_path.is_file()
                and self.telemetry_path.stat().st_size >= MAX_TELEMETRY_LOG_BYTES
            ):
                backup = self.telemetry_path.with_name(self.telemetry_path.name + ".1")
                os.replace(self.telemetry_path, backup)
            with self.telemetry_path.open("a", encoding="utf-8") as fh:
                fh.write(
                    json.dumps(entry, ensure_ascii=False, separators=(",", ":")) + "\n"
                )
        except OSError:
            pass

    def telemetry_tail(self, limit: int = 20) -> list[str]:
        try:
            if not self.telemetry_path.is_file():
                return []
            size = self.telemetry_path.stat().st_size
            read_bytes = min(size, max(65536, limit * 2048))
            with self.telemetry_path.open("rb") as fh:
                if size > read_bytes:
                    fh.seek(size - read_bytes)
                    fh.readline()
                lines = fh.read().decode("utf-8", errors="replace").splitlines()
            return lines[-limit:]
        except OSError:
            return []

    async def handle_client_disconnect(self, conn: Conn, msg: dict[str, Any]) -> None:
        host_id = msg.get("hostId")
        if not isinstance(host_id, str) or not conn.conn_id:
            return
        linked = self.client_hosts.get(conn.conn_id)
        if linked is not None:
            linked.discard(host_id)
            if not linked:
                self.client_hosts.pop(conn.conn_id, None)
        peers = self.host_clients.get(host_id)
        if peers is not None:
            peers.discard(conn.conn_id)
        host = self.hosts.get(host_id)
        if host is not None:
            await self.safe_send(host, {"type": "client_disconnect", "clientId": conn.conn_id})

    async def cleanup(self, conn: Conn) -> None:
        if conn.role == "host" and conn.conn_id:
            host_id = conn.conn_id
            if self.hosts.get(host_id) is conn:
                del self.hosts[host_id]
                self._drop_host_links(host_id)
                await self.broadcast_host_list()
        elif conn.role == "client" and conn.conn_id:
            client_id = conn.conn_id
            if self.clients.get(client_id) is conn:
                del self.clients[client_id]
            host_ids = self._drop_client_links(client_id)
            for hid in host_ids:
                host = self.hosts.get(hid)
                if host is not None:
                    await self.safe_send(
                        host, {"type": "client_disconnect", "clientId": client_id}
                    )


def _local_ips_cache() -> set[str]:
    ips: set[str] = {"127.0.0.1", "::1"}
    for ip, _version in detect_local_addresses():
        norm = normalize_ip(ip)
        if norm:
            ips.add(norm)
    return ips


def create_app(
    token: str | None = None,
    web_dir: Path | str | None = None,
    ice_servers: list[dict[str, Any]] | None = None,
    telemetry_path: Path | str | None = None,
    max_auth_failures: int | None = None,
    lockout_seconds: int | None = None,
    stun_port: int = 0,
    stun_bind_host: str = "0.0.0.0",
    host_tokens: list[str] | set[str] | None = None,
    enable_turn: bool = False,
    turn_host: str | None = None,
    turn_min_port: int = 50000,
    turn_max_port: int = 50031,
    turn_secret: str | None = None,
) -> FastAPI:
    if max_auth_failures is None:
        max_auth_failures = _env_int("CAMPUSDESK_MAX_AUTH_FAILURES", 5)
    if lockout_seconds is None:
        lockout_seconds = _env_int("CAMPUSDESK_LOCKOUT_SECONDS", 300)
    hub = SignalingHub(
        token=token or os.environ.get("CAMPUSDESK_TOKEN") or DEFAULT_TOKEN,
        ice_servers=ice_servers if ice_servers is not None else [],
        telemetry_path=telemetry_path,
        rate_limiter=AuthRateLimiter(
            max_failures=max_auth_failures, lockout_seconds=lockout_seconds
        ),
        host_tokens=host_tokens,
        turn_host=turn_host,
    )

    @asynccontextmanager
    async def lifespan(app: FastAPI):
        app.state.stun_transport = None
        app.state.stun_port_bound = None
        app.state.turn_server = None
        turn_srv: StunTurnServer | None = None
        if stun_port and stun_port > 0:
            loop = asyncio.get_running_loop()
            if enable_turn:
                resolved_turn_host = turn_host or pick_best_lan_ipv4()
                secret_bytes = turn_secret.encode("utf-8") if turn_secret else None
                turn_srv = StunTurnServer(
                    bind_host=stun_bind_host,
                    port=stun_port,
                    enable_turn=True,
                    relay_bind_host=stun_bind_host,
                    relay_advertise_ip=resolved_turn_host,
                    relay_min_port=turn_min_port,
                    relay_max_port=turn_max_port,
                    credential_factory=TurnCredentialFactory(secret=secret_bytes),
                    peer_policy=hub.is_turn_peer_allowed,
                )
                try:
                    await turn_srv.start(loop)
                    hub.turn_server = turn_srv
                    app.state.turn_server = turn_srv
                    app.state.stun_port_bound = turn_srv.port_bound
                except OSError as exc:
                    print(
                        f"Warning: built-in STUN/TURN server could not bind "
                        f"{stun_bind_host}:{stun_port}: {exc}",
                        file=sys.stderr,
                    )
                    try:
                        turn_srv.close()
                    except Exception:
                        pass
                    turn_srv = None
            else:
                try:
                    transport, _ = await loop.create_datagram_endpoint(
                        StunUdpProtocol, local_addr=(stun_bind_host, stun_port)
                    )
                    app.state.stun_transport = transport
                    app.state.stun_port_bound = transport.get_extra_info("sockname")[1]
                except OSError as exc:
                    print(
                        f"Warning: built-in STUN server could not bind "
                        f"{stun_bind_host}:{stun_port}: {exc}",
                        file=sys.stderr,
                    )
        try:
            yield
        finally:
            if turn_srv is not None:
                try:
                    turn_srv.close()
                except Exception:
                    pass
                hub.turn_server = None
                app.state.turn_server = None
            transport = getattr(app.state, "stun_transport", None)
            if transport is not None:
                try:
                    transport.close()
                except Exception:
                    pass
                app.state.stun_transport = None

    app = FastAPI(
        title="CampusDesk",
        docs_url=None,
        redoc_url=None,
        openapi_url=None,
        lifespan=lifespan,
    )
    app.state.hub = hub

    @app.middleware("http")
    async def no_cache_web_assets(request, call_next):
        response = await call_next(request)
        path = request.url.path
        if path == "/" or path.endswith((".html", ".js", ".css")):
            response.headers["Cache-Control"] = "no-store, max-age=0"
        return response

    @app.get("/api/health")
    async def health() -> JSONResponse:
        return JSONResponse({"status": "ok", "hosts": len(hub.hosts)})

    @app.get("/api/config")
    async def config() -> JSONResponse:
        return JSONResponse({"iceServers": hub.ice_servers})

    @app.get("/api/telemetry/tail")
    async def telemetry_tail() -> JSONResponse:
        return JSONResponse({"lines": hub.telemetry_tail(20)})

    @app.websocket("/ws")
    async def ws_endpoint(ws: WebSocket) -> None:
        await ws.accept()
        conn = Conn(ws=ws)
        try:
            while True:
                try:
                    raw = await ws.receive_text()
                except WebSocketDisconnect:
                    break
                try:
                    msg = json.loads(raw)
                except (json.JSONDecodeError, ValueError):
                    await hub.send_error(ws, "invalid_message", "Malformed JSON")
                    continue
                if not isinstance(msg, dict):
                    await hub.send_error(ws, "invalid_message", "Message must be an object")
                    continue
                mtype = msg.get("type")
                if not isinstance(mtype, str):
                    await hub.send_error(ws, "invalid_message", "Missing message type")
                    continue

                if mtype == "ws_ping":
                    await hub.safe_send(conn, {"type": "ws_pong"})
                    continue

                if mtype == "register":
                    if not await hub.handle_register(ws, conn, msg):
                        break
                    continue

                if mtype == "auth":
                    if not await hub.handle_auth(ws, conn, msg):
                        break
                    continue

                if conn.role is None:
                    await hub.send_error(
                        ws, "unauthorized", "Authenticate before sending messages"
                    )
                    continue

                if conn.role == "client":
                    if mtype == "connect":
                        await hub.handle_connect(conn, msg)
                    elif mtype == "answer":
                        await hub.handle_answer(conn, msg)
                    elif mtype == "ice":
                        await hub.handle_ice(conn, msg)
                    elif mtype == "disconnect":
                        await hub.handle_client_disconnect(conn, msg)
                    elif mtype == "telemetry":
                        hub.record_telemetry(ws, conn, msg)
                    else:
                        await hub.send_error(
                            ws, "invalid_message", f"Unsupported type '{mtype}'"
                        )
                else:  # host
                    if mtype == "offer":
                        await hub.handle_offer(conn, msg)
                    elif mtype == "ice":
                        await hub.handle_ice(conn, msg)
                    elif mtype == "disconnect":
                        # Host-side voluntary disconnect of client session
                        target_id = msg.get("clientId") or msg.get("targetId")
                        if isinstance(target_id, str):
                            reason = msg.get("reason")
                            peers = hub.host_clients.get(conn.conn_id)
                            if peers is not None:
                                peers.discard(target_id)
                            linked = hub.client_hosts.get(target_id)
                            if linked is not None:
                                linked.discard(conn.conn_id)
                                if not linked:
                                    hub.client_hosts.pop(target_id, None)
                            payload: dict[str, Any] = {
                                "type": "host_disconnect",
                                "hostId": conn.conn_id,
                            }
                            if isinstance(reason, str) and reason:
                                payload["reason"] = reason
                            await hub.safe_send(hub.clients.get(target_id), payload)
                    else:
                        await hub.send_error(
                            ws, "invalid_message", f"Unsupported type '{mtype}'"
                        )
        except WebSocketDisconnect:
            pass
        except Exception:
            pass
        finally:
            await hub.cleanup(conn)

    static_dir = Path(web_dir) if web_dir is not None else WEB_DIR
    if static_dir.is_dir():
        app.mount("/", StaticFiles(directory=str(static_dir), html=True), name="web")
    return app


def parse_ice_servers(stun_arg: str | None) -> list[dict[str, Any]]:
    raw = stun_arg if stun_arg is not None else os.environ.get("CAMPUSDESK_STUN", "")
    urls = [u.strip() for u in raw.split(",") if u.strip()]
    return [{"urls": [u]} for u in urls]


def detect_local_addresses() -> list[tuple[str, int]]:
    """Return (ip, family) tuples for all local non-loopback IPv4/IPv6 addresses."""
    found: dict[str, int] = {}

    def add(ip_str: str) -> None:
        try:
            ip = ipaddress.ip_address(ip_str.split("%")[0])
        except ValueError:
            return
        if ip.is_loopback or ip.is_unspecified or ip.is_link_local or ip.is_multicast:
            return
        found.setdefault(str(ip), ip.version)

    # Hostname resolution
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None):
            add(info[4][0])
    except OSError:
        pass

    # Primary outbound interface address(es)
    for family, probe in (
        (socket.AF_INET, "192.168.0.1"),
        (socket.AF_INET6, "2001:4860:4860::8888"),
    ):
        try:
            s = socket.socket(family, socket.SOCK_DGRAM)
            try:
                s.connect((probe, 80))
                add(s.getsockname()[0])
            finally:
                s.close()
        except OSError:
            pass

    v4 = sorted((ip for ip, ver in found.items() if ver == 4), key=lambda s: tuple(int(p) for p in s.split(".")))
    v6 = sorted(ip for ip, ver in found.items() if ver == 6)
    return [(ip, 4) for ip in v4] + [(ip, 6) for ip in v6]


def pick_best_lan_ipv4() -> str | None:
    """Pick the most suitable non-loopback IPv4 for advertising the built-in STUN server."""
    avoided_prefixes = ("198.18.", "100.", "172.31.", "169.254.")
    preferred_prefixes = ("114.214.", "210.45.", "192.168.", "10.")
    candidates = [
        ip
        for ip, version in detect_local_addresses()
        if version == 4 and not ip.startswith(avoided_prefixes)
    ]
    if not candidates:
        return None

    def rank(ip_str: str) -> tuple[int, tuple[int, ...]]:
        octets = tuple(int(p) for p in ip_str.split("."))
        for idx, prefix in enumerate(preferred_prefixes):
            if ip_str.startswith(prefix):
                return (idx, octets)
        return (len(preferred_prefixes), octets)

    return min(candidates, key=rank)


def format_urls(host: str, port: int, use_ssl: bool) -> list[str]:
    scheme = "https" if use_ssl else "http"
    ws_scheme = "wss" if use_ssl else "ws"
    urls = [f"{scheme}://127.0.0.1:{port}/", f"{scheme}://localhost:{port}/"]
    for ip, version in detect_local_addresses():
        if version == 6:
            urls.append(f"{scheme}://[{ip}]:{port}/")
        else:
            urls.append(f"{scheme}://{ip}:{port}/")
    urls.append(f"{ws_scheme}://127.0.0.1:{port}/ws")
    return urls


def print_banner(
    host: str,
    port: int,
    use_ssl: bool,
    hub: SignalingHub,
    stun_port: int = 0,
    stun_advertised: str | None = None,
    turn_enabled: bool = False,
    turn_min_port: int = 50000,
    turn_max_port: int = 50031,
) -> None:
    line = "=" * 62
    print(line)
    print(" CampusDesk Signaling & Web Server")
    print(line)
    print(f" Bind address : {host}:{port}")
    print(f" Token        : {hub.token}")
    print(f" ICE servers  : {hub.ice_servers or 'none (direct LAN host candidates)'}")
    if stun_port and stun_port > 0:
        label = "STUN+TURN" if turn_enabled else "STUN"
        if stun_advertised:
            print(f" Built-in {label}: udp://{stun_advertised}:{stun_port}")
        else:
            print(f" Built-in {label}: UDP port {stun_port} (no LAN IPv4 advertised)")
        if turn_enabled:
            print(
                f" TURN relay   : UDP ports {turn_min_port}-{turn_max_port} "
                f"(short-lived credentials issued on auth)"
            )
    else:
        print(" Built-in STUN: disabled")
    if hub.host_tokens:
        print(f" Host token   : configured ({len(hub.host_tokens)} restricted, register only)")
    else:
        print(" Host token   : not configured (master token only)")
    print("-" * 62)
    print(" Open on another Windows PC or iPad:")
    for ip, version in detect_local_addresses():
        label = "IPv6" if version == 6 else "IPv4"
        addr = f"[{ip}]" if version == 6 else ip
        scheme = "https" if use_ssl else "http"
        print(f"   {label}: {scheme}://{addr}:{port}/")
    scheme = "https" if use_ssl else "http"
    print(f"   Local : {scheme}://localhost:{port}/  {scheme}://127.0.0.1:{port}/")
    print(f" Signaling WS : {'wss' if use_ssl else 'ws'}://<this-host>:{port}/ws")
    print(line, flush=True)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="CampusDesk signaling & static web server")
    parser.add_argument("--host", default="0.0.0.0", help="Bind address (default 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8080, help="Port (default 8080)")
    parser.add_argument(
        "--token",
        default=os.environ.get("CAMPUSDESK_TOKEN") or DEFAULT_TOKEN,
        help="Shared auth token (default env CAMPUSDESK_TOKEN or 'campusdesk')",
    )
    parser.add_argument("--ssl-cert", default=None, help="TLS certificate file (PEM)")
    parser.add_argument("--ssl-key", default=None, help="TLS private key file (PEM)")
    parser.add_argument(
        "--stun",
        default=None,
        help="Comma-separated STUN/TURN URLs (default env CAMPUSDESK_STUN)",
    )
    parser.add_argument(
        "--stun-port",
        type=int,
        default=3478,
        help="Built-in RFC 5389 UDP STUN port; 0 to disable (default 3478)",
    )
    parser.add_argument(
        "--stun-host",
        default=None,
        help="Advertised LAN IP for built-in STUN server (default: auto-detected LAN IPv4)",
    )
    parser.add_argument(
        "--host-token",
        default=os.environ.get("CAMPUSDESK_HOST_TOKEN", ""),
        help="Comma-separated restricted host-only tokens accepted only by host register (default env CAMPUSDESK_HOST_TOKEN)",
    )
    parser.add_argument(
        "--no-turn",
        action="store_true",
        help="Disable built-in TURN relay while keeping STUN enabled",
    )
    parser.add_argument(
        "--turn-host",
        default=None,
        help="Advertised IP for built-in TURN relay (default: --stun-host or auto-detected LAN IPv4)",
    )
    parser.add_argument(
        "--turn-min-port",
        type=int,
        default=50000,
        help="Lowest UDP relay port for built-in TURN (default 50000)",
    )
    parser.add_argument(
        "--turn-max-port",
        type=int,
        default=50031,
        help="Highest UDP relay port for built-in TURN (default 50031)",
    )
    parser.add_argument(
        "--turn-secret",
        default=os.environ.get("CAMPUSDESK_TURN_SECRET", ""),
        help="Shared secret for TURN short-lived credentials (default env CAMPUSDESK_TURN_SECRET; random if unset)",
    )
    return parser


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    return build_parser().parse_args(argv)


def _normalize_ice_urls(urls: Any) -> tuple[str, ...]:
    if isinstance(urls, str):
        return (urls,)
    if isinstance(urls, (list, tuple)):
        return tuple(str(u) for u in urls)
    return ()


def build_ice_servers(stun_arg: str | None, stun_port: int, stun_host: str | None) -> list[dict[str, Any]]:
    ice_servers: list[dict[str, Any]] = []
    seen: set[tuple[str, ...]] = set()

    def add(entry: dict[str, Any]) -> None:
        key = _normalize_ice_urls(entry.get("urls"))
        if not key or key in seen:
            return
        seen.add(key)
        ice_servers.append(entry)

    if stun_port and stun_port > 0:
        adv_ip = stun_host or pick_best_lan_ipv4()
        if adv_ip:
            add({"urls": f"stun:{adv_ip}:{stun_port}"})
    for entry in parse_ice_servers(stun_arg):
        add(entry)
    return ice_servers


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if bool(args.ssl_cert) != bool(args.ssl_key):
        print("Error: --ssl-cert and --ssl-key must be provided together", file=sys.stderr)
        return 2

    host_tokens = [t.strip() for t in (args.host_token or "").split(",") if t.strip()]
    enable_turn = args.stun_port > 0 and not args.no_turn
    turn_host = args.turn_host or args.stun_host

    ice_servers = build_ice_servers(args.stun, args.stun_port, args.stun_host)
    app = create_app(
        token=args.token,
        ice_servers=ice_servers,
        stun_port=args.stun_port,
        host_tokens=host_tokens,
        enable_turn=enable_turn,
        turn_host=turn_host,
        turn_min_port=args.turn_min_port,
        turn_max_port=args.turn_max_port,
        turn_secret=args.turn_secret or None,
    )

    use_ssl = bool(args.ssl_cert and args.ssl_key)
    stun_advertised = (
        args.stun_host or pick_best_lan_ipv4() if args.stun_port > 0 else None
    )
    print_banner(
        args.host,
        args.port,
        use_ssl,
        app.state.hub,
        stun_port=args.stun_port,
        stun_advertised=stun_advertised,
        turn_enabled=enable_turn,
        turn_min_port=args.turn_min_port,
        turn_max_port=args.turn_max_port,
    )

    import uvicorn

    uvicorn.run(
        app,
        host=args.host,
        port=args.port,
        ssl_certfile=args.ssl_cert if use_ssl else None,
        ssl_keyfile=args.ssl_key if use_ssl else None,
        log_level="info",
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
