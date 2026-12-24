"""Automated tests for CampusDesk signaling server."""

from __future__ import annotations

import asyncio
import ipaddress
import json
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
