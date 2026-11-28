/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef DHT_DHT_TYPES_H_
#define DHT_DHT_TYPES_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "rtc_base/system/rtc_export.h"

namespace webrtc {
namespace dht {

// A DHT node id is the BLAKE2b-256 digest of the node's UTF-8 login. Two
// different logins may theoretically collide; the protocol treats such logins
// as the same node.
using NodeId = std::array<uint8_t, 32>;

// Links are announced under a 256 bit key. In the simplest case the key is
// BLAKE2b-256 of the resource name, e.g. a file descriptor.
using LinkKey = std::array<uint8_t, 32>;

constexpr size_t kNodeIdSize = sizeof(NodeId);
constexpr size_t kLinkKeySize = sizeof(LinkKey);

// Transport address kinds. 0..127 are reserved by this specification;
// 128..255 are application defined.
enum class AddressKind : uint8_t {
  kUdpIpv4 = 0,
  kUdpIpv6 = 1,
  // Opaque route identifier for a WebRTC data channel, WebSocket, or any
  // other application managed transport. Interpreted only by the application.
  kDataChannel = 2,
  kOpaque = 3,
  // Bluetooth Mesh. bytes = network id (u16) followed by mesh unicast address
  // (u16), both big endian. The mesh network id is application defined; the
  // recommended value is the low 16 bits of BLAKE2b-256(network key).
  kBleMesh = 4,
  // Test-only kind used by the simulated transport.
  kSimulated = 200,
};

// A transport address is intentionally opaque to the DHT core. How the bytes
// are interpreted is defined by the address kind and by the application's
// DhtTransport implementation.
struct TransportAddress {
  AddressKind kind = AddressKind::kOpaque;
  std::vector<uint8_t> bytes;

  static TransportAddress UdpIpv4(std::string_view ip, uint16_t port);
  static TransportAddress UdpIpv6(std::string_view ip, uint16_t port);
  static TransportAddress DataChannel(std::string_view route_id);
  static TransportAddress BleMesh(uint16_t network_id, uint16_t unicast);
  static TransportAddress Simulated(uint64_t id);

  // Returns a human readable representation suitable for logs. The format is
  // not part of the wire protocol.
  std::string ToString() const;

  friend bool operator==(const TransportAddress& a, const TransportAddress& b) {
    return a.kind == b.kind && a.bytes == b.bytes;
  }
  friend bool operator!=(const TransportAddress& a, const TransportAddress& b) {
    return !(a == b);
  }
  friend bool operator<(const TransportAddress& a, const TransportAddress& b) {
    if (a.kind != b.kind) {
      return a.kind < b.kind;
    }
    return a.bytes < b.bytes;
  }
};

// Capability bits advertised in NodeRecord::capabilities.
enum Capability : uint32_t {
  kCapabilityRelay = 1u << 0,
  kCapabilityStore = 1u << 1,
  kCapabilityMailbox = 1u << 2,
  kCapabilityFile = 1u << 3,
  kCapabilityDataChannel = 1u << 4,
  kCapabilityBleMesh = 1u << 5,
};

// A signed description of a node. Records are exchanged in every request and
// response so that peers can learn and verify each other.
//
// The signature is an Ed25519 signature by `signing_public_key` over the
// canonical encoding described in PROTOCOL.md ("NodeRecord signing payload").
struct NodeRecord {
  NodeId node_id{};
  std::string login;
  std::array<uint8_t, 32> encryption_public_key{};
  std::array<uint8_t, 32> signing_public_key{};
  uint64_t sequence = 0;
  std::vector<TransportAddress> addresses;
  uint32_t capabilities = 0;
  std::array<uint8_t, 64> signature{};

  bool operator==(const NodeRecord& other) const;
  bool operator!=(const NodeRecord& other) const { return !(*this == other); }
  friend bool operator<(const NodeRecord& a, const NodeRecord& b) {
    return a.node_id < b.node_id;
  }
};

// A mailbox message is an end-to-end encrypted payload that lives inside the
// sender's UserData and is addressed to a target node.
struct MailboxMessage {
  std::array<uint8_t, 16> id{};
  NodeId target{};
  int64_t created_at_ms = 0;
  // Version 1 sealed envelope, see crypto.h / PROTOCOL.md.
  std::vector<uint8_t> ciphertext;

  bool operator==(const MailboxMessage& other) const;
};

// UserData is the replicated record owned by a node. It is stored under the
// owner's NodeId and contains arbitrary key/value pairs plus the owner's
// outgoing mailbox.
struct UserData {
  // Unix time in milliseconds when this revision was created.
  uint64_t version = 0;
  // Unix time in milliseconds after which replicas may discard this record.
  int64_t expires_at_ms = 0;
  std::map<std::string, std::vector<uint8_t>> data;
  std::deque<MailboxMessage> messages;

  bool operator==(const UserData& other) const;
};

// Result codes used by the public API. The numeric values are local and are
// not part of the wire protocol.
enum class Status : uint8_t {
  kOk = 0,
  kInvalidArgument = 1,
  kNotStarted = 2,
  kNotConnected = 3,
  kNoPeers = 4,
  kNotFound = 5,
  kTimeout = 6,
  kTransportError = 7,
  kCryptoError = 8,
  kInvalidFrame = 9,
  kTooLarge = 10,
  kRejected = 11,
  kBusy = 12,
  kCancelled = 13,
  kInternalError = 14,
};

std::string_view StatusToString(Status status);

struct Result {
  Status status = Status::kOk;
  std::string message;

  bool ok() const { return status == Status::kOk; }
  explicit operator bool() const { return ok(); }

  static Result Ok() { return {}; }
  static Result Error(Status status, std::string message = {});
};

struct LookupStats {
  size_t requests_sent = 0;
  size_t responses_received = 0;
  size_t timeouts = 0;
  size_t nodes_discovered = 0;
  int64_t duration_ms = 0;
};

// Public callback signatures. All callbacks are invoked on the task queue
// passed to DhtNode.
using ResultCallback = std::function<void(const Result&)>;
using NodesCallback =
    std::function<void(const Result&, std::vector<NodeRecord>)>;
using UserDataCallback = std::function<void(const Result&, const UserData&)>;
using DataCallback = std::function<void(const Result&, std::vector<uint8_t>)>;
using LinksCallback = std::function<void(const Result&, std::vector<NodeId>)>;
using EndpointsCallback =
    std::function<void(const Result&, std::vector<TransportAddress>)>;
using MessageCallback = std::function<void(const std::string& sender_login,
                                           std::vector<uint8_t> payload)>;
using DeliveryCallback = std::function<void(const Result&, bool relayed)>;
using NodeCallback = std::function<void(const NodeRecord&)>;

struct RoutingTableConfig {
  // Maximum number of live contacts per k-bucket.
  size_t bucket_size = 20;
  // Number of replacement contacts kept per k-bucket.
  size_t replacement_cache_size = 40;
  // Maximum number of addresses remembered per contact (observed + advertised).
  size_t max_addresses_per_contact = 8;
  // A contact is online if it was seen within this interval.
  int64_t online_threshold_ms = 10 * 60 * 1000;
  // Contacts are dropped after this interval without a successful contact.
  int64_t contact_expiry_ms = 120ll * 60 * 60 * 1000;
};

struct LookupConfig {
  // K in the Kademlia paper.
  size_t k = 13;
  // Alpha: maximum number of parallel requests per lookup.
  size_t alpha = 3;
  // Hard limit on requests per lookup.
  size_t max_requests = 100;
  // Maximum number of candidates kept by a lookup.
  size_t candidate_limit = 40;
};

struct DhtConfig {
  // Required. UTF-8 login. The node id is BLAKE2b-256(login).
  std::string login;

  // 32-byte master seed from which the Ed25519 signing key and X25519
  // encryption key are derived. If empty a random seed is generated. Provide a
  // stable seed (from secure storage) to keep the node id/key stable across
  // restarts.
  std::vector<uint8_t> identity_seed;

  // Addresses where this node can be reached. At least one is recommended.
  std::vector<TransportAddress> local_addresses;

  // Addresses contacted at startup with HELLO.
  std::vector<TransportAddress> bootstrap_addresses;

  uint32_t capabilities =
      kCapabilityRelay | kCapabilityStore | kCapabilityMailbox;

  RoutingTableConfig routing;
  LookupConfig lookup;

  // Request timeout. Responses after this deadline are ignored.
  int64_t request_timeout_ms = 3000;

  // Public API data limits.
  size_t max_data_entries = 1024;
  size_t max_data_value_bytes = 64 * 1024;
  size_t max_user_data_messages = 64;
  size_t max_nodes_per_response = 20;
  size_t max_frame_bytes = 256 * 1024;
  size_t max_addresses_per_record = 8;

  // Replication.
  size_t store_replication_factor = 8;
  int64_t user_data_ttl_ms = 24ll * 60 * 60 * 1000;
  int64_t mailbox_ttl_ms = 7ll * 24 * 60 * 60 * 1000;
  int64_t link_ttl_ms = 60ll * 60 * 1000;
  size_t max_cached_user_data = 1000;
  size_t max_link_keys = 1000;
  size_t max_links_per_key = 50;

  // Message relay.
  uint8_t max_relay_hops = 1;
  size_t relay_fanout = 3;

  // Maintenance timers.
  int64_t ping_interval_ms = 5000;
  int64_t refresh_interval_ms = 30000;
  int64_t expire_interval_ms = 60000;

  // If true, Start() also calls Register() after sending bootstrap HELLOs.
  bool auto_register = true;
  // If true, Register() also fetches offline messages.
  bool auto_fetch_offline = true;

  // Link key announced to discover other nodes of the same application.
  // Empty disables swarm announcement.
  std::string swarm_name = "webrtc-dht";

  // Optional clock override, primarily for tests. When empty rtc::TimeMillis()
  // is used.
  std::function<int64_t()> now_ms;
};

// Applies conservative defaults for a Bluetooth Mesh bearer: fewer parallel
// lookups, smaller responses, longer timers, and smaller user data values.
// Login, identity seed, local/bootstrap addresses, and transport selection are
// left untouched. Pair this with FragmentingDhtTransport (PROTOCOL.md §11).
RTC_EXPORT void ApplyBleMeshProfile(DhtConfig* config);

struct DhtStats {
  uint64_t requests_sent = 0;
  uint64_t requests_received = 0;
  uint64_t responses_sent = 0;
  uint64_t responses_received = 0;
  uint64_t request_timeouts = 0;
  uint64_t messages_delivered = 0;
  uint64_t messages_relayed = 0;
  uint64_t bytes_sent = 0;
  uint64_t bytes_received = 0;
  size_t routing_table_size = 0;
  size_t cached_user_data = 0;
  size_t cached_link_keys = 0;
};

}  // namespace dht
}  // namespace webrtc

#endif  // DHT_DHT_TYPES_H_
