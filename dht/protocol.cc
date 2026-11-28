/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "dht/protocol.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "dht/crypto.h"
#include "dht/node_id.h"
#include "dht/wire.h"
#include "rtc_base/checks.h"

namespace webrtc {
namespace dht {

namespace {

bool Fail(std::string* error, std::string message) {
  if (error) {
    *error = std::move(message);
  }
  return false;
}

bool WriteFixed(ByteWriter* writer, std::span<const uint8_t> bytes) {
  writer->WriteRaw(bytes);
  return true;
}

template <size_t N>
bool ReadFixed(ByteReader* reader, std::array<uint8_t, N>* value) {
  std::span<const uint8_t> bytes;
  if (!reader->ReadBytes(N, &bytes)) {
    return false;
  }
  std::copy(bytes.begin(), bytes.end(), value->begin());
  return true;
}

bool WriteNodeId(ByteWriter* writer, const NodeId& id) {
  return WriteFixed(writer, id);
}

bool ReadNodeId(ByteReader* reader, NodeId* id) {
  return ReadFixed(reader, id);
}

bool WriteLinkKey(ByteWriter* writer, const LinkKey& key) {
  return WriteFixed(writer, key);
}

bool ReadLinkKey(ByteReader* reader, LinkKey* key) {
  return ReadFixed(reader, key);
}

bool WriteTransportAddress(ByteWriter* writer,
                           const TransportAddress& address) {
  if (address.bytes.size() > kMaxAddressBytes) {
    return false;
  }
  writer->WriteU8(static_cast<uint8_t>(address.kind));
  writer->WriteBytes(address.bytes);
  return true;
}

bool ReadTransportAddress(ByteReader* reader, TransportAddress* address) {
  uint8_t kind = 0;
  if (!reader->ReadU8(&kind)) {
    return false;
  }
  address->kind = static_cast<AddressKind>(kind);
  return reader->ReadByteVector(kMaxAddressBytes, &address->bytes);
}

bool WriteNodeRecord(ByteWriter* writer, const NodeRecord& record) {
  if (record.login.empty() || record.login.size() > kMaxLoginBytes ||
      record.addresses.size() > kMaxAddressesPerRecord) {
    return false;
  }
  WriteNodeId(writer, record.node_id);
  writer->WriteString(record.login);
  WriteFixed(writer, record.encryption_public_key);
  WriteFixed(writer, record.signing_public_key);
  writer->WriteU64(record.sequence);
  writer->WriteVarint(record.addresses.size());
  for (const TransportAddress& address : record.addresses) {
    if (!WriteTransportAddress(writer, address)) {
      return false;
    }
  }
  writer->WriteU32(record.capabilities);
  WriteFixed(writer, record.signature);
  return true;
}

bool ReadNodeRecord(ByteReader* reader,
                    NodeRecord* record,
                    std::string* error) {
  if (!ReadNodeId(reader, &record->node_id)) {
    return Fail(error, "truncated node id");
  }
  if (!reader->ReadString(kMaxLoginBytes, &record->login) ||
      record->login.empty()) {
    return Fail(error, "bad login");
  }
  if (!ReadFixed(reader, &record->encryption_public_key) ||
      !ReadFixed(reader, &record->signing_public_key) ||
      !reader->ReadU64(&record->sequence)) {
    return Fail(error, "truncated node keys");
  }
  uint64_t address_count = 0;
  if (!reader->ReadVarint(&address_count) ||
      address_count > kMaxAddressesPerRecord) {
    return Fail(error, "bad address count");
  }
  record->addresses.clear();
  record->addresses.reserve(static_cast<size_t>(address_count));
  for (uint64_t i = 0; i < address_count; ++i) {
    TransportAddress address;
    if (!ReadTransportAddress(reader, &address)) {
      return Fail(error, "bad address");
    }
    record->addresses.push_back(std::move(address));
  }
  if (!reader->ReadU32(&record->capabilities) ||
      !ReadFixed(reader, &record->signature)) {
    return Fail(error, "truncated node record");
  }
  return true;
}

bool WriteUserData(ByteWriter* writer, const UserData& user_data) {
  if (user_data.data.size() > kMaxDataEntries ||
      user_data.messages.size() > kMaxMessagesPerUserData) {
    return false;
  }
  writer->WriteU64(user_data.version);
  writer->WriteU64(static_cast<uint64_t>(user_data.expires_at_ms));
  writer->WriteVarint(user_data.data.size());
  for (const auto& [key, value] : user_data.data) {
    if (key.size() > kMaxStoreKeyBytes || value.size() > kMaxDataValueBytes) {
      return false;
    }
    writer->WriteString(key);
    writer->WriteBytes(value);
  }
  writer->WriteVarint(user_data.messages.size());
  for (const MailboxMessage& message : user_data.messages) {
    if (message.ciphertext.size() > kMaxCiphertextBytes) {
      return false;
    }
    WriteFixed(writer, message.id);
    WriteNodeId(writer, message.target);
    writer->WriteU64(static_cast<uint64_t>(message.created_at_ms));
    writer->WriteBytes(message.ciphertext);
  }
  return true;
}

bool ReadUserData(ByteReader* reader, UserData* user_data, std::string* error) {
  if (!reader->ReadU64(&user_data->version)) {
    return Fail(error, "truncated user data version");
  }
  uint64_t expires = 0;
  if (!reader->ReadU64(&expires)) {
    return Fail(error, "truncated user data expiry");
  }
  user_data->expires_at_ms = static_cast<int64_t>(expires);
  uint64_t data_count = 0;
  if (!reader->ReadVarint(&data_count) || data_count > kMaxDataEntries) {
    return Fail(error, "bad data entry count");
  }
  user_data->data.clear();
  for (uint64_t i = 0; i < data_count; ++i) {
    std::string key;
    std::vector<uint8_t> value;
    if (!reader->ReadString(kMaxStoreKeyBytes, &key) ||
        !reader->ReadByteVector(kMaxDataValueBytes, &value)) {
      return Fail(error, "bad data entry");
    }
    user_data->data.emplace(std::move(key), std::move(value));
  }
  uint64_t message_count = 0;
  if (!reader->ReadVarint(&message_count) ||
      message_count > kMaxMessagesPerUserData) {
    return Fail(error, "bad message count");
  }
  user_data->messages.clear();
  for (uint64_t i = 0; i < message_count; ++i) {
    MailboxMessage message;
    if (!ReadFixed(reader, &message.id) ||
        !ReadNodeId(reader, &message.target)) {
      return Fail(error, "bad mailbox message id");
    }
    uint64_t created = 0;
    if (!reader->ReadU64(&created) ||
        !reader->ReadByteVector(kMaxCiphertextBytes, &message.ciphertext)) {
      return Fail(error, "bad mailbox message");
    }
    message.created_at_ms = static_cast<int64_t>(created);
    user_data->messages.push_back(std::move(message));
  }
  return true;
}

bool WriteOptionalNodeRecord(ByteWriter* writer,
                             const std::optional<NodeRecord>& record,
                             std::string* error) {
  writer->WriteU8(record.has_value() ? 1 : 0);
  if (record && !WriteNodeRecord(writer, *record)) {
    return Fail(error, "node record too large");
  }
  return true;
}

bool ReadOptionalNodeRecord(ByteReader* reader,
                            std::optional<NodeRecord>* record,
                            std::string* error) {
  uint8_t present = 0;
  if (!reader->ReadU8(&present) || present > 1) {
    return Fail(error, "bad optional node record flag");
  }
  if (present == 0) {
    record->reset();
    return true;
  }
  NodeRecord value;
  if (!ReadNodeRecord(reader, &value, error)) {
    return false;
  }
  *record = std::move(value);
  return true;
}

bool EncodeHeader(ByteWriter* writer,
                  FrameType type,
                  uint16_t flags,
                  uint64_t transaction_id) {
  writer->WriteRaw(kProtocolMagic);
  writer->WriteU8(kProtocolVersion);
  writer->WriteU8(static_cast<uint8_t>(type));
  writer->WriteU16(flags);
  writer->WriteU64(transaction_id);
  return true;
}

bool DecodeHeader(ByteReader* reader, FrameHeader* header, std::string* error) {
  std::array<uint8_t, 4> magic{};
  if (!ReadFixed(reader, &magic) || magic != kProtocolMagic) {
    return Fail(error, "bad magic");
  }
  uint8_t version = 0;
  uint8_t type = 0;
  if (!reader->ReadU8(&version) || version != kProtocolVersion) {
    return Fail(error, "unsupported protocol version");
  }
  if (!reader->ReadU8(&type) ||
      (type != static_cast<uint8_t>(FrameType::kRequest) &&
       type != static_cast<uint8_t>(FrameType::kResponse))) {
    return Fail(error, "unknown frame type");
  }
  if (!reader->ReadU16(&header->flags) ||
      !reader->ReadU64(&header->transaction_id)) {
    return Fail(error, "truncated frame header");
  }
  header->version = version;
  header->type = static_cast<FrameType>(type);
  return true;
}

bool EncodeRequestPayload(ByteWriter* writer,
                          const RequestPayload& payload,
                          std::string* error) {
  return std::visit(
      [&](const auto& value) -> bool {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, HelloRequest>) {
          return true;
        } else if constexpr (std::is_same_v<T, PingRequest>) {
          writer->WriteU64(value.nonce);
          return true;
        } else if constexpr (std::is_same_v<T, FindNodeRequest>) {
          return WriteNodeId(writer, value.target);
        } else if constexpr (std::is_same_v<T, FindUserDataRequest>) {
          return WriteNodeId(writer, value.target);
        } else if constexpr (std::is_same_v<T, FindLinksRequest>) {
          return WriteLinkKey(writer, value.link_key);
        } else if constexpr (std::is_same_v<T, StoreUserDataRequest>) {
          return WriteNodeId(writer, value.target) &&
                 WriteUserData(writer, value.user_data);
        } else if constexpr (std::is_same_v<T, AnnounceLinkRequest>) {
          if (!WriteLinkKey(writer, value.link_key)) {
            return false;
          }
          writer->WriteU8(value.file_descriptor.has_value() ? 1 : 0);
          if (value.file_descriptor) {
            if (value.file_descriptor->size() > kMaxDataValueBytes) {
              return Fail(error, "file descriptor too large");
            }
            writer->WriteBytes(*value.file_descriptor);
          }
          return true;
        } else if constexpr (std::is_same_v<T, DeliverRequest>) {
          if (!WriteNodeRecord(writer, value.origin) ||
              !WriteNodeId(writer, value.target)) {
            return false;
          }
          WriteFixed(writer, value.message_id);
          writer->WriteU8(value.hops);
          if (value.ciphertext.size() > kMaxCiphertextBytes) {
            return Fail(error, "ciphertext too large");
          }
          writer->WriteBytes(value.ciphertext);
          return true;
        }
        return Fail(error, "unknown request payload");
      },
      payload);
}

bool DecodeRequestPayload(ByteReader* reader,
                          Method method,
                          RequestPayload* payload,
                          std::string* error) {
  switch (method) {
    case Method::kHello:
      *payload = HelloRequest{};
      return true;
    case Method::kPing: {
      PingRequest request;
      if (!reader->ReadU64(&request.nonce)) {
        return Fail(error, "truncated ping");
      }
      *payload = request;
      return true;
    }
    case Method::kFindNode: {
      FindNodeRequest request;
      if (!ReadNodeId(reader, &request.target)) {
        return Fail(error, "truncated find node");
      }
      *payload = request;
      return true;
    }
    case Method::kFindUserData: {
      FindUserDataRequest request;
      if (!ReadNodeId(reader, &request.target)) {
        return Fail(error, "truncated find user data");
      }
      *payload = request;
      return true;
    }
    case Method::kFindLinks: {
      FindLinksRequest request;
      if (!ReadLinkKey(reader, &request.link_key)) {
        return Fail(error, "truncated find links");
      }
      *payload = request;
      return true;
    }
    case Method::kStoreUserData: {
      StoreUserDataRequest request;
      if (!ReadNodeId(reader, &request.target) ||
          !ReadUserData(reader, &request.user_data, error)) {
        return false;
      }
      *payload = std::move(request);
      return true;
    }
    case Method::kAnnounceLink: {
      AnnounceLinkRequest request;
      if (!ReadLinkKey(reader, &request.link_key)) {
        return Fail(error, "truncated announce link");
      }
      uint8_t present = 0;
      if (!reader->ReadU8(&present) || present > 1) {
        return Fail(error, "bad file descriptor flag");
      }
      if (present == 1) {
        std::vector<uint8_t> descriptor;
        if (!reader->ReadByteVector(kMaxDataValueBytes, &descriptor)) {
          return Fail(error, "bad file descriptor");
        }
        request.file_descriptor = std::move(descriptor);
      }
      *payload = std::move(request);
      return true;
    }
    case Method::kDeliver: {
      DeliverRequest request;
      if (!ReadNodeRecord(reader, &request.origin, error) ||
          !ReadNodeId(reader, &request.target) ||
          !ReadFixed(reader, &request.message_id)) {
        return false;
      }
      if (!reader->ReadU8(&request.hops) ||
          !reader->ReadByteVector(kMaxCiphertextBytes, &request.ciphertext)) {
        return Fail(error, "bad deliver request");
      }
      *payload = std::move(request);
      return true;
    }
  }
  return Fail(error, "unknown method");
}

}  // namespace

Method MethodOf(const RequestPayload& payload) {
  return std::visit(
      [](const auto& value) -> Method {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, HelloRequest>) {
          return Method::kHello;
        } else if constexpr (std::is_same_v<T, PingRequest>) {
          return Method::kPing;
        } else if constexpr (std::is_same_v<T, FindNodeRequest>) {
          return Method::kFindNode;
        } else if constexpr (std::is_same_v<T, FindUserDataRequest>) {
          return Method::kFindUserData;
        } else if constexpr (std::is_same_v<T, FindLinksRequest>) {
          return Method::kFindLinks;
        } else if constexpr (std::is_same_v<T, StoreUserDataRequest>) {
          return Method::kStoreUserData;
        } else if constexpr (std::is_same_v<T, AnnounceLinkRequest>) {
          return Method::kAnnounceLink;
        } else {
          return Method::kDeliver;
        }
      },
      payload);
}

bool IsRequestMethod(Method method) {
  switch (method) {
    case Method::kHello:
    case Method::kPing:
    case Method::kFindNode:
    case Method::kFindUserData:
    case Method::kFindLinks:
    case Method::kStoreUserData:
    case Method::kAnnounceLink:
    case Method::kDeliver:
      return true;
  }
  return false;
}

Method RequestMessage::method() const {
  return MethodOf(payload);
}

bool EncodeRequest(const RequestMessage& message,
                   uint64_t transaction_id,
                   uint16_t flags,
                   std::vector<uint8_t>* bytes,
                   std::string* error) {
  if (!bytes) {
    return Fail(error, "null output");
  }
  ByteWriter writer(512);
  EncodeHeader(&writer, FrameType::kRequest, flags, transaction_id);
  if (!WriteNodeRecord(&writer, message.sender)) {
    return Fail(error, "sender record invalid");
  }
  writer.WriteU8(static_cast<uint8_t>(MethodOf(message.payload)));
  if (!EncodeRequestPayload(&writer, message.payload, error)) {
    return false;
  }
  if (writer.size() > kMaxFrameBytes) {
    return Fail(error, "frame too large");
  }
  *bytes = writer.Take();
  return true;
}

bool DecodeRequest(std::span<const uint8_t> bytes,
                   RequestMessage* message,
                   FrameHeader* header,
                   std::string* error) {
  if (!message || !header) {
    return Fail(error, "null output");
  }
  if (bytes.size() > kMaxFrameBytes) {
    return Fail(error, "frame too large");
  }
  ByteReader reader(bytes);
  FrameHeader parsed_header;
  if (!DecodeHeader(&reader, &parsed_header, error) ||
      parsed_header.type != FrameType::kRequest) {
    return Fail(error, "not a request frame");
  }
  RequestMessage result;
  if (!ReadNodeRecord(&reader, &result.sender, error)) {
    return false;
  }
  uint8_t method_byte = 0;
  if (!reader.ReadU8(&method_byte)) {
    return Fail(error, "missing method");
  }
  Method method = static_cast<Method>(method_byte);
  if (!IsRequestMethod(method)) {
    return Fail(error, "unknown method");
  }
  RequestPayload payload;
  if (!DecodeRequestPayload(&reader, method, &payload, error)) {
    return false;
  }
  if (!reader.empty()) {
    return Fail(error, "trailing request bytes");
  }
  result.payload = std::move(payload);
  *message = std::move(result);
  *header = parsed_header;
  return true;
}

bool EncodeResponse(const ResponseMessage& message,
                    uint64_t transaction_id,
                    uint16_t flags,
                    std::vector<uint8_t>* bytes,
                    std::string* error) {
  if (!bytes) {
    return Fail(error, "null output");
  }
  if (message.nodes.size() > kMaxRecordsPerResponse ||
      message.links.size() > kMaxLinksPerResponse ||
      message.error.size() > kMaxErrorBytes) {
    return Fail(error, "response exceeds limits");
  }
  ByteWriter writer(1024);
  EncodeHeader(&writer, FrameType::kResponse, flags, transaction_id);
  if (!WriteNodeRecord(&writer, message.sender)) {
    return Fail(error, "sender record invalid");
  }
  writer.WriteU8(static_cast<uint8_t>(message.status));
  writer.WriteString(message.error);
  writer.WriteVarint(message.nodes.size());
  for (const NodeRecord& node : message.nodes) {
    if (!WriteNodeRecord(&writer, node)) {
      return Fail(error, "response node invalid");
    }
  }
  writer.WriteU8(message.user_data.has_value() ? 1 : 0);
  if (message.user_data && !WriteUserData(&writer, *message.user_data)) {
    return Fail(error, "user data too large");
  }
  if (!WriteOptionalNodeRecord(&writer, message.owner, error) ||
      !WriteOptionalNodeRecord(&writer, message.target, error)) {
    return false;
  }
  writer.WriteVarint(message.links.size());
  for (const NodeId& link : message.links) {
    WriteNodeId(&writer, link);
  }
  writer.WriteU8(message.reflected.has_value() ? 1 : 0);
  if (message.reflected &&
      !WriteTransportAddress(&writer, *message.reflected)) {
    return Fail(error, "bad reflected address");
  }
  writer.WriteU8(message.echo.has_value() ? 1 : 0);
  if (message.echo) {
    writer.WriteU64(*message.echo);
  }
  if (writer.size() > kMaxFrameBytes) {
    return Fail(error, "frame too large");
  }
  *bytes = writer.Take();
  return true;
}

bool DecodeResponse(std::span<const uint8_t> bytes,
                    ResponseMessage* message,
                    FrameHeader* header,
                    std::string* error) {
  if (!message || !header) {
    return Fail(error, "null output");
  }
  if (bytes.size() > kMaxFrameBytes) {
    return Fail(error, "frame too large");
  }
  ByteReader reader(bytes);
  FrameHeader parsed_header;
  if (!DecodeHeader(&reader, &parsed_header, error) ||
      parsed_header.type != FrameType::kResponse) {
    return Fail(error, "not a response frame");
  }
  ResponseMessage result;
  if (!ReadNodeRecord(&reader, &result.sender, error)) {
    return false;
  }
  uint8_t status = 0;
  if (!reader.ReadU8(&status) ||
      status > static_cast<uint8_t>(ResponseStatus::kForwarded)) {
    return Fail(error, "unknown response status");
  }
  result.status = static_cast<ResponseStatus>(status);
  if (!reader.ReadString(kMaxErrorBytes, &result.error)) {
    return Fail(error, "bad error text");
  }
  uint64_t node_count = 0;
  if (!reader.ReadVarint(&node_count) || node_count > kMaxRecordsPerResponse) {
    return Fail(error, "bad response node count");
  }
  result.nodes.reserve(static_cast<size_t>(node_count));
  for (uint64_t i = 0; i < node_count; ++i) {
    NodeRecord node;
    if (!ReadNodeRecord(&reader, &node, error)) {
      return false;
    }
    result.nodes.push_back(std::move(node));
  }
  uint8_t has_user_data = 0;
  if (!reader.ReadU8(&has_user_data) || has_user_data > 1) {
    return Fail(error, "bad user data flag");
  }
  if (has_user_data == 1) {
    UserData user_data;
    if (!ReadUserData(&reader, &user_data, error)) {
      return false;
    }
    result.user_data = std::move(user_data);
  }
  if (!ReadOptionalNodeRecord(&reader, &result.owner, error) ||
      !ReadOptionalNodeRecord(&reader, &result.target, error)) {
    return false;
  }
  uint64_t link_count = 0;
  if (!reader.ReadVarint(&link_count) || link_count > kMaxLinksPerResponse) {
    return Fail(error, "bad link count");
  }
  result.links.reserve(static_cast<size_t>(link_count));
  for (uint64_t i = 0; i < link_count; ++i) {
    NodeId link{};
    if (!ReadNodeId(&reader, &link)) {
      return Fail(error, "bad link");
    }
    result.links.push_back(link);
  }
  uint8_t has_reflected = 0;
  if (!reader.ReadU8(&has_reflected) || has_reflected > 1) {
    return Fail(error, "bad reflected flag");
  }
  if (has_reflected == 1) {
    TransportAddress address;
    if (!ReadTransportAddress(&reader, &address)) {
      return Fail(error, "bad reflected address");
    }
    result.reflected = std::move(address);
  }
  uint8_t has_echo = 0;
  if (!reader.ReadU8(&has_echo) || has_echo > 1) {
    return Fail(error, "bad echo flag");
  }
  if (has_echo == 1) {
    uint64_t echo = 0;
    if (!reader.ReadU64(&echo)) {
      return Fail(error, "bad echo value");
    }
    result.echo = echo;
  }
  if (!reader.empty()) {
    return Fail(error, "trailing response bytes");
  }
  *message = std::move(result);
  *header = parsed_header;
  return true;
}

std::vector<uint8_t> NodeRecordSigningPayload(const NodeRecord& record) {
  ByteWriter writer(256);
  writer.WriteString("DHT2/record/v1");
  WriteNodeId(&writer, record.node_id);
  writer.WriteString(record.login);
  WriteFixed(&writer, record.encryption_public_key);
  WriteFixed(&writer, record.signing_public_key);
  writer.WriteU64(record.sequence);
  writer.WriteVarint(record.addresses.size());
  for (const TransportAddress& address : record.addresses) {
    WriteTransportAddress(&writer, address);
  }
  writer.WriteU32(record.capabilities);
  return writer.Take();
}

bool VerifyNodeRecord(const NodeRecord& record, std::string* error) {
  if (record.login.empty() || record.login.size() > kMaxLoginBytes) {
    return Fail(error, "bad login");
  }
  if (record.addresses.size() > kMaxAddressesPerRecord) {
    return Fail(error, "too many addresses");
  }
  for (const TransportAddress& address : record.addresses) {
    if (address.bytes.size() > kMaxAddressBytes) {
      return Fail(error, "address too large");
    }
  }
  NodeId expected = NodeIdFromLogin(record.login);
  if (expected != record.node_id) {
    return Fail(error, "node id does not match login");
  }
  std::vector<uint8_t> payload = NodeRecordSigningPayload(record);
  if (!Identity::Verify(record.signing_public_key, payload, record.signature)) {
    return Fail(error, "bad node record signature");
  }
  return true;
}

bool EncodeNodeRecord(const NodeRecord& record, std::vector<uint8_t>* bytes) {
  if (!bytes) {
    return false;
  }
  ByteWriter writer(256);
  if (!WriteNodeRecord(&writer, record)) {
    return false;
  }
  *bytes = writer.Take();
  return true;
}

bool DecodeNodeRecord(std::span<const uint8_t> bytes,
                      NodeRecord* record,
                      std::string* error) {
  if (!record) {
    return Fail(error, "null output");
  }
  ByteReader reader(bytes);
  NodeRecord result;
  if (!ReadNodeRecord(&reader, &result, error)) {
    return false;
  }
  if (!reader.empty()) {
    return Fail(error, "trailing node record bytes");
  }
  *record = std::move(result);
  return true;
}

std::string_view ResponseStatusToString(ResponseStatus status) {
  switch (status) {
    case ResponseStatus::kOk:
      return "ok";
    case ResponseStatus::kNotFound:
      return "not_found";
    case ResponseStatus::kInvalidRequest:
      return "invalid_request";
    case ResponseStatus::kForbidden:
      return "forbidden";
    case ResponseStatus::kLimitExceeded:
      return "limit_exceeded";
    case ResponseStatus::kInternalError:
      return "internal_error";
    case ResponseStatus::kForwarded:
      return "forwarded";
  }
  return "unknown";
}

}  // namespace dht
}  // namespace webrtc
