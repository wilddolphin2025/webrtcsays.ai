/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef DHT_DHT_TRANSPORT_H_
#define DHT_DHT_TRANSPORT_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "dht/dht_types.h"
#include "rtc_base/system/rtc_export.h"

namespace webrtc {
namespace dht {

// Transport abstraction used by DhtNode.
//
// The DHT core is deliberately unaware of ICE, SCTP, UDP sockets, BLE Mesh,
// and signaling. The application maps TransportAddress values to real
// transports:
//
//   * UDP: AddressKind::kUdpIpv4 / kUdpIpv6, send one datagram per frame.
//   * WebRTC: AddressKind::kDataChannel, where bytes contain an application
//     selected route id (for example a peer connection identifier). Send one
//     binary DataChannel message per frame.
//   * Bluetooth Mesh: AddressKind::kBleMesh, where bytes contain the network
//     id and the mesh unicast address. Send one access-layer message to the
//     vendor model. See PROTOCOL.md, "BLE Mesh binding".
//
// Incoming bytes must be delivered to DhtNode::OnTransportFrame together with
// the TransportAddress that identifies the sender on that transport. The
// address is used for reflection and for replying.
class RTC_EXPORT DhtTransport {
 public:
  virtual ~DhtTransport() = default;

  // Sends one complete DHT frame. Returns false if no route to `destination`
  // exists right now. A return value of true only means the frame was handed
  // to the transport; DHT request timing is handled by DhtNode.
  virtual bool Send(const TransportAddress& destination,
                    const NodeId& destination_id,
                    std::span<const uint8_t> frame) = 0;
};

// Convenience adapter for applications that do not want to subclass.
class RTC_EXPORT FunctionalDhtTransport final : public DhtTransport {
 public:
  using SendFunction = std::function<bool(const TransportAddress& destination,
                                          const NodeId& destination_id,
                                          std::span<const uint8_t> frame)>;

  explicit FunctionalDhtTransport(SendFunction send) : send_(std::move(send)) {}

  bool Send(const TransportAddress& destination,
            const NodeId& destination_id,
            std::span<const uint8_t> frame) override {
    return send_ && send_(destination, destination_id, frame);
  }

 private:
  SendFunction send_;
};

// Convenience Bluetooth Mesh bearer adapter. The application supplies a
// function that writes one access-layer message to its vendor model. Incoming
// access messages should be delivered to DhtNode::OnTransportFrame with
// TransportAddress::BleMesh(network_id, source_unicast).
class RTC_EXPORT BleMeshDhtTransport final : public DhtTransport {
 public:
  using SendFunction = std::function<bool(uint16_t network_id,
                                          uint16_t unicast,
                                          std::span<const uint8_t> frame)>;

  explicit BleMeshDhtTransport(SendFunction send) : send_(std::move(send)) {}

  bool Send(const TransportAddress& destination,
            const NodeId& /*destination_id*/,
            std::span<const uint8_t> frame) override {
    if (destination.kind != AddressKind::kBleMesh ||
        destination.bytes.size() != 4 || !send_) {
      return false;
    }
    uint16_t network_id =
        static_cast<uint16_t>(destination.bytes[0] << 8 | destination.bytes[1]);
    uint16_t unicast =
        static_cast<uint16_t>(destination.bytes[2] << 8 | destination.bytes[3]);
    return send_(network_id, unicast, frame);
  }

 private:
  SendFunction send_;
};

// Dispatches DHT frames to one of several transports based on the address
// kind. This is how a gateway bridges, for example, WebRTC data channels and
// Bluetooth Mesh.
class RTC_EXPORT CompositeDhtTransport final : public DhtTransport {
 public:
  CompositeDhtTransport() = default;

  void SetTransport(AddressKind kind, DhtTransport* transport) {
    transports_[kind] = transport;
  }

  DhtTransport* GetTransport(AddressKind kind) const {
    auto it = transports_.find(kind);
    return it == transports_.end() ? nullptr : it->second;
  }

  bool Send(const TransportAddress& destination,
            const NodeId& destination_id,
            std::span<const uint8_t> frame) override {
    auto it = transports_.find(destination.kind);
    return it != transports_.end() && it->second &&
           it->second->Send(destination, destination_id, frame);
  }

 private:
  std::map<AddressKind, DhtTransport*> transports_;
};

// Fragmentation shim for transports with a small maximum payload, notably
// Bluetooth Mesh. It sits between DhtNode and a real transport:
//
//   outgoing: DhtNode -> FragmentingDhtTransport::Send -> mesh transport
//   incoming: mesh transport -> FragmentingDhtTransport::OnFrame
//             -> DhtNode::OnTransportFrame
//
// Non-fragmented frames (including every normal DHT2 frame) pass through
// unchanged. Fragment frames use a private "DHTF" envelope and never reach
// DhtNode.
class RTC_EXPORT FragmentingDhtTransport final : public DhtTransport {
 public:
  static constexpr size_t kFragmentOverhead = 14;
  static constexpr size_t kDefaultMaxFrameBytes = 1024 * 1024;
  static constexpr int64_t kDefaultTransferTimeoutMs = 30000;

  // `mtu` is the maximum application payload accepted by the underlying
  // transport, including the fragment header for fragmented frames.
  FragmentingDhtTransport(
      DhtTransport* transport,
      size_t mtu,
      size_t max_frame_bytes = kDefaultMaxFrameBytes,
      int64_t transfer_timeout_ms = kDefaultTransferTimeoutMs);
  ~FragmentingDhtTransport() override = default;

  bool Send(const TransportAddress& destination,
            const NodeId& destination_id,
            std::span<const uint8_t> frame) override;

  // Returns a complete DHT frame, or nullopt while more fragments are needed.
  // Must be called on the DHT thread.
  std::optional<std::vector<uint8_t>> OnFrame(const TransportAddress& source,
                                              std::span<const uint8_t> frame);

  // Drops incomplete transfers. Call periodically from the DHT task queue.
  void Expire(int64_t now_ms);

  struct TransferKey {
    TransportAddress source;
    uint32_t transfer_id = 0;
    friend bool operator<(const TransferKey& a, const TransferKey& b) {
      if (a.source != b.source) {
        return a.source < b.source;
      }
      return a.transfer_id < b.transfer_id;
    }
  };

 private:
  struct Transfer {
    std::vector<std::vector<uint8_t>> fragments;
    size_t received = 0;
    size_t total_bytes = 0;
    int64_t started_ms = 0;
  };

  void EvictIfNeeded();

  DhtTransport* transport_;
  size_t mtu_;
  size_t max_frame_bytes_;
  int64_t transfer_timeout_ms_;
  std::map<TransferKey, Transfer> transfers_;
};

}  // namespace dht
}  // namespace webrtc

#endif  // DHT_DHT_TRANSPORT_H_
