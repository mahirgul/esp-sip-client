# ESP-SIP-Client

A lightweight, standalone **SIP/RTP VoIP desktop phone firmware** built with **ESP-IDF v5.5** for the **ESP32-S3 1.28" Round Touch LCD Box** (`Spotpear ESP32-S3-1.28-BOX` / XiaoZhi AI Box hardware).

Turns an inexpensive circular ESP32-S3 voice box into a full-duplex Asterisk / FreeSWITCH / standard SIP PBX subscriber with smartwatch-style touch gestures, live call animations, NTP desk clock, and a password-protected Web Management Portal.

![ESP-SIP-Client Hero](docs/hero.jpg)

> [!WARNING]
> **Experimental Project — Use at Your Own Risk**
>
> This firmware is an **experimental prototype / proof-of-concept** created for testing and educational purposes. It is provided **"AS IS"**, without warranty of any kind. Flashing custom firmware onto your hardware, modifying device configurations, or connecting it to any VoIP/PBX network is **entirely at your own risk and responsibility**. The author assumes no liability for bricked devices, hardware damage, security issues, or any other loss. Always back up your device's original flash memory (`esptool read-flash 0x0 ALL backup.bin`) before flashing.

## Features

- **Dual Voice Modes (Switchable in Web UI)**
  - **Local SIP (LAN Direct UDP):** Standard RFC 3261 SIP/UDP + RTP (G.711 PCMA / PCMU) with MD5 Digest Authentication (`401`/`407`), `OPTIONS`/`NOTIFY` `200 OK`, incoming/outgoing `INVITE`, `CANCEL`, `BYE`, `486 Busy Here`, speed-dial, and live Auto-Answer
  - **Cloud WSS (Internet TLS `:443`):** Secure WebSocket over TLS with **ALPN `http/1.1`** (compatible with port-443 Nginx/TURNS multiplexers), ESP-IDF root CA bundle verification (plus optional self-signed mode), JSON call signaling, and decoupled non-blocking full-duplex 20 ms G.711 A-law (`PCMA`) binary audio streaming — no exposed SIP/RTP ports required! See [docs/AIPBX_WSS_BRIDGE_SPEC.md](docs/AIPBX_WSS_BRIDGE_SPEC.md) for the server-side bridge protocol
  - Full-duplex 8 kHz 16-bit audio via **ES8311** codec + Class-D PA (`NS4150B`) with soft 30% startup chime
- **3D Glossy 240×240 Round Touch UI (`GC9A01` + `CST816D`)**
  - **Smartwatch 3D Renderer:** Precomputed radial-gradient watch-glass background, drop-shadowed vertical-gradient text, glossy 3D spherical buttons (`X` / `OK`), raised glass cards, glowing bezel rings, and synchronized internal SPI DMA strip transfers (tear-free during TLS calls)
  - **1:1 Finger-Tracking Transitions:** Smooth PSRAM double-buffered vertical menu sliding and horizontal contact sliding with cubic ease-out physics
  - **6 Screens:** `Clock` (NTP time/date + battery arc + SIP/WSS dot) · `Dialpad` (3D round touch 0–9 keypad + Backspace + Call) · `Info` · `Recents` (last 10 calls persisted in NVS) · `Phonebook` (up to 10 contacts) · `Settings` (Volume, PWM Brightness & live **Auto-Answer ON/OFF**)
  - **Hold-to-Dial Speedometer Gauge:** Thick 16 px glowing clockwise circular progress ring prevents accidental dialing (configurable `Instant` / `1s` / `2s`)
  - **Live Call Animations:** Expanding green sonar radar ripples + 3D Answer/Reject buttons on incoming calls, rotating cyan orbit spinner on outgoing calls, and a live 9-bar 3D audio EQ visualizer + Mute indicator during calls
  - **Missed Call Badge & Auto Sleep:** Red missed-call badge + RGB LED (`IO48`) indicator, idle backlight sleep with **tap-to-wake** or physical button wake
- **Zero-Friction Wi-Fi & Unified Web Portal**
  - **Automatic Hotspot Fallback:** Boots into SoftAP (`AiPBX-Box-XXXX`, `192.168.4.1`) with Captive Portal DNS if no Wi-Fi is saved or unreachable (or hold the left button for 5s anytime)
  - **Bright 4-Tab Web UI (`SIP / Cloud` · `Phonebook` · `Wi-Fi` · `Device`):** Accessible in both Hotspot mode (`http://192.168.4.1`) and normal STA mode (`http://<ip>` / `http://aipbx-box.local`), protected by HttpOnly cookie session login (default password: `admin`)
  - **Live Apply (No Reboot Needed):** Auto-Answer, Phonebook (10 contacts), Speaker Volume, Microphone Gain, Screen Brightness, Sleep Timeout, Dial Hold Time, and Web Password apply immediately on **Save Only** (reboot is only needed when changing Wi-Fi, connection mode, or SIP/WSS server credentials)

## Supported Hardware

Tested on **Spotpear `ESP32S3-AI-BOX-1.28`** (ESP32-S3 QFN56, 16 MB QIO Flash, 8 MB Octal PSRAM):

| Peripheral | Component | GPIO Pins |
| :--- | :--- | :--- |
| **Power Latch** | Battery Hold | `GPIO 3` (must be driven HIGH on boot) |
| **Display** | 1.28" 240×240 GC9A01 (SPI) | `SCLK=4`, `MOSI=2`, `CS=5`, `DC=47`, `RST=38`, `BL=42` (PWM inverted) |
| **Touch** | CST816D (I2C1, `0x15`) | `SDA=11`, `SCL=7`, `RST=6`, `INT=12` |
| **Audio Codec** | ES8311 (I2C0 `0x18` + I2S0) | `MCLK=16`, `BCLK=9`, `WS=45`, `DOUT=8`, `DIN=10`, `SDA=15`, `SCL=14` |
| **Audio Amp** | Class-D PA (NS4150B) | `PA_EN=46` |
| **Controls / LED** | Left Button & WS2812 RGB | `BOOT=0`, `RGB_LED=48` |
| **Battery** | ADC + Charge Detect | `ADC=1`, `CHG=41` |

## Touch & Button Controls

| Context | Gesture / Button | Action |
| :--- | :--- | :--- |
| **Idle** | Swipe **Up / Down** | Slide between `Clock`, `Dialpad`, `Info`, `Recents`, `Phonebook`, `Settings` |
| **Dialpad** | Tap **`0`–`9`** / **`<`** / **`OK`** | Enter digits / Backspace / Dial immediately (left physical button also dials) |
| **Recents / Phonebook** | Swipe **Left / Right** | Slide between entries (up to 10) |
| **Recents / Phonebook** | **Hold** (1s / 2s) | Fill circular gauge to dial selected number |
| **Settings** | **Tap** / Swipe **Left / Right** | Switch `VOL` → `BRT` → `AUTO` / Adjust or toggle live |
| **Incoming Call** | Tap **Left (X)** / **Right (OK)** | Reject (`486 Busy`) / Answer (`200 OK`) |
| **In Call** | Swipe **Up / Down** | Adjust speaker volume (`±10%`) |
| **In Call** | Swipe **Left / Right** or Left Button | Toggle microphone **Mute** |
| **In Call** | **Tap** screen | Hang up (`BYE`) |
| **Screen Asleep** | **Tap** screen or Left Physical Button | Wake screen (first tap only wakes, no accidental press) |
| **Anytime** | Hold Left Physical Button **5s** | Force Wi-Fi Hotspot Setup Mode |

## Architecture

Designed with strict lower-triangular (uncoupled) layering:

```
Layer 4 (Orchestrator):  main.c (mode dispatcher: Local SIP / Cloud WSS)
Layer 3 (Presentation):  ui_display (GC9A01 3D PSRAM renderer + sync SPI DMA strips)
Layer 2 (Services):      wifi_manager (STA/AP/DNS/mDNS) | web_portal (HTTP+Auth) | sip_client (SIP/RTP) | wss_client (TLS WSS/PCMA)
Layer 1 (Hardware):      board_bsp (Power/Touch/LED/Button/Battery) | audio_hal (ES8311/I2S/G.711)
Layer 0 (Core State):    app_config (NVS) | app_state (thread-safe state snapshot)
```

## Build & Flash

Requires **ESP-IDF v5.5+**:

```bash
git clone https://github.com/mahirgul/esp-sip-client.git
cd esp-sip-client
source ~/esp/esp-idf/export.sh
idf.py set-target esp32s3
# Optional: configure default Wi-Fi / Web password via menuconfig
# idf.py menuconfig  -> "ESP-SIP-Client Defaults"
idf.py build
idf.py -p /dev/ttyACM0 -b 921600 flash monitor
```

## First-Time Setup

1. Power on the device — if no Wi-Fi is configured, it creates an open hotspot **`AiPBX-Box-XXXX`** (`192.168.4.1`).
2. Connect from your phone or laptop and open **http://192.168.4.1**.
3. Sign in with the default password **`admin`** (change it immediately under *Audio, Display & Security*).
4. Scan & select your Wi-Fi network, choose **Local SIP** (LAN IP/extension/password) or **Cloud WSS** (`wss://<domain>/api/plugins/wss-voice-bridge/ws` + device token), then click **Save & Reboot**.
5. Once connected to Wi-Fi, manage the device anytime via its LAN IP or **http://aipbx-box.local**.

## License

Released under the [MIT License](LICENSE).
