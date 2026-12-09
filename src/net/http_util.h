#pragma once
#include <Arduino.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>

// ArduinoJson allocator that places documents in PSRAM
struct SpiRamAllocator : ArduinoJson::Allocator {
  void *allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
  void deallocate(void *p) override { heap_caps_free(p); }
  void *reallocate(void *p, size_t n) override { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM); }
};
inline SpiRamAllocator *psram_alloc() { static SpiRamAllocator a; return &a; }

// Certificates are not pinned: the connection is encrypted but the server is not
// verified. See README ("Security notes") for how to enable a CA bundle.
inline void tls_prepare(WiFiClientSecure &c) { c.setInsecure(); c.setTimeout(20); }

inline String device_id() {
  uint64_t mac = ESP.getEfuseMac();
  char b[24];
  snprintf(b, sizeof b, "muse-%012llX", (unsigned long long)mac);
  return b;
}
