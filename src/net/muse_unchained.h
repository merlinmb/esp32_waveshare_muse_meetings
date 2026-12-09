#pragma once
#include <Arduino.h>

#define MUSE_VOICE_NOTE_INSTRUCTION \
  "Respond in concise, natural spoken sentences suitable for text-to-speech. " \
  "Do not use Markdown, bullet points, asterisks, code blocks, URLs, or emojis."

#ifndef MUSE_BASE_URL
#define MUSE_BASE_URL "https://muse.ai"
#endif
// Wire endpoints are overridable at build time (-DMUSE_VOICE_PATH=\"...\") if muse.ai changes them.
#ifndef MUSE_VOICE_PATH
#define MUSE_VOICE_PATH "/api/gadgets/voice_note"
#endif
#ifndef MUSE_TEXT_PATH
#define MUSE_TEXT_PATH "/api/gadgets/ask"
#endif

enum class MuseState : uint8_t { Idle, Listening, Thinking, Speaking, Sleeping };
enum class MuseAuth : uint8_t { Unknown, Ok, CookieExpired, Offline };

void muse_begin();                         // worker task on Core 0
MuseState muse_state();
MuseAuth muse_auth();
String muse_last_reply();
String muse_last_transcript();

void muse_ptt_begin();                     // start capturing mic
void muse_ptt_end();                       // stop, upload, ask, speak
void muse_interrupt();                     // stop TTS playback
void muse_ask_text(const String &text);    // text query (also used by local tool bridge)
void muse_set_error_cb(void (*cb)(const char *));  // UI toast hook (cookie expired etc.)
