#pragma once
#include <Arduino.h>
#include <vector>

enum class SyncState : uint8_t { None, Queued, Synced, Error };

struct RecInfo {
  String name;       // base name, e.g. 20260101_120000
  uint32_t size = 0;
  uint32_t duration_s = 0;
  SyncState sync = SyncState::None;
};

bool sd_begin();
void sd_unmount();
bool sd_ready();
uint64_t sd_free_bytes();
String sd_wav_path(const String &base);
String sd_json_path(const String &base);
std::vector<RecInfo> sd_list_recordings();      // newest first
bool sd_delete_recording(const String &base);
String sd_read_text(const String &path);
bool sd_write_text(const String &path, const String &txt);
// Sidecar helpers
bool sd_sidecar_update(const String &base, std::function<void(class JsonDocument &)> fn);
bool sd_sidecar_load(const String &base, class JsonDocument &doc);
bool sd_queue_add(const String &base);          // adds to /sync_queue.json
bool sd_queue_pop(String &base);                // peek+remove first
size_t sd_queue_size();
