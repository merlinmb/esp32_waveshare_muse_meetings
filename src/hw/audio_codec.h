#pragma once
#include <Arduino.h>

bool audio_begin();                       // ES8311 + I2S (full duplex, 16 kHz) + PSRAM ring + tasks
void audio_set_mic_gain(uint8_t g);       // 0..10 (PGA)
void audio_set_volume(uint8_t pct);       // 0..100
void audio_pa_enable(bool on);

// Recorder (WAV on SD)
bool rec_start();
void rec_pause(bool paused);
bool rec_stop();                          // finalizes header + sidecar, returns true if saved
bool rec_active();
bool rec_paused();
uint32_t rec_elapsed_s();
String rec_current_base();
void rec_flag_moment();                   // adds highlight to sidecar

// Push-to-talk capture (PSRAM buffer, 16 kHz mono)
void ptt_start();
int16_t *ptt_stop(size_t &samples);       // returns PSRAM buffer (owned by audio module, valid until next ptt_start)
bool ptt_reserve();                       // allocate the PTT buffer now (otherwise done by the first ptt_start)
const int16_t *ptt_live(size_t &samples); // buffer and samples captured so far, readable while capturing

// Playback
void audio_play_pcm(const int16_t *pcm, size_t n, int channels, int src_rate);  // blocking, streamable
void audio_play_wav_file(const String &path);                                   // async
void audio_stop_playback();
void audio_playback_reset();                // clear a stop request before new playback (TTS)
bool audio_is_playing();
bool audio_is_busy();
void audio_click();                       // short UI tick, non-blocking; skipped while recording/playing

// Levels for UI (0..1) and 16-band spectrum
float audio_mic_level();
float audio_spk_level();
void audio_spectrum(float bars[16]);
