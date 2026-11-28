/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef DHT_ROUTING_TABLE_H_
#define DHT_ROUTING_TABLE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "dht/dht_types.h"
#include "rtc_base/system/rtc_export.h"

namespace webrtc {
namespace dht {

enum class ContactSource {
  // The peer sent us a request or we completed a request to it.
  kDirect,
  // The peer was learned from a third party.
  kIndirect,
  // The peer contacted us; do not update its score.
  kForced,
};

struct Contact {
  NodeRecord record;
  // Addresses observed on the wire. These take priority over advertised
  // addresses when sending.
  std::vector<TransportAddress> observed_addresses;
  int64_t last_seen_ms = 0;
  int64_t last_activity_ms = 0;
  int64_t last_ping_ms = 0;
  int64_t rtt_ms = -1;
  int32_t score = 0;
  uint32_t consecutive_failures = 0;
  bool online = false;

  // Observed addresses first (most recent first), then advertised addresses.
  std::vector<TransportAddress> ReachableAddresses(size_t limit = 8) const;

  void AddObservedAddress(const TransportAddress& address, size_t limit);
};

// Kademlia routing table. Buckets are indexed by the position of the most
// significant differing bit between this node and the contact, i.e. one bucket
// per id bit (256 buckets for 256-bit ids).
class RTC_EXPORT RoutingTable {
 public:
  RoutingTable(const NodeId& self, RoutingTableConfig config);

  // Adds or refreshes a contact. The record must already be verified.
  bool AddOrUpdate(
      const NodeRecord& record,
      ContactSource source,
      int64_t now_ms,
      const std::optional<TransportAddress>& observed = std::nullopt);

  // Marks a request to `node_id` as successful.
  void MarkSuccess(const NodeId& node_id, int64_t rtt_ms, int64_t now_ms);

  // Marks a request to `node_id` as timed out.
  void MarkFailure(const NodeId& node_id, int64_t now_ms);

  // Updates the online flag after receiving any valid frame.
  void Touch(const NodeId& node_id, int64_t now_ms);

  const Contact* Find(const NodeId& node_id) const;
  Contact* Find(const NodeId& node_id);

  // Returns up to `max_count` contacts closest to `target`, sorted by XOR
  // distance. When `online_only` is true, only contacts seen within
  // `online_threshold_ms` are returned.
  std::vector<Contact> Closest(const NodeId& target,
                               size_t max_count,
                               bool online_only,
                               int64_t now_ms) const;

  // Picks a contact that has not been pinged recently. Used by maintenance.
  std::optional<Contact> NextPingCandidate(int64_t now_ms,
                                           int64_t min_age_ms) const;
  void MarkPingSent(const NodeId& node_id, int64_t now_ms);

  // Removes contacts that have not had any activity for the configured expiry.
  // Returns the number of removed contacts.
  size_t Expire(int64_t now_ms);

  size_t size() const;
  size_t bucket_size(size_t bucket) const;
  size_t replacement_size(size_t bucket) const;

  const NodeId& self_id() const { return self_id_; }
  const RoutingTableConfig& config() const { return config_; }

  // Iterates contacts from live buckets (not replacements).
  void Visit(const std::function<void(const Contact&)>& visitor) const;
  std::vector<Contact> Snapshot() const;

 private:
  using Bucket = std::vector<Contact>;
  using Buckets = std::array<Bucket, 256>;

  static void SortBucket(Bucket* bucket);
  static bool BetterReplacement(const Contact& candidate,
                                const Contact& current);

  Contact* FindMutable(const NodeId& node_id);
  const Contact* FindInBucket(const Bucket& bucket,
                              const NodeId& node_id) const;
  Contact* FindInBucket(Bucket* bucket, const NodeId& node_id);
  void InsertLive(size_t bucket_index, Contact contact);
  void InsertReplacement(size_t bucket_index, Contact contact);

  NodeId self_id_;
  RoutingTableConfig config_;
  Buckets buckets_{};
  Buckets replacements_{};
  mutable size_t ping_cursor_ = 0;
};

}  // namespace dht
}  // namespace webrtc

#endif  // DHT_ROUTING_TABLE_H_
