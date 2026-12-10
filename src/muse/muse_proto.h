#pragma once
// Protobuf subset used by the Muse Noise transport (ServiceRequest/Response, ServiceFrame,
// NoiseTransportFrame). Field numbers follow the muse-gadget-sdk envelope definitions.
#include "muse_util.h"
#include <utility>

typedef std::vector<std::pair<String, String>> HeaderList;

inline void pb_varint(Bytes &o, uint64_t v) {
  while (v >= 0x80) { o.push_back((uint8_t)(v | 0x80)); v >>= 7; }
  o.push_back((uint8_t)v);
}
inline void pb_key(Bytes &o, int field, int wire) { pb_varint(o, ((uint64_t)field << 3) | wire); }
inline void pb_uint(Bytes &o, int field, uint64_t v) { pb_key(o, field, 0); pb_varint(o, v); }
inline void pb_bytes(Bytes &o, int field, const uint8_t *p, size_t n) {
  pb_key(o, field, 2);
  pb_varint(o, n);
  o.insert(o.end(), p, p + n);
}
inline void pb_str(Bytes &o, int field, const String &s) { pb_bytes(o, field, (const uint8_t *)s.c_str(), s.length()); }

struct PbReader {
  const uint8_t *p, *end;
  PbReader(const uint8_t *d, size_t n) : p(d), end(d + n) {}
  bool done() const { return p >= end; }
  bool varint(uint64_t &v) {
    v = 0;
    for (int i = 0, shift = 0; i < 10; i++, shift += 7) {
      if (p >= end) return false;
      uint8_t b = *p++;
      v |= (uint64_t)(b & 0x7F) << shift;
      if (!(b & 0x80)) return true;
    }
    return false;
  }
  bool key(int &field, int &wire) {
    uint64_t k;
    if (!varint(k)) return false;
    field = (int)(k >> 3);
    wire = (int)(k & 7);
    return field != 0;
  }
  bool bytes(const uint8_t *&b, size_t &n) {
    uint64_t len;
    if (!varint(len) || len > (uint64_t)(end - p)) return false;
    b = p;
    n = (size_t)len;
    p += len;
    return true;
  }
  bool skip(int wire) {
    uint64_t v;
    const uint8_t *b;
    size_t n;
    switch (wire) {
      case 0: return varint(v);
      case 1: if (end - p < 8) return false; p += 8; return true;
      case 2: return bytes(b, n);
      case 5: if (end - p < 4) return false; p += 4; return true;
    }
    return false;
  }
};

enum ServiceType : uint8_t { SVC_DAEMON = 0, SVC_GADGET = 6 };

// ---- encoding -----------------------------------------------------------------------------

inline Bytes frame_request(int64_t stream_id, const char *verb, const String &path, const HeaderList &hdrs,
                           const uint8_t *body, size_t blen, bool end_body) {
  Bytes req;
  pb_bytes(req, 1, (const uint8_t *)verb, strlen(verb));
  pb_str(req, 2, path);
  for (auto &h : hdrs) {
    Bytes hb;
    if (h.first.length()) pb_str(hb, 1, h.first);
    if (h.second.length()) pb_str(hb, 2, h.second);
    pb_bytes(req, 3, hb.data(), hb.size());
  }
  if (blen) pb_bytes(req, 4, body, blen);
  if (end_body) pb_uint(req, 5, 1);
  Bytes f;
  if (stream_id) pb_uint(f, 1, (uint64_t)stream_id);
  pb_bytes(f, 2, req.data(), req.size());
  return f;
}

inline Bytes frame_body(int64_t stream_id, const uint8_t *data, size_t n, bool end_body) {
  Bytes bc;
  if (n) pb_bytes(bc, 1, data, n);
  if (end_body) pb_uint(bc, 2, 1);
  Bytes f;
  if (stream_id) pb_uint(f, 1, (uint64_t)stream_id);
  pb_bytes(f, 4, bc.data(), bc.size());
  return f;
}

inline Bytes frame_reset(int64_t stream_id, int code, const char *reason) {
  Bytes r;
  if (code) pb_uint(r, 1, (uint64_t)code);
  if (reason && *reason) pb_bytes(r, 2, (const uint8_t *)reason, strlen(reason));
  Bytes f;
  if (stream_id) pb_uint(f, 1, (uint64_t)stream_id);
  pb_bytes(f, 5, r.data(), r.size());
  return f;
}

inline Bytes service_request(ServiceType svc, const Bytes &frame) {
  Bytes o;
  if (svc != SVC_DAEMON) pb_uint(o, 1, svc);
  if (!frame.empty()) pb_bytes(o, 2, frame.data(), frame.size());
  return o;
}

#define NOISE_MAX_CHUNK 65489

// NoiseTransportFrame: chunk_id(int64) chunk_index total_chunks payload
inline Bytes noise_chunk(int64_t chunk_id, uint32_t index, uint32_t total, const uint8_t *p, size_t n) {
  Bytes o;
  if (chunk_id) pb_uint(o, 1, (uint64_t)chunk_id);
  if (index) pb_uint(o, 2, index);
  if (total) pb_uint(o, 3, total);
  if (n) pb_bytes(o, 4, p, n);
  return o;
}

// ---- decoding -----------------------------------------------------------------------------

struct NoiseChunk {
  int64_t chunk_id = 0;
  uint32_t index = 0, total = 1;
  const uint8_t *payload = nullptr;
  size_t payload_len = 0;
};

inline bool decode_noise_chunk(const uint8_t *d, size_t n, NoiseChunk &c) {
  PbReader r(d, n);
  int f, w;
  while (!r.done()) {
    if (!r.key(f, w)) return false;
    uint64_t v;
    if (f == 1 && w == 0) { if (!r.varint(v)) return false; c.chunk_id = (int64_t)v; }
    else if (f == 2 && w == 0) { if (!r.varint(v)) return false; c.index = (uint32_t)v; }
    else if (f == 3 && w == 0) { if (!r.varint(v)) return false; c.total = (uint32_t)v; }
    else if (f == 4 && w == 2) { if (!r.bytes(c.payload, c.payload_len)) return false; }
    else if (!r.skip(w)) return false;
  }
  return true;
}

enum FrameKind : uint8_t { FK_NONE, FK_REQUEST, FK_RESPONSE, FK_BODY, FK_RESET };

// Decoded ServiceFrame; pointers reference the input buffer.
struct ServiceFrameView {
  int64_t stream_id = 0;
  FrameKind kind = FK_NONE;
  int status = 0;
  const uint8_t *body = nullptr;
  size_t body_len = 0;
  bool end_body = false;
  int reset_code = 0;
  String reset_reason;
};

inline bool decode_service_frame(const uint8_t *d, size_t n, ServiceFrameView &o) {
  PbReader r(d, n);
  int f, w;
  while (!r.done()) {
    if (!r.key(f, w)) return false;
    if (f == 1 && w == 0) {
      uint64_t v;
      if (!r.varint(v)) return false;
      o.stream_id = (int64_t)v;
    } else if (w == 2 && f >= 2 && f <= 5) {
      const uint8_t *b;
      size_t bn;
      if (!r.bytes(b, bn)) return false;
      PbReader s(b, bn);
      int sf, sw;
      if (f == 2) o.kind = FK_REQUEST;
      else if (f == 3) o.kind = FK_RESPONSE;
      else if (f == 4) o.kind = FK_BODY;
      else o.kind = FK_RESET;
      while (!s.done()) {
        if (!s.key(sf, sw)) return false;
        uint64_t v;
        if (f == 3) {  // ApplicationResponse: status headers body end_body
          if (sf == 1 && sw == 0) { if (!s.varint(v)) return false; o.status = (int)(int32_t)v; }
          else if (sf == 3 && sw == 2) { if (!s.bytes(o.body, o.body_len)) return false; }
          else if (sf == 4 && sw == 0) { if (!s.varint(v)) return false; o.end_body = v != 0; }
          else if (!s.skip(sw)) return false;
        } else if (f == 4) {  // BodyChunk: data end_body
          if (sf == 1 && sw == 2) { if (!s.bytes(o.body, o.body_len)) return false; }
          else if (sf == 2 && sw == 0) { if (!s.varint(v)) return false; o.end_body = v != 0; }
          else if (!s.skip(sw)) return false;
        } else if (f == 5) {  // Reset: code reason
          if (sf == 1 && sw == 0) { if (!s.varint(v)) return false; o.reset_code = (int)v; }
          else if (sf == 2 && sw == 2) {
            const uint8_t *rb; size_t rn;
            if (!s.bytes(rb, rn)) return false;
            o.reset_reason = "";
            o.reset_reason.concat((const char *)rb, (unsigned int)rn);
          } else if (!s.skip(sw)) return false;
        } else if (!s.skip(sw)) return false;
      }
    } else if (!r.skip(w)) return false;
  }
  return true;
}

// ServiceResponse: payload(1)
inline bool decode_service_response(const uint8_t *d, size_t n, const uint8_t *&payload, size_t &plen) {
  PbReader r(d, n);
  int f, w;
  payload = nullptr;
  plen = 0;
  while (!r.done()) {
    if (!r.key(f, w)) return false;
    if (f == 1 && w == 2) { if (!r.bytes(payload, plen)) return false; }
    else if (!r.skip(w)) return false;
  }
  return true;
}
