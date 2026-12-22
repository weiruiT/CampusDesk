# CampusDesk Protocol & Architecture Contract

This document is the single source of truth shared between `server/` (Python signaling & web server), `web/` (Browser / iPad PWA client), and `host/` (C++20 Windows Host). All three components MUST strictly adhere to this contract.

---

## 1. System Overview

- **Host (`host/`)**: Runs on the controlled Windows 10/11 machine. Captures screen via DXGI Desktop Duplication, encodes H.264 via Windows Media Foundation (hardware MFT with software fallback), streams video and receives input/clipboard via `libdatachannel` (WebRTC). Connects to Signaling Server via WebSocket (`/ws`).
- **Server (`server/`)**: Lightweight Python 3.13 server (FastAPI + uvicorn). Serves static files from `web/` and relays JSON WebSocket signaling messages at `/ws`. Never relays media traffic.
- **Web Client (`web/`)**: Zero-build HTML/CSS/Vanilla JS PWA running on Windows browsers and iPadOS Safari. Connects to `/ws` for signaling, then establishes a direct WebRTC peer connection with the chosen Host.

---

## 2. Signaling Protocol (WebSocket `/ws`)

All messages are UTF-8 JSON objects with a required `"type"` field.

### 2.1 Host Registration
Host -> Server:
```json
{
  "type": "register",
  "role": "host",
  "hostId": "workstation-1",
  "hostName": "My Desktop",
  "token": "shared-secret",
  "screen": { "width": 1920, "height": 1080 }
}
```
Server -> Host (success):
```json
{
  "type": "registered",
  "role": "host",
  "hostId": "workstation-1"
}
```

### 2.2 Client Authentication & Host Discovery
Client -> Server:
```json
{
  "type": "auth",
  "role": "client",
  "token": "shared-secret"
}
```
Server -> Client (success):
```json
{
  "type": "auth_ok",
  "clientId": "c-uuid",
  "hosts": [
    {
      "hostId": "workstation-1",
      "hostName": "My Desktop",
      "online": true,
      "screen": { "width": 1920, "height": 1080 }
    }
  ]
}
```
Whenever a Host registers or disconnects, Server broadcasts to all authenticated Clients:
```json
{
  "type": "host_list",
  "hosts": [ ... ]
}
```

### 2.3 Error Response
Server -> Any:
```json
{
  "type": "error",
  "code": "unauthorized",
  "message": "Invalid token"
}
```
Error codes: `unauthorized`, `invalid_message`, `host_offline`, `duplicate_host`.

### 2.4 WebRTC Handshake (Host-Initiated Offer)

1. **Client requests connection**:
   Client -> Server:
   ```json
   { "type": "connect", "hostId": "workstation-1" }
   ```
   Server -> Host:
   ```json
   { "type": "client_connect", "clientId": "c-uuid" }
   ```

2. **Host sends SDP Offer**:
   Host creates `PeerConnection`, adds `sendonly` H.264 video track and creates DataChannels `mouse-move` and `control`, then sends:
   Host -> Server:
   ```json
   { "type": "offer", "targetId": "c-uuid", "sdp": "v=0\r\n..." }
   ```
   Server -> Client:
   ```json
   { "type": "offer", "hostId": "workstation-1", "sdp": "v=0\r\n..." }
   ```

3. **Client sends SDP Answer**:
   Client -> Server:
   ```json
   { "type": "answer", "hostId": "workstation-1", "sdp": "v=0\r\n..." }
   ```
   Server -> Host:
   ```json
   { "type": "answer", "clientId": "c-uuid", "sdp": "v=0\r\n..." }
   ```

4. **Trickle ICE Candidates**:
   Host -> Server:
   ```json
   { "type": "ice", "targetId": "c-uuid", "candidate": "candidate:...", "mid": "0" }
   ```
   Server -> Client:
   ```json
   { "type": "ice", "hostId": "workstation-1", "candidate": "candidate:...", "mid": "0" }
   ```
   Client -> Server:
   ```json
   { "type": "ice", "hostId": "workstation-1", "candidate": "candidate:...", "mid": "0" }
   ```
   Server -> Host:
   ```json
   { "type": "ice", "clientId": "c-uuid", "candidate": "candidate:...", "mid": "0" }
   ```

5. **Disconnect**:
   Client -> Server (or automatically when Client WebSocket closes):
   ```json
   { "type": "disconnect", "hostId": "workstation-1" }
   ```
   Server -> Host:
   ```json
   { "type": "client_disconnect", "clientId": "c-uuid" }
   ```

6. **Keepalive Ping**:
   Either side may send `{ "type": "ws_ping" }` and Server replies `{ "type": "ws_pong" }`.

---

## 3. WebRTC Media & DataChannel Specification

### 3.1 Video Track
- Direction: Host `sendonly`, Client `recvonly`.
- Codec: H.264, Payload Type `96`, Clock Rate `90000`.
- SDP `fmtp`: `level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f`
- Annex-B NAL units with SPS & PPS prepended before every IDR keyframe.
- Host MUST support RTCP PLI (`PliHandler`) and DataChannel `{"t":"kf"}` to force an immediate IDR keyframe.
- No audio track.

### 3.2 DataChannel 1: `mouse-move` (Unreliable, Unordered)
Created by Host with `ordered = false`, `maxRetransmits = 0`.
- Absolute move (normalized `[0.0, 1.0]`):
  `{"t":"mm","x":0.5123,"y":0.3456}`
- Relative move (pixel delta, used by iPad trackpad mode):
  `{"t":"mr","dx":12,"dy":-8}`

### 3.3 DataChannel 2: `control` (Reliable, Ordered)
Created by Host with `ordered = true`.
- Mouse button (`b`: `0`=left, `1`=middle, `2`=right; `d`: `1`=down, `0`=up; `x`/`y` optional normalized coords):
  `{"t":"mb","b":0,"d":1,"x":0.5123,"y":0.3456}`
  `{"t":"mb","b":0,"d":0}`
- Mouse wheel (`dy` vertical, `dx` horizontal; standard Win32 wheel delta units e.g. `120` / `-120`, or browser normalized delta):
  `{"t":"mw","dx":0,"dy":-120}`
- Keyboard key event (`code`: W3C DOM `KeyboardEvent.code`, e.g. `"KeyA"`, `"ControlLeft"`, `"Enter"`, `"Escape"`, `"Tab"`, `"ArrowUp"`, `"Backspace"`, `"MetaLeft"`, `"ShiftLeft"`, `"AltLeft"`, `"Space"`; `vk`: optional Win32 VK hint; `d`: `1`=down, `0`=up):
  `{"t":"kb","code":"KeyA","vk":65,"d":1}`
- Unicode text input (for iPad soft keyboard / IME):
  `{"t":"text","s":"你好"}`
- Release all stuck modifier/mouse keys (sent on window blur or disconnect):
  `{"t":"reset"}`
- Clipboard sync (bidirectional):
  `{"t":"clip","text":"copied text"}`
- Keyframe request (Client -> Host):
  `{"t":"kf"}`
- Stats / RTT Ping-Pong:
  Client -> Host: `{"t":"ping","ts":1700000000000}`
  Host -> Client: `{"t":"pong","ts":1700000000000,"fps":30,"kbps":4200,"encoder":"Intel QSV"}`
- Screen resolution & monitor metadata (Host -> Client, sent on connect and on resolution/monitor change):
  `{"t":"meta","w":1920,"h":1080,"monitor":0,"monitors":[{"id":0,"w":1920,"h":1080,"primary":true},{"id":1,"w":1080,"h":1920,"primary":false}]}`
- Switch active monitor (Client -> Host):
  `{"t":"mon","id":1}`
  Host re-initializes DXGI capture on monitor `id`, updates WinInput monitor rect, re-initializes the H.264 encoder for the new dimensions, forces an immediate IDR keyframe, and broadcasts the updated `meta`.

---

## 4. Network & Deployment Defaults

- Default HTTP signaling + web port: `8080` (`0.0.0.0` / `::` dual-stack when possible)
- Optional HTTPS port: `8443` (enabled when TLS cert/key provided)
- Default ICE config: Empty `iceServers` by default on campus LAN (host candidates only for zero external dependency), with optional configurable STUN/TURN list via CLI/env or `/api/config` (`GET /api/config` returns `{"iceServers": [...]}`).
- Host connects locally to `ws://127.0.0.1:8080/ws` by default, configurable via `--server`, `--token`, `--host-id`, `--name`, `--fps`, `--bitrate`, `--monitor`.
