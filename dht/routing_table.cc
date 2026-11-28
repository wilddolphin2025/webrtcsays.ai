/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "dht/routing_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "dht/node_id.h"
#include "rtc_base/checks.h"

namespace webrtc {
namespace dht {
namespace {

bool IsOnline(const Contact& contact,
              int64_t now_ms,
              int64_t online_threshold_ms) {
  return contact.online && contact.last_seen_ms > 0 &&
         now_ms - contact.last_seen_ms <= online_threshold_ms;
}

}  // namespace

std::vector<TransportAddress> Contact::ReachableAddresses(size_t limit) const {
  std::vector<TransportAddress> result;
  result.reserve(
      std::min(limit, observed_addresses.size() + record.addresses.size()));
  for (auto it = observed_addresses.rbegin();
       it != observed_addresses.rend() && result.size() < limit; ++it) {
    if (std::find(result.begin(), result.end(), *it) == result.end()) {
      result.push_back(*it);
    }
  }
  for (const TransportAddress& address : record.addresses) {
    if (result.size() >= limit) {
      break;
    }
    if (std::find(result.begin(), result.end(), address) == result.end()) {
      result.push_back(address);
    }
  }
  return result;
}

void Contact::AddObservedAddress(const TransportAddress& address,
                                 size_t limit) {
  auto it =
      std::find(observed_addresses.begin(), observed_addresses.end(), address);
  if (it != observed_addresses.end()) {
    observed_addresses.erase(it);
  }
  observed_addresses.push_back(address);
  while (observed_addresses.size() > limit) {
    observed_addresses.erase(observed_addresses.begin());
  }
}

RoutingTable::RoutingTable(const NodeId& self, RoutingTableConfig config)
    : self_id_(self), config_(config) {
  if (config_.bucket_size == 0) {
    config_.bucket_size = 1;
  }
  if (config_.max_addresses_per_contact == 0) {
    config_.max_addresses_per_contact = 1;
  }
}

bool RoutingTable::AddOrUpdate(
    const NodeRecord& record,
    ContactSource source,
    int64_t now_ms,
    const std::optional<TransportAddress>& observed) {
  if (record.node_id == self_id_) {
    return false;
  }
  int bucket_index = BucketIndex(self_id_, record.node_id);
  if (bucket_index < 0 || bucket_index >= static_cast<int>(buckets_.size())) {
    return false;
  }

  if (Contact* existing = FindMutable(record.node_id)) {
    if (record.sequence > existing->record.sequence ||
        (record.sequence == existing->record.sequence &&
         existing->record.addresses.empty() && !record.addresses.empty())) {
      existing->record = record;
    }
    if (observed) {
      existing->AddObservedAddress(*observed,
                                   config_.max_addresses_per_contact);
    }
    existing->last_activity_ms = now_ms;
    if (source != ContactSource::kIndirect) {
      existing->online = true;
      existing->last_seen_ms = now_ms;
      if (source == ContactSource::kDirect) {
        existing->consecutive_failures = 0;
      }
    }
    return true;
  }

  Contact contact;
  contact.record = record;
  contact.last_activity_ms = now_ms;
  contact.score = source == ContactSource::kIndirect ? 0 : 1;
  if (observed) {
    contact.AddObservedAddress(*observed, config_.max_addresses_per_contact);
  }
  if (source != ContactSource::kIndirect) {
    contact.online = true;
    contact.last_seen_ms = now_ms;
  }

  size_t index = static_cast<size_t>(bucket_index);
  if (buckets_[index].size() < config_.bucket_size) {
    InsertLive(index, std::move(contact));
  } else {
    InsertReplacement(index, std::move(contact));
  }
  return true;
}

void RoutingTable::MarkSuccess(const NodeId& node_id,
                               int64_t rtt_ms,
                               int64_t now_ms) {
  Contact* contact = FindMutable(node_id);
  if (!contact) {
    return;
  }
  contact->score = std::min<int32_t>(5, contact->score + 1);
  contact->consecutive_failures = 0;
  contact->online = true;
  contact->last_seen_ms = now_ms;
  contact->last_activity_ms = now_ms;
  contact->rtt_ms = rtt_ms;

  int bucket_index = BucketIndex(self_id_, node_id);
  if (bucket_index < 0) {
    return;
  }
  size_t index = static_cast<size_t>(bucket_index);
  Bucket& replacement = replacements_[index];
  auto it = std::find_if(
      replacement.begin(), replacement.end(),
      [&](const Contact& value) { return value.record.node_id == node_id; });
  if (it == replacement.end()) {
    return;
  }
  if (buckets_[index].size() < config_.bucket_size) {
    Contact promoted = std::move(*it);
    replacement.erase(it);
    InsertLive(index, std::move(promoted));
  }
}

void RoutingTable::MarkFailure(const NodeId& node_id, int64_t now_ms) {
  Contact* contact = FindMutable(node_id);
  if (!contact) {
    return;
  }
  contact->score = std::max<int32_t>(-5, contact->score - 1);
  ++contact->consecutive_failures;
  contact->last_activity_ms = now_ms;
  if (contact->consecutive_failures >= 10) {
    contact->online = false;
  }
}

void RoutingTable::Touch(const NodeId& node_id, int64_t now_ms) {
  Contact* contact = FindMutable(node_id);
  if (!contact) {
    return;
  }
  contact->online = true;
  contact->last_seen_ms = now_ms;
  contact->last_activity_ms = now_ms;
  contact->consecutive_failures = 0;
}

const Contact* RoutingTable::Find(const NodeId& node_id) const {
  if (node_id == self_id_) {
    return nullptr;
  }
  int index = BucketIndex(self_id_, node_id);
  if (index < 0) {
    return nullptr;
  }
  size_t bucket_index = static_cast<size_t>(index);
  if (const Contact* contact = FindInBucket(buckets_[bucket_index], node_id)) {
    return contact;
  }
  return FindInBucket(replacements_[bucket_index], node_id);
}

Contact* RoutingTable::Find(const NodeId& node_id) {
  return const_cast<Contact*>(
      static_cast<const RoutingTable*>(this)->Find(node_id));
}

std::vector<Contact> RoutingTable::Closest(const NodeId& target,
                                           size_t max_count,
                                           bool online_only,
                                           int64_t now_ms) const {
  std::vector<Contact> contacts;
  contacts.reserve(size());
  for (const Bucket& bucket : buckets_) {
    for (const Contact& contact : bucket) {
      if (online_only &&
          !IsOnline(contact, now_ms, config_.online_threshold_ms)) {
        continue;
      }
      contacts.push_back(contact);
    }
  }
  std::sort(contacts.begin(), contacts.end(),
            [&](const Contact& a, const Contact& b) {
              if (IsCloser(a.record.node_id, b.record.node_id, target)) {
                return true;
              }
              if (IsCloser(b.record.node_id, a.record.node_id, target)) {
                return false;
              }
              return a.record.node_id < b.record.node_id;
            });
  if (contacts.size() > max_count) {
    contacts.resize(max_count);
  }
  return contacts;
}

std::optional<Contact> RoutingTable::NextPingCandidate(
    int64_t now_ms,
    int64_t min_age_ms) const {
  std::vector<const Contact*> contacts;
  contacts.reserve(size());
  for (const Bucket& bucket : buckets_) {
    for (const Contact& contact : bucket) {
      contacts.push_back(&contact);
    }
  }
  if (contacts.empty()) {
    return std::nullopt;
  }
  for (size_t attempt = 0; attempt < contacts.size(); ++attempt) {
    size_t index = (ping_cursor_ + attempt) % contacts.size();
    const Contact& contact = *contacts[index];
    if (now_ms - contact.last_ping_ms < min_age_ms) {
      continue;
    }
    ping_cursor_ = (index + 1) % contacts.size();
    return contact;
  }
  return std::nullopt;
}

void RoutingTable::MarkPingSent(const NodeId& node_id, int64_t now_ms) {
  Contact* contact = FindMutable(node_id);
  if (contact) {
    contact->last_ping_ms = now_ms;
  }
}

size_t RoutingTable::Expire(int64_t now_ms) {
  size_t removed = 0;
  for (size_t index = 0; index < buckets_.size(); ++index) {
    Bucket& bucket = buckets_[index];
    auto new_end = std::remove_if(
        bucket.begin(), bucket.end(), [&](const Contact& contact) {
          return now_ms - contact.last_activity_ms > config_.contact_expiry_ms;
        });
    removed += static_cast<size_t>(std::distance(new_end, bucket.end()));
    bucket.erase(new_end, bucket.end());

    Bucket& replacement = replacements_[index];
    auto replacement_end = std::remove_if(
        replacement.begin(), replacement.end(), [&](const Contact& contact) {
          return now_ms - contact.last_activity_ms > config_.contact_expiry_ms;
        });
    removed +=
        static_cast<size_t>(std::distance(replacement_end, replacement.end()));
    replacement.erase(replacement_end, replacement.end());

    while (bucket.size() < config_.bucket_size && !replacement.empty()) {
      auto best =
          std::max_element(replacement.begin(), replacement.end(),
                           [](const Contact& a, const Contact& b) {
                             if (a.score != b.score) {
                               return a.score < b.score;
                             }
                             return a.last_activity_ms < b.last_activity_ms;
                           });
      Contact promoted = std::move(*best);
      replacement.erase(best);
      InsertLive(index, std::move(promoted));
    }
  }
  return removed;
}

size_t RoutingTable::size() const {
  size_t result = 0;
  for (const Bucket& bucket : buckets_) {
    result += bucket.size();
  }
  return result;
}

size_t RoutingTable::bucket_size(size_t bucket) const {
  RTC_DCHECK_LT(bucket, buckets_.size());
  return buckets_[bucket].size();
}

size_t RoutingTable::replacement_size(size_t bucket) const {
  RTC_DCHECK_LT(bucket, replacements_.size());
  return replacements_[bucket].size();
}

void RoutingTable::Visit(
    const std::function<void(const Contact&)>& visitor) const {
  for (const Bucket& bucket : buckets_) {
    for (const Contact& contact : bucket) {
      visitor(contact);
    }
  }
}

std::vector<Contact> RoutingTable::Snapshot() const {
  std::vector<Contact> result;
  result.reserve(size());
  Visit([&](const Contact& contact) { result.push_back(contact); });
  return result;
}

void RoutingTable::SortBucket(Bucket* bucket) {
  std::sort(bucket->begin(), bucket->end(),
            [](const Contact& a, const Contact& b) {
              if (a.score != b.score) {
                return a.score > b.score;
              }
              if (a.last_activity_ms != b.last_activity_ms) {
                return a.last_activity_ms > b.last_activity_ms;
              }
              return a.record.node_id < b.record.node_id;
            });
}

bool RoutingTable::BetterReplacement(const Contact& candidate,
                                     const Contact& current) {
  if (candidate.score != current.score) {
    return candidate.score > current.score;
  }
  if (candidate.consecutive_failures != current.consecutive_failures) {
    return candidate.consecutive_failures < current.consecutive_failures;
  }
  return candidate.last_activity_ms > current.last_activity_ms;
}

Contact* RoutingTable::FindMutable(const NodeId& node_id) {
  if (node_id == self_id_) {
    return nullptr;
  }
  int index = BucketIndex(self_id_, node_id);
  if (index < 0) {
    return nullptr;
  }
  size_t bucket_index = static_cast<size_t>(index);
  if (Contact* contact = FindInBucket(&buckets_[bucket_index], node_id)) {
    return contact;
  }
  return FindInBucket(&replacements_[bucket_index], node_id);
}

const Contact* RoutingTable::FindInBucket(const Bucket& bucket,
                                          const NodeId& node_id) const {
  for (const Contact& contact : bucket) {
    if (contact.record.node_id == node_id) {
      return &contact;
    }
  }
  return nullptr;
}

Contact* RoutingTable::FindInBucket(Bucket* bucket, const NodeId& node_id) {
  for (Contact& contact : *bucket) {
    if (contact.record.node_id == node_id) {
      return &contact;
    }
  }
  return nullptr;
}

void RoutingTable::InsertLive(size_t bucket_index, Contact contact) {
  RTC_DCHECK_LT(bucket_index, buckets_.size());
  Bucket& bucket = buckets_[bucket_index];
  bucket.push_back(std::move(contact));
  if (bucket.size() > config_.bucket_size) {
    InsertReplacement(bucket_index, std::move(bucket.back()));
    bucket.pop_back();
  }
  SortBucket(&bucket);
}

void RoutingTable::InsertReplacement(size_t bucket_index, Contact contact) {
  RTC_DCHECK_LT(bucket_index, replacements_.size());
  Bucket& bucket = replacements_[bucket_index];
  if (bucket.size() < config_.replacement_cache_size) {
    bucket.push_back(std::move(contact));
    return;
  }
  auto worst = std::max_element(bucket.begin(), bucket.end(),
                                [](const Contact& a, const Contact& b) {
                                  return BetterReplacement(a, b);
                                });
  if (worst != bucket.end() && BetterReplacement(contact, *worst)) {
    *worst = std::move(contact);
  }
}

}  // namespace dht
}  // namespace webrtc
