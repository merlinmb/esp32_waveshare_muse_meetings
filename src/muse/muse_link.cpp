#include "muse_link.h"
#include "muse_ca.h"
#include "muse_store.h"
#include "net/http_util.h"

#define CONTROL_PATH "/api/gadget/control"
#define APP_ID "musegadget"
#define MAX_INLINE_REQUEST 65536
// Body pieces of a large upload: 2 KB, as the SDK's link path sends a voice note (muse_chat_link.c,
// CHUNK_BYTES), with the socket serviced between pieces rather than one burst.
#define REQUEST_CHUNK 2048
#define MAX_RESPONSE_BYTES (1024 * 1024)
#define MAX_INBOUND_MESSAGE (4 * 1024 * 1024)

// Internal RAM as hardware AES sees it: it needs a DMA-capable internal block per encrypted frame.
static String heap_report() {
  char b[120];
  snprintf(b, sizeof b, "internal free %u, largest DMA block %u, lowest ever %u, task stack left %u",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)uxTaskGetStackHighWaterMark(nullptr));
  return b;
}

static int64_t random_chunk_id() {
  uint64_t v;
  esp_fill_random(&v, sizeof v);
  v &= 0x7FFFFFFFFFFFFFFFULL;
  return v ? (int64_t)v : 1;
}

void MuseLink::fail(const char *why) {
  if (!closed_) Serial.printf("[link] closed: %s\n", why);
  closed_ = true;
  ready_ = false;
  for (auto &s : streams_)
    if (s.used) s.failed = true;
}

void MuseLink::close() {
  if (ready_ && !closed_) Serial.println("[link] closed by the firmware");
  if (ws_) {
    ws_->disconnect();
    delete ws_;
    ws_ = nullptr;
  }
  delete hs_;
  hs_ = nullptr;
  ready_ = false;
  closed_ = true;
  phase_ = P_IDLE;
  frag_.clear();
  control_id_ = 0;
  ctrl_buf_.clear();
  asm_id_ = 0;
  asm_parts_.clear();
  for (auto &s : streams_) { s.used = false; s.body.clear(); s.sink = nullptr; }
}

MuseLink::Result MuseLink::connect(const String &noise_host, const String &vm_id, const String &vm_token,
                                   uint32_t timeout_ms) {
  close();
  closed_ = false;
  upgraded_ = false;
  next_stream_ = 1;
  phase_ = P_WAIT_UPGRADE;
  hs_ = new NoiseInitiator();
  ws_ = new WebSocketsClient();
  String path = "/v1/noise?vm_id=" + uri_component(vm_id);
  // beginSslWithClientKey, not beginSslWithCA: WebSockets 2.7.3 never initialises the client
  // cert/key pointers, so on a heap-allocated client they hold garbage that TLS then tries to parse.
  ws_->beginSslWithClientKey(noise_host.c_str(), 443, path.c_str(), MUSE_ROOT_CA, nullptr, nullptr, "");
  ws_->setExtraHeaders(("Authorization: Bearer " + vm_token).c_str());
  ws_->onEvent([this](WStype_t t, uint8_t *p, size_t n) { onEvent(t, p, n); });

  uint32_t t0 = millis();
  while (!ready_ && !closed_ && millis() - t0 < timeout_ms) {
    ws_->loop();
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  if (ready_) {
    ws_->enableHeartbeat(20000, 15000, 2);
    last_rx_ = millis();
    Serial.println("[link] Noise session established");
    return Result::Ok;
  }
  Serial.printf("[link] connect failed (upgraded=%d)\n", upgraded_);
  close();
  return Result::Failed;
}

void MuseLink::pump() {
  if (ws_) ws_->loop();
  if (pump_hook_ && !in_hook_ && connected()) {  // lets device commands run while a chat turn is waiting
    in_hook_ = true;
    pump_hook_();
    in_hook_ = false;
  }
}

bool MuseLink::waitUntil(const std::function<bool()> &done, uint32_t timeout_ms) {
  uint32_t t0 = millis();
  for (;;) {
    pump();
    if (done()) return true;
    if (!connected() || millis() - t0 >= timeout_ms) return false;
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

void MuseLink::onEvent(WStype_t type, uint8_t *p, size_t n) {
  switch (type) {
    case WStype_CONNECTED: {
      upgraded_ = true;
      Bytes m1;
      if (!hs_ || !hs_->begin(m1) || !ws_->sendBIN(m1.data(), m1.size())) { fail("handshake start"); break; }
      phase_ = P_WAIT_MSG2;
      break;
    }
    case WStype_BIN:
      last_rx_ = millis();
      if (phase_ == P_WAIT_MSG2) onHandshakeMsg2(p, n);
      else if (phase_ == P_READY) onCiphertext(p, n);
      break;
    // A message the server split into WebSocket fragments is one Noise ciphertext: reassemble it first.
    case WStype_FRAGMENT_BIN_START:
      frag_.assign(p, p + n);
      break;
    case WStype_FRAGMENT:
      if (frag_.size() + n > 70000) { fail("fragmented message too large"); break; }
      frag_.insert(frag_.end(), p, p + n);
      break;
    case WStype_FRAGMENT_FIN:
      last_rx_ = millis();
      frag_.insert(frag_.end(), p, p + n);
      if (phase_ == P_READY) onCiphertext(frag_.data(), frag_.size());
      frag_.clear();
      break;
    case WStype_DISCONNECTED:
      if (ws_) ws_->setReconnectInterval(0xFFFFFFFF);  // never reconnect behind our back; the caller decides
      fail(ready_ ? "socket closed" : "upgrade refused or dropped");
      break;
    case WStype_ERROR:
      fail("socket error");
      break;
    default: break;
  }
}

void MuseLink::onHandshakeMsg2(const uint8_t *p, size_t n) {
  Bytes m3;
  if (!hs_->readMsg2(p, n) || !hs_->writeMsg3(m3) || !ws_->sendBIN(m3.data(), m3.size())) { fail("Noise handshake"); return; }
  hs_->split(send_, recv_);
  delete hs_;
  hs_ = nullptr;
  phase_ = P_READY;
  ready_ = true;
}

void MuseLink::onCiphertext(const uint8_t *p, size_t n) {
  if (n < 16) { fail("short frame"); return; }
  Bytes plain(n - 16 ? n - 16 : 1);
  if (!recv_.decrypt(nullptr, 0, p, n, plain.data())) { fail("decrypt"); return; }
  plain.resize(n - 16);
  NoiseChunk c;
  if (!decode_noise_chunk(plain.data(), plain.size(), c) || c.total < 1 || c.total > 256 || c.index >= c.total) {
    fail("bad noise frame");
    return;
  }
  const uint8_t *msg = c.payload;
  size_t mlen = c.payload_len;
  Bytes whole;
  if (c.total > 1) {
    if (asm_id_ != c.chunk_id || asm_total_ != c.total) {
      asm_id_ = c.chunk_id; asm_total_ = c.total; asm_got_ = 0;
      asm_parts_.assign(c.total, Bytes());
    }
    if (!asm_parts_[c.index].empty()) { fail("duplicate chunk"); return; }
    asm_parts_[c.index].assign(c.payload, c.payload + c.payload_len);
    if (++asm_got_ < asm_total_) return;
    for (auto &part : asm_parts_) whole.insert(whole.end(), part.begin(), part.end());
    asm_parts_.clear();
    asm_id_ = 0;
    msg = whole.data();
    mlen = whole.size();
  }
  const uint8_t *payload;
  size_t plen;
  if (!decode_service_response(msg, mlen, payload, plen) || plen == 0) { fail("bad service response"); return; }
  ServiceFrameView f;
  if (!decode_service_frame(payload, plen, f)) { fail("bad service frame"); return; }
  onServiceFrame(f);
}

void MuseLink::onServiceFrame(const ServiceFrameView &f) {
  if (f.kind == FK_REQUEST) { fail("unexpected request frame"); return; }
  if (control_id_ && f.stream_id == control_id_) {
    if (f.kind == FK_RESET) {
      Serial.printf("[link] VM reset the control stream: code %d, '%s'\n", f.reset_code, f.reset_reason.c_str());
      fail("control stream reset");
      return;
    }
    if (f.kind == FK_RESPONSE && (f.status < 200 || f.status >= 300)) {
      Serial.printf("[link] control stream refused: HTTP %d\n", f.status);
      fail("control refused");
      return;
    }
    if (f.body_len) onControlData(f.body, f.body_len);
    if (f.end_body) fail("control stream ended by VM");
    return;
  }
  for (auto &s : streams_) {
    if (!s.used || s.id != f.stream_id) continue;
    if (f.kind == FK_RESET) {
      Serial.printf("[link] VM reset stream %lld: code %d, '%s'\n", (long long)f.stream_id, f.reset_code, f.reset_reason.c_str());
      s.failed = true; s.ended = true;
      return;
    }
    if (f.kind == FK_RESPONSE) { s.status = f.status; s.head = true; }
    else if (!s.head) { s.failed = true; return; }
    if (f.body_len) {
      if (s.sink) s.sink(f.body, f.body_len);
      else if (s.body.size() + f.body_len <= MAX_RESPONSE_BYTES) s.body.insert(s.body.end(), f.body, f.body + f.body_len);
      else s.failed = true;
    }
    if (f.end_body) s.ended = true;
    return;
  }
}

void MuseLink::onControlData(const uint8_t *p, size_t n) {
  ctrl_buf_.insert(ctrl_buf_.end(), p, p + n);
  while (ctrl_buf_.size() >= 4) {
    uint32_t len = ctrl_buf_[0] | (ctrl_buf_[1] << 8) | (ctrl_buf_[2] << 16) | ((uint32_t)ctrl_buf_[3] << 24);
    if (len > MAX_INBOUND_MESSAGE) { fail("control message too large"); return; }
    if (ctrl_buf_.size() < 4 + (size_t)len) break;
    if (len) {
      JsonDocument d(psram_alloc());
      if (!deserializeJson(d, ctrl_buf_.data() + 4, len) && d.is<JsonObject>() && control_cb_) control_cb_(d);
    }
    ctrl_buf_.erase(ctrl_buf_.begin(), ctrl_buf_.begin() + 4 + len);
  }
}

bool MuseLink::sendService(ServiceType svc, const Bytes &frame) {
  if (!connected()) return false;
  Bytes req = service_request(svc, frame);
  size_t total = (req.size() + NOISE_MAX_CHUNK - 1) / NOISE_MAX_CHUNK;
  if (total == 0) total = 1;
  if (total > 256) return false;
  int64_t id = random_chunk_id();
  for (size_t i = 0; i < total; i++) {
    size_t off = i * NOISE_MAX_CHUNK, len = min((size_t)NOISE_MAX_CHUNK, req.size() - off);
    Bytes c = noise_chunk(id, (uint32_t)i, (uint32_t)total, req.data() + off, len);
    Bytes ct(c.size() + 16);
    // Encrypting advances the Noise nonce: after a failed send the cipher is never reused
    if (!send_.encrypt(nullptr, 0, c.data(), c.size(), ct.data()) || !ws_->sendBIN(ct.data(), ct.size())) {
      fail("send failed");
      return false;
    }
  }
  return true;
}

bool MuseLink::openControl(const String &register_json) {
  control_id_ = next_stream_++;
  if (!sendService(SVC_GADGET, frame_request(control_id_, "POST", CONTROL_PATH, {}, nullptr, 0, false))) return false;
  return sendControl(register_json);
}

bool MuseLink::sendControl(const String &json) {
  if (!control_id_) return false;
  Bytes m(4 + json.length());
  uint32_t n = json.length();
  m[0] = n & 0xFF; m[1] = (n >> 8) & 0xFF; m[2] = (n >> 16) & 0xFF; m[3] = (n >> 24) & 0xFF;
  memcpy(m.data() + 4, json.c_str(), n);
  return sendService(SVC_GADGET, frame_body(control_id_, m.data(), m.size(), false));
}

int MuseLink::allocStream(ServiceType svc) {
  for (int i = 0; i < 6; i++) {
    if (!streams_[i].used) {
      Stream &s = streams_[i];
      s = Stream();
      s.used = true;
      s.svc = svc;
      return i;
    }
  }
  return -1;
}

void MuseLink::freeStream(int slot) {
  if (slot < 0) return;
  streams_[slot].used = false;
  streams_[slot].body.clear();
  streams_[slot].body.shrink_to_fit();
  streams_[slot].sink = nullptr;
}

bool MuseLink::sendRequest(Stream &s, const char *method, const String &path, const uint8_t *body, size_t len,
                           const HeaderList &headers) {
  HeaderList h = headers;
  h.push_back({"x-request-id", uuid_v4()});
  h.push_back({"x-app-id", APP_ID});
  s.id = next_stream_++;
  if (len <= MAX_INLINE_REQUEST)
    return sendService(s.svc, frame_request(s.id, method, path, h, body, len, true));
  // large upload: open the stream, then send the body in parts
  uint32_t t0 = millis();
  Serial.printf("[link] uploading %u bytes to %s (RSSI %d dBm, power save %s; %s)\n", (unsigned)len, path.c_str(),
                WiFi.RSSI(), WiFi.getSleep() ? "on" : "off", heap_report().c_str());
  if (!sendService(s.svc, frame_request(s.id, method, path, h, nullptr, 0, false))) return false;
  for (size_t off = 0; off < len; off += REQUEST_CHUNK) {
    size_t n = min((size_t)REQUEST_CHUNK, len - off);
    if (!sendService(s.svc, frame_body(s.id, body + off, n, off + n == len)) || s.failed) {
      Serial.printf("[link] upload stopped after %u of %u bytes, %lu ms (RSSI %d dBm, last data from VM %lu ms ago; %s)\n",
                    (unsigned)off, (unsigned)len, (unsigned long)(millis() - t0), WiFi.RSSI(),
                    (unsigned long)(millis() - last_rx_), heap_report().c_str());
      return false;
    }
    pump();  // keep the socket serviced: read what the VM sends while the body goes up
    vTaskDelay(pdMS_TO_TICKS(1));
  }
  Serial.printf("[link] uploaded %u bytes in %lu ms (%s)\n", (unsigned)len, (unsigned long)(millis() - t0),
                heap_report().c_str());
  return true;
}

bool MuseLink::request(const char *method, const String &path, const uint8_t *body, size_t len,
                       const HeaderList &headers, ServiceType svc, uint32_t timeout_ms, Response &out) {
  int slot = allocStream(svc);
  if (slot < 0) return false;
  Stream &s = streams_[slot];
  body_sent_ = false;
  bool ok = sendRequest(s, method, path, body, len, headers);
  body_sent_ = ok;
  if (ok) ok = waitUntil([&] { return s.ended || s.failed; }, timeout_ms) && !s.failed;
  if (!ok && s.id && connected() && !s.ended) sendService(s.svc, frame_reset(s.id, 1, "request ended"));
  out.status = s.status;
  out.body = "";
  if (!s.body.empty()) out.body.concat((const char *)s.body.data(), (unsigned int)s.body.size());
  freeStream(slot);
  return ok;
}

int MuseLink::openStream(const char *method, const String &path, const uint8_t *body, size_t len,
                         const HeaderList &headers, const Sink &sink) {
  int slot = allocStream(SVC_DAEMON);
  if (slot < 0) return -1;
  streams_[slot].sink = sink;
  if (!sendRequest(streams_[slot], method, path, body, len, headers)) { freeStream(slot); return -1; }
  return slot;
}

void MuseLink::closeStream(int slot) {
  if (slot < 0 || !streams_[slot].used) return;
  Stream &s = streams_[slot];
  if (!s.ended && !s.failed && s.id && connected()) sendService(s.svc, frame_reset(s.id, 1, "consumer closed"));
  freeStream(slot);
}
