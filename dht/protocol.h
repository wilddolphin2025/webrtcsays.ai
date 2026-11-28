/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef DHT_PROTOCOL_H_
#define DHT_PROTOCOL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "dht/dht_types.h"
#include "rtc_base/system/rtc_export.h"

namespace webrtc {
namespace dht {

// DHT2 wire protocol, version 1. The authoritative description is
// dht/PROTOCOL.md; this header is the machine readable counterpart.
constexpr uint8_t kProtocolVersion = 1;
constexpr std::array<uint8_t, 4> kProtocolMagic = {'D', 'H', 'T', '2'};
constexpr size_t kMaxFrameBytes = 256 * 1024;
constexpr size_t kMaxLoginBytes = 255;
constexpr size_t kMaxAddressesPerRecord = 8;
constexpr size_t kMaxRecordsPerResponse = 40;
constexpr size_t kMaxLinksPerResponse = 50;
constexpr size_t kMaxDataEntries = 1024;
constexpr size_t kMaxStoreKeyBytes = 255;
constexpr size_t kMaxDataValueBytes = 64 * 1024;
constexpr size_t kMaxMessagesPerUserData = 64;
constexpr size_t kMaxCiphertextBytes = 128 * 1024;
constexpr size_t kMaxErrorBytes = 1024;
constexpr size_t kMaxAddressBytes = 256;

enum class FrameType : uint8_t {
  kRequest = 1,
  kResponse = 2,
};

enum class Method : uint8_t {
  kHello = 1,
  kPing = 2,
  kFindNode = 3,
  kFindUserData = 4,
  kFindLinks = 5,
  kStoreUserData = 6,
  kAnnounceLink = 7,
  kDeliver = 8,
};

enum class ResponseStatus : uint8_t {
  kOk = 0,
  kNotFound = 1,
  kInvalidRequest = 2,
  kForbidden = 3,
  kLimitExceeded = 4,
  kInternalError = 5,
  kForwarded = 6,
};

struct FrameHeader {
  uint8_t version = kProtocolVersion;
  FrameType type = FrameType::kRequest;
  uint16_t flags = 0;
  uint64_t transaction_id = 0;
};

struct HelloRequest {
  bool operator==(const HelloRequest&) const { return true; }
};

struct PingRequest {
  uint64_t nonce = 0;
  bool operator==(const PingRequest&) const = default;
};

struct FindNodeRequest {
  NodeId target{};
  bool operator==(const FindNodeRequest&) const = default;
};

struct FindUserDataRequest {
  NodeId target{};
  bool operator==(const FindUserDataRequest&) const = default;
};

struct FindLinksRequest {
  LinkKey link_key{};
  bool operator==(const FindLinksRequest&) const = default;
};

struct StoreUserDataRequest {
  NodeId target{};
  UserData user_data;
  bool operator==(const StoreUserDataRequest&) const = default;
};

struct AnnounceLinkRequest {
  LinkKey link_key{};
  std::optional<std::vector<uint8_t>> file_descriptor;
  bool operator==(const AnnounceLinkRequest&) const = default;
};

struct DeliverRequest {
  // Original sender. Preserved across relays.
  NodeRecord origin;
  NodeId target{};
  std::array<uint8_t, 16> message_id{};
  uint8_t hops = 0;
  std::vector<uint8_t> ciphertext;
  bool operator==(const DeliverRequest&) const = default;
};

using RequestPayload = std::variant<HelloRequest,
                                    PingRequest,
                                    FindNodeRequest,
                                    FindUserDataRequest,
                                    FindLinksRequest,
                                    StoreUserDataRequest,
                                    AnnounceLinkRequest,
                                    DeliverRequest>;

struct RequestMessage {
  NodeRecord sender;
  RequestPayload payload{HelloRequest{}};

  Method method() const;
};

struct ResponseMessage {
  NodeRecord sender;
  ResponseStatus status = ResponseStatus::kOk;
  std::string error;
  std::vector<NodeRecord> nodes;
  std::optional<UserData> user_data;
  // Record of the owner of `user_data`.
  std::optional<NodeRecord> owner;
  // Record identified by the request target, when the responder knows it.
  std::optional<NodeRecord> target;
  std::vector<NodeId> links;
  // Address at which the responder observed the request sender.
  std::optional<TransportAddress> reflected;
  // Echoed nonce for PING.
  std::optional<uint64_t> echo;
};

RTC_EXPORT Method MethodOf(const RequestPayload& payload);
RTC_EXPORT bool IsRequestMethod(Method method);

// Encoders return false when the message violates a protocol limit.
RTC_EXPORT bool EncodeRequest(const RequestMessage& message,
                              uint64_t transaction_id,
                              uint16_t flags,
                              std::vector<uint8_t>* bytes,
                              std::string* error = nullptr);
RTC_EXPORT bool DecodeRequest(std::span<const uint8_t> bytes,
                              RequestMessage* message,
                              FrameHeader* header,
                              std::string* error = nullptr);

RTC_EXPORT bool EncodeResponse(const ResponseMessage& message,
                               uint64_t transaction_id,
                               uint16_t flags,
                               std::vector<uint8_t>* bytes,
                               std::string* error = nullptr);
RTC_EXPORT bool DecodeResponse(std::span<const uint8_t> bytes,
                               ResponseMessage* message,
                               FrameHeader* header,
                               std::string* error = nullptr);

// Canonical byte representation signed by a NodeRecord's Ed25519 key.
RTC_EXPORT std::vector<uint8_t> NodeRecordSigningPayload(
    const NodeRecord& record);

// Checks that the node id matches BLAKE2b-256(login), that size limits hold,
// and that the Ed25519 signature is valid.
RTC_EXPORT bool VerifyNodeRecord(const NodeRecord& record,
                                 std::string* error = nullptr);

RTC_EXPORT bool EncodeNodeRecord(const NodeRecord& record,
                                 std::vector<uint8_t>* bytes);
RTC_EXPORT bool DecodeNodeRecord(std::span<const uint8_t> bytes,
                                 NodeRecord* record,
                                 std::string* error = nullptr);

RTC_EXPORT std::string_view ResponseStatusToString(ResponseStatus status);

}  // namespace dht
}  // namespace webrtc

#endif  // DHT_PROTOCOL_H_
