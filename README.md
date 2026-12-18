# esp32_waveshare_muse_meetings

Firmware for the **Waveshare ESP32-S3-Touch-AMOLED-1.8** (368×448 AMOLED, ES8311 codec, microSD) combining:

1. **AI meeting recorder** – 16 kHz mono WAV + JSON sidecar on SD, resumable auto-upload to the meeting-buddy server (`meetings.mgbeets.com`).
2. **Phone-free Meta Muse agent ("Unchained")** – pairs with the Muse app as a community gadget and talks to Muse through the [muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk) protocol (SDK token, BLE pairing, Noise-encrypted tunnel), speech-friendly prompt wrapper, local OpenAI-compatible TTS (Kokoro-82M) decoded with Helix MP3.
3. **On-chip speech-to-text** – [Oído](https://github.com/lokutor-ai/oido) (`tinyasr`) transcribes Talk to Muse on the ESP32-S3 itself, so Muse gets text instead of a WAV.
4. **LVGL 9 touch UI** – 4 screens (Muse, Record, Library, Settings) reachable from a large bottom tab bar or by swiping, [RoboEyes](https://github.com/FluxGarage/RoboEyes) animated face, 16-bar recording level meter, on-device Wi-Fi keyboard.

> **Status:** pairing, registration and voice turns with a live Muse work. Watch the serial log on first use (see *Serial log* below).

## Hardware notes
- Two board revisions are auto-detected at boot by I²C probing: **V1** `SH8601` + `FT3168` (0x38), **V2** `CO5300` + `CST820` (0x15, 16-px X offset).
- Pins and addresses: `include/board_config.h`. Brightness uses MIPI DCS `0x51` (no PWM backlight).
- Keep UI inside the ~55 px rounded corners (`UI_SAFE` = 24 px plus status-bar insets). Layout constants (status bar, tab bar, content area, 56 px touch targets) live in `src/ui/ui_theme.h`.
- Core split: **Core 1** = LVGL, touch, IMU/power. **Core 0** = I²S capture, SD writer, Wi-Fi, Muse, TTS, uploads, on-chip STT (lowest priority).
- All big buffers (LVGL draw buffers, 512 KB audio ring, PTT buffer, JSON docs) live in PSRAM.
- Builds on the [pioarduino](https://github.com/pioarduino/platform-espressif32) platform 55.03.313 (Arduino-ESP32 3.x, ESP-IDF 5) and still uses the legacy `driver/i2s.h` API. I²S runs at a fixed 16 kHz full duplex; TTS audio is resampled to 16 kHz.
- **Audio:** ES8311 initialised with the register sequence from Waveshare's `15_ES8311` example (same on V1 and V2). The speaker amplifier enable is **GPIO46**, not the TCA9554 expander.
- **Power:** AXP2101 PMU (battery %, charging, USB/VBUS detection, power key), PCF85063 RTC, QMI8658 IMU. The `PWR` key is on the PMU, not a GPIO, so it can't wake the ESP32 directly: during a nap its press is read from the PMU's IRQ register every 500 ms.
- **I²C recovery:** a USB/esptool reset restarts only the ESP32, so a sensor caught mid-read can hold SDA low. At boot the bus is clocked free and given a STOP before `Wire` starts.
- **TLS memory:** mbedTLS allocations are redirected to PSRAM (`mbedtls_platform_set_calloc_free` in `main.cpp`), so several TLS sessions (Muse link, TTS, uploads) fit alongside BLE.
- **WebSockets library patch:** `scripts/patch_websockets.py` (a pre-build script) makes the library's 15 KB inbound frame limit overridable; `platformio.ini` raises it to 70 KB (`-DWEBSOCKETS_MAX_DATA_SIZE`) because Muse sends larger frames.

## Build & flash (PlatformIO / VS Code)
```sh
cp include/secrets.h.example include/secrets.h   # optional first-boot defaults (git-ignored)
pio run -t upload
pio device monitor
```
Partition table (`partitions.csv`): nvs 32 KB, otadata 8 KB, app0/app1 4.5 MB each, `oido` ~6.8 MB (data, subtype 0x40) holding the speech model. It replaced the unused `littlefs` partition, so a device built before that needs one USB flash to take the new table.

## First-time setup
`include/secrets.h` holds first-boot defaults. Values saved later in the web portal or on the device (NVS) take precedence, except that an empty saved value falls back to `secrets.h` for the TTS and meetings URL/keys and the Find My key file path.

| Define | Used for |
|---|---|
| `SECRET_WIFI_SSID` / `SECRET_WIFI_PASS` | fallback Wi-Fi network |
| `SECRET_WIFI_SSID2` / `SECRET_WIFI_PASS2` | optional failover network (e.g. a phone hotspot), tried after the first |
| `SECRET_AP_SSID` / `SECRET_AP_PASS` | setup access point (optional) |
| `MUSE_GADGET_TOKEN` | Muse SDK token (`mgst_...`) |
| `SECRET_TTS_URL` / `SECRET_TTS_KEY` | Kokoro / OpenAI-compatible TTS server and its Bearer key |
| `SECRET_MEETINGS_URL` / `SECRET_MEETINGS_KEY` | meeting-buddy server and its `UPLOAD_TOKEN` |
| `SECRET_FINDMY_KEYS_PATH` | Find My (Haystack) key file on the SD card (default `/haystack/keyfile`) |

1. If no saved network can be joined, the device falls back to the network in `include/secrets.h` (`SECRET_WIFI_SSID` / `SECRET_WIFI_PASS`) and, if that also fails, starts the setup AP (**`MuseBuddy-Setup`** by default, override with `SECRET_AP_SSID` / `SECRET_AP_PASS`); browse to `http://192.168.4.1`. Otherwise use Settings → *Scan Wi-Fi* on the device, or open `http://<device-ip>`.
2. The **web portal** (port 80) lets you paste long values: Muse SDK token, TTS URL/key/model/voice, meetings URL / upload token, and download `.wav` recordings. Key fields left blank keep the current value. Everything is stored in NVS (`Preferences`).

### Connecting to Muse (muse-gadget-sdk)
The device registers as a *community gadget*, exactly like the SDK's own ESP32/Linux gadgets.
1. Create an SDK token at <https://gadgets.muse.ai/settings/sdk-tokens> and put it in `include/secrets.h` as `#define MUSE_GADGET_TOKEN "mgst_..."` (or paste it into the web portal). Review the [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms).
2. In the Muse app turn on **Settings > Devices > Developer mode > Allow community devices**.
3. On the device open **Settings > Muse > Pair with Muse app** (it also opens by itself on first boot while unpaired). In the app choose **Settings > Devices > Add Device** and pick **`MuseGadget-XXXXXX`** (the name is shown on the device) and tap **Pair** on the device when it asks for confirmation (the SDK's one-press confirmation). Pairing runs over BLE; the app hands the device its device token and tells Muse which SDK token it uses.
   Starting pairing disconnects the device from Wi-Fi, so it can join the network the app hands over. Afterwards it reconnects as usual.
4. After pairing the device fetches your Muse VM from `api.muse.ai`, opens a Noise-encrypted WebSocket tunnel to it, registers with the commands below and sends your voice notes/text through `/chat/stream`. The status dot in the top bar is purple (not paired), green (connected), amber (Muse refused the device: pair again) or red (offline).

**The phone app is only needed for pairing.** Afterwards the device connects to your Muse VM on its own over Wi-Fi; the app does not need to be running. Conversations still appear in your Muse chat history.

Following the SDK's post-pairing rules:
- **Device commands:** `device.guide` (a short usage guide Muse can read), `recorder.start`, `recorder.stop`, `recorder.bookmark`, `meetings.list_recent`.
- **Keep-alive:** a `link.heartbeat` goes out after each successful registration and every 24 h; without it Muse drops the session after a few seconds.
- **Token refresh:** the device token is refreshed only when Muse rejects it, retrying from 1 min doubling to 30 min, or after 30 days of uptime. A periodic refresh never unpairs the device.
- **VM choice:** the preferred VM, then the default, then the first one.
- **Voice turns:** with on-chip STT ready (below), the transcript is sent to `/chat/stream` as a text turn; otherwise the voice note goes as a 16 kHz WAV. Either way it carries the device's `node_id`. Muse does not speak gadget replies, so the device speaks them through its own TTS (below).

Muse only records the SDK token at pairing time: after changing it, use **Unpair** and pair again. Tokens are stored in NVS (not encrypted). TLS to `api.muse.ai` and the Noise host is verified against the DigiCert Global Root G2 anchor in `src/muse/muse_ca.h`, so the clock must be set (NTP) before connecting.

### Local Kokoro-82M TTS
Run an OpenAI-compatible server (e.g. [Kokoro-FastAPI](https://github.com/remsky/Kokoro-FastAPI)).
- **URL:** set `tts_url` to the server, e.g. `https://tts.example.com`. `/v1/audio/speech` is appended if missing, and http or https both work.
- **Key:** if the server needs one, set `tts_key` (sent as `Authorization: Bearer <key>`).
- **Defaults:** model `kokoro`, voice `af_heart`.
- **Playback:** the MP3 reply is streamed into a 256 KB PSRAM buffer. A separate player task decodes and plays it once about 16 KB has arrived, so network pauses don't cause gaps.
- **Testing:** use Settings → *Test TTS voice*. A failure toast gives the reason (unreachable, TLS error, 401 bad key, nothing decoded). If the server is unreachable, Muse's reply is shown as text only.

### Meetings server (meetings.mgbeets.com)
The device talks to the [AI Meeting Buddy](https://github.com/merlinmb/esp32_ai-meeting-buddy) server (`server/receive_and_transcribe.py`).

**Setup:** set `meetings_url` (`https://meetings.mgbeets.com`; a URL ending in `/upload` also works) and `meetings_key`. The key is the server's `UPLOAD_TOKEN`, sent as `X-Upload-Token`. Without the key, uploads wait.

**Upload protocol:** the same resumable chunked protocol as the reference M5StickS3 device.
1. `GET /upload/status?name=<file>.wav` returns how many bytes the server already has.
2. `POST /upload/chunk` sends 256 KB at a time, with the headers `X-File-Name`, `X-Chunk-Offset` and `X-Upload-Final`.
3. A 409 reply means the device continues from the server's byte count.
4. `<bytes> COMPLETE <id>` finishes the upload; the meeting id is stored in the `.json` sidecar.
5. Moments flagged during the recording then go to `POST /api/meetings/<id>/moments`.

**Upload queue:**
- Recordings are queued in `/sync_queue.json` on the SD card: automatically when one stops (auto-sync on), from the Library, or all at once with Settings → *Upload recordings*.
- A background task uploads one recording at a time when Wi-Fi, the token and the SD card are ready and nothing is recording. Uploads pause while a Talk to Muse utterance is being heard and transcribed on the device (between 256 KB chunks for one already running).
- A failed upload is retried after 1 min and resumes where it stopped. Queue entries whose WAV no longer exists are dropped.

**Reading back:** the device calls the REST API that the server's `mcp-server` wraps, directly with the same token (no MCP session needed).
- `GET /api/notes`: recent meetings, for Muse's `meetings.list_recent`.
- `GET /api/notes/<id>`: a recording's processed note, for the Library's *AI Summary*.
- `POST /api/ask`: answers from your notes (available in code, not yet in the UI).

### On-chip speech-to-text (Oído)
Talk to Muse is transcribed on the device by the [Oído](https://github.com/lokutor-ai/oido) streaming engine (`lib/tinyasr`, copied from the upstream repo with small local changes listed in its README), so Muse receives a text turn.

- **Models:** put `oido_v2b.tnm` (acoustic model, ~5.9 MB) and `oido_v2.tlm` (language model, ~1.3 MB) on the SD card under `/models/` ([Hugging Face](https://huggingface.co/lokutor-ai/oido-v2-realtime-int4)). On first use the `.tnm` is copied into the `oido` flash partition (about a minute; progress in the web portal) and memory-mapped from then on; it is copied again only when the file on the card changes. The `.tlm` is read into PSRAM at each start when it fits, otherwise decoding is greedy (somewhat less accurate).
- **Settings:** web portal → *On-chip speech-to-text*: the *On-Chip Speech-to-Text (Oído)* switch (on by default), the two model paths and a status line with the last transcript. With STT off or not ready, Talk to Muse sends the WAV as before.
- **Memory:** the engine's streaming state and as many weights as fit go to PSRAM (about 25% of the weights; the rest are read from flash). Its GEMM work buffers (~27 KB) are lent internal RAM only for the duration of an utterance. The STT task has a 13 KB stack.
- **Speed:** about 1.75× real time on this board (upstream measures 0.54 on a bare ESP-IDF build with all weights in PSRAM and a 64 KB data cache), so the text follows a 10 s utterance by roughly 8 s. While Muse is thinking the avatar stays still to leave the CPU and memory bus to the engine.
- **Recordings to Muse:** the Library's *↑ Muse* runs a recording of up to 30 s through the same engine, read from the SD card as one utterance. Push-to-talk isn't transcribed meanwhile and sends the WAV instead. Meeting uploads keep running, so no internal RAM is lent. The Muse SDK only documents `audio/wav` file items and image items, so the `text/plain` attachment may be refused. If Muse rejects it, the transcript is sent again inline after the prompt, and the serial log shows `[muse] text attachment refused`.
- **Licences:** the engine code is GPL-3.0 (`lib/tinyasr/LICENSE`); the model files are CC BY-NC-SA 4.0 with Lokutor's terms (non-commercial) and are not part of this repository.

## Usage
- **Muse screen:** tap **Talk to Muse** to start talking and tap it again to send (it sends by itself after 30 s, the longest utterance), or hold `BOOT` to talk and release it to send. The button is greyed out and ignores touches while the device isn't connected to Muse or the speech model is still loading (*Loading speech model...*); `BOOT` then shows why. While you speak the recognised words appear as you go; Muse gets the text only after the whole utterance is transcribed. The button also shows what Muse is doing (*Talk to Muse*, *Tap to send* / *Release to send*, *Thinking...*, *Speaking*). Tap the avatar to interrupt speech; rub the avatar for a happy reaction; shake the device for a dizzy one. Ask Muse to "start recording", "stop recording", "bookmark this moment" or "list my recent meetings" - it calls the device commands registered above.
- **Record:** big red button starts/stops, left button pauses/resumes, right button flags a key moment. The level meter only moves while recording. On this page `BOOT` toggles recording.
- **Recordings:** each row shows the date, length and size, and whether it is synced. Synced recordings stay on the SD card until you delete them. Tap a row for its menu:
  - **Play** plays it; tap again to stop. **Upload** queues it for the meetings server.
  - **↑ Muse** (recordings shorter than 30 s) transcribes it on the device with Oído, then sends the transcript to Muse as `transcript.txt` with the prompt *Review, and action any items in the attached file*. The button shows progress while transcribing. Muse's reply appears and is spoken on the Muse screen. The button is greyed out while Muse isn't connected or the recording is 30 s or longer, and it needs on-chip speech-to-text to be on and ready.
  - **AI Summary** fetches the note the meetings server wrote for an uploaded recording (`GET /api/notes/<id>`).
  - **Delete** removes the recording and its sidecar. **Back** closes the menu.
- **Settings:**
  - **Wi-Fi:** scan and join networks.
  - **Muse:** pair or unpair.
  - **Display & Audio:** brightness, speaker volume, mic gain and the auto-nap timeout.
  - **Storage:** *Check SD card*; *Format SD card*, which erases everything after a second tap within 5 s, then recreates `/recordings` and `/transcripts`.
  - **Services:** *Test TTS voice*; *Auto-sync to meetings* (queue each recording for upload when it stops); *Upload recordings*, which uploads every recording not yet on the server. The button stays disabled until the run finishes, and a toast gives the outcome.
- **Power:**
  - **Nap:** after the nap timeout (not while recording or playing), the panel and amplifier switch off and the ESP32-S3 light-sleeps. A short press of `PWR` or `BOOT`, or plugging in USB, wakes it; touch and motion don't, so it stays asleep in a pocket. A short press of `PWR` also naps immediately. Shaking the device only animates the eyes and doesn't keep the screen awake.
  - **USB:** while USB power is connected, auto-nap is off, so flashing, serial logs, the Muse link and uploads aren't interrupted.
  - **Wi-Fi:** power save is off while connected (it stalled large uploads), and on while Bluetooth pairing runs, which needs it. After a nap, Wi-Fi reconnects cleanly with exponential backoff.
  - **Off:** a long press of `PWR` unmounts the SD card and powers off, awake or napping. Press `PWR` again to power on.

## Serial log
115200 baud. Useful prefixes:

| Prefix | What it shows |
|---|---|
| `[ui]` | touches (what was hit, tap or swipe), screen changes, toasts |
| `[pair]`, `[muse-api]`, `[link]`, `[muse]` | pairing, VM lookup, Noise link, registration, heartbeat, chat turns, upload size/speed |
| `[tts]` | MP3 bytes, frames decoded, buffer underruns, timing |
| `[stt]` | speech model install/load, memory, per utterance: seconds of speech, compute time (RTF), delay after release, transcript |
| `[audio]`, `[rec]` | playback of SD files, saved recordings |
| `[sync]`, `[meetings]` | upload queue (why it waits), chunk progress, server replies |
| `[power]` | USB connected or disconnected |
| `SD:` | mount, format |

The boot line names the reset reason, for example `crash (panic)` or `task watchdog`.

## Security notes
TLS to the Muse API and the Noise host is verified (see above). Other TLS connections (TTS, meetings server) use `setInsecure()` (encrypted, server not verified) – see `src/net/http_util.h`; swap in a CA bundle/pinned certs for production. The setup portal has no authentication; use it on trusted networks only.

## Layout
`src/hw` (display/touch, power/IMU/RTC, audio, SD) · `src/muse` (BLE pairing, Muse API, Noise link, credential store) · `src/net` (Wi-Fi, Muse session, TTS, meetings sync, portal) · `src/stt` (on-chip STT) · `lib/tinyasr` (Oído engine, GPL-3.0) · `src/ui` (theme, manager, avatar, 4 screens) · `src/settings.*` (NVS) · `scripts/` (build patches).
