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

#include "dht/dht_types.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include "rtc_base/ip_address.h"

namespace webrtc {
namespace dht {

namespace {

std::vector<uint8_t> ParseIpLiteral(std::string_view ip, bool* ok) {
  *ok = false;
  std::vector<uint8_t> result;
  if (ip.empty()) {
    return result;
  }
  // IPv4 dotted quad.
  if (ip.find(':') == std::string_view::npos) {
    int values[4] = {};
    int value = 0;
    int part = 0;
    for (size_t i = 0; i <= ip.size(); ++i) {
      if (i == ip.size() || ip[i] == '.') {
        if (part >= 4 || value > 255) {
          return result;
        }
        values[part++] = value;
        value = 0;
      } else if (ip[i] >= '0' && ip[i] <= '9') {
        value = value * 10 + (ip[i] - '0');
      } else {
        return result;
      }
    }
    if (part != 4) {
      return result;
    }
    result.resize(4);
    for (int i = 0; i < 4; ++i) {
      result[i] = static_cast<uint8_t>(values[i]);
    }
    *ok = true;
    return result;
  }
  return result;
}

}  // namespace

TransportAddress TransportAddress::UdpIpv4(std::string_view ip, uint16_t port) {
  TransportAddress address;
  address.kind = AddressKind::kUdpIpv4;
  bool ok = false;
  address.bytes = ParseIpLiteral(ip, &ok);
  if (!ok) {
    address.bytes.clear();
    return address;
  }
  address.bytes.push_back(static_cast<uint8_t>(port >> 8));
  address.bytes.push_back(static_cast<uint8_t>(port));
  return address;
}

TransportAddress TransportAddress::UdpIpv6(std::string_view ip, uint16_t port) {
  TransportAddress address;
  address.kind = AddressKind::kUdpIpv6;
  webrtc::IPAddress parsed;
  if (!webrtc::IPFromString(std::string(ip), &parsed) ||
      parsed.family() != AF_INET6) {
    return address;
  }
  in6_addr native = parsed.ipv6_address();
  address.bytes.assign(native.s6_addr, native.s6_addr + 16);
  address.bytes.push_back(static_cast<uint8_t>(port >> 8));
  address.bytes.push_back(static_cast<uint8_t>(port));
  return address;
}

TransportAddress TransportAddress::DataChannel(std::string_view route_id) {
  TransportAddress address;
  address.kind = AddressKind::kDataChannel;
  address.bytes.assign(route_id.begin(), route_id.end());
  return address;
}

TransportAddress TransportAddress::BleMesh(uint16_t network_id,
                                           uint16_t unicast) {
  TransportAddress address;
  address.kind = AddressKind::kBleMesh;
  address.bytes = {
      static_cast<uint8_t>(network_id >> 8), static_cast<uint8_t>(network_id),
      static_cast<uint8_t>(unicast >> 8), static_cast<uint8_t>(unicast)};
  return address;
}

TransportAddress TransportAddress::Simulated(uint64_t id) {
  TransportAddress address;
  address.kind = AddressKind::kSimulated;
  address.bytes.resize(8);
  for (int i = 0; i < 8; ++i) {
    address.bytes[i] = static_cast<uint8_t>(id >> (56 - 8 * i));
  }
  return address;
}

std::string TransportAddress::ToString() const {
  switch (kind) {
    case AddressKind::kUdpIpv4: {
      if (bytes.size() == 6) {
        return "udp4:" + std::to_string(bytes[0]) + "." +
               std::to_string(bytes[1]) + "." + std::to_string(bytes[2]) + "." +
               std::to_string(bytes[3]) + ":" +
               std::to_string(static_cast<uint16_t>(bytes[4] << 8 | bytes[5]));
      }
      break;
    }
    case AddressKind::kUdpIpv6: {
      if (bytes.size() == 18) {
        in6_addr native{};
        std::copy(bytes.begin(), bytes.begin() + 16, native.s6_addr);
        webrtc::IPAddress ip(native);
        uint16_t port = static_cast<uint16_t>(bytes[16] << 8 | bytes[17]);
        return "udp6:[" + ip.ToString() + "]:" + std::to_string(port);
      }
      break;
    }
    case AddressKind::kDataChannel: {
      return "dc:" + std::string(bytes.begin(), bytes.end());
    }
    case AddressKind::kBleMesh: {
      if (bytes.size() == 4) {
        uint16_t network = static_cast<uint16_t>(bytes[0] << 8 | bytes[1]);
        uint16_t unicast = static_cast<uint16_t>(bytes[2] << 8 | bytes[3]);
        return "blemesh:" + std::to_string(network) + "/" +
               std::to_string(unicast);
      }
      break;
    }
    case AddressKind::kSimulated: {
      if (bytes.size() == 8) {
        uint64_t id = 0;
        for (uint8_t byte : bytes) {
          id = (id << 8) | byte;
        }
        return "sim:" + std::to_string(id);
      }
      break;
    }
    default:
      break;
  }
  return "addr(" + std::to_string(static_cast<int>(kind)) + "," +
         std::to_string(bytes.size()) + "B)";
}

bool NodeRecord::operator==(const NodeRecord& other) const {
  return node_id == other.node_id && login == other.login &&
         encryption_public_key == other.encryption_public_key &&
         signing_public_key == other.signing_public_key &&
         sequence == other.sequence && addresses == other.addresses &&
         capabilities == other.capabilities && signature == other.signature;
}

bool MailboxMessage::operator==(const MailboxMessage& other) const {
  return id == other.id && target == other.target &&
         created_at_ms == other.created_at_ms && ciphertext == other.ciphertext;
}

bool UserData::operator==(const UserData& other) const {
  return version == other.version && expires_at_ms == other.expires_at_ms &&
         data == other.data && messages == other.messages;
}

void ApplyBleMeshProfile(DhtConfig* config) {
  if (!config) {
    return;
  }
  config->capabilities |= kCapabilityBleMesh;
  config->lookup.k = 5;
  config->lookup.alpha = 1;
  config->lookup.candidate_limit = 12;
  config->lookup.max_requests = 40;
  config->max_nodes_per_response = 3;
  config->request_timeout_ms = 15000;
  config->ping_interval_ms = 60000;
  config->refresh_interval_ms = 300000;
  config->expire_interval_ms = 120000;
  config->store_replication_factor = 2;
  config->relay_fanout = 1;
  config->max_relay_hops = 1;
  config->max_data_value_bytes =
      std::min<size_t>(config->max_data_value_bytes, 1024);
  config->max_user_data_messages =
      std::min<size_t>(config->max_user_data_messages, 8);
}

std::string_view StatusToString(Status status) {
  switch (status) {
    case Status::kOk:
      return "ok";
    case Status::kInvalidArgument:
      return "invalid_argument";
    case Status::kNotStarted:
      return "not_started";
    case Status::kNotConnected:
      return "not_connected";
    case Status::kNoPeers:
      return "no_peers";
    case Status::kNotFound:
      return "not_found";
    case Status::kTimeout:
      return "timeout";
    case Status::kTransportError:
      return "transport_error";
    case Status::kCryptoError:
      return "crypto_error";
    case Status::kInvalidFrame:
      return "invalid_frame";
    case Status::kTooLarge:
      return "too_large";
    case Status::kRejected:
      return "rejected";
    case Status::kBusy:
      return "busy";
    case Status::kCancelled:
      return "cancelled";
    case Status::kInternalError:
      return "internal_error";
  }
  return "unknown";
}

Result Result::Error(Status status, std::string message) {
  Result result;
  result.status = status;
  result.message = std::move(message);
  return result;
}

}  // namespace dht
}  // namespace webrtc
