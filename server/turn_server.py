"""Built-in zero-SSRF RFC 5389 STUN + RFC 5766 TURN UDP server."""

import asyncio
import base64
import hashlib
import hmac
import ipaddress
import os
import secrets
import socket
import struct
import time
import zlib
from collections.abc import Callable

STUN_MAGIC_COOKIE = 0x2112A442
DEFAULT_TURN_REALM = "campusdesk"

_MAGIC_COOKIE_BYTES = struct.pack("!I", STUN_MAGIC_COOKIE)
_FINGERPRINT_XOR = 0x5354554E

ATTR_USERNAME = 0x0006
ATTR_MESSAGE_INTEGRITY = 0x0008
ATTR_ERROR_CODE = 0x0009
ATTR_CHANNEL_NUMBER = 0x000C
ATTR_LIFETIME = 0x000D
ATTR_XOR_PEER_ADDRESS = 0x0012
ATTR_DATA = 0x0013
ATTR_REALM = 0x0014
ATTR_NONCE = 0x0015
ATTR_XOR_RELAYED_ADDRESS = 0x0016
ATTR_REQUESTED_TRANSPORT = 0x0019
ATTR_XOR_MAPPED_ADDRESS = 0x0020
ATTR_FINGERPRINT = 0x8028

_MSG_BINDING_REQUEST = 0x0001
_MSG_ALLOCATE_REQUEST = 0x0003
_MSG_REFRESH_REQUEST = 0x0004
_MSG_CREATE_PERMISSION_REQUEST = 0x0008
_MSG_CHANNEL_BIND_REQUEST = 0x0009
_MSG_SEND_INDICATION = 0x0016
_MSG_DATA_INDICATION = 0x0017

_NONCE_ROTATE_SECONDS = 300.0
_NONCE_VALID_SECONDS = 600.0
_PERMISSION_TTL_SECONDS = 300.0
_CHANNEL_TTL_SECONDS = 600.0

_SAFE_IDENTITY_CHARS = frozenset(
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-"
)

_ERROR_REASONS = {
    400: "Bad Request",
    401: "Unauthorized",
    403: "Forbidden",
    437: "Allocation Mismatch",
    438: "Stale Nonce",
    441: "Wrong Credentials",
    442: "Unsupported Transport Protocol",
    486: "Allocation Quota Reached",
    508: "Insufficient Capacity",
}


def normalize_ip(addr: str) -> str | None:
    """Normalize an IPv4/IPv6 address, unwrapping IPv4-mapped IPv6 and stripping zone IDs."""
    if not isinstance(addr, str):
        return None
    text = addr.strip()
    if not text:
        return None
    if "%" in text:
        text = text.split("%", 1)[0]
    try:
        ip = ipaddress.ip_address(text)
    except ValueError:
        return None
    if isinstance(ip, ipaddress.IPv6Address) and ip.ipv4_mapped is not None:
        ip = ip.ipv4_mapped
    return str(ip)


def _encode_xor_address(ip: str, port: int, tx_id: bytes) -> bytes | None:
    norm = normalize_ip(ip)
    if norm is None:
        return None
    if not isinstance(port, int) or port < 0 or port > 0xFFFF:
        return None
    addr = ipaddress.ip_address(norm)
    xport = port ^ 0x2112
    if addr.version == 4:
        xip = int(addr) ^ STUN_MAGIC_COOKIE
        return struct.pack("!BBHI", 0, 0x01, xport, xip)
    mask = _MAGIC_COOKIE_BYTES + tx_id
    xip_bytes = bytes(a ^ b for a, b in zip(addr.packed, mask))
    return struct.pack("!BBH", 0, 0x02, xport) + xip_bytes


def _decode_xor_address(value: bytes, tx_id: bytes) -> tuple[str, int] | None:
    if len(value) < 4:
        return None
    _reserved, family, xport = struct.unpack("!BBH", value[:4])
    port = xport ^ 0x2112
    if family == 0x01:
        if len(value) < 8:
            return None
        xip = struct.unpack("!I", value[4:8])[0] ^ STUN_MAGIC_COOKIE
        return str(ipaddress.IPv4Address(xip)), port
    if family == 0x02:
        if len(value) < 20:
            return None
        mask = _MAGIC_COOKIE_BYTES + tx_id
        packed = bytes(a ^ b for a, b in zip(value[4:20], mask))
        ip = ipaddress.IPv6Address(packed)
        norm = normalize_ip(str(ip))
        if norm is None:
            return None
        return norm, port
    return None


def pack_attr(attr_type: int, value: bytes) -> bytes:
    padding = b"\x00" * ((-len(value)) % 4)
    return struct.pack("!HH", attr_type, len(value)) + value + padding


class _StunMessage:
    __slots__ = ("msg_type", "msg_len", "tx_id", "attrs")

    def __init__(self, msg_type: int, msg_len: int, tx_id: bytes, attrs: list) -> None:
        self.msg_type = msg_type
        self.msg_len = msg_len
        self.tx_id = tx_id
        self.attrs = attrs  # list of (attr_type, value, attr_offset)


def parse_stun(data: bytes) -> _StunMessage | None:
    if len(data) < 20:
        return None
    msg_type, msg_len, cookie = struct.unpack("!HHI", data[:8])
    if cookie != STUN_MAGIC_COOKIE:
        return None
    if msg_len % 4 != 0:
        return None
    end = 20 + msg_len
    if end > len(data):
        return None
    tx_id = data[8:20]
    attrs: list[tuple[int, bytes, int]] = []
    offset = 20
    while offset < end:
        if offset + 4 > end:
            return None
        attr_type, attr_len = struct.unpack("!HH", data[offset:offset + 4])
        value_start = offset + 4
        value_end = value_start + attr_len
        if value_end > end:
            return None
        attrs.append((attr_type, data[value_start:value_end], offset))
        offset = value_start + ((attr_len + 3) & ~3)
    return _StunMessage(msg_type, msg_len, tx_id, attrs)


def _get_attr(msg: _StunMessage, attr_type: int) -> bytes | None:
    for atype, value, _offset in msg.attrs:
        if atype == attr_type:
            return value
    return None


def _get_attr_utf8(msg: _StunMessage, attr_type: int) -> str | None:
    value = _get_attr(msg, attr_type)
    if value is None:
        return None
    try:
        return value.decode("utf-8")
    except UnicodeDecodeError:
        return None


def verify_message_integrity(data: bytes, msg: _StunMessage, key: bytes) -> bool:
    for attr_type, value, offset in msg.attrs:
        if attr_type != ATTR_MESSAGE_INTEGRITY:
            continue
        if len(value) != 20:
            return False
        mi_msg_len = (offset - 20) + 24
        prefix = (
            struct.pack("!HHI12s", msg.msg_type, mi_msg_len, STUN_MAGIC_COOKIE, msg.tx_id)
            + data[20:offset]
        )
        expected = hmac.new(key, prefix, hashlib.sha1).digest()
        return hmac.compare_digest(expected, value)
    return False


def build_stun_message(
    msg_type: int,
    tx_id: bytes,
    attrs: list[tuple[int, bytes]],
    key: bytes | None = None,
    fingerprint: bool = True,
) -> bytes:
    body = b"".join(pack_attr(attr_type, value) for attr_type, value in attrs)
    if key is not None:
        mi_len = len(body) + 24
        prefix = struct.pack("!HHI12s", msg_type, mi_len, STUN_MAGIC_COOKIE, tx_id) + body
        digest = hmac.new(key, prefix, hashlib.sha1).digest()
        body += pack_attr(ATTR_MESSAGE_INTEGRITY, digest)
    if fingerprint:
        final_len = len(body) + 8
        fp_prefix = struct.pack("!HHI12s", msg_type, final_len, STUN_MAGIC_COOKIE, tx_id) + body
        fp = (zlib.crc32(fp_prefix) & 0xFFFFFFFF) ^ _FINGERPRINT_XOR
        return fp_prefix + pack_attr(ATTR_FINGERPRINT, struct.pack("!I", fp))
    return struct.pack("!HHI12s", msg_type, len(body), STUN_MAGIC_COOKIE, tx_id) + body


def _response_type(request_type: int, error: bool = False) -> int:
    return (request_type & 0x000F) | (0x0110 if error else 0x0100)


def _is_udp_requested_transport(value: bytes | None) -> bool:
    return value is not None and len(value) == 4 and value[0] == 17


def _error_code_value(code: int, reason: str) -> bytes:
    return struct.pack("!HBB", 0, code // 100, code % 100) + reason.encode("utf-8")


def build_stun_binding_response(request: bytes, addr: tuple) -> bytes | None:
    """Build an RFC 5389 Binding Success Response with XOR-MAPPED-ADDRESS."""
    if len(request) < 20:
        return None
    msg_type, msg_len, cookie = struct.unpack("!HHI", request[:8])
    if msg_type != _MSG_BINDING_REQUEST or cookie != STUN_MAGIC_COOKIE:
        return None
    if msg_len % 4 != 0 or 20 + msg_len > len(request):
        return None
    tx_id = request[8:20]
    try:
        ip = normalize_ip(addr[0])
        port = int(addr[1])
    except (IndexError, TypeError, ValueError):
        return None
    if ip is None:
        return None
    value = _encode_xor_address(ip, port, tx_id)
    if value is None:
        return None
    return build_stun_message(
        0x0101,
        tx_id,
        [(ATTR_XOR_MAPPED_ADDRESS, value)],
        key=None,
        fingerprint=False,
    )


class TurnCredentialFactory:
    def __init__(
        self,
        secret: bytes | None = None,
        realm: str = DEFAULT_TURN_REALM,
        ttl_seconds: int = 3600,
    ) -> None:
        if isinstance(secret, (bytes, bytearray)) and len(secret) > 0:
            self._secret = bytes(secret)
        else:
            self._secret = os.urandom(32)
        self._realm = str(realm)
        self.ttl_seconds = int(ttl_seconds)

    @property
    def realm(self) -> str:
        return self._realm

    def issue(self, identity: str, ttl_seconds: int | None = None) -> tuple[str, str]:
        ttl = self.ttl_seconds if ttl_seconds is None else int(ttl_seconds)
        expiry = int(time.time()) + ttl
        raw = "" if identity is None else str(identity)
        safe = "".join(ch for ch in raw if ch in _SAFE_IDENTITY_CHARS)[:48]
        if not safe:
            safe = "client"
        username = f"{expiry}:{safe}"
        credential = base64.b64encode(
            hmac.new(self._secret, username.encode("utf-8"), hashlib.sha1).digest()
        ).decode("ascii")
        return username, credential

    def password_for_username(self, username: str, now: float | None = None) -> str | None:
        if not isinstance(username, str):
            return None
        expiry_str, sep, ident = username.partition(":")
        if not sep or not ident:
            return None
        if not expiry_str.isdigit():
            return None
        expiry = int(expiry_str)
        current = time.time() if now is None else float(now)
        if expiry <= current:
            return None
        return base64.b64encode(
            hmac.new(self._secret, username.encode("utf-8"), hashlib.sha1).digest()
        ).decode("ascii")

    def long_term_key(self, username: str, password: str) -> bytes:
        return hashlib.md5(
            f"{username}:{self._realm}:{password}".encode("utf-8"),
            usedforsecurity=False,
        ).digest()


class _Allocation:
    __slots__ = (
        "client_ip",
        "client_port",
        "client_addr",
        "username",
        "allocate_tx_id",
        "allocate_response",
        "relay_transport",
        "relay_port",
        "relay_family",
        "permissions",
        "ch_to_peer",
        "peer_to_ch",
        "expires_at",
    )

    def __init__(self, client_ip: str, client_port: int, client_addr: tuple, username: str) -> None:
        self.client_ip = client_ip
        self.client_port = client_port
        self.client_addr = client_addr
        self.username = username
        self.allocate_tx_id = b""
        self.allocate_response: bytes | None = None
        self.relay_transport: asyncio.DatagramTransport | None = None
        self.relay_port = 0
        self.relay_family = socket.AF_INET
        self.permissions: dict[str, float] = {}
        self.ch_to_peer: dict[int, tuple[str, int, float]] = {}
        self.peer_to_ch: dict[tuple[str, int], tuple[int, float]] = {}
        self.expires_at = 0.0


class _RelayProtocol(asyncio.DatagramProtocol):
    def __init__(self, server: "StunTurnServer", alloc: _Allocation) -> None:
        self._server = server
        self._alloc = alloc

    def datagram_received(self, data: bytes, addr: tuple) -> None:
        self._server._handle_relay_datagram(self._alloc, data, addr)

    def error_received(self, exc: Exception) -> None:
        return


class _TurnServerProtocol(asyncio.DatagramProtocol):
    def __init__(self, server: "StunTurnServer") -> None:
        self._server = server
        self.transport: asyncio.DatagramTransport | None = None

    def connection_made(self, transport: asyncio.BaseTransport) -> None:
        self.transport = transport  # type: ignore[assignment]
        self._server._set_transport(self.transport)

    def datagram_received(self, data: bytes, addr: tuple) -> None:
        transport = self.transport
        if transport is not None:
            self._server._handle_datagram(data, addr, transport)

    def error_received(self, exc: Exception) -> None:
        return

    def connection_lost(self, exc: Exception | None) -> None:
        self._server._transport_lost(self)


class StunTurnServer:
    def __init__(
        self,
        bind_host: str = "0.0.0.0",
        port: int = 3478,
        enable_turn: bool = True,
        relay_bind_host: str = "0.0.0.0",
        relay_advertise_ip: str = "127.0.0.1",
        relay_min_port: int = 50000,
        relay_max_port: int = 50031,
        credential_factory: TurnCredentialFactory | None = None,
        peer_policy: Callable[[str, str, int], bool] | None = None,
        max_allocations: int = 16,
        max_allocations_per_ip: int = 4,
        max_lifetime: int = 600,
    ) -> None:
        self.bind_host = bind_host
        self.port = int(port)
        self.enable_turn = bool(enable_turn)
        self.relay_bind_host = relay_bind_host
        norm_advertise = normalize_ip(relay_advertise_ip)
        self._relay_advertise_ip = norm_advertise if norm_advertise is not None else str(relay_advertise_ip)
        self.relay_min_port = int(relay_min_port)
        self.relay_max_port = int(relay_max_port)
        self._factory = credential_factory if credential_factory is not None else TurnCredentialFactory()
        self._peer_policy = peer_policy
        self.max_allocations = int(max_allocations)
        self.max_allocations_per_ip = int(max_allocations_per_ip)
        self.max_lifetime = int(max_lifetime)

        self._loop: asyncio.AbstractEventLoop | None = None
        self._transport: asyncio.DatagramTransport | None = None
        self._port_bound: int | None = None
        self._reaper_task: asyncio.Task | None = None
        self._tasks: set[asyncio.Task] = set()
        self._pending_alloc: dict[tuple[str, int], bytes] = {}
        self._closed = False

        self._allocations: dict[tuple[str, int], _Allocation] = {}
        self._used_relay_ports: set[int] = set()

        self._nonce_current: str | None = None
        self._nonce_previous: str | None = None
        self._nonce_current_created = 0.0
        self._nonce_prev_expires = 0.0

    @property
    def port_bound(self) -> int | None:
        return self._port_bound

    @property
    def relay_advertise_ip(self) -> str:
        return self._relay_advertise_ip

    @property
    def relay_port_range(self) -> tuple[int, int]:
        return (self.relay_min_port, self.relay_max_port)

    @property
    def credential_factory(self) -> TurnCredentialFactory:
        return self._factory

    @property
    def active_allocations(self) -> int:
        return len(self._allocations)

    async def start(self, loop: asyncio.AbstractEventLoop | None = None) -> int:
        if loop is None:
            loop = asyncio.get_running_loop()
        self._loop = loop
        self._closed = False
        transport, _protocol = await loop.create_datagram_endpoint(
            lambda: _TurnServerProtocol(self),
            local_addr=(self.bind_host, self.port),
        )
        self._transport = transport
        self._port_bound = int(transport.get_extra_info("sockname")[1])
        self._reaper_task = loop.create_task(self._reaper_loop())
        return self._port_bound

    def close(self) -> None:
        self._closed = True
        reaper = self._reaper_task
        self._reaper_task = None
        if reaper is not None and not reaper.done():
            reaper.cancel()
        for task in list(self._tasks):
            if not task.done():
                task.cancel()
        self._tasks.clear()
        for key in list(self._allocations.keys()):
            self._drop_allocation(key)
        self._allocations.clear()
        self._used_relay_ports.clear()
        self._pending_alloc.clear()
        transport = self._transport
        self._transport = None
        self._port_bound = None
        if transport is not None:
            try:
                transport.close()
            except Exception:
                pass

    # ------------------------------------------------------------------ transport hooks

    def _set_transport(self, transport: asyncio.DatagramTransport) -> None:
        self._transport = transport

    def _transport_lost(self, protocol: _TurnServerProtocol) -> None:
        if self._transport is protocol.transport:
            self._transport = None

    def _send(self, packet: bytes, addr: tuple) -> None:
        transport = self._transport
        if transport is None:
            return
        try:
            transport.sendto(packet, addr)
        except (OSError, RuntimeError):
            pass

    def _client_key(self, addr: tuple) -> tuple[str, int] | None:
        try:
            ip = normalize_ip(addr[0])
            port = int(addr[1])
        except (IndexError, TypeError, ValueError):
            return None
        if ip is None or port < 0 or port > 0xFFFF:
            return None
        return (ip, port)

    # ------------------------------------------------------------------ nonce handling

    def _refresh_nonce(self, now: float) -> str:
        current = self._nonce_current
        if current is None or (now - self._nonce_current_created) >= _NONCE_ROTATE_SECONDS:
            if current is not None:
                self._nonce_previous = current
                self._nonce_prev_expires = self._nonce_current_created + _NONCE_VALID_SECONDS
            self._nonce_current = secrets.token_hex(16)
            self._nonce_current_created = now
        return self._nonce_current

    def _nonce_is_valid(self, nonce: str, now: float) -> bool:
        self._refresh_nonce(now)
        if nonce == self._nonce_current:
            return True
        if self._nonce_previous is not None and nonce == self._nonce_previous:
            return now <= self._nonce_prev_expires
        return False

    # ------------------------------------------------------------------ peer policy

    def _is_peer_allowed(self, client_ip: str, peer_ip: str, peer_port: int) -> bool:
        try:
            client_obj = ipaddress.ip_address(client_ip)
            peer_obj = ipaddress.ip_address(peer_ip)
        except ValueError:
            return False
        if isinstance(client_obj, ipaddress.IPv6Address) and client_obj.ipv4_mapped is not None:
            client_obj = client_obj.ipv4_mapped
        if isinstance(peer_obj, ipaddress.IPv6Address) and peer_obj.ipv4_mapped is not None:
            peer_obj = peer_obj.ipv4_mapped
        if peer_obj.is_multicast or peer_obj.is_unspecified or peer_obj.is_link_local:
            return False
        if isinstance(peer_obj, ipaddress.IPv4Address) and int(peer_obj) == 0xFFFFFFFF:
            return False
        if peer_port != 0 and (peer_port < 1024 or peer_port > 65535):
            return False
        if peer_obj.is_loopback and not client_obj.is_loopback:
            return False
        if self._peer_policy is not None:
            try:
                if not bool(self._peer_policy(str(client_obj), str(peer_obj), peer_port)):
                    return False
            except Exception:
                return False
        return True

    # ------------------------------------------------------------------ datagram dispatch

    def _handle_datagram(self, data: bytes, addr: tuple, transport) -> None:
        if not data:
            return
        if len(data) >= 4 and (data[0] & 0xC0) == 0x40:
            if self.enable_turn:
                self._handle_channel_data(data, addr)
            return
        parsed = parse_stun(data)
        if parsed is None:
            return
        if parsed.msg_type == _MSG_BINDING_REQUEST:
            resp = build_stun_binding_response(data, addr)
            if resp is not None:
                self._send(resp, addr)
            return
        if not self.enable_turn:
            return
        if parsed.msg_type == _MSG_ALLOCATE_REQUEST:
            key = self._client_key(addr)
            loop = self._loop
            if key is None or loop is None or self._closed:
                return
            if key in self._pending_alloc:
                return
            self._pending_alloc[key] = parsed.tx_id
            task = loop.create_task(self._allocate_task(data, parsed, addr, key))
            self._tasks.add(task)
            task.add_done_callback(self._tasks.discard)
            return
        if parsed.msg_type == _MSG_REFRESH_REQUEST:
            resp = self._handle_refresh(data, parsed, addr)
        elif parsed.msg_type == _MSG_CREATE_PERMISSION_REQUEST:
            resp = self._handle_create_permission(data, parsed, addr)
        elif parsed.msg_type == _MSG_CHANNEL_BIND_REQUEST:
            resp = self._handle_channel_bind(data, parsed, addr)
        elif parsed.msg_type == _MSG_SEND_INDICATION:
            self._handle_send_indication(parsed, addr)
            return
        else:
            return
        if resp is not None:
            self._send(resp, addr)

    # ------------------------------------------------------------------ auth

    def _challenge_response(self, parsed: _StunMessage, code: int, reason: str) -> bytes:
        now = time.time()
        nonce = self._refresh_nonce(now)
        attrs = [
            (ATTR_ERROR_CODE, _error_code_value(code, reason)),
            (ATTR_REALM, self._factory.realm.encode("utf-8")),
            (ATTR_NONCE, nonce.encode("utf-8")),
        ]
        return build_stun_message(
            _response_type(parsed.msg_type, error=True), parsed.tx_id, attrs, None
        )

    def _error_response(
        self,
        parsed: _StunMessage,
        code: int,
        key: bytes | None = None,
        reason: str | None = None,
    ) -> bytes:
        text = reason if reason is not None else _ERROR_REASONS.get(code, "Error")
        attrs = [(ATTR_ERROR_CODE, _error_code_value(code, text))]
        return build_stun_message(
            _response_type(parsed.msg_type, error=True), parsed.tx_id, attrs, key
        )

    def _authenticate(
        self, data: bytes, parsed: _StunMessage
    ) -> tuple[str | None, bytes | None, bytes | None]:
        username = _get_attr_utf8(parsed, ATTR_USERNAME)
        realm = _get_attr_utf8(parsed, ATTR_REALM)
        nonce = _get_attr_utf8(parsed, ATTR_NONCE)
        has_mi = any(attr_type == ATTR_MESSAGE_INTEGRITY for attr_type, _v, _o in parsed.attrs)
        now = time.time()
        if not username or not realm or not nonce or not has_mi:
            return None, None, self._challenge_response(parsed, 401, "Unauthorized")
        if not self._nonce_is_valid(nonce, now):
            return None, None, self._challenge_response(parsed, 438, "Stale Nonce")
        if realm != self._factory.realm:
            return None, None, self._challenge_response(parsed, 401, "Unauthorized")
        password = self._factory.password_for_username(username, now)
        if not password:
            return None, None, self._challenge_response(parsed, 401, "Unauthorized")
        key = self._factory.long_term_key(username, password)
        if not verify_message_integrity(data, parsed, key):
            return None, None, self._challenge_response(parsed, 401, "Unauthorized")
        return username, key, None

    # ------------------------------------------------------------------ allocation helpers

    def _within_quota(self, client_ip: str) -> bool:
        if len(self._allocations) >= self.max_allocations:
            return False
        count = 0
        for alloc in self._allocations.values():
            if alloc.client_ip == client_ip:
                count += 1
        return count < self.max_allocations_per_ip

    def _close_single_allocation(self, alloc: _Allocation) -> None:
        if alloc.relay_port:
            self._used_relay_ports.discard(alloc.relay_port)
        transport = alloc.relay_transport
        alloc.relay_transport = None
        if transport is not None:
            try:
                transport.close()
            except Exception:
                pass

    def _drop_allocation(self, key: tuple[str, int]) -> None:
        alloc = self._allocations.pop(key, None)
        if alloc is not None:
            self._close_single_allocation(alloc)

    def _lookup_allocation(
        self, addr: tuple, username: str, hmac_key: bytes, parsed: _StunMessage
    ) -> tuple[_Allocation | None, bytes | None]:
        key = self._client_key(addr)
        if key is None:
            return None, None
        alloc = self._allocations.get(key)
        now = time.time()
        if alloc is None or alloc.expires_at <= now:
            if alloc is not None:
                self._drop_allocation(key)
            return None, self._error_response(parsed, 437, hmac_key)
        if alloc.username != username:
            return None, self._error_response(parsed, 441, hmac_key)
        return alloc, None

    async def _bind_relay(self, alloc: _Allocation) -> bool:
        loop = self._loop
        if loop is None:
            return False
        family = socket.AF_INET6 if ":" in self.relay_bind_host else socket.AF_INET
        for port in range(self.relay_min_port, self.relay_max_port + 1):
            if port in self._used_relay_ports:
                continue
            sock = socket.socket(family, socket.SOCK_DGRAM)
            registered = False
            try:
                try:
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2 * 1024 * 1024)
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 2 * 1024 * 1024)
                except OSError:
                    pass
                sock.setblocking(False)
                try:
                    sock.bind((self.relay_bind_host, port))
                except OSError:
                    continue
                self._used_relay_ports.add(port)
                try:
                    transport, _proto = await loop.create_datagram_endpoint(
                        lambda: _RelayProtocol(self, alloc), sock=sock
                    )
                except asyncio.CancelledError:
                    self._used_relay_ports.discard(port)
                    raise
                except (OSError, ValueError):
                    self._used_relay_ports.discard(port)
                    continue
                registered = True
                sock = None  # ownership transferred to the transport
                alloc.relay_transport = transport
                alloc.relay_port = port
                alloc.relay_family = family
                return True
            finally:
                if not registered and sock is not None:
                    try:
                        sock.close()
                    except Exception:
                        pass
        return False

    async def _allocate_task(
        self, data: bytes, parsed: _StunMessage, addr: tuple, key: tuple[str, int]
    ) -> None:
        try:
            resp = await self._process_allocate(data, parsed, addr, key)
            if resp is not None:
                self._send(resp, addr)
        except asyncio.CancelledError:
            raise
        except Exception:
            pass
        finally:
            self._pending_alloc.pop(key, None)

    async def _process_allocate(
        self, data: bytes, parsed: _StunMessage, addr: tuple, key: tuple[str, int]
    ) -> bytes | None:
        username, hmac_key, err = self._authenticate(data, parsed)
        if err is not None:
            return err
        transport_attr = _get_attr(parsed, ATTR_REQUESTED_TRANSPORT)
        if not _is_udp_requested_transport(transport_attr):
            return self._error_response(parsed, 442, hmac_key)

        now = time.time()
        existing = self._allocations.get(key)
        if existing is not None:
            if existing.expires_at > now:
                if existing.allocate_tx_id == parsed.tx_id and existing.allocate_response is not None:
                    return existing.allocate_response
                return self._error_response(parsed, 437, hmac_key)
            self._drop_allocation(key)

        raw_lifetime = _get_attr(parsed, ATTR_LIFETIME)
        requested_lifetime: int | None = None
        if raw_lifetime is not None and len(raw_lifetime) >= 4:
            requested_lifetime = struct.unpack("!I", raw_lifetime[:4])[0]
        if requested_lifetime == 0:
            return self._error_response(parsed, 400, hmac_key)
        if requested_lifetime is None:
            granted_lifetime = self.max_lifetime
        else:
            granted_lifetime = min(requested_lifetime, self.max_lifetime)
        granted_lifetime = max(1, int(granted_lifetime))

        client_ip, client_port = key
        if not self._within_quota(client_ip):
            return self._error_response(parsed, 486, hmac_key)

        alloc = _Allocation(client_ip, client_port, addr, username)
        bound = await self._bind_relay(alloc)
        if not bound:
            return self._error_response(parsed, 508, hmac_key)
        if self._closed:
            self._close_single_allocation(alloc)
            return None
        if key in self._allocations:
            self._close_single_allocation(alloc)
            return self._error_response(parsed, 437, hmac_key)
        if not self._within_quota(client_ip):
            self._close_single_allocation(alloc)
            return self._error_response(parsed, 486, hmac_key)

        relayed_value = _encode_xor_address(self._relay_advertise_ip, alloc.relay_port, parsed.tx_id)
        mapped_value = _encode_xor_address(client_ip, client_port, parsed.tx_id)
        if relayed_value is None or mapped_value is None:
            self._close_single_allocation(alloc)
            return self._error_response(parsed, 508, hmac_key)

        alloc.expires_at = time.time() + granted_lifetime
        alloc.allocate_tx_id = parsed.tx_id
        attrs = [
            (ATTR_XOR_RELAYED_ADDRESS, relayed_value),
            (ATTR_XOR_MAPPED_ADDRESS, mapped_value),
            (ATTR_LIFETIME, struct.pack("!I", granted_lifetime)),
        ]
        response = build_stun_message(
            _response_type(parsed.msg_type), parsed.tx_id, attrs, hmac_key
        )
        alloc.allocate_response = response
        self._allocations[key] = alloc
        return response

    # ------------------------------------------------------------------ Refresh

    def _handle_refresh(self, data: bytes, parsed: _StunMessage, addr: tuple) -> bytes | None:
        username, hmac_key, err = self._authenticate(data, parsed)
        if err is not None:
            return err
        alloc, alloc_err = self._lookup_allocation(addr, username, hmac_key, parsed)
        if alloc_err is not None:
            return alloc_err
        if alloc is None:
            return None
        now = time.time()
        raw_lifetime = _get_attr(parsed, ATTR_LIFETIME)
        requested: int | None = None
        if raw_lifetime is not None and len(raw_lifetime) >= 4:
            requested = struct.unpack("!I", raw_lifetime[:4])[0]
        if requested == 0:
            key = self._client_key(addr)
            if key is not None:
                self._drop_allocation(key)
            attrs = [(ATTR_LIFETIME, struct.pack("!I", 0))]
            return build_stun_message(
                _response_type(parsed.msg_type), parsed.tx_id, attrs, hmac_key
            )
        if requested is None:
            granted = self.max_lifetime
        else:
            granted = min(requested, self.max_lifetime)
        granted = max(1, int(granted))
        alloc.expires_at = now + granted
        attrs = [(ATTR_LIFETIME, struct.pack("!I", granted))]
        return build_stun_message(
            _response_type(parsed.msg_type), parsed.tx_id, attrs, hmac_key
        )

    # ------------------------------------------------------------------ CreatePermission

    def _handle_create_permission(
        self, data: bytes, parsed: _StunMessage, addr: tuple
    ) -> bytes | None:
        username, hmac_key, err = self._authenticate(data, parsed)
        if err is not None:
            return err
        alloc, alloc_err = self._lookup_allocation(addr, username, hmac_key, parsed)
        if alloc_err is not None:
            return alloc_err
        if alloc is None:
            return None
        peer_values = [
            value for attr_type, value, _o in parsed.attrs if attr_type == ATTR_XOR_PEER_ADDRESS
        ]
        if not peer_values:
            return self._error_response(parsed, 400, hmac_key)
        peers: list[tuple[str, int]] = []
        for value in peer_values:
            decoded = _decode_xor_address(value, parsed.tx_id)
            if decoded is None:
                return self._error_response(parsed, 400, hmac_key)
            peers.append(decoded)
        for peer_ip, _peer_port in peers:
            if not self._is_peer_allowed(alloc.client_ip, peer_ip, 0):
                return self._error_response(parsed, 403, hmac_key)
        expires = time.time() + _PERMISSION_TTL_SECONDS
        for peer_ip, _peer_port in peers:
            alloc.permissions[peer_ip] = expires
        return build_stun_message(_response_type(parsed.msg_type), parsed.tx_id, [], hmac_key)

    # ------------------------------------------------------------------ ChannelBind

    def _handle_channel_bind(
        self, data: bytes, parsed: _StunMessage, addr: tuple
    ) -> bytes | None:
        username, hmac_key, err = self._authenticate(data, parsed)
        if err is not None:
            return err
        alloc, alloc_err = self._lookup_allocation(addr, username, hmac_key, parsed)
        if alloc_err is not None:
            return alloc_err
        if alloc is None:
            return None
        channel_value = _get_attr(parsed, ATTR_CHANNEL_NUMBER)
        peer_value = _get_attr(parsed, ATTR_XOR_PEER_ADDRESS)
        if channel_value is None or len(channel_value) < 4 or peer_value is None:
            return self._error_response(parsed, 400, hmac_key)
        channel, _reserved = struct.unpack("!HH", channel_value[:4])
        if channel < 0x4000 or channel > 0x7FFF:
            return self._error_response(parsed, 400, hmac_key)
        decoded = _decode_xor_address(peer_value, parsed.tx_id)
        if decoded is None:
            return self._error_response(parsed, 400, hmac_key)
        peer_ip, peer_port = decoded
        if not self._is_peer_allowed(alloc.client_ip, peer_ip, peer_port):
            return self._error_response(parsed, 403, hmac_key)

        now = time.time()
        existing_ch = alloc.ch_to_peer.get(channel)
        if existing_ch is not None:
            if existing_ch[2] <= now:
                alloc.ch_to_peer.pop(channel, None)
            elif (existing_ch[0], existing_ch[1]) != (peer_ip, peer_port):
                return self._error_response(parsed, 400, hmac_key)
        existing_peer = alloc.peer_to_ch.get((peer_ip, peer_port))
        if existing_peer is not None:
            if existing_peer[1] <= now:
                alloc.peer_to_ch.pop((peer_ip, peer_port), None)
            elif existing_peer[0] != channel:
                return self._error_response(parsed, 400, hmac_key)

        expires = now + _CHANNEL_TTL_SECONDS
        alloc.ch_to_peer[channel] = (peer_ip, peer_port, expires)
        alloc.peer_to_ch[(peer_ip, peer_port)] = (channel, expires)
        previous_perm = alloc.permissions.get(peer_ip, 0.0)
        if expires > previous_perm:
            alloc.permissions[peer_ip] = expires
        return build_stun_message(_response_type(parsed.msg_type), parsed.tx_id, [], hmac_key)

    # ------------------------------------------------------------------ Send / ChannelData

    def _send_to_peer(self, alloc: _Allocation, payload: bytes, peer_ip: str, peer_port: int) -> None:
        transport = alloc.relay_transport
        if transport is None:
            return
        target: tuple = (peer_ip, peer_port)
        if alloc.relay_family == socket.AF_INET6 and ":" not in peer_ip:
            target = (f"::ffff:{peer_ip}", peer_port)
        try:
            transport.sendto(payload, target)
        except (OSError, RuntimeError, ValueError):
            pass

    def _handle_send_indication(self, parsed: _StunMessage, addr: tuple) -> None:
        key = self._client_key(addr)
        if key is None:
            return
        alloc = self._allocations.get(key)
        if alloc is None:
            return
        now = time.time()
        if alloc.expires_at <= now:
            return
        peer_value = _get_attr(parsed, ATTR_XOR_PEER_ADDRESS)
        payload = _get_attr(parsed, ATTR_DATA)
        if peer_value is None or payload is None:
            return
        decoded = _decode_xor_address(peer_value, parsed.tx_id)
        if decoded is None:
            return
        peer_ip, peer_port = decoded
        if alloc.permissions.get(peer_ip, 0.0) <= now:
            return
        if not self._is_peer_allowed(alloc.client_ip, peer_ip, peer_port):
            return
        self._send_to_peer(alloc, payload, peer_ip, peer_port)

    def _handle_channel_data(self, data: bytes, addr: tuple) -> None:
        if len(data) < 4:
            return
        channel, length = struct.unpack("!HH", data[:4])
        if channel < 0x4000 or channel > 0x7FFF:
            return
        if 4 + length > len(data):
            return
        key = self._client_key(addr)
        if key is None:
            return
        alloc = self._allocations.get(key)
        if alloc is None:
            return
        now = time.time()
        if alloc.expires_at <= now:
            return
        binding = alloc.ch_to_peer.get(channel)
        if binding is None:
            return
        peer_ip, peer_port, expires = binding
        if expires <= now:
            return
        if not self._is_peer_allowed(alloc.client_ip, peer_ip, peer_port):
            return
        payload = data[4:4 + length]
        self._send_to_peer(alloc, payload, peer_ip, peer_port)

    # ------------------------------------------------------------------ peer -> client relay

    def _handle_relay_datagram(self, alloc: _Allocation, data: bytes, addr: tuple) -> None:
        try:
            peer_ip = normalize_ip(addr[0])
            peer_port = int(addr[1])
        except (IndexError, TypeError, ValueError):
            return
        if peer_ip is None:
            return
        now = time.time()
        if alloc.expires_at <= now:
            return
        if alloc.permissions.get(peer_ip, 0.0) <= now:
            return
        if not self._is_peer_allowed(alloc.client_ip, peer_ip, peer_port):
            return
        binding = alloc.peer_to_ch.get((peer_ip, peer_port))
        if binding is not None and binding[1] > now:
            channel = binding[0]
            packet = struct.pack("!HH", channel, len(data)) + data
            self._send(packet, alloc.client_addr)
            return
        tx_id = secrets.token_bytes(12)
        peer_value = _encode_xor_address(peer_ip, peer_port, tx_id)
        if peer_value is None:
            return
        attrs = [
            (ATTR_XOR_PEER_ADDRESS, peer_value),
            (ATTR_DATA, data),
        ]
        indication = build_stun_message(
            _MSG_DATA_INDICATION, tx_id, attrs, key=None, fingerprint=False
        )
        self._send(indication, alloc.client_addr)

    # ------------------------------------------------------------------ reaper

    async def _reaper_loop(self) -> None:
        try:
            while True:
                await asyncio.sleep(10.0)
                self._reap(time.time())
        except asyncio.CancelledError:
            return

    def _reap(self, now: float) -> None:
        for key in list(self._allocations.keys()):
            alloc = self._allocations.get(key)
            if alloc is None:
                continue
            if alloc.expires_at <= now:
                self._drop_allocation(key)
                continue
            for peer_ip in [ip for ip, exp in alloc.permissions.items() if exp <= now]:
                alloc.permissions.pop(peer_ip, None)
            for channel in [ch for ch, entry in alloc.ch_to_peer.items() if entry[2] <= now]:
                alloc.ch_to_peer.pop(channel, None)
            for peer in [p for p, entry in alloc.peer_to_ch.items() if entry[1] <= now]:
                alloc.peer_to_ch.pop(peer, None)
