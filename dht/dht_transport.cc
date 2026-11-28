/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "dht/dht_transport.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "dht/crypto.h"
#include "dht/wire.h"
#include "rtc_base/checks.h"
#include "rtc_base/time_utils.h"

namespace webrtc {
namespace dht {

namespace {

constexpr std::array<uint8_t, 4> kFragmentMagic = {'D', 'H', 'T', 'F'};
constexpr uint8_t kFragmentVersion = 1;
constexpr size_t kMaxTransfers = 64;

using FragmentKey = FragmentingDhtTransport::TransferKey;

}  // namespace

FragmentingDhtTransport::FragmentingDhtTransport(DhtTransport* transport,
                                                 size_t mtu,
                                                 size_t max_frame_bytes,
                                                 int64_t transfer_timeout_ms)
    : transport_(transport),
      mtu_(mtu),
      max_frame_bytes_(max_frame_bytes),
      transfer_timeout_ms_(transfer_timeout_ms) {
  if (mtu_ <= kFragmentOverhead) {
    mtu_ = kFragmentOverhead + 1;
  }
}

bool FragmentingDhtTransport::Send(const TransportAddress& destination,
                                   const NodeId& destination_id,
                                   std::span<const uint8_t> frame) {
  if (!transport_) {
    return false;
  }
  if (frame.size() <= mtu_) {
    return transport_->Send(destination, destination_id, frame);
  }
  if (frame.size() > max_frame_bytes_) {
    return false;
  }
  const size_t fragment_payload = mtu_ - kFragmentOverhead;
  const size_t count = (frame.size() + fragment_payload - 1) / fragment_payload;
  if (count > 0xffff) {
    return false;
  }
  uint32_t transfer_id = static_cast<uint32_t>(RandomU64());
  if (transfer_id == 0) {
    transfer_id = 1;
  }
  for (size_t i = 0; i < count; ++i) {
    const size_t offset = i * fragment_payload;
    const size_t size = std::min(fragment_payload, frame.size() - offset);
    ByteWriter writer(kFragmentOverhead + size);
    writer.WriteRaw(kFragmentMagic);
    writer.WriteU8(kFragmentVersion);
    writer.WriteU8(0);
    writer.WriteU32(transfer_id);
    writer.WriteU16(static_cast<uint16_t>(i));
    writer.WriteU16(static_cast<uint16_t>(count));
    writer.WriteRaw(frame.subspan(offset, size));
    if (!transport_->Send(destination, destination_id, writer.data())) {
      return false;
    }
  }
  return true;
}

std::optional<std::vector<uint8_t>> FragmentingDhtTransport::OnFrame(
    const TransportAddress& source,
    std::span<const uint8_t> frame) {
  if (frame.size() < kFragmentMagic.size() ||
      !std::equal(kFragmentMagic.begin(), kFragmentMagic.end(),
                  frame.begin())) {
    return std::vector<uint8_t>(frame.begin(), frame.end());
  }
  ByteReader reader(frame);
  std::span<const uint8_t> magic_span;
  if (!reader.ReadBytes(kFragmentMagic.size(), &magic_span) ||
      !std::equal(kFragmentMagic.begin(), kFragmentMagic.end(),
                  magic_span.begin())) {
    return std::nullopt;
  }
  uint8_t version = 0;
  uint8_t flags = 0;
  uint32_t transfer_id = 0;
  uint16_t index = 0;
  uint16_t count = 0;
  if (!reader.ReadU8(&version) || version != kFragmentVersion ||
      !reader.ReadU8(&flags) || flags != 0 || !reader.ReadU32(&transfer_id) ||
      !reader.ReadU16(&index) || !reader.ReadU16(&count) || count == 0 ||
      index >= count) {
    return std::nullopt;
  }
  std::span<const uint8_t> payload;
  if (!reader.ReadBytes(reader.remaining(), &payload) || payload.empty()) {
    return std::nullopt;
  }
  FragmentKey key{source, transfer_id};
  auto it = transfers_.find(key);
  if (it == transfers_.end()) {
    if (transfers_.size() >= kMaxTransfers) {
      EvictIfNeeded();
    }
    Transfer transfer;
    transfer.fragments.resize(count);
    transfer.started_ms = TimeMillis();
    it = transfers_.emplace(std::move(key), std::move(transfer)).first;
  }
  Transfer& transfer = it->second;
  if (transfer.fragments.size() != count ||
      !transfer.fragments[index].empty()) {
    return std::nullopt;
  }
  if (transfer.total_bytes + payload.size() > max_frame_bytes_) {
    transfers_.erase(it);
    return std::nullopt;
  }
  transfer.fragments[index].assign(payload.begin(), payload.end());
  transfer.total_bytes += payload.size();
  ++transfer.received;
  if (transfer.received != count) {
    return std::nullopt;
  }
  std::vector<uint8_t> result;
  result.reserve(transfer.total_bytes);
  for (const std::vector<uint8_t>& fragment : transfer.fragments) {
    result.insert(result.end(), fragment.begin(), fragment.end());
  }
  transfers_.erase(it);
  if (result.size() > max_frame_bytes_) {
    return std::nullopt;
  }
  return result;
}

void FragmentingDhtTransport::Expire(int64_t now_ms) {
  for (auto it = transfers_.begin(); it != transfers_.end();) {
    if (it->second.started_ms >= 0 &&
        now_ms - it->second.started_ms > transfer_timeout_ms_) {
      it = transfers_.erase(it);
    } else {
      ++it;
    }
  }
}

void FragmentingDhtTransport::EvictIfNeeded() {
  if (transfers_.size() < kMaxTransfers) {
    return;
  }
  auto oldest = std::min_element(
      transfers_.begin(), transfers_.end(), [](const auto& a, const auto& b) {
        return a.second.started_ms < b.second.started_ms;
      });
  if (oldest != transfers_.end()) {
    transfers_.erase(oldest);
  }
}

}  // namespace dht
}  // namespace webrtc
