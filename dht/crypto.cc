/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#pragma allow_unsafe_buffers

#include "dht/crypto.h"

#include <openssl/aead.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hkdf.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "dht/node_id.h"
#include "dht/wire.h"
#include "rtc_base/checks.h"

namespace webrtc {
namespace dht {
namespace {

constexpr char kIdentitySalt[] = "DHT2/identity/v1";
constexpr char kEd25519Info[] = "ed25519";
constexpr char kX25519Info[] = "x25519";
constexpr char kMessageInfo[] = "DHT2/message/v1";
constexpr char kEnvelopeAadPrefix[] = "DHT2/envelope/v1";
constexpr uint8_t kEnvelopeVersion = 1;

using PKeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using MdCtxPtr = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
using PKeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;

bool DeriveKey(std::span<const uint8_t> seed,
               std::string_view info,
               std::array<uint8_t, 32>* out) {
  return HKDF(out->data(), out->size(), EVP_sha256(), seed.data(), seed.size(),
              reinterpret_cast<const uint8_t*>(kIdentitySalt),
              sizeof(kIdentitySalt) - 1,
              reinterpret_cast<const uint8_t*>(info.data()), info.size()) == 1;
}

bool RawPublicKey(EVP_PKEY* key, std::array<uint8_t, 32>* out) {
  size_t size = out->size();
  return EVP_PKEY_get_raw_public_key(key, out->data(), &size) == 1 &&
         size == out->size();
}

// Computes X25519(private_key, peer_public_key). Returns false on error or on
// an all-zero shared secret (low order point).
bool X25519Derive(EVP_PKEY* private_key,
                  std::span<const uint8_t> peer_public_key,
                  std::array<uint8_t, 32>* shared) {
  if (peer_public_key.size() != 32) {
    return false;
  }
  PKeyPtr peer(EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr,
                                           peer_public_key.data(),
                                           peer_public_key.size()),
               &EVP_PKEY_free);
  if (!peer) {
    return false;
  }
  PKeyCtxPtr ctx(EVP_PKEY_CTX_new(private_key, nullptr), &EVP_PKEY_CTX_free);
  if (!ctx || EVP_PKEY_derive_init(ctx.get()) != 1 ||
      EVP_PKEY_derive_set_peer(ctx.get(), peer.get()) != 1) {
    return false;
  }
  size_t size = shared->size();
  if (EVP_PKEY_derive(ctx.get(), shared->data(), &size) != 1 ||
      size != shared->size()) {
    return false;
  }
  uint8_t accumulator = 0;
  for (uint8_t byte : *shared) {
    accumulator |= byte;
  }
  return accumulator != 0;
}

bool HkdfSha256(std::span<const uint8_t> ikm,
                std::span<const uint8_t> salt,
                std::string_view info,
                std::array<uint8_t, 32>* out) {
  return HKDF(out->data(), out->size(), EVP_sha256(), ikm.data(), ikm.size(),
              salt.data(), salt.size(),
              reinterpret_cast<const uint8_t*>(info.data()), info.size()) == 1;
}

}  // namespace

struct Identity::Impl {
  PKeyPtr ed25519{nullptr, &EVP_PKEY_free};
  PKeyPtr x25519{nullptr, &EVP_PKEY_free};
};

bool RandomBytes(std::span<uint8_t> out) {
  if (out.empty()) {
    return true;
  }
  return RAND_bytes(out.data(), out.size()) == 1;
}

uint64_t RandomU64() {
  uint64_t value = 0;
  if (!RandomBytes(std::span<uint8_t>(reinterpret_cast<uint8_t*>(&value),
                                      sizeof(value)))) {
    return 0;
  }
  return value;
}

std::array<uint8_t, 16> RandomMessageId() {
  std::array<uint8_t, 16> id{};
  RandomBytes(id);
  return id;
}

Identity::Identity() = default;

Identity::Identity(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Identity::~Identity() = default;

Identity::Identity(Identity&& other) noexcept = default;

Identity& Identity::operator=(Identity&& other) noexcept = default;

std::optional<Identity> Identity::Create(std::string_view login,
                                         std::span<const uint8_t> seed) {
  if (seed.size() != kIdentitySeedSize || login.empty() || login.size() > 255) {
    return std::nullopt;
  }

  auto impl = std::make_unique<Impl>();
  std::array<uint8_t, 32> ed25519_seed{};
  std::array<uint8_t, 32> x25519_seed{};
  if (!DeriveKey(seed, kEd25519Info, &ed25519_seed) ||
      !DeriveKey(seed, kX25519Info, &x25519_seed)) {
    OPENSSL_cleanse(ed25519_seed.data(), ed25519_seed.size());
    OPENSSL_cleanse(x25519_seed.data(), x25519_seed.size());
    return std::nullopt;
  }

  impl->ed25519.reset(EVP_PKEY_new_raw_private_key(
      EVP_PKEY_ED25519, nullptr, ed25519_seed.data(), ed25519_seed.size()));
  impl->x25519.reset(EVP_PKEY_new_raw_private_key(
      EVP_PKEY_X25519, nullptr, x25519_seed.data(), x25519_seed.size()));
  OPENSSL_cleanse(ed25519_seed.data(), ed25519_seed.size());
  OPENSSL_cleanse(x25519_seed.data(), x25519_seed.size());
  if (!impl->ed25519 || !impl->x25519) {
    return std::nullopt;
  }

  Identity identity(std::move(impl));
  identity.login_.assign(login);
  identity.node_id_ = NodeIdFromLogin(login);
  std::copy(seed.begin(), seed.end(), identity.seed_.begin());
  if (!RawPublicKey(identity.impl_->ed25519.get(),
                    &identity.signing_public_key_) ||
      !RawPublicKey(identity.impl_->x25519.get(),
                    &identity.encryption_public_key_)) {
    return std::nullopt;
  }
  return identity;
}

std::optional<Identity> Identity::Generate(std::string_view login) {
  std::array<uint8_t, kIdentitySeedSize> seed{};
  if (!RandomBytes(seed)) {
    return std::nullopt;
  }
  return Create(login, seed);
}

bool Identity::Sign(std::span<const uint8_t> message,
                    std::array<uint8_t, kSignatureSize>* signature) const {
  if (!impl_ || !impl_->ed25519 || !signature) {
    return false;
  }
  MdCtxPtr ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
  if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr,
                                 impl_->ed25519.get()) != 1) {
    return false;
  }
  size_t size = signature->size();
  return EVP_DigestSign(ctx.get(), signature->data(), &size, message.data(),
                        message.size()) == 1 &&
         size == signature->size();
}

bool Identity::Verify(std::span<const uint8_t> public_key,
                      std::span<const uint8_t> message,
                      std::span<const uint8_t> signature) {
  if (public_key.size() != 32 || signature.size() != kSignatureSize) {
    return false;
  }
  PKeyPtr key(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr,
                                          public_key.data(), public_key.size()),
              &EVP_PKEY_free);
  if (!key) {
    return false;
  }
  MdCtxPtr ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
  if (!ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr,
                                   key.get()) != 1) {
    return false;
  }
  return EVP_DigestVerify(ctx.get(), signature.data(), signature.size(),
                          message.data(), message.size()) == 1;
}

bool Identity::EncryptFor(const std::array<uint8_t, 32>& recipient_public_key,
                          std::span<const uint8_t> plaintext,
                          std::vector<uint8_t>* envelope) const {
  if (!impl_ || !impl_->x25519 || !envelope) {
    return false;
  }

  PKeyCtxPtr ephemeral_ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr),
                           &EVP_PKEY_CTX_free);
  if (!ephemeral_ctx || EVP_PKEY_keygen_init(ephemeral_ctx.get()) != 1) {
    return false;
  }
  EVP_PKEY* raw_ephemeral = nullptr;
  if (EVP_PKEY_keygen(ephemeral_ctx.get(), &raw_ephemeral) != 1 ||
      raw_ephemeral == nullptr) {
    return false;
  }
  PKeyPtr ephemeral(raw_ephemeral, &EVP_PKEY_free);

  std::array<uint8_t, 32> ephemeral_public{};
  if (!RawPublicKey(ephemeral.get(), &ephemeral_public)) {
    return false;
  }

  std::array<uint8_t, 32> ephemeral_shared{};
  std::array<uint8_t, 32> static_shared{};
  if (!X25519Derive(ephemeral.get(), recipient_public_key, &ephemeral_shared) ||
      !X25519Derive(impl_->x25519.get(), recipient_public_key,
                    &static_shared)) {
    OPENSSL_cleanse(ephemeral_shared.data(), ephemeral_shared.size());
    return false;
  }

  std::array<uint8_t, 64> ikm{};
  std::copy(ephemeral_shared.begin(), ephemeral_shared.end(), ikm.begin());
  std::copy(static_shared.begin(), static_shared.end(), ikm.begin() + 32);
  std::array<uint8_t, 64> salt{};
  std::copy(encryption_public_key_.begin(), encryption_public_key_.end(),
            salt.begin());
  std::copy(recipient_public_key.begin(), recipient_public_key.end(),
            salt.begin() + 32);

  std::array<uint8_t, 32> key{};
  bool ok = HkdfSha256(ikm, salt, kMessageInfo, &key);
  OPENSSL_cleanse(ephemeral_shared.data(), ephemeral_shared.size());
  OPENSSL_cleanse(static_shared.data(), static_shared.size());
  OPENSSL_cleanse(ikm.data(), ikm.size());
  if (!ok) {
    OPENSSL_cleanse(key.data(), key.size());
    return false;
  }

  std::array<uint8_t, kEnvelopeNonceSize> nonce{};
  if (!RandomBytes(nonce)) {
    OPENSSL_cleanse(key.data(), key.size());
    return false;
  }

  envelope->assign(kEnvelopeOverhead + plaintext.size(), 0);
  (*envelope)[0] = kEnvelopeVersion;
  std::copy(ephemeral_public.begin(), ephemeral_public.end(),
            envelope->begin() + 1);
  std::copy(nonce.begin(), nonce.end(),
            envelope->begin() + 1 + kEnvelopeEphemeralKeySize);

  EVP_AEAD_CTX aead;
  if (EVP_AEAD_CTX_init(&aead, EVP_aead_chacha20_poly1305(), key.data(),
                        key.size(), kEnvelopeTagSize, nullptr) != 1) {
    OPENSSL_cleanse(key.data(), key.size());
    return false;
  }

  std::array<uint8_t, 64 + sizeof(kEnvelopeAadPrefix) - 1> aad{};
  size_t aad_size = sizeof(kEnvelopeAadPrefix) - 1;
  std::memcpy(aad.data(), kEnvelopeAadPrefix, aad_size);
  std::copy(encryption_public_key_.begin(), encryption_public_key_.end(),
            aad.begin() + aad_size);
  aad_size += encryption_public_key_.size();
  std::copy(recipient_public_key.begin(), recipient_public_key.end(),
            aad.begin() + aad_size);
  aad_size += recipient_public_key.size();

  size_t out_len = 0;
  uint8_t* out =
      envelope->data() + 1 + kEnvelopeEphemeralKeySize + kEnvelopeNonceSize;
  size_t out_capacity =
      envelope->size() - (1 + kEnvelopeEphemeralKeySize + kEnvelopeNonceSize);
  ok = EVP_AEAD_CTX_seal(&aead, out, &out_len, out_capacity, nonce.data(),
                         nonce.size(), plaintext.data(), plaintext.size(),
                         aad.data(), aad_size) == 1 &&
       out_len == plaintext.size() + kEnvelopeTagSize;
  EVP_AEAD_CTX_cleanup(&aead);
  OPENSSL_cleanse(key.data(), key.size());
  if (!ok) {
    envelope->clear();
  }
  return ok;
}

bool Identity::DecryptFrom(const std::array<uint8_t, 32>& sender_public_key,
                           std::span<const uint8_t> envelope,
                           std::vector<uint8_t>* plaintext) const {
  if (!impl_ || !impl_->x25519 || !plaintext ||
      envelope.size() < kEnvelopeOverhead || envelope[0] != kEnvelopeVersion) {
    return false;
  }

  std::array<uint8_t, 32> ephemeral_public{};
  std::copy(envelope.begin() + 1,
            envelope.begin() + 1 + kEnvelopeEphemeralKeySize,
            ephemeral_public.begin());
  std::array<uint8_t, kEnvelopeNonceSize> nonce{};
  std::copy(
      envelope.begin() + 1 + kEnvelopeEphemeralKeySize,
      envelope.begin() + 1 + kEnvelopeEphemeralKeySize + kEnvelopeNonceSize,
      nonce.begin());

  std::array<uint8_t, 32> ephemeral_shared{};
  std::array<uint8_t, 32> static_shared{};
  if (!X25519Derive(impl_->x25519.get(), ephemeral_public, &ephemeral_shared) ||
      !X25519Derive(impl_->x25519.get(), sender_public_key, &static_shared)) {
    OPENSSL_cleanse(ephemeral_shared.data(), ephemeral_shared.size());
    return false;
  }

  std::array<uint8_t, 64> ikm{};
  std::copy(ephemeral_shared.begin(), ephemeral_shared.end(), ikm.begin());
  std::copy(static_shared.begin(), static_shared.end(), ikm.begin() + 32);
  std::array<uint8_t, 64> salt{};
  std::copy(sender_public_key.begin(), sender_public_key.end(), salt.begin());
  std::copy(encryption_public_key_.begin(), encryption_public_key_.end(),
            salt.begin() + 32);

  std::array<uint8_t, 32> key{};
  bool ok = HkdfSha256(ikm, salt, kMessageInfo, &key);
  OPENSSL_cleanse(ephemeral_shared.data(), ephemeral_shared.size());
  OPENSSL_cleanse(static_shared.data(), static_shared.size());
  OPENSSL_cleanse(ikm.data(), ikm.size());
  if (!ok) {
    OPENSSL_cleanse(key.data(), key.size());
    return false;
  }

  std::array<uint8_t, 64 + sizeof(kEnvelopeAadPrefix) - 1> aad{};
  size_t aad_size = sizeof(kEnvelopeAadPrefix) - 1;
  std::memcpy(aad.data(), kEnvelopeAadPrefix, aad_size);
  std::copy(sender_public_key.begin(), sender_public_key.end(),
            aad.begin() + aad_size);
  aad_size += sender_public_key.size();
  std::copy(encryption_public_key_.begin(), encryption_public_key_.end(),
            aad.begin() + aad_size);
  aad_size += encryption_public_key_.size();

  size_t ciphertext_offset = 1 + kEnvelopeEphemeralKeySize + kEnvelopeNonceSize;
  std::span<const uint8_t> ciphertext = envelope.subspan(ciphertext_offset);
  std::vector<uint8_t> output(ciphertext.size(), 0);
  EVP_AEAD_CTX aead;
  if (EVP_AEAD_CTX_init(&aead, EVP_aead_chacha20_poly1305(), key.data(),
                        key.size(), kEnvelopeTagSize, nullptr) != 1) {
    OPENSSL_cleanse(key.data(), key.size());
    return false;
  }
  size_t out_len = 0;
  ok = EVP_AEAD_CTX_open(&aead, output.data(), &out_len, output.size(),
                         nonce.data(), nonce.size(), ciphertext.data(),
                         ciphertext.size(), aad.data(), aad_size) == 1;
  EVP_AEAD_CTX_cleanup(&aead);
  OPENSSL_cleanse(key.data(), key.size());
  if (!ok) {
    plaintext->clear();
    return false;
  }
  plaintext->assign(output.begin(), output.begin() + out_len);
  OPENSSL_cleanse(output.data(), output.size());
  return true;
}

}  // namespace dht
}  // namespace webrtc
