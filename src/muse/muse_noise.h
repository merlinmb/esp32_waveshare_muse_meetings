#pragma once
#include "muse_util.h"
#include <mbedtls/gcm.h>

// Noise_XX_25519_AESGCM_SHA256, initiator side (ported from the muse-gadget-sdk noise_xx.py).

class NoiseCipher {
 public:
  NoiseCipher();
  ~NoiseCipher();
  NoiseCipher(const NoiseCipher &) = delete;
  NoiseCipher &operator=(const NoiseCipher &) = delete;
  void init(const uint8_t key[32]);  // keyed, nonce 0
  bool keyed() const { return keyed_; }
  // out must hold n + 16 bytes
  bool encrypt(const uint8_t *ad, size_t adn, const uint8_t *in, size_t n, uint8_t *out);
  // n includes the 16-byte tag; out must hold n - 16 bytes
  bool decrypt(const uint8_t *ad, size_t adn, const uint8_t *in, size_t n, uint8_t *out);

 private:
  mbedtls_gcm_context g_;
  bool keyed_ = false, dead_ = false;
  uint64_t nonce_ = 0;
};

class NoiseInitiator {
 public:
  NoiseInitiator();
  bool begin(Bytes &msg1);                       // writes message 1 (the ephemeral key)
  bool readMsg2(const uint8_t *m, size_t n);
  bool writeMsg3(Bytes &msg3);
  void split(NoiseCipher &send, NoiseCipher &recv);

 private:
  uint8_t h_[32], ck_[32];
  NoiseCipher c_;
  uint8_t e_priv_[32], e_pub_[32], re_[32], rs_[32];
  void mixHash(const uint8_t *d, size_t n);
  void mixKey(const uint8_t *ikm, size_t n);
  bool encryptAndHash(const uint8_t *in, size_t n, uint8_t *out);  // out n (+16 once keyed)
  bool decryptAndHash(const uint8_t *in, size_t n, uint8_t *out);
};

// X25519 with the Noise low-order-point and all-zero-output checks.
bool x25519_keypair(uint8_t priv[32], uint8_t pub[32]);
bool x25519_dh(const uint8_t priv[32], const uint8_t pub[32], uint8_t out[32]);
