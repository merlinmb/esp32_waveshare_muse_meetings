#pragma once
#include "muse_util.h"
#include <ArduinoJson.h>
#include <mbedtls/gcm.h>

// Device side of Muse Gadget BLE pairing, protocol version 5, community mode (pairing_auth "none",
// policy "confirm_app"). Ported from the muse-gadget-sdk linux/pairing.py: P-256 ECDH, HKDF-SHA256,
// AES-256-GCM records. Thread safe; calls that advance the handshake return a generation token.

#define PAIRING_VERSION 5

class MusePairingSession {
 public:
  enum State : uint8_t { IDLE, WAIT_CLIENT_FINISHED, CONFIRM_REQUIRED, READY, PROVISIONING };

  MusePairingSession();
  void configure(const String &node_id, const String &device_id, const String &mac, const String &fw,
                 const String &sdk_token);

  // "pairing_client_hello" -> "pairing_ready" JSON, or a plaintext error status
  bool handleHello(JsonObjectConst msg, String &ready_json, String &error_status);
  // one mobile-to-device "pairing_encrypted" record; any failure clears the session
  bool decrypt(JsonObjectConst envelope, String &plaintext, String &error_status);
  uint32_t handleClientFinished(JsonObjectConst command);  // generation, or 0 (session cleared); then a press confirms
  bool confirmationRequired();
  bool armConfirmation(uint32_t generation);               // after confirm_required was sent
  uint32_t confirmPress();                                 // the on-device press: generation of the confirmed session, or 0
  uint32_t markProvisioning();                             // generation, or 0
  bool extendProvisioning(uint32_t generation);
  bool provisioningValid(uint32_t generation);
  bool isCurrent(uint32_t generation);

  bool encryptJson(const String &plaintext, uint32_t generation, String &envelope);
  bool encryptStatus(const char *status, uint32_t generation, String &envelope, const char *reason = nullptr);

  void reset();
  bool confirmed();
  State state();

 private:
  void lock();
  void unlock();
  bool expireLocked();
  void clearLocked();
  void resetLocked();

  SemaphoreHandle_t mx_;
  String node_id_, device_id_, mac_, fw_, sdk_token_;
  State state_ = IDLE;
  uint32_t deadline_ = 0, generation_ = 0;
  mbedtls_gcm_context rx_, tx_;
  bool keys_ = false, armed_ = false;
  String session_id_b64_;
  uint64_t rx_counter_ = 0, tx_counter_ = 0;
};
