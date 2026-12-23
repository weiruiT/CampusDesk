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
   Host creates `PeerConnection`, adds `sendonly` H.264 video track and creates DataChannels `mouse-move`, `control`, and `file-transfer`, then sends:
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
- Host cursor position telemetry (Host -> Client, unreliable, unordered):
  `{"t":"cur","x":0.5123,"y":0.1842,"in":true}`
  - `x`, `y`: cursor position normalized to the currently captured monitor's logical RECT (`[0.0, 1.0]`, rounded to 4 decimal places).
  - `in`: boolean, `true` if the Windows cursor currently lies within the captured monitor's RECT, `false` otherwise.
  - Throttled to `<= 30 Hz` and sent only on cursor movement (`>= 2 px`), monitor switch, `in` state change, or initial channel open. Host drops the frame when the channel has more than 4096 bytes buffered, so stale cursor telemetry is never queued.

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
  `"id"` is optional (Client -> Host). When present, the Host replies on the same `control` DataChannel once the text has been placed on the Windows clipboard:
  `{"t":"clip_ack","id":"c1","ok":true}`
  On failure the Host replies `{"t":"clip_ack","id":"c1","ok":false,"message":"..."}`. Images are NOT sent as `clip` text; see 3.4.7 for the chunked clipboard image protocol on `file-transfer`.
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

### 3.4 DataChannel 3: `file-transfer` (Reliable, Ordered)
Created by Host with `ordered = true`. Text frames are UTF-8 JSON objects with a `"t"` field; binary frames carry raw file bytes for the currently active upload or download.

- Fixed Host transfer directory: `%USERPROFILE%\Downloads\CampusDesk` (resolved via `SHGetKnownFolderPath(FOLDERID_Downloads)`, falling back to `%USERPROFILE%\Downloads\CampusDesk`). Clients never supply a directory path; all operations are confined to this folder.
- Maximum file size: `maxBytes` (default `524288000` = 500 MiB). Downloads/uploads larger than this are rejected with `too_large`.
- Chunk size: `16384` bytes (16 KiB, safe SCTP message size). Binary frames carry raw file bytes with no header; the active transfer is identified by the preceding start/ack exchange.
- Concurrency: at most one upload (`f_put_*`) and one download (`f_get`) may be active at a time; overlapping requests are rejected with `busy`.
- Uploads are written to `<savedAs>.campusdesk.part` (truncate mode) and atomically renamed to the final name on completion. Existing files are never overwritten: collisions are saved as `name (1).ext`, `name (2).ext`, etc. Partial `.campusdesk.part` files are hidden from listings and deleted on cancel/error/shutdown.
- `id` is a client-generated opaque string echoed by the Host in every response/error for that transfer.

#### 3.4.1 List files
Client -> Host:
```json
{"t":"f_list"}
```
Host -> Client:
```json
{"t":"f_list_res","dir":"Downloads\\CampusDesk","maxBytes":524288000,"files":[{"name":"report.pdf","size":1234,"mtime":1734930000}]}
```
- `dir`: human-readable display path of the transfer folder (e.g. `Downloads\CampusDesk`), also passed to `onFileReceived`.
- `maxBytes`: maximum accepted file size in bytes.
- `files`: regular files directly inside the transfer folder only; directories, symlinks/reparse points, and `*.campusdesk.part` files are skipped. Sorted by `mtime` descending (ties by `name` ascending).
- `size`: file size in bytes; `mtime`: Unix epoch seconds (UTC).

#### 3.4.2 Upload (Client -> Host)
1. Start:
   Client -> Host:
   ```json
   {"t":"f_put_start","id":"u1","name":"report.pdf","size":1234}
   ```
   Host validates in order: no other upload active (`busy`), `size <= maxBytes` (`too_large`), sanitized filename non-empty (`invalid_name`). `name` is sanitized to a safe basename (no `/`, `\`, `:`, invalid Windows characters, control characters, trailing dot/space, or reserved device names such as `CON`, `NUL`, `COM1`, `LPT1`).
   Host ensures the transfer directory exists, picks a unique final name, opens `<finalName>.campusdesk.part` in binary truncate mode, and replies:
   ```json
   {"t":"f_put_ack","id":"u1","savedAs":"report (1).pdf","chunkSize":16384}
   ```
2. Binary data:
   Client -> Host sends zero or more binary frames (typically `chunkSize` bytes, final frame may be shorter). Host writes them directly to the `.part` stream. If `receivedBytes + frameSize > size`, Host aborts the upload, deletes the `.part` file, and sends `f_err` with code `size_mismatch`.
3. End:
   Client -> Host:
   ```json
   {"t":"f_put_end","id":"u1"}
   ```
   Host verifies `receivedBytes == size`; on mismatch it deletes `.part` and sends `f_err` (`size_mismatch`). On success it flushes/closes the stream, renames `.part` to the final path, and replies:
   ```json
   {"t":"f_put_done","id":"u1","name":"report (1).pdf","size":1234}
   ```
   Host then invokes its upload-complete callback (`onFileReceived`) and immediately pushes a fresh `f_list_res`.

#### 3.4.3 Download (Host -> Client)
Client -> Host:
```json
{"t":"f_get","id":"d1","name":"report.pdf"}
```
Host rejects with `invalid_name` if `name` contains `/`, `\`, `:`, equals `.` or `..`, or is changed by filename sanitization. Host verifies the resolved candidate is a direct child of the transfer directory (no directory escape), exists, is a regular file, and is NOT a symlink; then checks `size <= maxBytes` (`too_large`) and no download active (`busy`). Other errors use `not_found` or `io_error`.

Host -> Client:
```json
{"t":"f_get_start","id":"d1","name":"report.pdf","size":1234,"chunkSize":16384}
```
Host streams zero or more binary frames of at most `chunkSize` bytes. Backpressure: while the DataChannel buffered amount exceeds 512 KiB, the Host pauses (polling every 2 ms) and aborts promptly if the transfer is cancelled, then continues. Transfer completes with:
```json
{"t":"f_get_end","id":"d1","size":1234}
```
For `size == 0` (empty file), Host sends `f_get_start` followed immediately by `f_get_end` with zero binary frames.

#### 3.4.4 Cancel
Client -> Host:
```json
{"t":"f_cancel","id":"u1"}
```
Cancels the matching upload (closes stream and deletes `.campusdesk.part`) and/or the matching download thread (stops chunk sending and joins it cleanly). No response frame is sent.

#### 3.4.5 Open transfer folder
Client -> Host:
```json
{"t":"f_open_dir"}
```
Host ensures the fixed transfer directory exists and opens it in Windows Explorer via `ShellExecuteW(nullptr, L"open", transferDir, nullptr, nullptr, SW_SHOWNORMAL)`. No user-supplied path is accepted, and no response frame is sent.

#### 3.4.6 Error envelope
Host -> Client:
```json
{"t":"f_err","id":"u1","code":"too_large","message":"File exceeds the maximum allowed size"}
```
Error codes: `too_large`, `busy`, `invalid_name`, `not_found`, `size_mismatch`, `io_error`.

#### 3.4.7 Clipboard image transfer (Client -> Host)
Clipboard images (e.g. a copied screenshot as `image/png`) are uploaded over the same `file-transfer` DataChannel using chunked binary frames, mutually exclusive with any active `f_put_*` upload (overlapping requests are rejected with `busy`). Maximum image size: `kMaxClipImageBytes` = `26214400` bytes (25 MiB). Chunk size: `16384` bytes.

1. Start:
   Client -> Host:
   ```json
   {"t":"clip_img_start","id":"ci1","size":12345,"mime":"image/png"}
   ```
   `id` must be non-empty and `0 < size <= 26214400`; the Host rejects with `{"t":"clip_img_done","id":"ci1","ok":false,"code":"busy","message":"..."}` when another upload or clipboard image is active (other failure codes: `invalid_name` for empty `id`, `too_large` for size out of range). On success the Host reserves the buffer and replies:
   ```json
   {"t":"clip_img_ack","id":"ci1","chunkSize":16384}
   ```
2. Binary data:
   Client -> Host sends zero or more binary frames carrying raw image bytes (typically `chunkSize` bytes, final frame may be shorter). If a frame would make the received total exceed `size`, the Host aborts the clipboard image and replies:
   ```json
   {"t":"clip_img_done","id":"ci1","ok":false,"message":"Image exceeded declared size"}
   ```
3. End:
   Client -> Host:
   ```json
   {"t":"clip_img_end","id":"ci1"}
   ```
   The Host verifies the id matches the active clipboard image and that exactly `size` bytes were received (`size_mismatch` / `invalid_id` otherwise), then decodes/places the image onto the Windows clipboard and replies:
   ```json
   {"t":"clip_img_done","id":"ci1","ok":true,"w":1920,"h":1080}
   ```
   On decode/clipboard failure it replies `{"t":"clip_img_done","id":"ci1","ok":false,"w":0,"h":0,"message":"..."}`.
4. Cancel: `{"t":"f_cancel","id":"ci1"}` discards the in-progress clipboard image; no response frame is sent. Closing the DataChannel or shutting down the host also discards any in-progress clipboard image.

---

## 4. Network & Deployment Defaults

- Default HTTP signaling + web port: `8080` (`0.0.0.0` / `::` dual-stack when possible)
- Optional HTTPS port: `8443` (enabled when TLS cert/key provided)
- Default ICE config: Empty `iceServers` by default on campus LAN (host candidates only for zero external dependency), with optional configurable STUN/TURN list via CLI/env or `/api/config` (`GET /api/config` returns `{"iceServers": [...]}`).
- Host connects locally to `ws://127.0.0.1:8080/ws` by default, configurable via `--server`, `--token`, `--host-id`, `--name`, `--fps`, `--bitrate`, `--monitor`.
