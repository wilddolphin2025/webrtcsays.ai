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

#include "dht/node_id.h"

#include <openssl/blake2.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>

#include "rtc_base/checks.h"

namespace webrtc {
namespace dht {
namespace {

template <size_t N>
std::array<uint8_t, N> Hash(std::span<const uint8_t> data) {
  std::array<uint8_t, N> result{};
  static_assert(N == BLAKE2B256_DIGEST_LENGTH, "Only BLAKE2b-256 is used");
  BLAKE2B256(data.data(), data.size(), result.data());
  return result;
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

template <size_t N>
std::string ToHex(const std::array<uint8_t, N>& value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string result;
  result.resize(N * 2);
  for (size_t i = 0; i < N; ++i) {
    result[2 * i] = kHex[value[i] >> 4];
    result[2 * i + 1] = kHex[value[i] & 0x0f];
  }
  return result;
}

template <size_t N>
bool FromHex(std::string_view hex, std::array<uint8_t, N>* value) {
  if (hex.size() != N * 2) {
    return false;
  }
  std::array<uint8_t, N> result{};
  for (size_t i = 0; i < N; ++i) {
    int high = HexDigit(hex[2 * i]);
    int low = HexDigit(hex[2 * i + 1]);
    if (high < 0 || low < 0) {
      return false;
    }
    result[i] = static_cast<uint8_t>((high << 4) | low);
  }
  *value = result;
  return true;
}

}  // namespace

NodeId HashToNodeId(std::span<const uint8_t> data) {
  std::array<uint8_t, BLAKE2B256_DIGEST_LENGTH> digest{};
  BLAKE2B256(data.data(), data.size(), digest.data());
  NodeId result{};
  static_assert(sizeof(result) == sizeof(digest), "Digest size mismatch");
  std::memcpy(result.data(), digest.data(), sizeof(result));
  return result;
}

LinkKey HashToLinkKey(std::span<const uint8_t> data) {
  std::array<uint8_t, BLAKE2B256_DIGEST_LENGTH> digest{};
  BLAKE2B256(data.data(), data.size(), digest.data());
  LinkKey result{};
  static_assert(sizeof(result) == sizeof(digest), "Digest size mismatch");
  std::memcpy(result.data(), digest.data(), sizeof(result));
  return result;
}

NodeId NodeIdFromLogin(std::string_view login) {
  return HashToNodeId(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(login.data()), login.size()));
}

LinkKey LinkKeyFromString(std::string_view value) {
  constexpr char kPrefix[] = "DHT2/LINK/";
  std::string input;
  input.reserve(sizeof(kPrefix) - 1 + value.size());
  input.append(kPrefix);
  input.append(value);
  return HashToLinkKey(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(input.data()), input.size()));
}

std::string NodeIdToHex(const NodeId& id) {
  return ToHex(id);
}

std::string LinkKeyToHex(const LinkKey& key) {
  return ToHex(key);
}

bool NodeIdFromHex(std::string_view hex, NodeId* id) {
  return FromHex(hex, id);
}

bool LinkKeyFromHex(std::string_view hex, LinkKey* key) {
  return FromHex(hex, key);
}

int CommonPrefixLength(const NodeId& a, const NodeId& b) {
  for (size_t i = 0; i < a.size(); ++i) {
    uint8_t diff = static_cast<uint8_t>(a[i] ^ b[i]);
    if (diff != 0) {
      int bit = 7;
      while ((diff & 0x80) == 0) {
        diff <<= 1;
        --bit;
      }
      return static_cast<int>(i * 8 + (7 - bit));
    }
  }
  return -1;
}

int BucketIndex(const NodeId& self, const NodeId& target) {
  return CommonPrefixLength(self, target);
}

bool IsCloser(const NodeId& a, const NodeId& b, const NodeId& target) {
  for (size_t i = 0; i < a.size(); ++i) {
    uint8_t da = static_cast<uint8_t>(a[i] ^ target[i]);
    uint8_t db = static_cast<uint8_t>(b[i] ^ target[i]);
    if (da != db) {
      return da < db;
    }
  }
  return false;
}

}  // namespace dht
}  // namespace webrtc
