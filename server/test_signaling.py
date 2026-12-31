"""Automated tests for CampusDesk signaling server."""

from __future__ import annotations

import asyncio
import hashlib
import hmac
import ipaddress
import json
import os
import socket
import struct
import sys
from pathlib import Path

import pytest
from fastapi.testclient import TestClient
from starlette.websockets import WebSocketDisconnect

sys.path.insert(0, str(Path(__file__).resolve().parent))
from main import (  # noqa: E402
    DEFAULT_TOKEN,
    WEB_DIR,
    Conn,
    SignalingHub,
    StunUdpProtocol,
    build_stun_binding_response,
    create_app,
)

TOKEN = "test-secret-token"


@pytest.fixture
def app(tmp_path):
    return create_app(
        token=TOKEN,
        web_dir=WEB_DIR,
        ice_servers=[],
        telemetry_path=tmp_path / "client_telemetry.jsonl",
    )


@pytest.fixture
def client(app):
    with TestClient(app) as c:
        yield c


def register_msg(host_id: str = "workstation-1", token: str = TOKEN) -> dict:
    return {
        "type": "register",
        "role": "host",
        "hostId": host_id,
        "hostName": "My Desktop",
        "token": token,
        "screen": {"width": 1920, "height": 1080},
    }


def auth_msg(token: str = TOKEN) -> dict:
    return {"type": "auth", "role": "client", "token": token}


def register_host(ws, host_id: str = "workstation-1") -> dict:
    ws.send_json(register_msg(host_id))
    msg = ws.receive_json()
    assert msg == {
        "type": "registered",
        "role": "host",
        "hostId": host_id,
        "iceServers": [],
    }
    return msg


def auth_client(ws) -> dict:
    ws.send_json(auth_msg())
    msg = ws.receive_json()
    assert msg["type"] == "auth_ok"
    return msg


# ---------------------------------------------------------------------------
# HTTP endpoints & static files
# ---------------------------------------------------------------------------


def test_health(client):
    r = client.get("/api/health")
    assert r.status_code == 200
    assert r.json() == {"status": "ok", "hosts": 0}


def test_config_empty_by_default(client):
    r = client.get("/api/config")
    assert r.status_code == 200
    assert r.json() == {"iceServers": []}


def test_config_with_stun(app):
    stun = [{"urls": ["stun:stun.example.org:3478"]}]
    app2 = create_app(token=TOKEN, web_dir=WEB_DIR, ice_servers=stun)
    with TestClient(app2) as c:
        r = c.get("/api/config")
        assert r.status_code == 200
        assert r.json() == {"iceServers": stun}


def test_index_served(client):
    r = client.get("/")
    assert r.status_code == 200
    assert "text/html" in r.headers["content-type"]
    body = r.text
    assert "CampusDesk" in body
    assert "remoteVideo" in body
    for asset in ("style.css", "app.js", "manifest.json"):
        resp = client.get(f"/{asset}")
        assert resp.status_code == 200, asset
    icon = client.get("/icon.svg")
    assert icon.status_code == 200
    assert "svg" in icon.headers["content-type"]


def test_cache_control_no_store_on_web_assets(client):
    for path in ("/", "/app.js", "/style.css", "/index.html"):
        r = client.get(path)
        assert r.status_code == 200, path
        assert r.headers.get("cache-control") == "no-store, max-age=0", path


# ---------------------------------------------------------------------------
# Client telemetry
# ---------------------------------------------------------------------------


def test_client_telemetry_accepted_and_logged(client, app):
    telemetry_path = app.state.hub.telemetry_path
    with client.websocket_connect("/ws") as cws:
        auth = auth_client(cws)
        cws.send_json({"type": "telemetry", "fps": 30})
        # accepted silently; next message must not be an error
        cws.send_json({"type": "ws_ping"})
        assert cws.receive_json() == {"type": "ws_pong"}
        client_id = auth["clientId"]

    assert telemetry_path.is_file()
    lines = telemetry_path.read_text(encoding="utf-8").splitlines()
    assert len(lines) == 1
    entry = json.loads(lines[0])
    assert entry["client_id"] == client_id
    assert entry["data"] == {"fps": 30}
    assert "server_ts" in entry
    assert "client_ip" in entry

    tail = client.get("/api/telemetry/tail")
    assert tail.status_code == 200
    assert tail.json()["lines"] == lines


# ---------------------------------------------------------------------------
# Authentication failures
# ---------------------------------------------------------------------------


def test_host_auth_failure(client):
    with client.websocket_connect("/ws") as ws:
        ws.send_json(register_msg(token="wrong-token"))
        msg = ws.receive_json()
        assert msg == {
            "type": "error",
            "code": "unauthorized",
            "message": "Invalid token",
        }
        with pytest.raises(WebSocketDisconnect):
            ws.receive_json()


def test_client_auth_failure(client):
    with client.websocket_connect("/ws") as ws:
        ws.send_json(auth_msg(token="nope"))
        msg = ws.receive_json()
        assert msg["type"] == "error"
        assert msg["code"] == "unauthorized"
        assert msg["message"] == "Invalid token"
        with pytest.raises(WebSocketDisconnect):
            ws.receive_json()


def test_unauthenticated_message_rejected(client):
    with client.websocket_connect("/ws") as ws:
        ws.send_json({"type": "connect", "hostId": "x"})
        msg = ws.receive_json()
        assert msg["type"] == "error"
        assert msg["code"] == "unauthorized"


def test_invalid_json_rejected(client):
    with client.websocket_connect("/ws") as ws:
        ws.send_text("{not json")
        msg = ws.receive_json()
        assert msg["type"] == "error"
        assert msg["code"] == "invalid_message"


# ---------------------------------------------------------------------------
# Registration & discovery
# ---------------------------------------------------------------------------


def test_client_auth_returns_empty_hosts(client):
    with client.websocket_connect("/ws") as ws:
        msg = auth_client(ws)
        assert msg["clientId"].startswith("c-")
        assert msg["hosts"] == []


def test_host_register_broadcasts_host_list(client):
    with client.websocket_connect("/ws") as cws:
        auth_client(cws)
        with client.websocket_connect("/ws") as hws:
            register_host(hws)
            msg = cws.receive_json()
            assert msg["type"] == "host_list"
            assert len(msg["hosts"]) == 1
            host = msg["hosts"][0]
            assert host == {
                "hostId": "workstation-1",
                "hostName": "My Desktop",
                "online": True,
                "screen": {"width": 1920, "height": 1080},
            }
        # host disconnected -> updated host_list broadcast
        msg = cws.receive_json()
        assert msg == {"type": "host_list", "hosts": []}


def test_client_auth_receives_existing_hosts(client):
    with client.websocket_connect("/ws") as hws:
        register_host(hws)
        with client.websocket_connect("/ws") as cws:
            msg = auth_client(cws)
            assert len(msg["hosts"]) == 1
            assert msg["hosts"][0]["hostId"] == "workstation-1"


def test_health_reports_online_hosts(client):
    with client.websocket_connect("/ws") as hws:
        register_host(hws)
        assert client.get("/api/health").json() == {"status": "ok", "hosts": 1}
    assert client.get("/api/health").json() == {"status": "ok", "hosts": 0}


def test_stale_host_replaced_cleanly(client):
    with client.websocket_connect("/ws") as cws:
        auth_client(cws)
        with client.websocket_connect("/ws") as h1:
            register_host(h1, "dup-host")
            msg = cws.receive_json()
            assert len(msg["hosts"]) == 1
            with client.websocket_connect("/ws") as h2:
                h2.send_json(register_msg("dup-host"))
                # h2 receives registered; cws receives host_list
                assert h2.receive_json() == {
                    "type": "registered",
                    "role": "host",
                    "hostId": "dup-host",
                    "iceServers": [],
                }
                msg = cws.receive_json()
                assert msg["type"] == "host_list"
                assert len(msg["hosts"]) == 1
                assert msg["hosts"][0]["hostId"] == "dup-host"
                # h1 should be closed by server
                with pytest.raises(WebSocketDisconnect):
                    h1.receive_json()
                # h2 still usable after h1's socket closed
                cws.send_json({"type": "connect", "hostId": "dup-host"})
                cc = h2.receive_json()
                assert cc["type"] == "client_connect"
        # after h2 disconnects, host list empty (stale cleanup did not break registry)
        msg = cws.receive_json()
        assert msg == {"type": "host_list", "hosts": []}


def test_connect_unknown_host_returns_host_offline(client):
    with client.websocket_connect("/ws") as cws:
        auth_client(cws)
        cws.send_json({"type": "connect", "hostId": "ghost"})
        msg = cws.receive_json()
        assert msg["type"] == "error"
        assert msg["code"] == "host_offline"


# ---------------------------------------------------------------------------
# Full signaling flow
# ---------------------------------------------------------------------------


def test_full_webrtc_signaling_flow(client):
    with client.websocket_connect("/ws") as cws, client.websocket_connect("/ws") as hws:
        auth = auth_client(cws)
        client_id = auth["clientId"]
        register_host(hws)
        assert cws.receive_json()["type"] == "host_list"

        # 1. connect -> client_connect
        cws.send_json({"type": "connect", "hostId": "workstation-1"})
        cc = hws.receive_json()
        assert cc["type"] == "client_connect"
        assert cc["clientId"] == client_id
        assert isinstance(cc["clientIp"], str) and cc["clientIp"]

        # 2. host offer -> client
        hws.send_json({"type": "offer", "targetId": client_id, "sdp": "v=0\r\nOFFER"})
        offer = cws.receive_json()
        assert offer == {"type": "offer", "hostId": "workstation-1", "sdp": "v=0\r\nOFFER"}

        # 3. client answer -> host
        cws.send_json({"type": "answer", "hostId": "workstation-1", "sdp": "v=0\r\nANSWER"})
        answer = hws.receive_json()
        assert answer == {
            "type": "answer",
            "clientId": client_id,
            "sdp": "v=0\r\nANSWER",
        }

        # 4a. host ICE -> client
        hws.send_json(
            {
                "type": "ice",
                "targetId": client_id,
                "candidate": "candidate:1 1 udp 2122260223 192.168.1.10 50000 typ host",
                "mid": "0",
            }
        )
        ice_to_client = cws.receive_json()
        assert ice_to_client == {
            "type": "ice",
            "hostId": "workstation-1",
            "candidate": "candidate:1 1 udp 2122260223 192.168.1.10 50000 typ host",
            "mid": "0",
        }

        # 4b. client ICE -> host
        cws.send_json(
            {
                "type": "ice",
                "hostId": "workstation-1",
                "candidate": "candidate:2 1 udp 2122260223 192.168.1.20 50001 typ host",
                "mid": "0",
            }
        )
        ice_to_host = hws.receive_json()
        assert ice_to_host == {
            "type": "ice",
            "clientId": client_id,
            "candidate": "candidate:2 1 udp 2122260223 192.168.1.20 50001 typ host",
            "mid": "0",
        }

        # 5. explicit disconnect -> client_disconnect
        cws.send_json({"type": "disconnect", "hostId": "workstation-1"})
        dc = hws.receive_json()
        assert dc == {"type": "client_disconnect", "clientId": client_id}


def test_unexpected_client_disconnect_notifies_host(client):
    with client.websocket_connect("/ws") as hws:
        register_host(hws)
        with client.websocket_connect("/ws") as cws:
            auth = auth_client(cws)
            client_id = auth["clientId"]
            cws.send_json({"type": "connect", "hostId": "workstation-1"})
            cc = hws.receive_json()
            assert cc["type"] == "client_connect"
            assert cc["clientId"] == client_id
            assert isinstance(cc["clientIp"], str) and cc["clientIp"]
        # client WS closed abruptly
        msg = hws.receive_json()
        assert msg == {"type": "client_disconnect", "clientId": client_id}


def test_client_connected_to_multiple_hosts_disconnect_notifies_all(client):
    with client.websocket_connect("/ws") as h1, client.websocket_connect("/ws") as h2:
        register_host(h1, "host-a")
        register_host(h2, "host-b")
        with client.websocket_connect("/ws") as cws:
            auth = auth_client(cws)
            cid = auth["clientId"]
            cws.send_json({"type": "connect", "hostId": "host-a"})
            cws.send_json({"type": "connect", "hostId": "host-b"})
            for h in (h1, h2):
                cc = h.receive_json()
                assert cc["type"] == "client_connect"
                assert cc["clientId"] == cid
                assert isinstance(cc["clientIp"], str) and cc["clientIp"]
        assert h1.receive_json() == {"type": "client_disconnect", "clientId": cid}
        assert h2.receive_json() == {"type": "client_disconnect", "clientId": cid}


def test_explicit_disconnect_not_repeated_on_ws_close(client):
    with client.websocket_connect("/ws") as hws:
        register_host(hws)
        with client.websocket_connect("/ws") as cws:
            auth = auth_client(cws)
            cid = auth["clientId"]
            cws.send_json({"type": "connect", "hostId": "workstation-1"})
            hws.receive_json()
            cws.send_json({"type": "disconnect", "hostId": "workstation-1"})
            assert hws.receive_json() == {"type": "client_disconnect", "clientId": cid}
            # no duplicate message should arrive; verify with a ping round-trip
            hws.send_json({"type": "ws_ping"})
            assert hws.receive_json() == {"type": "ws_pong"}


# ---------------------------------------------------------------------------
# Keepalive
# ---------------------------------------------------------------------------


def test_ws_ping_pong(client):
    with client.websocket_connect("/ws") as ws:
        ws.send_json({"type": "ws_ping"})
        assert ws.receive_json() == {"type": "ws_pong"}
        ws.send_json({"type": "ws_ping"})
        assert ws.receive_json() == {"type": "ws_pong"}


def test_ws_ping_pong_authenticated(client):
    with client.websocket_connect("/ws") as cws, client.websocket_connect("/ws") as hws:
        auth_client(cws)
        register_host(hws)
        cws.receive_json()  # host_list
        hws.send_json({"type": "ws_ping"})
        assert hws.receive_json() == {"type": "ws_pong"}
        cws.send_json({"type": "ws_ping"})
        assert cws.receive_json() == {"type": "ws_pong"}


def test_default_token():
    assert DEFAULT_TOKEN == "campusdesk"


# ---------------------------------------------------------------------------
# Authentication rate limiting
# ---------------------------------------------------------------------------


def _expect_auth_error(client, token: str, code: str) -> dict:
    with client.websocket_connect("/ws") as ws:
        ws.send_json(auth_msg(token=token))
        msg = ws.receive_json()
        assert msg["type"] == "error"
        assert msg["code"] == code
        with pytest.raises(WebSocketDisconnect) as exc:
            ws.receive_json()
        assert exc.value.code == (4429 if code == "rate_limited" else 4003)
        return msg


def test_auth_rate_limit_locks_after_5_failures(client):
    for _ in range(4):
        _expect_auth_error(client, "bad-token", "unauthorized")

    fifth = _expect_auth_error(client, "bad-token", "rate_limited")
    assert fifth["retryAfter"] > 0

    sixth = _expect_auth_error(client, TOKEN, "rate_limited")
    assert sixth["retryAfter"] > 0


def test_auth_success_resets_failure_counter(client):
    for _ in range(3):
        _expect_auth_error(client, "bad-token", "unauthorized")

    with client.websocket_connect("/ws") as ws:
        msg = auth_client(ws)
        assert msg["type"] == "auth_ok"
        assert msg["clientId"].startswith("c-")

    for _ in range(4):
        _expect_auth_error(client, "bad-token", "unauthorized")

    fifth = _expect_auth_error(client, "bad-token", "rate_limited")
    assert fifth["retryAfter"] > 0


# ---------------------------------------------------------------------------
# Client IP forwarding & host-side disconnect reason
# ---------------------------------------------------------------------------


def test_connect_forwards_client_ip_and_host_disconnect_reason(client, app):
    with client.websocket_connect("/ws") as cws, client.websocket_connect("/ws") as hws:
        auth = auth_client(cws)
        cid = auth["clientId"]
        register_host(hws)
        assert cws.receive_json()["type"] == "host_list"

        cws.send_json({"type": "connect", "hostId": "workstation-1"})
        cc = hws.receive_json()
        assert cc == {
            "type": "client_connect",
            "clientId": cid,
            "clientIp": "testclient",
        }

        hws.send_json(
            {
                "type": "disconnect",
                "clientId": cid,
                "reason": "max_clients_reached",
            }
        )
        dc = cws.receive_json()
        assert dc == {
            "type": "host_disconnect",
            "hostId": "workstation-1",
            "reason": "max_clients_reached",
        }

        hub = app.state.hub
        assert cid not in hub.host_clients.get("workstation-1", set())
        assert "workstation-1" not in hub.client_hosts.get(cid, set())


# ---------------------------------------------------------------------------
# ICE servers forwarded on register & built-in STUN
# ---------------------------------------------------------------------------


def test_host_register_includes_configured_ice_servers(tmp_path):
    stun = [{"urls": ["stun:203.0.113.5:3478"]}]
    app2 = create_app(
        token=TOKEN,
        web_dir=WEB_DIR,
        ice_servers=stun,
        telemetry_path=tmp_path / "client_telemetry.jsonl",
    )
    with TestClient(app2) as c:
        with c.websocket_connect("/ws") as hws:
            hws.send_json(register_msg("host-with-stun"))
            msg = hws.receive_json()
            assert msg == {
                "type": "registered",
                "role": "host",
                "hostId": "host-with-stun",
                "iceServers": stun,
            }


def test_stun_binding_response_ipv4():
    tx_id = bytes(range(12))
    request = struct.pack("!HHI12s", 0x0001, 0, 0x2112A442, tx_id)
    resp = build_stun_binding_response(request, ("192.168.1.42", 54321))
    assert resp is not None
    msg_type, msg_len, cookie = struct.unpack("!HHI", resp[:8])
    assert msg_type == 0x0101
    assert cookie == 0x2112A442
    assert resp[8:20] == tx_id
    assert msg_len == len(resp) - 20

    attr_type, attr_len = struct.unpack("!HH", resp[20:24])
    assert attr_type == 0x0020
    assert attr_len == 8
    reserved, family, xport, xip = struct.unpack("!BBHI", resp[24:32])
    assert reserved == 0
    assert family == 0x01
    assert xport ^ 0x2112 == 54321
    assert xip ^ 0x2112A442 == int(ipaddress.IPv4Address("192.168.1.42"))


def test_stun_binding_response_ipv6():
    tx_id = b"\xaa\xbb\xcc\xdd\x11\x22\x33\x44\x55\x66\x77\x88"
    request = struct.pack("!HHI12s", 0x0001, 0, 0x2112A442, tx_id)
    resp = build_stun_binding_response(request, ("2001:db8::1", 40000))
    assert resp is not None
    msg_type, msg_len, cookie = struct.unpack("!HHI", resp[:8])
    assert msg_type == 0x0101
    assert cookie == 0x2112A442
    assert resp[8:20] == tx_id
    assert msg_len == len(resp) - 20

    attr_type, attr_len = struct.unpack("!HH", resp[20:24])
    assert attr_type == 0x0020
    assert attr_len == 20
    reserved, family, xport = struct.unpack("!BBH", resp[24:28])
    assert reserved == 0
    assert family == 0x02
    assert xport ^ 0x2112 == 40000
    mask = struct.pack("!I", 0x2112A442) + tx_id
    decoded = bytes(a ^ b for a, b in zip(resp[28:44], mask))
    assert decoded == ipaddress.IPv6Address("2001:db8::1").packed


def test_stun_binding_response_ipv4_mapped_ipv6_unwraps():
    tx_id = b"\x01" * 12
    request = struct.pack("!HHI12s", 0x0001, 0, 0x2112A442, tx_id)
    resp = build_stun_binding_response(request, ("::ffff:192.168.1.42", 54321))
    assert resp is not None
    _attr_type, attr_len = struct.unpack("!HH", resp[20:24])
    assert attr_len == 8
    _reserved, family, xport, xip = struct.unpack("!BBHI", resp[24:32])
    assert family == 0x01
    assert xport ^ 0x2112 == 54321
    assert xip ^ 0x2112A442 == int(ipaddress.IPv4Address("192.168.1.42"))


def test_stun_binding_response_rejects_invalid_packets():
    assert build_stun_binding_response(b"", ("127.0.0.1", 1234)) is None
    assert build_stun_binding_response(b"\x00" * 19, ("127.0.0.1", 1234)) is None
    tx_id = b"\x00" * 12
    # Wrong message type (not Binding Request)
    wrong_type = struct.pack("!HHI12s", 0x0002, 0, 0x2112A442, tx_id)
    assert build_stun_binding_response(wrong_type, ("127.0.0.1", 1234)) is None
    # Wrong magic cookie
    wrong_cookie = struct.pack("!HHI12s", 0x0001, 0, 0xDEADBEEF, tx_id)
    assert build_stun_binding_response(wrong_cookie, ("127.0.0.1", 1234)) is None


class _StunClientProtocol(asyncio.DatagramProtocol):
    def __init__(self, fut: asyncio.Future[bytes]):
        self.fut = fut

    def datagram_received(self, data: bytes, addr: tuple) -> None:
        if not self.fut.done():
            self.fut.set_result(data)


def test_stun_udp_protocol_loopback():
    async def scenario():
        loop = asyncio.get_running_loop()
        server_transport, _ = await loop.create_datagram_endpoint(
            StunUdpProtocol, local_addr=("127.0.0.1", 0)
        )
        try:
            stun_port = server_transport.get_extra_info("sockname")[1]
            fut: asyncio.Future[bytes] = loop.create_future()
            client_transport, _ = await loop.create_datagram_endpoint(
                lambda: _StunClientProtocol(fut), local_addr=("127.0.0.1", 0)
            )
            try:
                client_port = client_transport.get_extra_info("sockname")[1]
                tx_id = b"\x10\x20\x30\x40\x50\x60\x70\x80\x90\xa0\xb0\xc0"
                request = struct.pack("!HHI12s", 0x0001, 0, 0x2112A442, tx_id)
                client_transport.sendto(request, ("127.0.0.1", stun_port))
                resp = await asyncio.wait_for(fut, timeout=5)
            finally:
                client_transport.close()
        finally:
            server_transport.close()
        return resp, tx_id, client_port

    resp, tx_id, client_port = asyncio.run(scenario())
    assert len(resp) >= 32
    msg_type, _msg_len, cookie = struct.unpack("!HHI", resp[:8])
    assert msg_type == 0x0101
    assert cookie == 0x2112A442
    assert resp[8:20] == tx_id

    attr_type, attr_len = struct.unpack("!HH", resp[20:24])
    assert attr_type == 0x0020
    assert attr_len == 8
    _reserved, family, xport, xip = struct.unpack("!BBHI", resp[24:32])
    assert family == 0x01
    mapped_port = xport ^ 0x2112
    mapped_ip = str(ipaddress.IPv4Address(xip ^ 0x2112A442))
    assert mapped_ip == "127.0.0.1"
    assert mapped_port == client_port


# ---------------------------------------------------------------------------
# Built-in TURN relay, host-only tokens, zero-SSRF peer policy
# ---------------------------------------------------------------------------

_STUN_COOKIE = 0x2112A442
_ATTR_USERNAME = 0x0006
_ATTR_MESSAGE_INTEGRITY = 0x0008
_ATTR_ERROR_CODE = 0x0009
_ATTR_CHANNEL_NUMBER = 0x000C
_ATTR_LIFETIME = 0x000D
_ATTR_XOR_PEER_ADDRESS = 0x0012
_ATTR_DATA = 0x0013
_ATTR_REALM = 0x0014
_ATTR_NONCE = 0x0015
_ATTR_XOR_RELAYED_ADDRESS = 0x0016
_ATTR_REQUESTED_TRANSPORT = 0x0019
_ATTR_XOR_MAPPED_ADDRESS = 0x0020

_TURN_RELAY_MIN = 40000
_TURN_RELAY_MAX = 40031


def _free_udp_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


@pytest.fixture
def turn_app(tmp_path):
    stun_port = _free_udp_port()
    return create_app(
        token=TOKEN,
        web_dir=WEB_DIR,
        ice_servers=[{"urls": ["stun:203.0.113.5:3478"]}],
        telemetry_path=tmp_path / "client_telemetry.jsonl",
        stun_port=stun_port,
        stun_bind_host="127.0.0.1",
        enable_turn=True,
        turn_host="127.0.0.1",
        turn_min_port=_TURN_RELAY_MIN,
        turn_max_port=_TURN_RELAY_MAX,
        turn_secret="unit-test-turn-secret",
    )


def _pack_stun_attr(attr_type: int, value: bytes) -> bytes:
    padding = b"\x00" * ((-len(value)) % 4)
    return struct.pack("!HH", attr_type, len(value)) + value + padding


def _build_stun(
    msg_type: int,
    attrs: list[tuple[int, bytes]],
    tx_id: bytes | None = None,
    key: bytes | None = None,
) -> bytes:
    tx_id = tx_id or os.urandom(12)
    body = b"".join(_pack_stun_attr(t, v) for t, v in attrs)
    if key is not None:
        prefix = (
            struct.pack("!HHI12s", msg_type, len(body) + 24, _STUN_COOKIE, tx_id) + body
        )
        digest = hmac.new(key, prefix, hashlib.sha1).digest()
        body += _pack_stun_attr(_ATTR_MESSAGE_INTEGRITY, digest)
    return struct.pack("!HHI12s", msg_type, len(body), _STUN_COOKIE, tx_id) + body


def _parse_stun(data: bytes) -> tuple[int, bytes, dict[int, bytes]]:
    msg_type, msg_len, _cookie = struct.unpack("!HHI", data[:8])
    tx_id = data[8:20]
    attrs: dict[int, bytes] = {}
    offset = 20
    end = 20 + msg_len
    while offset + 4 <= end:
        attr_type, attr_len = struct.unpack("!HH", data[offset:offset + 4])
        value = data[offset + 4:offset + 4 + attr_len]
        attrs.setdefault(attr_type, value)
        offset += 4 + ((attr_len + 3) & ~3)
    return msg_type, tx_id, attrs


def _decode_error_code(value: bytes) -> int:
    _reserved, error_class, number = struct.unpack("!HBB", value[:4])
    return error_class * 100 + number


def _encode_xor_address(ip: str, port: int, tx_id: bytes) -> bytes:
    addr = ipaddress.ip_address(ip)
    xport = port ^ 0x2112
    if addr.version == 4:
        return struct.pack("!BBHI", 0, 0x01, xport, int(addr) ^ _STUN_COOKIE)
    mask = struct.pack("!I", _STUN_COOKIE) + tx_id
    return struct.pack("!BBH", 0, 0x02, xport) + bytes(
        a ^ b for a, b in zip(addr.packed, mask)
    )


def _decode_xor_address(value: bytes, tx_id: bytes) -> tuple[str, int]:
    _reserved, family, xport = struct.unpack("!BBH", value[:4])
    port = xport ^ 0x2112
    if family == 0x01:
        xip = struct.unpack("!I", value[4:8])[0] ^ _STUN_COOKIE
        return str(ipaddress.IPv4Address(xip)), port
    mask = struct.pack("!I", _STUN_COOKIE) + tx_id
    packed = bytes(a ^ b for a, b in zip(value[4:20], mask))
    return str(ipaddress.IPv6Address(packed)), port


def _verify_stun_integrity(data: bytes, key: bytes) -> bool:
    msg_type, msg_len, _cookie = struct.unpack("!HHI", data[:8])
    tx_id = data[8:20]
    offset = 20
    end = 20 + msg_len
    while offset + 4 <= end:
        attr_type, attr_len = struct.unpack("!HH", data[offset:offset + 4])
        if attr_type == _ATTR_MESSAGE_INTEGRITY:
            value = data[offset + 4:offset + 4 + attr_len]
            if len(value) != 20:
                return False
            prefix = (
                struct.pack(
                    "!HHI12s", msg_type, (offset - 20) + 24, _STUN_COOKIE, tx_id
                )
                + data[20:offset]
            )
            expected = hmac.new(key, prefix, hashlib.sha1).digest()
            return hmac.compare_digest(expected, value)
        offset += 4 + ((attr_len + 3) & ~3)
    return False


class _UdpClientProtocol(asyncio.DatagramProtocol):
    def __init__(self) -> None:
        self.queue: asyncio.Queue[tuple[bytes, tuple]] = asyncio.Queue()
        self.transport = None

    def connection_made(self, transport: asyncio.BaseTransport) -> None:
        self.transport = transport

    def datagram_received(self, data: bytes, addr: tuple) -> None:
        self.queue.put_nowait((data, addr))


async def _udp_recv(proto: _UdpClientProtocol, timeout: float = 5.0) -> tuple[bytes, tuple]:
    return await asyncio.wait_for(proto.queue.get(), timeout=timeout)


async def _open_udp() -> tuple[asyncio.DatagramTransport, _UdpClientProtocol]:
    loop = asyncio.get_running_loop()
    proto = _UdpClientProtocol()
    transport, _ = await loop.create_datagram_endpoint(
        lambda: proto, local_addr=("127.0.0.1", 0)
    )
    return transport, proto


async def _challenge_and_allocate(
    ctrans: asyncio.DatagramTransport,
    cproto: _UdpClientProtocol,
    server_addr: tuple,
) -> tuple[str, str, bytes]:
    """Send an unauthenticated Allocate and return (realm, nonce, tx_id)."""
    tx_id = os.urandom(12)
    request = _build_stun(
        0x0003, [(_ATTR_REQUESTED_TRANSPORT, b"\x11\x00\x00\x00")], tx_id=tx_id
    )
    ctrans.sendto(request, server_addr)
    data, _ = await _udp_recv(cproto)
    msg_type, rtx, attrs = _parse_stun(data)
    assert msg_type == 0x0113
    assert rtx == tx_id
    assert _decode_error_code(attrs[_ATTR_ERROR_CODE]) == 401
    return attrs[_ATTR_REALM].decode(), attrs[_ATTR_NONCE].decode(), tx_id


async def _turn_relay_scenario(
    server_port: int, username: str, key: bytes, realm: str
) -> None:
    ctrans, cproto = await _open_udp()
    ptrans, pproto = await _open_udp()
    try:
        client_port = ctrans.get_extra_info("sockname")[1]
        peer_addr = ptrans.get_extra_info("sockname")
        server_addr = ("127.0.0.1", server_port)

        # 1. Unauthenticated STUN Binding
        tx_id = os.urandom(12)
        ctrans.sendto(_build_stun(0x0001, [], tx_id=tx_id), server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, rtx, attrs = _parse_stun(data)
        assert msg_type == 0x0101
        assert rtx == tx_id
        mapped_ip, mapped_port = _decode_xor_address(
            attrs[_ATTR_XOR_MAPPED_ADDRESS], rtx
        )
        assert mapped_ip == "127.0.0.1"
        assert mapped_port == client_port

        # 2. Allocate without credentials -> 401 challenge
        challenge_realm, nonce, _ = await _challenge_and_allocate(
            ctrans, cproto, server_addr
        )
        assert challenge_realm == realm
        auth_attrs = [
            (_ATTR_USERNAME, username.encode("utf-8")),
            (_ATTR_REALM, realm.encode("utf-8")),
            (_ATTR_NONCE, nonce.encode("utf-8")),
        ]

        # 3. Authenticated Allocate -> XOR-RELAYED-ADDRESS inside relay range
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0003,
            [(_ATTR_REQUESTED_TRANSPORT, b"\x11\x00\x00\x00")] + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, rtx, attrs = _parse_stun(data)
        assert msg_type == 0x0103
        assert rtx == tx_id
        relay_ip, relay_port = _decode_xor_address(
            attrs[_ATTR_XOR_RELAYED_ADDRESS], rtx
        )
        assert relay_ip == "127.0.0.1"
        assert _TURN_RELAY_MIN <= relay_port <= _TURN_RELAY_MAX
        mapped_ip, mapped_port = _decode_xor_address(
            attrs[_ATTR_XOR_MAPPED_ADDRESS], rtx
        )
        assert mapped_ip == "127.0.0.1"
        assert mapped_port == client_port
        assert _ATTR_LIFETIME in attrs
        assert _verify_stun_integrity(data, key)

        # 4. CreatePermission for loopback peer
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0008,
            [
                (
                    _ATTR_XOR_PEER_ADDRESS,
                    _encode_xor_address(peer_addr[0], peer_addr[1], tx_id),
                )
            ]
            + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, _attrs = _parse_stun(data)
        assert msg_type == 0x0108
        assert _verify_stun_integrity(data, key)

        # 5. Send Indication -> peer receives data from relay address
        payload = b"hello-from-turn-client"
        tx_id = os.urandom(12)
        indication = _build_stun(
            0x0016,
            [
                (
                    _ATTR_XOR_PEER_ADDRESS,
                    _encode_xor_address(peer_addr[0], peer_addr[1], tx_id),
                ),
                (_ATTR_DATA, payload),
            ],
            tx_id=tx_id,
        )
        ctrans.sendto(indication, server_addr)
        pdata, pfrom = await _udp_recv(pproto)
        assert pdata == payload
        assert pfrom == (relay_ip, relay_port)

        # 6. Peer -> relay -> Data Indication back to client
        reply = b"hello-from-peer"
        ptrans.sendto(reply, (relay_ip, relay_port))
        data, _ = await _udp_recv(cproto)
        msg_type, rtx, attrs = _parse_stun(data)
        assert msg_type == 0x0017
        ind_ip, ind_port = _decode_xor_address(attrs[_ATTR_XOR_PEER_ADDRESS], rtx)
        assert (ind_ip, ind_port) == (peer_addr[0], peer_addr[1])
        assert attrs[_ATTR_DATA] == reply

        # 7. ChannelBind then ChannelData both directions
        channel = 0x4001
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0009,
            [
                (_ATTR_CHANNEL_NUMBER, struct.pack("!HH", channel, 0)),
                (
                    _ATTR_XOR_PEER_ADDRESS,
                    _encode_xor_address(peer_addr[0], peer_addr[1], tx_id),
                ),
            ]
            + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, _attrs = _parse_stun(data)
        assert msg_type == 0x0109
        assert _verify_stun_integrity(data, key)

        payload2 = b"channel-data-to-peer"
        ctrans.sendto(
            struct.pack("!HH", channel, len(payload2)) + payload2, server_addr
        )
        pdata, _ = await _udp_recv(pproto)
        assert pdata == payload2

        reply2 = b"channel-data-to-client"
        ptrans.sendto(reply2, (relay_ip, relay_port))
        data, _ = await _udp_recv(cproto)
        recv_channel, recv_len = struct.unpack("!HH", data[:4])
        assert recv_channel == channel
        assert data[4:4 + recv_len] == reply2

        # 8. Refresh(0) tears the allocation down
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0004,
            [(_ATTR_LIFETIME, struct.pack("!I", 0))] + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, attrs = _parse_stun(data)
        assert msg_type == 0x0104
        assert struct.unpack("!I", attrs[_ATTR_LIFETIME][:4])[0] == 0
        assert _verify_stun_integrity(data, key)

        # Allocation is gone: CreatePermission now returns 437 Allocation Mismatch
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0008,
            [
                (
                    _ATTR_XOR_PEER_ADDRESS,
                    _encode_xor_address(peer_addr[0], peer_addr[1], tx_id),
                )
            ]
            + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, attrs = _parse_stun(data)
        assert msg_type == 0x0118
        assert _decode_error_code(attrs[_ATTR_ERROR_CODE]) == 437
    finally:
        ctrans.close()
        ptrans.close()


async def _turn_ssrf_scenario(server_port: int, username: str, key: bytes) -> None:
    ctrans, cproto = await _open_udp()
    ptrans, _pproto = await _open_udp()
    try:
        peer_port = ptrans.get_extra_info("sockname")[1]
        server_addr = ("127.0.0.1", server_port)
        realm, nonce, _ = await _challenge_and_allocate(ctrans, cproto, server_addr)
        auth_attrs = [
            (_ATTR_USERNAME, username.encode("utf-8")),
            (_ATTR_REALM, realm.encode("utf-8")),
            (_ATTR_NONCE, nonce.encode("utf-8")),
        ]

        tx_id = os.urandom(12)
        request = _build_stun(
            0x0003,
            [(_ATTR_REQUESTED_TRANSPORT, b"\x11\x00\x00\x00")] + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, _attrs = _parse_stun(data)
        assert msg_type == 0x0103

        # CreatePermission to an external unauthenticated IP -> 403
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0008,
            [
                (
                    _ATTR_XOR_PEER_ADDRESS,
                    _encode_xor_address("8.8.8.8", 3478, tx_id),
                )
            ]
            + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, attrs = _parse_stun(data)
        assert msg_type == 0x0118
        assert _decode_error_code(attrs[_ATTR_ERROR_CODE]) == 403

        # ChannelBind to privileged port 53 -> 403
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0009,
            [
                (_ATTR_CHANNEL_NUMBER, struct.pack("!HH", 0x4002, 0)),
                (
                    _ATTR_XOR_PEER_ADDRESS,
                    _encode_xor_address("127.0.0.1", 53, tx_id),
                ),
            ]
            + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, attrs = _parse_stun(data)
        assert msg_type == 0x0119
        assert _decode_error_code(attrs[_ATTR_ERROR_CODE]) == 403

        # ChannelBind to an allowed peer on port >= 1024 -> success
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0009,
            [
                (_ATTR_CHANNEL_NUMBER, struct.pack("!HH", 0x4003, 0)),
                (
                    _ATTR_XOR_PEER_ADDRESS,
                    _encode_xor_address("127.0.0.1", peer_port, tx_id),
                ),
            ]
            + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, _attrs = _parse_stun(data)
        assert msg_type == 0x0109

        # CreatePermission to allowed loopback peer -> success
        tx_id = os.urandom(12)
        request = _build_stun(
            0x0008,
            [
                (
                    _ATTR_XOR_PEER_ADDRESS,
                    _encode_xor_address("127.0.0.1", peer_port, tx_id),
                )
            ]
            + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, _attrs = _parse_stun(data)
        assert msg_type == 0x0108

        tx_id = os.urandom(12)
        request = _build_stun(
            0x0004,
            [(_ATTR_LIFETIME, struct.pack("!I", 0))] + auth_attrs,
            tx_id=tx_id,
            key=key,
        )
        ctrans.sendto(request, server_addr)
        data, _ = await _udp_recv(cproto)
        msg_type, _rtx, _attrs = _parse_stun(data)
        assert msg_type == 0x0104
    finally:
        ctrans.close()
        ptrans.close()


def _find_turn_entry(ice_servers: list[dict]) -> dict:
    turns = []
    for entry in ice_servers:
        urls = entry.get("urls")
        url_list = urls if isinstance(urls, list) else [urls]
        if any(isinstance(u, str) and u.startswith("turn:") for u in url_list):
            turns.append(entry)
    assert len(turns) == 1, ice_servers
    return turns[0]


def test_host_only_token_allows_register_but_rejects_client_auth(tmp_path):
    master = "master-token"
    host_token = "host-only-token"
    app = create_app(
        token=master,
        web_dir=WEB_DIR,
        ice_servers=[],
        telemetry_path=tmp_path / "client_telemetry.jsonl",
        host_tokens=[host_token],
    )
    with TestClient(app) as c:
        # Restricted host token is accepted by register
        with c.websocket_connect("/ws") as ws:
            ws.send_json(register_msg("host-restricted", token=host_token))
            msg = ws.receive_json()
            assert msg["type"] == "registered"
            assert msg["hostId"] == "host-restricted"

        # Master token is accepted by register
        with c.websocket_connect("/ws") as ws:
            ws.send_json(register_msg("host-master", token=master))
            assert ws.receive_json()["type"] == "registered"

        # Restricted host token is rejected by client auth (web/tablet)
        with c.websocket_connect("/ws") as ws:
            ws.send_json(auth_msg(token=host_token))
            msg = ws.receive_json()
            assert msg == {
                "type": "error",
                "code": "unauthorized",
                "message": "Invalid token",
            }
            with pytest.raises(WebSocketDisconnect) as exc:
                ws.receive_json()
            assert exc.value.code == 4003

        # Master token works for client auth too
        with c.websocket_connect("/ws") as ws:
            ws.send_json(auth_msg(token=master))
            msg = ws.receive_json()
            assert msg["type"] == "auth_ok"
            assert msg["clientId"].startswith("c-")


def test_turn_credentials_not_leaked_in_public_config_but_delivered_on_auth(
    turn_app,
):
    with TestClient(turn_app) as c:
        hub = turn_app.state.hub
        assert hub.turn_server is not None
        bound_port = hub.turn_server.port_bound
        assert isinstance(bound_port, int) and bound_port > 0
        assert turn_app.state.stun_port_bound == bound_port

        public = c.get("/api/config")
        assert public.status_code == 200
        body = public.json()
        assert body == {"iceServers": [{"urls": ["stun:203.0.113.5:3478"]}]}
        assert "turn:" not in json.dumps(body)
        assert "credential" not in json.dumps(body)

        expected_url = f"turn:127.0.0.1:{bound_port}?transport=udp"

        def check_turn(ice_servers):
            entry = _find_turn_entry(ice_servers)
            assert entry["urls"] == [expected_url]
            assert isinstance(entry["username"], str) and entry["username"]
            assert isinstance(entry["credential"], str) and entry["credential"]
            return entry

        with c.websocket_connect("/ws") as hws:
            hws.send_json(register_msg("turn-host"))
            reg = hws.receive_json()
            assert reg["type"] == "registered"
            host_entry = check_turn(reg["iceServers"])
            # Non-secret STUN entry stays alongside the TURN entry
            assert {"urls": ["stun:203.0.113.5:3478"]} in reg["iceServers"]

            with c.websocket_connect("/ws") as cws:
                cws.send_json(auth_msg())
                aok = cws.receive_json()
                assert aok["type"] == "auth_ok"
                client_entry = check_turn(aok["iceServers"])

                cws.send_json({"type": "connect", "hostId": "turn-host"})
                cc = hws.receive_json()
                assert cc["type"] == "client_connect"
                check_turn(cc["iceServers"])

                hws.send_json(
                    {
                        "type": "offer",
                        "targetId": aok["clientId"],
                        "sdp": "v=0\r\nOFFER",
                    }
                )
                offer = cws.receive_json()
                assert offer["type"] == "offer"
                offer_entry = check_turn(offer["iceServers"])
                assert offer_entry["username"]
                # Host and client credentials are issued per identity
                assert host_entry["username"] != client_entry["username"]
    assert turn_app.state.turn_server is None
    assert hub.turn_server is None


def test_turn_allocate_auth_and_relay_loopback(turn_app):
    with TestClient(turn_app) as c:
        hub = turn_app.state.hub
        turn_srv = hub.turn_server
        assert turn_srv is not None
        entry = _find_turn_entry(hub.ice_servers_for("test-identity"))
        username = entry["username"]
        credential = entry["credential"]
        realm = turn_srv.credential_factory.realm
        key = turn_srv.credential_factory.long_term_key(username, credential)
        port_bound = turn_srv.port_bound
        assert port_bound and 0 < port_bound < 65536

        asyncio.run(_turn_relay_scenario(port_bound, username, key, realm))

        assert turn_srv.active_allocations == 0
        assert c.get("/api/health").json() == {"status": "ok", "hosts": 0}


class _FakeClientAddr:
    def __init__(self, host: str) -> None:
        self.host = host


class _FakeWs:
    def __init__(self, host: str) -> None:
        self.client = _FakeClientAddr(host)


def test_turn_ssrf_peer_policy_blocks_unauthorized_and_privileged_targets(
    turn_app,
):
    # Deterministic hub-level policy checks (non-loopback client scenarios)
    hub = SignalingHub(token="policy-token")
    assert hub.allowed_turn_peer_ips() == set()
    assert hub.is_turn_peer_allowed("192.168.1.50", "127.0.0.1", 0) is False
    assert hub.is_turn_peer_allowed("192.168.1.50", "127.0.0.1", 40000) is False
    assert hub.is_turn_peer_allowed("192.168.1.50", "8.8.8.8", 3478) is False
    assert hub.is_turn_peer_allowed("192.168.1.50", "224.0.0.1", 3478) is False
    assert hub.is_turn_peer_allowed("192.168.1.50", "169.254.1.1", 3478) is False
    assert hub.is_turn_peer_allowed("not-an-ip", "8.8.8.8", 3478) is False

    # Online authenticated peers become allowed targets on port >= 1024
    hub.hosts["fake-host"] = Conn(ws=_FakeWs("114.214.197.80"))
    hub.clients["fake-client"] = Conn(ws=_FakeWs("114.214.197.81"))
    assert hub.allowed_turn_peer_ips() == {"114.214.197.80", "114.214.197.81"}
    assert hub.is_turn_peer_allowed("114.214.197.80", "114.214.197.81", 40000) is True
    assert hub.is_turn_peer_allowed("114.214.197.80", "114.214.197.81", 0) is True
    assert hub.is_turn_peer_allowed("114.214.197.80", "114.214.197.81", 53) is False
    assert hub.is_turn_peer_allowed("114.214.197.80", "8.8.8.8", 40000) is False
    assert hub.is_turn_peer_allowed("114.214.197.80", "114.214.197.80", 40000) is True

    with TestClient(turn_app) as c:
        live_hub = turn_app.state.hub
        turn_srv = live_hub.turn_server
        assert turn_srv is not None
        entry = _find_turn_entry(live_hub.ice_servers_for("ssrf-identity"))
        username = entry["username"]
        credential = entry["credential"]
        key = turn_srv.credential_factory.long_term_key(username, credential)
        port_bound = turn_srv.port_bound
        assert port_bound

        asyncio.run(_turn_ssrf_scenario(port_bound, username, key))
        assert turn_srv.active_allocations == 0
        assert c.get("/api/health").json() == {"status": "ok", "hosts": 0}


class _FakeTurnServer:
    relay_advertise_ip = "114.214.197.80"
    relay_port_range = (50000, 50031)


def test_relay_to_relay_policy_allows_only_own_relay_port_range():
    hub = SignalingHub(token="t", turn_server=_FakeTurnServer())
    assert hub.is_turn_peer_allowed("114.214.197.90", "114.214.197.80", 50000) is True
    assert hub.is_turn_peer_allowed("114.214.197.90", "114.214.197.80", 50031) is True
    assert hub.is_turn_peer_allowed("114.214.197.90", "114.214.197.80", 0) is True
    assert hub.is_turn_peer_allowed("114.214.197.90", "114.214.197.80", 49999) is False
    assert hub.is_turn_peer_allowed("114.214.197.90", "114.214.197.80", 50032) is False

