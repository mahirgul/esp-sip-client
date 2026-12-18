# AiPBX Cloud WSS Bridge Specification (for ESP32-S3 Thin Client)

This document defines the exact **WebSocket over TLS (`wss://`)** protocol and server-side bridge architecture required on the **AiPBX (Asterisk + Nginx)** server so that `esp-sip-client` devices can connect securely from anywhere on the internet over **port 443** without exposing SIP (UDP 5060) or RTP ports to the public internet.

---

## 1. High-Level Architecture

```
[ESP32-S3 Device]
       │  WSS (TLS 1.2/1.3, port 443)
       │  - Text frames: JSON call signaling
       │  - Binary frames: raw 160-byte G.711 A-law (PCMA) every 20 ms
       ▼
[Nginx Reverse Proxy]  (location /ws/esp -> http://127.0.0.1:8765)
       │
       ▼
[Python asyncio Bridge Service]  (systemd: aipbx-esp-bridge.service)
       │  Local SIP/UDP (127.0.0.1:5060) + Local RTP (127.0.0.1)
       ▼
[Asterisk PJSIP]  (Standard AiPBX subscriber extension, never exposed externally)
```

### Why This Architecture?
- **Zero exposure of Asterisk:** UDP 5060 and RTP ports remain bound/firewalled to `127.0.0.1` / LAN only.
- **Works behind every NAT / 4G / 5G / Hotel firewall:** Uses standard HTTPS port `443` with existing Nginx SSL certificate (no custom ALPN required).
- **Full AiPBX native compatibility:** The Python bridge registers to Asterisk locally as the device's PJSIP extension, so CDR, recordings, queues, ring groups, IVR, and caller ID work with **zero Asterisk dialplan changes**.
- **Ultra-light ESP32-S3 client:** All SIP, Digest Auth, SDP, and RTP handling stays on the server.

---

## 2. Nginx Configuration

Add this location block inside the existing `server { listen 443 ssl ... }` block on the AiPBX server:

```nginx
location /ws/esp {
    proxy_pass http://127.0.0.1:8765;
    proxy_http_version 1.1;
    proxy_set_header Upgrade $http_upgrade;
    proxy_set_header Connection "upgrade";
    proxy_set_header Host $host;
    proxy_set_header X-Real-IP $remote_addr;
    proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;

    # Keep persistent device connections alive and low-latency
    proxy_read_timeout 3600s;
    proxy_send_timeout 3600s;
    proxy_buffering off;
    tcp_nodelay on;
}
```

---

## 3. Wire Protocol (ESP32-S3 ↔ Python Bridge)

### 3.1 Connection & Authentication
- **Endpoint URL:** `wss://<aipbx-domain>/api/plugins/wss-voice-bridge/ws` (or `/ws/esp`)
- **HTTP Upgrade Header (optional secondary check):** `Authorization: Bearer <device_token>`
- **Mandatory First Text Frame (Device → Server)** immediately after WebSocket connect:
  ```json
  {
    "type": "auth",
    "token": "<device_token>",
    "ext": "101",
    "codec": "pcma",
    "rate": 8000,
    "ptime": 20,
    "fw": "esp-sip-client"
  }
  ```
- **Server Response on Success (after authenticating token AND registering extension on local Asterisk):**
  ```json
  {"type": "registered", "ext": "101"}
  ```
- **Server Response on Failure (then close WebSocket with code `4001`/`4003`):**
  ```json
  {"type": "error", "code": "auth_failed", "message": "Invalid token"}
  ```
  Other error codes: `"sip_reg_failed"`, `"dial_failed"`, `"busy"`.

> **Security Note:** Map each `<device_token>` in AiPBX (DB or JSON config file) to its allowed Asterisk PJSIP credentials (`ext`, `sip_user`, `sip_pass`, `sip_server=127.0.0.1`, `sip_port=5060`). Never trust `ext` from the client without verifying it matches the token!

---

### 3.2 Call Control Signaling (WebSocket **Text** Frames — UTF-8 JSON)

#### A. Incoming Call (Asterisk → Bridge → Device)
1. When Asterisk sends `INVITE` to the bridge for this device's extension, bridge replies `180 Ringing` to Asterisk and sends to ESP32:
   ```json
   {"type": "incoming", "from": "19000", "name": "Reception"}
   ```
   *(If caller display name is unavailable, omit `"name"` or send `""`.)*
2. **If user answers (or Auto-Answer is ON on device):**
   - Device sends:
     ```json
     {"type": "answer"}
     ```
   - Bridge answers Asterisk (`200 OK` with PCMA SDP), starts local RTP socket, and optionally confirms:
     ```json
     {"type": "connected", "peer": "19000"}
     ```
3. **If user rejects (or hangs up later):**
   - Device sends:
     ```json
     {"type": "hangup", "reason": "user"}
     ```
   - Bridge sends `486 Busy Here` (if ringing) or `BYE` (if in call) to Asterisk and closes RTP.
4. **If remote caller cancels or hangs up:**
   - Bridge sends to ESP32:
     ```json
     {"type": "hangup", "reason": "remote"}
     ```

#### B. Outgoing Call (Device → Bridge → Asterisk)
1. Device sends:
   ```json
   {"type": "dial", "to": "19000"}
   ```
2. Bridge initiates local SIP `INVITE` to Asterisk (`127.0.0.1:5060`) with `PCMA` (`PT=8`) SDP.
3. Optional early progress (when Asterisk sends `180 Ringing` / `183 Session Progress`):
   ```json
   {"type": "ringing", "to": "19000"}
   ```
4. When remote party answers (Asterisk `200 OK`):
   - Bridge sends `ACK` to Asterisk, starts bidirectional RTP ↔ WS binary relay, and sends to ESP32:
     ```json
     {"type": "connected", "peer": "19000"}
     ```
5. If call fails (`486`, `404`, `480`, timeout) or remote hangs up:
   - Bridge sends:
     ```json
     {"type": "hangup", "reason": "failed"}
     ```
6. If device user cancels before answer or hangs up during call:
   - Device sends:
     ```json
     {"type": "hangup", "reason": "user"}
     ```
   - Bridge sends `CANCEL` (if ringing) or `BYE` (if connected) to Asterisk.

#### C. Keepalive (Required for Nginx & NAT)
- Every **25 seconds**, ESP32 sends:
  ```json
  {"type": "ping"}
  ```
- Bridge replies immediately:
  ```json
  {"type": "pong"}
  ```
- If the WebSocket disconnects unexpectedly while in a call, the bridge MUST immediately send `BYE` (or `CANCEL`) to Asterisk and unregister/clean up the device session.

---

### 3.3 Real-Time Audio Stream (WebSocket **Binary** Frames)

- **Format:** Raw **G.711 A-law (`PCMA`, RFC 3551 payload type `8`)**
- **Sample Rate:** `8000 Hz`, mono
- **Frame Size:** **20 ms = 160 bytes** per binary WebSocket frame (no extra header!)
- **Device → Bridge (Microphone TX):**
  - While in `connected` state, ESP32 sends a 160-byte binary frame every 20 ms.
  - Bridge wraps each 160-byte payload in a standard 12-byte RTP header (`PT=8`, incrementing `seq`, `timestamp += 160`, constant `SSRC`) and sends it via UDP to Asterisk's negotiated RTP IP:port.
- **Bridge → Device (Speaker RX):**
  - When Bridge receives a UDP RTP packet from Asterisk (payload type `8`), it strips the 12-byte RTP header (plus any CSRC/extension bytes) and forwards the raw **160-byte PCMA payload** as a single WebSocket binary frame to the ESP32.
- **Low-Latency Socket Options:**
  - Set `TCP_NODELAY = 1` on the accepted WebSocket TCP socket in Python.

---

## 4. Recommended Python Bridge Implementation Notes

- **Runtime:** Python 3.10+ with `asyncio` + `websockets` (`pip install websockets`).
- **Per-device session object (`DeviceSession`):**
  - Holds the WebSocket connection, bound local UDP SIP socket (`127.0.0.1:0`), bound local UDP RTP socket (`127.0.0.1:0`), SIP dialog state (`call_id`, `local_tag`, `remote_tag`, `cseq`, `invite_branch`, `remote_rtp_addr`), and periodic SIP `REGISTER` refresh task (every 60s).
  - Handles SIP `OPTIONS` and `NOTIFY` from Asterisk with `200 OK`.
  - Handles SIP `401 Unauthorized` Digest MD5 auth (`REGISTER` and `INVITE`).
- **AiPBX Integration:**
  - Store device tokens in AiPBX database (e.g. `esp_devices` table or `/etc/aipbx/esp_bridge.json`) mapping `token -> {ext, sip_user, sip_pass}`.
  - Provide a UI/API in AiPBX to generate/revoke a device token and display the `wss://<domain>/ws/esp` URL to paste into the ESP32 Web Portal (`SIP / Cloud` tab → **Cloud WSS** mode).
- **Systemd Service:** Run as an unprivileged user (`aipbx-esp-bridge.service`), listening strictly on `127.0.0.1:8765`, with `Restart=always`.
