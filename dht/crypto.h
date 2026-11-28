/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef DHT_CRYPTO_H_
#define DHT_CRYPTO_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "dht/dht_types.h"
#include "rtc_base/system/rtc_export.h"

namespace webrtc {
namespace dht {

constexpr size_t kIdentitySeedSize = 32;
constexpr size_t kSignatureSize = 64;
constexpr size_t kEncryptionPublicKeySize = 32;
constexpr size_t kEnvelopeNonceSize = 12;
constexpr size_t kEnvelopeTagSize = 16;
constexpr size_t kEnvelopeEphemeralKeySize = 32;
// version byte + ephemeral public key + nonce + AEAD tag.
constexpr size_t kEnvelopeOverhead =
    1 + kEnvelopeEphemeralKeySize + kEnvelopeNonceSize + kEnvelopeTagSize;

// Fills `out` with cryptographically secure random bytes.
RTC_EXPORT bool RandomBytes(std::span<uint8_t> out);
RTC_EXPORT uint64_t RandomU64();
RTC_EXPORT std::array<uint8_t, 16> RandomMessageId();

// An identity owns an Ed25519 signing key and an X25519 encryption key. Both
// are deterministically derived from a 32-byte master seed.
class RTC_EXPORT Identity {
 public:
  ~Identity();
  Identity(Identity&& other) noexcept;
  Identity& operator=(Identity&& other) noexcept;
  Identity(const Identity&) = delete;
  Identity& operator=(const Identity&) = delete;

  // Creates an identity for `login`. Returns nullopt if the seed is not 32
  // bytes or if the login is empty / too long.
  static std::optional<Identity> Create(std::string_view login,
                                        std::span<const uint8_t> seed);

  // Generates a random seed and creates an identity.
  static std::optional<Identity> Generate(std::string_view login);

  const NodeId& node_id() const { return node_id_; }
  const std::string& login() const { return login_; }
  const std::array<uint8_t, 32>& encryption_public_key() const {
    return encryption_public_key_;
  }
  const std::array<uint8_t, 32>& signing_public_key() const {
    return signing_public_key_;
  }
  const std::array<uint8_t, kIdentitySeedSize>& seed() const { return seed_; }

  // Signs `message` with Ed25519.
  bool Sign(std::span<const uint8_t> message,
            std::array<uint8_t, kSignatureSize>* signature) const;

  // Verifies an Ed25519 signature with a raw public key.
  static bool Verify(std::span<const uint8_t> public_key,
                     std::span<const uint8_t> message,
                     std::span<const uint8_t> signature);

  // Encrypts `plaintext` for the target X25519 public key. The resulting
  // envelope is self-contained and includes an ephemeral sender key. The
  // sender's static key is mixed in, so only the holder of the sender private
  // key can produce a valid envelope.
  bool EncryptFor(const std::array<uint8_t, 32>& recipient_public_key,
                  std::span<const uint8_t> plaintext,
                  std::vector<uint8_t>* envelope) const;

  // Decrypts an envelope produced by `EncryptFor`. `sender_public_key` is the
  // X25519 key of the sender.
  bool DecryptFrom(const std::array<uint8_t, 32>& sender_public_key,
                   std::span<const uint8_t> envelope,
                   std::vector<uint8_t>* plaintext) const;

 private:
  struct Impl;
  explicit Identity(std::unique_ptr<Impl> impl);
  Identity();

  NodeId node_id_{};
  std::string login_;
  std::array<uint8_t, kIdentitySeedSize> seed_{};
  std::array<uint8_t, 32> encryption_public_key_{};
  std::array<uint8_t, 32> signing_public_key_{};
  std::unique_ptr<Impl> impl_;
};

}  // namespace dht
}  // namespace webrtc

#endif  // DHT_CRYPTO_H_
