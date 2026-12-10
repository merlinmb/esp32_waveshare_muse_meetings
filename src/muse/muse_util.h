#pragma once
// Small helpers shared by the Muse gadget protocol code (ported from facebookincubator/muse-gadget-sdk).
#include <Arduino.h>
#include <vector>
#include <string>
#include <mbedtls/base64.h>
#include <esp_random.h>

typedef std::vector<uint8_t> Bytes;

inline int muse_rng(void *, unsigned char *buf, size_t n) {
  esp_fill_random(buf, n);
  return 0;
}

// base64url without padding, as the pairing protocol uses
inline String b64url_encode(const uint8_t *d, size_t n) {
  size_t olen = 0;
  mbedtls_base64_encode(nullptr, 0, &olen, d, n);
  std::vector<uint8_t> out(olen + 1);
  mbedtls_base64_encode(out.data(), out.size(), &olen, d, n);
  String s;
  s.reserve(olen);
  for (size_t i = 0; i < olen; i++) {
    char c = out[i];
    if (c == '=') break;
    s += c == '+' ? '-' : c == '/' ? '_' : c;
  }
  return s;
}

// Rejects anything the firmware would: bad characters, impossible length, over max_chars.
inline bool b64url_decode(const String &in, Bytes &out, size_t max_chars = 4096) {
  size_t n = in.length();
  if (n == 0 || n > max_chars || n % 4 == 1) return false;
  std::string s;
  s.reserve(n + 3);
  for (size_t i = 0; i < n; i++) {
    char c = in[i];
    if (c == '-') c = '+';
    else if (c == '_') c = '/';
    else if (!isalnum((unsigned char)c)) return false;
    s += c;
  }
  while (s.size() % 4) s += '=';
  out.resize(s.size());
  size_t olen = 0;
  if (mbedtls_base64_decode(out.data(), out.size(), &olen, (const uint8_t *)s.data(), s.size()) != 0) return false;
  out.resize(olen);
  return true;
}

// Standard base64 (voice notes travel inside JSON). Returns bytes written (without NUL).
inline size_t b64_encode_to(const uint8_t *src, size_t n, uint8_t *dst, size_t cap) {
  size_t olen = 0;
  if (mbedtls_base64_encode(dst, cap, &olen, src, n) != 0) return 0;
  return olen;
}
inline size_t b64_len(size_t n) { return ((n + 2) / 3) * 4; }

inline String uuid_v4() {
  uint8_t b[16];
  esp_fill_random(b, 16);
  b[6] = (b[6] & 0x0F) | 0x40;
  b[8] = (b[8] & 0x3F) | 0x80;
  char s[40];
  snprintf(s, sizeof s, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  return s;
}

// Matches JavaScript's encodeURIComponent, as the SDK does for the VM id.
inline String uri_component(const String &in) {
  String o;
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (isalnum((unsigned char)c) || strchr("-_.!~*'()", c)) o += c;
    else { char h[4]; snprintf(h, sizeof h, "%%%02X", (unsigned char)c); o += h; }
  }
  return o;
}
