# esp32_waveshare_muse_meetings

Firmware for the **Waveshare ESP32-S3-Touch-AMOLED-1.8** (368×448 AMOLED, ES8311 codec, microSD) combining:

1. **AI meeting recorder** – 16 kHz mono WAV + JSON sidecar on SD, auto-upload to `meetings.mgbeets.com` (REST + MCP JSON-RPC).
2. **Phone-free Meta Muse agent ("Unchained")** – talks to muse.ai with a browser session cookie, speech-friendly prompt wrapper, local OpenAI-compatible TTS (Kokoro-82M) decoded with Helix MP3.
3. **LVGL 9 touch UI** – 4 screens (Muse, Record, Library, Settings) reachable from a large bottom tab bar or by swiping, [RoboEyes](https://github.com/FluxGarage/RoboEyes) animated face, 16-bar recording level meter, on-device Wi-Fi keyboard.

> **Status:** this code was generated from a spec and has **not yet been compiled or run on hardware** (the authoring environment could not reach the PlatformIO registry). Expect to fix a few compile errors / register tweaks on first build. The muse.ai wire endpoints (`MUSE_VOICE_PATH`, `MUSE_TEXT_PATH` in `src/net/muse_unchained.h`) are placeholders – check them against the upstream [muse-esp32-unchained](https://github.com/dan1t0/muse-esp32-unchained) / Muse gadget SDK and override with `-D` build flags.

## Hardware notes
- Two board revisions are auto-detected at boot by I²C probing: **V1** `SH8601` + `FT3168` (0x38), **V2** `CO5300` + `CST820` (0x15, 16-px X offset).
- Pins and addresses: `include/board_config.h`. Brightness uses MIPI DCS `0x51` (no PWM backlight).
- Keep UI inside the ~55 px rounded corners (`UI_SAFE` = 24 px plus status-bar insets). Layout constants (status bar, tab bar, content area, 56 px touch targets) live in `src/ui/ui_theme.h`.
- Core split: **Core 1** = LVGL, touch, IMU/power. **Core 0** = I²S capture, SD writer, Wi-Fi, Muse, TTS, uploads.
- All big buffers (LVGL draw buffers, 512 KB audio ring, PTT buffer, JSON docs) live in PSRAM.
- Uses the legacy `driver/i2s.h` API with `platform = espressif32@^6.9.0` (Arduino-ESP32 2.x). I²S runs at a fixed 16 kHz full duplex; TTS audio is resampled to 16 kHz.

## Build & flash (PlatformIO / VS Code)
```sh
cp include/secrets.h.example include/secrets.h   # optional first-boot defaults (git-ignored)
pio run -t upload
pio device monitor
```
Partition table (`partitions.csv`): nvs 32 KB, otadata 8 KB, app0/app1 4.5 MB each, littlefs ~6.9 MB.

## First-time setup
1. If no saved network can be joined, the device falls back to the network in `include/secrets.h` (`SECRET_WIFI_SSID` / `SECRET_WIFI_PASS`) and, if that also fails, starts the setup AP (**`MuseBuddy-Setup`** by default, override with `SECRET_AP_SSID` / `SECRET_AP_PASS`); browse to `http://192.168.4.1`. Otherwise use Settings → *Scan Wi-Fi* on the device, or open `http://<device-ip>`.
2. The **web portal** (port 80) lets you paste long values: Muse cookie, TTS URL/model/voice, meetings URL / MCP URL / API key, and download `.wav` recordings. Everything is stored in NVS (`Preferences`).

### Getting the muse.ai session cookie
1. Log in at <https://muse.ai> in a desktop browser.
2. Open DevTools → Network, reload, click any request to `muse.ai`.
3. Copy the full **`Cookie:`** request header value.
4. Paste it into the portal's *Session cookie* field. It is stored under NVS namespace `muse_auth`, key `session_cookie`. On HTTP 401/403 the status dot turns amber and a toast asks you to refresh it.

Treat the device like a logged-in browser: NVS is not encrypted.

### Local Kokoro-82M TTS
Run an OpenAI-compatible server (e.g. [Kokoro-FastAPI](https://github.com/remsky/Kokoro-FastAPI)) and set `tts_url` to e.g. `http://savage.local:8880/v1/audio/speech`. Defaults: model `kokoro`, voice `af_heart`. Use Settings → *Test TTS Voice*. If the server is unreachable the reply is shown as text only.

### meetings.mgbeets.com
Set `meetings_url` (`https://meetings.mgbeets.com`), `mcp_url` (default `<url>/mcp`) and `meetings_key`. Finished recordings are POSTed to `/api/upload` (Bearer auth, `X-Device-ID`); the returned `meeting_id`, `transcript`, `action_items` are merged into the `.json` sidecar. MCP tools used: `meetings.list_recent`, `meetings.search_notes`, `meetings.push_bookmark`.

## Usage
- **Muse screen:** hold the on-screen button (or `BOOT`) to talk; tap the avatar to interrupt speech; rub the avatar for a happy reaction; shake the device for a dizzy one. Voice commands such as "start recording", "stop recording", "bookmark this moment", "summarize my last meeting" are handled locally / via MCP.
- **Record:** big red button starts/stops, left button pauses/resumes, right button flags a key moment, plus an auto-sync toggle. The level meter only moves while recording. On this page `BOOT` toggles recording.
- **Recordings:** tap an item to play, push, read the AI summary, or delete.
- **Power:** after the nap timeout (not while recording) the panel and PA power down and the ESP32-S3 light-sleeps (wake: touch, `BOOT`, motion polling). On wake Wi-Fi does a clean `esp_wifi_disconnect()` → `esp_wifi_connect()` with exponential backoff. Long-press `PWR` unmounts the SD card and powers off.

## Security notes
TLS connections currently use `setInsecure()` (encrypted, server not verified) – see `src/net/http_util.h`; swap in a CA bundle/pinned certs for production. The setup portal has no authentication; use it on trusted networks only.

## Layout
`src/hw` (display/touch, power/IMU/RTC, audio, SD) · `src/net` (Wi-Fi, Muse, TTS, meetings, portal) · `src/ui` (theme, manager, avatar, 4 screens) · `src/settings.*` (NVS).
