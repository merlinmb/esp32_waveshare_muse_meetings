#pragma once
#include "muse_util.h"
#include "muse_proto.h"
#include "muse_noise.h"
#include <ArduinoJson.h>
#include <WebSocketsClient.h>
#include <functional>

// One Noise-encrypted control session with a Muse VM (ported from the muse-gadget-sdk
// linux/link_client.py): wss://<noise host>/v1/noise upgrade with the per-VM bearer, Noise XX
// handshake, then HTTP-like request/response streams carried in protobuf envelopes.
// Single threaded: every call, and the socket pump, must come from the same task.

class MuseLink {
 public:
  enum class Result { Ok, AuthRejected, Failed };
  typedef std::function<void(JsonDocument &)> ControlHandler;
  typedef std::function<void(const uint8_t *, size_t)> Sink;

  struct Response {
    int status = 0;
    String body;
    bool ok() const { return status >= 200 && status < 300; }
  };

  MuseLink() {}
  ~MuseLink() { close(); }

  Result connect(const String &noise_host, const String &vm_id, const String &vm_token, uint32_t timeout_ms = 30000);
  void close();
  bool connected() const { return ws_ && ready_ && !closed_; }
  void pump();
  bool waitUntil(const std::function<bool()> &done, uint32_t timeout_ms);

  // device control stream (POST /api/gadget/control on the gadget service)
  bool openControl(const String &register_json);
  bool sendControl(const String &json);
  void setControlHandler(ControlHandler h) { control_cb_ = h; }
  void setPumpHook(std::function<void()> h) { pump_hook_ = h; }  // called from pump(), outside socket callbacks

  // buffered request on the daemon (or gadget) service
  bool request(const char *method, const String &path, const uint8_t *body, size_t len, const HeaderList &headers,
               ServiceType svc, uint32_t timeout_ms, Response &out);

  // streaming request; body bytes go to sink as they arrive. Returns a slot, or -1.
  int openStream(const char *method, const String &path, const uint8_t *body, size_t len, const HeaderList &headers,
                 const Sink &sink);
  int streamStatus(int slot) const { return slot >= 0 ? streams_[slot].status : 0; }
  bool streamEnded(int slot) const { return slot < 0 || !streams_[slot].used || streams_[slot].ended || streams_[slot].failed; }
  void closeStream(int slot);

  uint32_t lastRxMs() const { return last_rx_; }
  bool lastBodySent() const { return body_sent_; }  // the last request() got its whole body out

 private:
  struct Stream {
    bool used = false, head = false, ended = false, failed = false;
    int64_t id = 0;
    int status = 0;
    ServiceType svc = SVC_DAEMON;
    Bytes body;
    Sink sink;
  };
  enum Phase : uint8_t { P_IDLE, P_WAIT_UPGRADE, P_WAIT_MSG2, P_READY };

  void onEvent(WStype_t type, uint8_t *payload, size_t length);
  void onHandshakeMsg2(const uint8_t *p, size_t n);
  void onCiphertext(const uint8_t *p, size_t n);
  void onServiceFrame(const ServiceFrameView &f);
  void onControlData(const uint8_t *p, size_t n);
  bool sendService(ServiceType svc, const Bytes &frame);
  bool sendRequest(Stream &s, const char *method, const String &path, const uint8_t *body, size_t len,
                   const HeaderList &headers);
  int allocStream(ServiceType svc);
  void freeStream(int slot);
  void fail(const char *why);

  WebSocketsClient *ws_ = nullptr;
  Phase phase_ = P_IDLE;
  bool ready_ = false, closed_ = false, upgraded_ = false, rejected_ = false;
  NoiseInitiator *hs_ = nullptr;
  NoiseCipher send_, recv_;
  int64_t next_stream_ = 1;
  int64_t control_id_ = 0;
  Bytes ctrl_buf_;
  ControlHandler control_cb_;
  std::function<void()> pump_hook_;
  bool in_hook_ = false;
  Bytes frag_;
  uint32_t last_rx_ = 0;
  bool body_sent_ = false;

  // incoming noise chunk reassembly
  int64_t asm_id_ = 0;
  uint32_t asm_total_ = 0, asm_got_ = 0;
  std::vector<Bytes> asm_parts_;

  Stream streams_[6];
};
