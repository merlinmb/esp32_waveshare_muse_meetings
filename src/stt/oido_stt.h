#pragma once
#include <Arduino.h>

// On-chip speech-to-text with the Oido (tinyasr) engine, for Talk to Muse.
//   Acoustic model (.tnm, ~5.9 MB): copied once from the SD card into the 'oido' flash partition and memory-mapped;
//   the most-used weights are then copied into whatever PSRAM is spare.
//   Language model (.tlm, ~1.3 MB): read from the SD card into PSRAM when it fits, otherwise greedy decoding.
// The engine runs in its own task on Core 0 (low priority), only while STT is enabled. Muse gets the text only once
// the whole utterance is transcribed (all samples up to the release, then the final chunk and decode).

void oido_stt_begin();   // after settings_load(), sd_begin() and audio_begin(): loads the models if enabled
void oido_stt_apply();   // the settings changed: load, reload or unload to match g_cfg
bool oido_stt_ready();   // models loaded
bool oido_stt_loading(); // enabled and still installing / loading (false once ready, failed or off)
bool oido_stt_engine_up(); // the engine holds memory (loading or loaded); false while paused for BLE pairing
bool oido_stt_busy();   // a Talk to Muse utterance is being heard or transcribed (until its text is handed to Muse)
String oido_stt_status();  // one line for the web portal
String oido_stt_last();    // last final transcript

// Push-to-talk utterance. While the button is held the engine follows the PTT buffer (ptt_live), so only the last
// chunk is left to compute on release. Callbacks run on the STT task.
bool oido_stt_listen_start(void (*partial)(const String &text));  // false: not ready, use the recording instead
void oido_stt_listen_cancel();
// samples: the count ptt_stop() returned. false: STT went away, use the recording instead.
bool oido_stt_listen_finish(size_t samples, void (*done)(const String &text));

// A recording of up to 30 s (this firmware's 16 kHz mono WAV) transcribed from the SD card on the STT task. Push-to-talk
// is not transcribed meanwhile (listen_start returns false). done runs on the STT task: ok false when it stopped (STT
// unloaded, file unreadable or too long), text "" when there was no speech. false: STT not ready or already busy.
bool oido_stt_file_start(const String &wav_path, void (*done)(bool ok, const String &text));
int oido_stt_file_progress();  // 0..100 while a recording is being transcribed, else -1
