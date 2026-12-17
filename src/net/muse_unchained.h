#pragma once
#include <Arduino.h>

#define MUSE_VOICE_NOTE_INSTRUCTION \
  "Respond in concise, natural spoken sentences suitable for text-to-speech. " \
  "Do not use Markdown, bullet points, asterisks, code blocks, URLs, or emojis."

enum class MuseState : uint8_t { Idle, Listening, Thinking, Speaking, Sleeping };
// NotPaired: set the device up in the Muse app (Settings > Devices). Rejected: the Muse refused the
// device token / VM and the device must be paired again. Offline: no Wi-Fi or the Muse is unreachable.
enum class MuseAuth : uint8_t { Unknown, Ok, Rejected, Offline, NotPaired };

void muse_begin();                         // Muse session task on Core 0 + BLE setup worker
MuseState muse_state();
MuseAuth muse_auth();
String muse_status_text();                 // one-line connection / pairing status for the UI
String muse_last_reply();
String muse_last_transcript();

void muse_ptt_begin();                     // start capturing mic
void muse_ptt_end();                       // stop, send the voice note, speak the answer
void muse_interrupt();                     // stop TTS playback
bool muse_ask_text(const String &text);    // text query; false while another turn is under way (nothing sent)
// prompt with content attached as transcript.txt (text/plain); if Muse refuses the attachment, the content is sent
// inline after the prompt instead. false while another turn is under way (nothing sent).
bool muse_ask_with_text_file(const String &prompt, const String &content);
void muse_set_error_cb(void (*cb)(const char *));  // UI toast hook (not paired, rejected, ...)

void muse_notify_pairing_changed();        // wake the session task after pairing / unpairing
void muse_unpair();                        // forget the Muse pairing (the app can pair again)
