#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <functional>
#include <vector>

enum class SyncState : uint8_t { None, Queued, Synced, Error };

struct RecInfo {
  String name;       // base name, e.g. 20260101_120000
  uint32_t size = 0;
  uint32_t duration_s = 0;
  SyncState sync = SyncState::None;
};

bool sd_begin();                                // mounts + starts a watcher that retries until a card appears
void sd_request_mount();                        // ask the watcher to try mounting now (non-blocking)
bool sd_mount_pending();                        // true until the watcher has handled that request
void sd_unmount();
bool sd_format(String &err);                    // erase the card (new FAT volume), remount, recreate the folders
bool sd_ready();
uint64_t sd_free_bytes();
String sd_wav_path(const String &base);
String sd_json_path(const String &base);
std::vector<RecInfo> sd_list_recordings();      // newest first
bool sd_delete_recording(const String &base);
String sd_read_text(const String &path);
bool sd_write_text(const String &path, const String &txt);
// Sidecar helpers
bool sd_sidecar_update(const String &base, std::function<void(JsonDocument &)> fn);
bool sd_sidecar_load(const String &base, JsonDocument &doc);
bool sd_queue_add(const String &base);          // adds to /sync_queue.json
bool sd_queue_pop(String &base);                // peek+remove first
size_t sd_queue_size();
