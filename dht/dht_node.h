/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef DHT_DHT_NODE_H_
#define DHT_DHT_NODE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "api/task_queue/task_queue_base.h"
#include "dht/dht_transport.h"
#include "dht/dht_types.h"
#include "dht/routing_table.h"
#include "rtc_base/system/rtc_export.h"

namespace webrtc {
namespace dht {

// A transport independent Kademlia DHT with WebRTC friendly messaging.
//
// Threading: DhtNode is not thread safe. Every public method must be called on
// the task queue passed to the constructor. All callbacks are invoked on that
// same task queue. The object must be destroyed on that queue, after Stop().
//
// The application owns DhtTransport and keeps it alive for the lifetime of
// DhtNode. Incoming frames should be passed to OnTransportFrame().
class RTC_EXPORT DhtNode {
 public:
  DhtNode(TaskQueueBase* task_queue, DhtConfig config);
  ~DhtNode();

  DhtNode(const DhtNode&) = delete;
  DhtNode& operator=(const DhtNode&) = delete;

  // Starts timers and sends HELLO to bootstrap addresses. Can be restarted
  // after Stop().
  Result Start();
  void Stop();
  bool started() const;

  const NodeId& node_id() const;
  const std::string& login() const;
  const NodeRecord& local_record() const;
  const DhtConfig& config() const;

  // The transport can be set before or after Start(). Passing nullptr disables
  // outgoing traffic.
  void SetTransport(DhtTransport* transport);

  // Replaces the advertised addresses and re-signs the local record.
  void SetLocalAddresses(std::vector<TransportAddress> addresses);

  // Adds an address used at startup. If started, a HELLO is sent immediately.
  void AddBootstrapAddress(TransportAddress address);

  // Adds a verified peer record, for example after WebRTC signaling. Returns
  // false when the record is invalid or belongs to this node.
  bool AddContact(const NodeRecord& record);

  // Must be called for every received transport frame. `source` is the address
  // on which the frame was received and is used as the reflected address.
  void OnTransportFrame(const TransportAddress& source,
                        std::span<const uint8_t> frame);

  // Registers this node: merges any remotely stored copy of its UserData,
  // replicates the merged record, announces the configured swarm link and
  // optionally fetches offline messages.
  void Register(ResultCallback callback = nullptr);

  // Stores `key` -> `value` in this node's UserData and replicates it to the
  // closest nodes.
  void StoreData(std::string key,
                 std::vector<uint8_t> value,
                 ResultCallback callback = nullptr);

  // Loads a value stored by `login`.
  void LoadData(std::string login, std::string key, DataCallback callback);

  // Finds the target node and returns the closest known contacts, with the
  // target first when it was found.
  void FindNode(std::string login, NodesCallback callback);
  void FindNodeById(NodeId target, NodesCallback callback);
  void FindEndpoints(std::string login, EndpointsCallback callback);
  void FindEndpointsById(NodeId target, EndpointsCallback callback);
  // Resolves FIND_LINKS results to network addresses.
  void FindLinkedEndpoints(LinkKey link_key, EndpointsCallback callback);
  void FindUserData(std::string login, UserDataCallback callback);

  // Sends an end-to-end encrypted message. If the target is not reachable
  // directly the message is relayed through up to relay_fanout nodes.
  // `relayed` is true when the message was accepted by a relay.
  void SendMessage(std::string target_login,
                   std::vector<uint8_t> payload,
                   DeliveryCallback callback = nullptr);

  // Sends an encrypted message to every online contact. This is a convenience
  // wrapper around SendMessage and is not a separate wire message.
  void SendBroadcast(std::vector<uint8_t> payload,
                     ResultCallback callback = nullptr);

  // Encrypts a message for an offline target, stores it in this node's
  // replicated UserData and announces a link from the target's id to this
  // node. The target can retrieve it with FetchOfflineMessages().
  void StoreOfflineMessage(std::string target_login,
                           std::vector<uint8_t> payload,
                           DeliveryCallback callback = nullptr);

  // Retrieves mailbox messages addressed to this node and invokes the message
  // callback.
  void FetchOfflineMessages(ResultCallback callback = nullptr);

  // Announces that this node possesses `link_key`. `file_descriptor` is
  // opaque application data (for example a serialized file description).
  void AnnounceLink(LinkKey link_key,
                    std::optional<std::vector<uint8_t>> file_descriptor,
                    ResultCallback callback = nullptr);
  void FindLinks(LinkKey link_key, LinksCallback callback);

  // Sends a PING to a known node. Used mainly for diagnostics.
  void Ping(std::string login, ResultCallback callback = nullptr);

  // Events.
  void SetMessageCallback(MessageCallback callback);
  void SetNodeAddedCallback(NodeCallback callback);
  void SetReflectedAddressCallback(
      std::function<void(const TransportAddress&)> callback);
  void SetFileDescriptorCallback(
      std::function<void(LinkKey, const std::vector<uint8_t>&)> callback);

  DhtStats GetStats() const;
  std::vector<NodeRecord> GetContacts() const;
  const UserData& local_user_data() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace dht
}  // namespace webrtc

#endif  // DHT_DHT_NODE_H_
