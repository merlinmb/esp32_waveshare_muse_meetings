#pragma once
#include <Arduino.h>

// Strips Markdown/URLs/emoji so text is speakable.
String tts_clean_text(const String &in);
// POSTs to the OpenAI-compatible /v1/audio/speech endpoint, decodes MP3 (Helix) and plays it.
// Blocking; run from a Core 0 task. Returns false if TTS is disabled/unreachable (caller shows text only).
bool tts_speak(const String &text);
// Why the last tts_speak() failed, for the UI (empty after a success).
String tts_last_error();
