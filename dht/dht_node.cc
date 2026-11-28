/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "dht/dht_node.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "api/task_queue/pending_task_safety_flag.h"
#include "dht/crypto.h"
#include "dht/node_id.h"
#include "dht/protocol.h"
#include "dht/wire.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/time_utils.h"

namespace webrtc {
namespace dht {
namespace {

constexpr size_t kMaxSeenDeliveries = 2048;
constexpr size_t kMaxSeenMessages = 2048;
constexpr size_t kMaxFetchedSenders = 20;
constexpr size_t kMaxDeliveryAddresses = 3;

int64_t SaturatingAdd(int64_t a, int64_t b) {
  if (b > 0 && a > INT64_MAX - b) {
    return INT64_MAX;
  }
  if (b < 0 && a < INT64_MIN - b) {
    return INT64_MIN;
  }
  return a + b;
}

Status StatusFromResponse(ResponseStatus status) {
  switch (status) {
    case ResponseStatus::kOk:
    case ResponseStatus::kForwarded:
      return Status::kOk;
    case ResponseStatus::kNotFound:
      return Status::kNotFound;
    case ResponseStatus::kInvalidRequest:
      return Status::kInvalidArgument;
    case ResponseStatus::kForbidden:
      return Status::kRejected;
    case ResponseStatus::kLimitExceeded:
      return Status::kTooLarge;
    case ResponseStatus::kInternalError:
      return Status::kInternalError;
  }
  return Status::kInternalError;
}

template <typename Container, typename T>
void RemoveValue(Container* values, const T& value) {
  values->erase(std::remove(values->begin(), values->end(), value),
                values->end());
}

bool HasLogin(const std::string& login) {
  return !login.empty() && login.size() <= kMaxLoginBytes;
}

}  // namespace

class DhtNode::Impl {
 public:
  Impl(TaskQueueBase* task_queue, DhtConfig config)
      : queue_(task_queue), config_(std::move(config)) {
    RTC_DCHECK(queue_);
    ClampConfig();
    if (!HasLogin(config_.login)) {
      init_error_ = "login must be 1..255 bytes";
      init_status_ = Status::kInvalidArgument;
      return;
    }
    std::optional<Identity> identity;
    if (config_.identity_seed.empty()) {
      identity = Identity::Generate(config_.login);
    } else {
      identity = Identity::Create(config_.login, config_.identity_seed);
    }
    if (!identity) {
      init_error_ = "failed to create identity";
      init_status_ = Status::kCryptoError;
      return;
    }
    identity_ = std::move(*identity);
    routing_.emplace(identity_->node_id(), config_.routing);
    next_transaction_id_ = RandomU64();
    if (next_transaction_id_ == 0) {
      next_transaction_id_ = 1;
    }
    if (!BuildLocalRecord()) {
      init_error_ = "failed to sign local record";
      init_status_ = Status::kInternalError;
    }
  }

  ~Impl() = default;

  Result Start() {
    RTC_DCHECK(queue_->IsCurrent());
    if (!identity_ || !routing_) {
      return Result::Error(init_status_, init_error_);
    }
    if (started_) {
      return Result::Ok();
    }
    started_ = true;
    register_in_progress_ = false;
    auto_register_pending_ = config_.auto_register;
    safety_.reset();
    if (!BuildLocalRecord()) {
      started_ = false;
      return Result::Error(Status::kInternalError, "signing failed");
    }
    for (const TransportAddress& address : config_.bootstrap_addresses) {
      SendHello(address, NodeId{});
    }
    SchedulePing();
    ScheduleRefresh();
    ScheduleExpire();
    if (config_.bootstrap_addresses.empty() && config_.auto_register) {
      auto_register_pending_ = false;
      Register(nullptr);
    }
    return Result::Ok();
  }

  void Stop() {
    RTC_DCHECK(queue_->IsCurrent());
    started_ = false;
    safety_.reset();
    pending_.clear();
    for (auto& lookup : active_lookups_) {
      lookup->cancelled = true;
    }
    active_lookups_.clear();
    register_in_progress_ = false;
    refresh_in_progress_ = false;
    auto_register_pending_ = false;
  }

  bool started() const { return started_; }

  const NodeId& node_id() const {
    return identity_ ? identity_->node_id() : zero_id_;
  }
  const std::string& login() const { return config_.login; }
  const NodeRecord& local_record() const { return local_record_; }
  const DhtConfig& config() const { return config_; }
  const UserData& local_user_data() const { return self_data_; }

  void SetTransport(DhtTransport* transport) { transport_ = transport; }

  void SetLocalAddresses(std::vector<TransportAddress> addresses) {
    config_.local_addresses = std::move(addresses);
    NormalizeAddresses(&config_.local_addresses);
    if (identity_) {
      BuildLocalRecord();
    }
  }

  void AddBootstrapAddress(TransportAddress address) {
    NormalizeAddresses(&config_.bootstrap_addresses);
    if (std::find(config_.bootstrap_addresses.begin(),
                  config_.bootstrap_addresses.end(),
                  address) == config_.bootstrap_addresses.end()) {
      config_.bootstrap_addresses.push_back(address);
    }
    if (started_) {
      SendHello(address, NodeId{});
    }
  }

  bool AddContact(const NodeRecord& record) {
    if (!AddContactRecord(record, ContactSource::kDirect, std::nullopt)) {
      return false;
    }
    if (started_) {
      std::vector<TransportAddress> addresses = ReachableAddressesFor(record);
      if (!addresses.empty()) {
        SendHello(addresses.front(), record.node_id);
      }
    }
    return true;
  }

  void OnTransportFrame(const TransportAddress& source,
                        std::span<const uint8_t> frame) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_ || frame.size() > config_.max_frame_bytes) {
      return;
    }
    stats_.bytes_received += frame.size();
    if (frame.size() < kProtocolMagic.size() + 2) {
      return;
    }
    if (!std::equal(kProtocolMagic.begin(), kProtocolMagic.end(),
                    frame.begin()) ||
        frame[kProtocolMagic.size()] != kProtocolVersion) {
      RTC_LOG(LS_VERBOSE) << "[DHT] dropping frame with bad header";
      return;
    }
    uint8_t type = frame[kProtocolMagic.size() + 1];
    if (type == static_cast<uint8_t>(FrameType::kRequest)) {
      RequestMessage request;
      FrameHeader header;
      std::string error;
      if (!DecodeRequest(frame, &request, &header, &error)) {
        RTC_LOG(LS_VERBOSE) << "[DHT] bad request: " << error;
        return;
      }
      HandleRequest(source, header, std::move(request));
    } else if (type == static_cast<uint8_t>(FrameType::kResponse)) {
      ResponseMessage response;
      FrameHeader header;
      std::string error;
      if (!DecodeResponse(frame, &response, &header, &error)) {
        RTC_LOG(LS_VERBOSE) << "[DHT] bad response: " << error;
        return;
      }
      HandleResponse(source, header, std::move(response));
    }
  }

  void Register(ResultCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      Complete(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    if (register_in_progress_) {
      Complete(std::move(callback), Result::Error(Status::kBusy));
      return;
    }
    register_in_progress_ = true;
    StartLookup(
        Method::kFindUserData, identity_->node_id(), LinkKey{},
        [](const ResponseMessage&) {},
        [this,
         callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          if (outcome.best_user_data) {
            MergeUserData(*outcome.best_user_data);
          }
          TouchSelfData();
          ReplicateUserData(
              identity_->node_id(), self_data_,
              [this, callback =
                         std::move(callback)](Result replicate_result) mutable {
                auto finish = [this, callback = std::move(callback),
                               replicate_result](
                                  Result announce_result) mutable {
                  Result result = replicate_result;
                  if (!announce_result.ok() && replicate_result.ok()) {
                    result = announce_result;
                  }
                  register_in_progress_ = false;
                  if (config_.auto_fetch_offline) {
                    FetchOfflineMessages([callback = std::move(callback),
                                          result](const Result& fetch_result) {
                      if (!callback) {
                        return;
                      }
                      if (result.ok()) {
                        callback(fetch_result);
                      } else {
                        callback(result);
                      }
                    });
                  } else {
                    Complete(std::move(callback), result);
                  }
                };
                if (!config_.swarm_name.empty()) {
                  AnnounceLinkInternal(LinkKeyFromString(config_.swarm_name),
                                       std::nullopt, std::move(finish));
                } else {
                  finish(Result::Ok());
                }
              });
        });
  }

  void StoreData(std::string key,
                 std::vector<uint8_t> value,
                 ResultCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      Complete(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    if (key.empty() || key.size() > kMaxStoreKeyBytes) {
      Complete(std::move(callback), Result::Error(Status::kInvalidArgument));
      return;
    }
    if (value.size() > config_.max_data_value_bytes) {
      Complete(std::move(callback), Result::Error(Status::kTooLarge));
      return;
    }
    auto it = self_data_.data.find(key);
    if (it == self_data_.data.end() &&
        self_data_.data.size() >= config_.max_data_entries) {
      Complete(std::move(callback), Result::Error(Status::kTooLarge));
      return;
    }
    self_data_.data[std::move(key)] = std::move(value);
    TouchSelfData();
    ReplicateUserData(identity_->node_id(), self_data_, std::move(callback));
  }

  void LoadData(std::string login, std::string key, DataCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      CompleteData(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    if (!HasLogin(login) || key.empty() || key.size() > kMaxStoreKeyBytes) {
      CompleteData(std::move(callback),
                   Result::Error(Status::kInvalidArgument));
      return;
    }
    NodeId target = NodeIdFromLogin(login);
    if (target == identity_->node_id()) {
      auto it = self_data_.data.find(key);
      if (it == self_data_.data.end()) {
        CompleteData(std::move(callback), Result::Error(Status::kNotFound));
      } else {
        CompleteData(std::move(callback), Result::Ok(), it->second);
      }
      return;
    }
    LookupUserData(
        target, [this, key = std::move(key), callback = std::move(callback)](
                    Result result, const UserData* data,
                    const NodeRecord* /*owner*/) mutable {
          if (!result.ok() || !data) {
            CompleteData(std::move(callback), result);
            return;
          }
          auto it = data->data.find(key);
          if (it == data->data.end()) {
            CompleteData(std::move(callback), Result::Error(Status::kNotFound));
            return;
          }
          CompleteData(std::move(callback), Result::Ok(), it->second);
        });
  }

  void FindNode(std::string login, NodesCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!HasLogin(login)) {
      CompleteNodes(std::move(callback),
                    Result::Error(Status::kInvalidArgument));
      return;
    }
    FindNodeById(NodeIdFromLogin(login), std::move(callback));
  }

  void FindNodeById(const NodeId& target, NodesCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      CompleteNodes(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    if (target == identity_->node_id()) {
      CompleteNodes(std::move(callback), Result::Ok(), {local_record_});
      return;
    }
    StartLookup(
        Method::kFindNode, target, LinkKey{}, [](const ResponseMessage&) {},
        [this,
         callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          std::vector<NodeRecord> nodes;
          if (outcome.found_target) {
            nodes.push_back(*outcome.found_target);
          }
          for (const Contact& contact : outcome.closest) {
            if (nodes.size() >= config_.max_nodes_per_response) {
              break;
            }
            if (std::find(nodes.begin(), nodes.end(), contact.record) ==
                nodes.end()) {
              nodes.push_back(contact.record);
            }
          }
          Result result =
              nodes.empty() ? Result::Error(Status::kNoPeers) : Result::Ok();
          CompleteNodes(std::move(callback), result, std::move(nodes));
        });
  }

  void FindEndpoints(std::string login, EndpointsCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!HasLogin(login)) {
      CompleteEndpoints(std::move(callback),
                        Result::Error(Status::kInvalidArgument));
      return;
    }
    FindEndpointsById(NodeIdFromLogin(login), std::move(callback));
  }

  void FindEndpointsById(const NodeId& target, EndpointsCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      CompleteEndpoints(std::move(callback),
                        Result::Error(Status::kNotStarted));
      return;
    }
    if (target == identity_->node_id()) {
      CompleteEndpoints(std::move(callback), Result::Ok(),
                        config_.local_addresses);
      return;
    }
    if (const Contact* contact = routing_->Find(target)) {
      CompleteEndpoints(std::move(callback), Result::Ok(),
                        contact->ReachableAddresses(8));
      return;
    }
    StartLookup(
        Method::kFindNode, target, LinkKey{}, [](const ResponseMessage&) {},
        [this,
         callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          if (outcome.found_target) {
            CompleteEndpoints(std::move(callback), Result::Ok(),
                              outcome.found_target->addresses);
            return;
          }
          CompleteEndpoints(std::move(callback),
                            Result::Error(Status::kNotFound));
        });
  }

  void FindLinkedEndpoints(LinkKey link_key, EndpointsCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      CompleteEndpoints(std::move(callback),
                        Result::Error(Status::kNotStarted));
      return;
    }
    FindLinks(link_key, [this, callback = std::move(callback)](
                            Result result, std::vector<NodeId> links) mutable {
      if (!result.ok()) {
        CompleteEndpoints(std::move(callback), result);
        return;
      }
      auto state = std::make_shared<LinkedEndpointsState>();
      state->links = std::move(links);
      state->callback = std::move(callback);
      ContinueLinkedEndpoints(std::move(state));
    });
  }

  struct LinkedEndpointsState {
    std::vector<NodeId> links;
    size_t index = 0;
    std::vector<TransportAddress> addresses;
    EndpointsCallback callback;
  };

  void ContinueLinkedEndpoints(std::shared_ptr<LinkedEndpointsState> state) {
    if (state->index >= state->links.size()) {
      CompleteEndpoints(std::move(state->callback), Result::Ok(),
                        std::move(state->addresses));
      return;
    }
    NodeId target = state->links[state->index++];
    FindEndpointsById(target, [this, state = std::move(state)](
                                  const Result& result,
                                  std::vector<TransportAddress> addresses) {
      if (result.ok()) {
        for (const TransportAddress& address : addresses) {
          if (std::find(state->addresses.begin(), state->addresses.end(),
                        address) == state->addresses.end()) {
            state->addresses.push_back(address);
          }
        }
      }
      ContinueLinkedEndpoints(std::move(state));
    });
  }

  void FindUserData(std::string login, UserDataCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      CompleteUserData(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    if (!HasLogin(login)) {
      CompleteUserData(std::move(callback),
                       Result::Error(Status::kInvalidArgument));
      return;
    }
    NodeId target = NodeIdFromLogin(login);
    if (target == identity_->node_id()) {
      CompleteUserData(std::move(callback), Result::Ok(), self_data_);
      return;
    }
    LookupUserData(target, [this, callback = std::move(callback)](
                               Result result, const UserData* data,
                               const NodeRecord* /*owner*/) mutable {
      if (!result.ok() || !data) {
        CompleteUserData(std::move(callback), result);
        return;
      }
      CompleteUserData(std::move(callback), Result::Ok(), *data);
    });
  }

  void SendMessage(std::string target_login,
                   std::vector<uint8_t> payload,
                   DeliveryCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      CompleteDelivery(std::move(callback), Result::Error(Status::kNotStarted),
                       false);
      return;
    }
    if (!HasLogin(target_login) ||
        payload.size() > config_.max_data_value_bytes) {
      CompleteDelivery(
          std::move(callback),
          Result::Error(payload.size() > config_.max_data_value_bytes
                            ? Status::kTooLarge
                            : Status::kInvalidArgument),
          false);
      return;
    }
    NodeId target = NodeIdFromLogin(target_login);
    if (target == identity_->node_id()) {
      if (message_callback_) {
        message_callback_(config_.login, payload);
      }
      CompleteDelivery(std::move(callback), Result::Ok(), false);
      return;
    }
    const Contact* local = routing_->Find(target);
    if (local) {
      DeliverToRecord(local->record, std::move(payload), std::move(callback));
      return;
    }
    StartLookup(
        Method::kFindNode, target, LinkKey{}, [](const ResponseMessage&) {},
        [this, payload = std::move(payload),
         callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          if (!outcome.found_target) {
            CompleteDelivery(std::move(callback),
                             Result::Error(Status::kNotFound), false);
            return;
          }
          DeliverToRecord(*outcome.found_target, std::move(payload),
                          std::move(callback));
        });
  }

  void SendBroadcast(std::vector<uint8_t> payload, ResultCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      Complete(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    if (payload.size() > config_.max_data_value_bytes) {
      Complete(std::move(callback), Result::Error(Status::kTooLarge));
      return;
    }
    std::vector<Contact> contacts =
        routing_->Closest(identity_->node_id(), 64, true, Now());
    if (contacts.empty()) {
      Complete(std::move(callback), Result::Error(Status::kNoPeers));
      return;
    }
    struct BroadcastState {
      size_t remaining = 0;
      size_t successes = 0;
      Result last_error = Result::Error(Status::kTimeout);
      ResultCallback callback;
    };
    auto state = std::make_shared<BroadcastState>();
    state->remaining = contacts.size();
    state->callback = std::move(callback);
    for (const Contact& contact : contacts) {
      DeliverToRecord(
          contact.record, payload,
          [this, state](const Result& result, bool /*relayed*/) {
            if (result.ok()) {
              ++state->successes;
            } else {
              state->last_error = result;
            }
            if (state->remaining > 0) {
              --state->remaining;
            }
            if (state->remaining == 0) {
              Complete(std::move(state->callback),
                       state->successes > 0 ? Result::Ok() : state->last_error);
            }
          });
    }
  }

  void StoreOfflineMessage(std::string target_login,
                           std::vector<uint8_t> payload,
                           DeliveryCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      CompleteDelivery(std::move(callback), Result::Error(Status::kNotStarted),
                       false);
      return;
    }
    if (!HasLogin(target_login) ||
        payload.size() > config_.max_data_value_bytes) {
      CompleteDelivery(
          std::move(callback),
          Result::Error(payload.size() > config_.max_data_value_bytes
                            ? Status::kTooLarge
                            : Status::kInvalidArgument),
          false);
      return;
    }
    NodeId target = NodeIdFromLogin(target_login);
    if (target == identity_->node_id()) {
      if (message_callback_) {
        message_callback_(config_.login, payload);
      }
      CompleteDelivery(std::move(callback), Result::Ok(), false);
      return;
    }
    ResolveRecord(target, [this, target, payload = std::move(payload),
                           callback = std::move(callback)](
                              std::optional<NodeRecord> record,
                              std::vector<Contact> /*closest*/) mutable {
      if (!record) {
        CompleteDelivery(std::move(callback), Result::Error(Status::kNotFound),
                         false);
        return;
      }
      std::vector<uint8_t> ciphertext;
      if (!identity_->EncryptFor(record->encryption_public_key, payload,
                                 &ciphertext)) {
        CompleteDelivery(std::move(callback),
                         Result::Error(Status::kCryptoError), false);
        return;
      }
      MailboxMessage message;
      message.id = RandomMessageId();
      message.target = target;
      message.created_at_ms = Now();
      message.ciphertext = std::move(ciphertext);
      AddMailboxMessage(std::move(message));
      TouchSelfData();
      ReplicateUserData(
          identity_->node_id(), self_data_,
          [this, target,
           callback = std::move(callback)](Result replicate_result) mutable {
            AnnounceLinkInternal(
                target, std::nullopt,
                [this, callback = std::move(callback),
                 replicate_result](Result announce_result) mutable {
                  Result result = replicate_result;
                  if (!announce_result.ok() && replicate_result.ok()) {
                    result = announce_result;
                  }
                  CompleteDelivery(std::move(callback), result, false);
                });
          });
    });
  }

  void FetchOfflineMessages(ResultCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      Complete(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    StartLookup(
        Method::kFindLinks, identity_->node_id(), identity_->node_id(),
        [](const ResponseMessage&) {},
        [this,
         callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          auto state = std::make_shared<FetchState>();
          state->senders = outcome.links;
          for (const NodeId& local : LocalLinks(identity_->node_id())) {
            if (std::find(state->senders.begin(), state->senders.end(),
                          local) == state->senders.end()) {
              state->senders.push_back(local);
            }
          }
          RemoveValue(&state->senders, identity_->node_id());
          if (state->senders.size() > kMaxFetchedSenders) {
            state->senders.resize(kMaxFetchedSenders);
          }
          FetchNextSender(std::move(state), std::move(callback));
        });
  }

  void AnnounceLink(LinkKey link_key,
                    std::optional<std::vector<uint8_t>> file_descriptor,
                    ResultCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      Complete(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    if (file_descriptor &&
        file_descriptor->size() > config_.max_data_value_bytes) {
      Complete(std::move(callback), Result::Error(Status::kTooLarge));
      return;
    }
    AnnounceLinkInternal(link_key, std::move(file_descriptor),
                         std::move(callback));
  }

  void FindLinks(LinkKey link_key, LinksCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      CompleteLinks(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    std::vector<NodeId> initial = LocalLinks(link_key);
    StartLookup(
        Method::kFindLinks, link_key, link_key, [](const ResponseMessage&) {},
        [this, initial = std::move(initial),
         callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          std::vector<NodeId> links = std::move(initial);
          for (const NodeId& link : outcome.links) {
            if (std::find(links.begin(), links.end(), link) == links.end()) {
              links.push_back(link);
            }
          }
          CompleteLinks(std::move(callback), Result::Ok(), std::move(links));
        });
  }

  void Ping(std::string login, ResultCallback callback) {
    RTC_DCHECK(queue_->IsCurrent());
    if (!started_) {
      Complete(std::move(callback), Result::Error(Status::kNotStarted));
      return;
    }
    if (!HasLogin(login)) {
      Complete(std::move(callback), Result::Error(Status::kInvalidArgument));
      return;
    }
    NodeId target = NodeIdFromLogin(login);
    if (target == identity_->node_id()) {
      Complete(std::move(callback), Result::Ok());
      return;
    }
    ResolveRecord(target, [this, target, callback = std::move(callback)](
                              std::optional<NodeRecord> record,
                              std::vector<Contact> /*closest*/) mutable {
      if (!record) {
        Complete(std::move(callback), Result::Error(Status::kNotFound));
        return;
      }
      std::vector<TransportAddress> addresses = ReachableAddressesFor(*record);
      if (addresses.empty()) {
        Complete(std::move(callback), Result::Error(Status::kNoPeers));
        return;
      }
      SendPayload(addresses.front(), target, PingRequest{RandomU64()},
                  [this, callback = std::move(callback)](
                      std::optional<ResponseMessage> response) mutable {
                    if (!response) {
                      Complete(std::move(callback),
                               Result::Error(Status::kTimeout));
                      return;
                    }
                    Result result;
                    result.status = StatusFromResponse(response->status);
                    if (!result.ok()) {
                      result.message = response->error;
                    }
                    Complete(std::move(callback), result);
                  });
    });
  }

  void SetMessageCallback(MessageCallback callback) {
    message_callback_ = std::move(callback);
  }
  void SetNodeAddedCallback(NodeCallback callback) {
    node_added_callback_ = std::move(callback);
  }
  void SetReflectedAddressCallback(
      std::function<void(const TransportAddress&)> callback) {
    reflected_callback_ = std::move(callback);
  }
  void SetFileDescriptorCallback(
      std::function<void(LinkKey, const std::vector<uint8_t>&)> callback) {
    file_descriptor_callback_ = std::move(callback);
  }

  DhtStats GetStats() const {
    DhtStats stats = stats_;
    stats.routing_table_size = routing_ ? routing_->size() : 0;
    stats.cached_user_data = user_cache_.size();
    stats.cached_link_keys = links_.size();
    return stats;
  }

  std::vector<NodeRecord> GetContacts() const {
    std::vector<NodeRecord> result;
    if (!routing_) {
      return result;
    }
    for (const Contact& contact : routing_->Snapshot()) {
      result.push_back(contact.record);
    }
    return result;
  }

 private:
  struct PendingRequest {
    NodeId peer;
    TransportAddress destination;
    int64_t started_ms = 0;
    std::function<void(std::optional<ResponseMessage>)> callback;
  };

  struct LookupCandidate {
    Contact contact;
    bool queried = false;
    bool responded = false;
    bool failed = false;
  };

  struct LookupOutcome {
    std::vector<Contact> closest;
    std::optional<NodeRecord> found_target;
    std::optional<UserData> best_user_data;
    std::optional<NodeRecord> best_owner;
    std::vector<NodeId> links;
    LookupStats stats;
    bool any_response = false;
  };

  struct LookupOperation {
    Method method = Method::kFindNode;
    NodeId target{};
    LinkKey link_key{};
    std::vector<LookupCandidate> candidates;
    std::set<NodeId> seen;
    size_t in_flight = 0;
    size_t requests = 0;
    int64_t started_ms = 0;
    bool finished = false;
    bool cancelled = false;
    LookupOutcome outcome;
    std::function<void(const ResponseMessage&)> progress;
    std::function<void(LookupOutcome&&)> done;
  };

  struct CachedUserData {
    UserData data;
    std::optional<NodeRecord> owner;
    int64_t stored_ms = 0;
    int64_t last_access_ms = 0;
  };

  struct LinkEntry {
    std::deque<NodeId> nodes;
    int64_t updated_ms = 0;
  };

  struct FetchState {
    std::vector<NodeId> senders;
    size_t index = 0;
  };

  using ResponseCallback = std::function<void(std::optional<ResponseMessage>)>;

  void ClampConfig() {
    config_.max_frame_bytes = std::min(config_.max_frame_bytes, kMaxFrameBytes);
    config_.max_addresses_per_record =
        std::min(config_.max_addresses_per_record, kMaxAddressesPerRecord);
    config_.max_data_entries =
        std::min(config_.max_data_entries, kMaxDataEntries);
    config_.max_data_value_bytes =
        std::min(config_.max_data_value_bytes, kMaxDataValueBytes);
    config_.max_user_data_messages =
        std::min(config_.max_user_data_messages, kMaxMessagesPerUserData);
    config_.max_nodes_per_response =
        std::min(config_.max_nodes_per_response, kMaxRecordsPerResponse);
    if (config_.max_nodes_per_response == 0) {
      config_.max_nodes_per_response = 1;
    }
    if (config_.lookup.k == 0) {
      config_.lookup.k = 1;
    }
    if (config_.lookup.alpha == 0) {
      config_.lookup.alpha = 1;
    }
    if (config_.lookup.candidate_limit < config_.lookup.k) {
      config_.lookup.candidate_limit = config_.lookup.k;
    }
    if (config_.lookup.max_requests < config_.lookup.k) {
      config_.lookup.max_requests = config_.lookup.k;
    }
    config_.max_relay_hops = std::min<uint8_t>(config_.max_relay_hops, 8);
    config_.request_timeout_ms =
        std::max<int64_t>(config_.request_timeout_ms, 100);
    NormalizeAddresses(&config_.local_addresses);
    NormalizeAddresses(&config_.bootstrap_addresses);
  }

  int64_t Now() const {
    return config_.now_ms ? config_.now_ms() : TimeMillis();
  }

  void NormalizeAddresses(std::vector<TransportAddress>* addresses) const {
    addresses->erase(std::remove_if(addresses->begin(), addresses->end(),
                                    [](const TransportAddress& address) {
                                      return address.bytes.size() >
                                             kMaxAddressBytes;
                                    }),
                     addresses->end());
    if (addresses->size() > config_.max_addresses_per_record) {
      addresses->resize(config_.max_addresses_per_record);
    }
  }

  bool BuildLocalRecord() {
    if (!identity_) {
      return false;
    }
    local_record_.node_id = identity_->node_id();
    local_record_.login = identity_->login();
    local_record_.encryption_public_key = identity_->encryption_public_key();
    local_record_.signing_public_key = identity_->signing_public_key();
    local_record_.capabilities = config_.capabilities;
    local_record_.addresses = config_.local_addresses;
    NormalizeAddresses(&local_record_.addresses);
    int64_t now = Now();
    sequence_ = static_cast<uint64_t>(
        std::max<int64_t>(now, static_cast<int64_t>(sequence_) + 1));
    local_record_.sequence = sequence_;
    local_record_.signature.fill(0);
    return identity_->Sign(NodeRecordSigningPayload(local_record_),
                           &local_record_.signature);
  }

  uint64_t NextTransactionId() {
    uint64_t id = next_transaction_id_++;
    if (next_transaction_id_ == 0) {
      next_transaction_id_ = 1;
    }
    return id;
  }

  void Complete(ResultCallback callback, Result result) {
    if (callback) {
      callback(result);
    }
  }

  void CompleteNodes(NodesCallback callback,
                     Result result,
                     std::vector<NodeRecord> nodes = {}) {
    if (callback) {
      callback(result, std::move(nodes));
    }
  }

  void CompleteUserData(UserDataCallback callback,
                        Result result,
                        UserData data = {}) {
    if (callback) {
      callback(result, data);
    }
  }

  void CompleteData(DataCallback callback,
                    Result result,
                    std::vector<uint8_t> data = {}) {
    if (callback) {
      callback(result, std::move(data));
    }
  }

  void CompleteLinks(LinksCallback callback,
                     Result result,
                     std::vector<NodeId> links = {}) {
    if (callback) {
      callback(result, std::move(links));
    }
  }

  void CompleteEndpoints(EndpointsCallback callback,
                         Result result,
                         std::vector<TransportAddress> addresses = {}) {
    if (callback) {
      callback(result, std::move(addresses));
    }
  }

  void CompleteDelivery(DeliveryCallback callback,
                        Result result,
                        bool relayed) {
    if (callback) {
      callback(result, relayed);
    }
  }

  void SendHello(const TransportAddress& address, const NodeId& node_id) {
    SendPayload(address, node_id, HelloRequest{}, nullptr);
  }

  void SendPayload(const TransportAddress& destination,
                   const NodeId& destination_id,
                   RequestPayload payload,
                   ResponseCallback callback) {
    if (!transport_) {
      if (callback) {
        callback(std::nullopt);
      }
      return;
    }
    uint64_t transaction_id = NextTransactionId();
    RequestMessage request;
    request.sender = local_record_;
    request.payload = std::move(payload);
    std::vector<uint8_t> bytes;
    std::string error;
    if (!EncodeRequest(request, transaction_id, 0, &bytes, &error)) {
      RTC_LOG(LS_WARNING) << "[DHT] failed to encode request: " << error;
      if (callback) {
        callback(std::nullopt);
      }
      return;
    }
    if (bytes.size() > config_.max_frame_bytes) {
      if (callback) {
        callback(std::nullopt);
      }
      return;
    }
    PendingRequest pending;
    pending.peer = destination_id;
    pending.destination = destination;
    pending.started_ms = Now();
    pending.callback = std::move(callback);
    pending_[transaction_id] = std::move(pending);
    if (!transport_->Send(destination, destination_id, bytes)) {
      auto it = pending_.find(transaction_id);
      if (it != pending_.end()) {
        PendingRequest failed = std::move(it->second);
        pending_.erase(it);
        if (failed.peer != NodeId{}) {
          routing_->MarkFailure(failed.peer, Now());
        }
        if (failed.callback) {
          failed.callback(std::nullopt);
        }
      }
      return;
    }
    ++stats_.requests_sent;
    stats_.bytes_sent += bytes.size();
    // The transport is allowed to deliver the response synchronously.
    if (pending_.find(transaction_id) == pending_.end()) {
      return;
    }
    scoped_refptr<PendingTaskSafetyFlag> flag = safety_.flag();
    queue_->PostDelayedTask(SafeTask(flag,
                                     [this, transaction_id]() {
                                       OnRequestTimeout(transaction_id);
                                     }),
                            TimeDelta::Millis(config_.request_timeout_ms));
  }

  void OnRequestTimeout(uint64_t transaction_id) {
    auto it = pending_.find(transaction_id);
    if (it == pending_.end()) {
      return;
    }
    PendingRequest pending = std::move(it->second);
    pending_.erase(it);
    ++stats_.request_timeouts;
    if (pending.peer != NodeId{}) {
      routing_->MarkFailure(pending.peer, Now());
    }
    if (pending.callback) {
      pending.callback(std::nullopt);
    }
  }

  void HandleRequest(const TransportAddress& source,
                     const FrameHeader& header,
                     RequestMessage&& request) {
    std::string error;
    if (!VerifyNodeRecord(request.sender, &error)) {
      RTC_LOG(LS_VERBOSE) << "[DHT] dropping request with bad sender: "
                          << error;
      return;
    }
    if (request.sender.node_id == identity_->node_id()) {
      return;
    }
    ++stats_.requests_received;
    bool is_new = routing_->Find(request.sender.node_id) == nullptr;
    routing_->AddOrUpdate(request.sender, ContactSource::kForced, Now(),
                          source);
    if (is_new && node_added_callback_) {
      node_added_callback_(request.sender);
    }
    MaybeAutoRegister();

    ResponseMessage response;
    response.sender = local_record_;
    if (!source.bytes.empty()) {
      response.reflected = source;
    }
    Method method = request.method();
    switch (method) {
      case Method::kHello:
        response.nodes = ClosestRecords(request.sender.node_id);
        break;
      case Method::kPing: {
        response.echo = std::get<PingRequest>(request.payload).nonce;
        response.nodes = ClosestRecords(request.sender.node_id);
        break;
      }
      case Method::kFindNode: {
        const NodeId& target =
            std::get<FindNodeRequest>(request.payload).target;
        response.target = FindRecord(target);
        response.nodes = ClosestRecords(target);
        break;
      }
      case Method::kFindUserData: {
        const NodeId& target =
            std::get<FindUserDataRequest>(request.payload).target;
        if (target == identity_->node_id()) {
          response.user_data = self_data_;
          response.owner = local_record_;
        } else {
          auto it = user_cache_.find(target);
          if (it != user_cache_.end() &&
              it->second.data.expires_at_ms > Now()) {
            it->second.last_access_ms = Now();
            response.user_data = it->second.data;
            if (it->second.owner) {
              response.owner = it->second.owner;
            } else if (const Contact* owner = routing_->Find(target)) {
              response.owner = owner->record;
            }
          }
        }
        response.nodes = ClosestRecords(target);
        break;
      }
      case Method::kFindLinks: {
        const LinkKey& key =
            std::get<FindLinksRequest>(request.payload).link_key;
        response.links = LocalLinks(key);
        response.nodes = ClosestRecords(key);
        break;
      }
      case Method::kStoreUserData: {
        const auto& store = std::get<StoreUserDataRequest>(request.payload);
        if (store.user_data.expires_at_ms <= Now()) {
          response.status = ResponseStatus::kInvalidRequest;
          break;
        }
        if (store.target == identity_->node_id()) {
          MergeUserData(store.user_data);
        } else {
          std::optional<NodeRecord> owner;
          if (store.target == request.sender.node_id) {
            owner = request.sender;
          }
          CacheUserData(store.target, store.user_data, std::move(owner));
        }
        response.nodes = ClosestRecords(store.target);
        break;
      }
      case Method::kAnnounceLink: {
        const auto& announce = std::get<AnnounceLinkRequest>(request.payload);
        AddLink(announce.link_key, request.sender.node_id);
        if (announce.file_descriptor && file_descriptor_callback_) {
          file_descriptor_callback_(announce.link_key,
                                    *announce.file_descriptor);
        }
        response.nodes = ClosestRecords(announce.link_key);
        break;
      }
      case Method::kDeliver: {
        HandleDeliver(std::get<DeliverRequest>(request.payload), &response);
        break;
      }
    }

    SendResponse(source, request.sender.node_id, header.transaction_id,
                 std::move(response));
  }

  void SendResponse(const TransportAddress& destination,
                    const NodeId& destination_id,
                    uint64_t transaction_id,
                    ResponseMessage response) {
    if (!transport_) {
      return;
    }
    while (true) {
      std::vector<uint8_t> bytes;
      std::string error;
      if (EncodeResponse(response, transaction_id, 0, &bytes, &error)) {
        if (bytes.size() <= config_.max_frame_bytes &&
            transport_->Send(destination, destination_id, bytes)) {
          ++stats_.responses_sent;
          stats_.bytes_sent += bytes.size();
        } else {
          RTC_LOG(LS_WARNING) << "[DHT] failed to send response: " << error;
        }
        return;
      }
      if (response.nodes.empty()) {
        RTC_LOG(LS_WARNING) << "[DHT] failed to encode response: " << error;
        return;
      }
      response.nodes.pop_back();
    }
  }

  void HandleDeliver(DeliverRequest request, ResponseMessage* response) {
    std::string error;
    if (!VerifyNodeRecord(request.origin, &error)) {
      response->status = ResponseStatus::kForbidden;
      return;
    }
    if (seen_deliveries_.count(request.message_id) > 0) {
      response->status = ResponseStatus::kOk;
      return;
    }
    if (request.target == identity_->node_id()) {
      std::vector<uint8_t> plaintext;
      if (!identity_->DecryptFrom(request.origin.encryption_public_key,
                                  request.ciphertext, &plaintext)) {
        response->status = ResponseStatus::kInvalidRequest;
        return;
      }
      MarkDeliverySeen(request.message_id);
      ++stats_.messages_delivered;
      if (message_callback_) {
        message_callback_(request.origin.login, std::move(plaintext));
      }
      response->status = ResponseStatus::kOk;
      return;
    }
    if (request.hops >= config_.max_relay_hops) {
      response->status = ResponseStatus::kNotFound;
      return;
    }
    Contact* target = routing_->Find(request.target);
    if (!target) {
      response->status = ResponseStatus::kNotFound;
      return;
    }
    std::vector<TransportAddress> addresses =
        target->ReachableAddresses(kMaxDeliveryAddresses);
    if (addresses.empty()) {
      response->status = ResponseStatus::kNotFound;
      return;
    }
    request.hops = static_cast<uint8_t>(request.hops + 1);
    for (const TransportAddress& address : addresses) {
      SendPayload(address, request.target, request, nullptr);
    }
    ++stats_.messages_relayed;
    response->status = ResponseStatus::kForwarded;
  }

  void HandleResponse(const TransportAddress& source,
                      const FrameHeader& header,
                      ResponseMessage&& response) {
    std::string error;
    if (!VerifyNodeRecord(response.sender, &error)) {
      RTC_LOG(LS_VERBOSE) << "[DHT] dropping response with bad sender: "
                          << error;
      return;
    }
    if (response.sender.node_id == identity_->node_id()) {
      return;
    }
    ++stats_.responses_received;
    bool is_new = routing_->Find(response.sender.node_id) == nullptr;
    routing_->AddOrUpdate(response.sender, ContactSource::kDirect, Now(),
                          source);
    if (is_new && node_added_callback_) {
      node_added_callback_(response.sender);
    }
    MaybeAutoRegister();

    auto valid_nodes = std::remove_if(
        response.nodes.begin(), response.nodes.end(),
        [](const NodeRecord& record) { return !VerifyNodeRecord(record); });
    response.nodes.erase(valid_nodes, response.nodes.end());
    for (const NodeRecord& record : response.nodes) {
      AddContactRecord(record, ContactSource::kIndirect, std::nullopt);
    }
    if (response.owner && !VerifyNodeRecord(*response.owner)) {
      response.owner.reset();
    }
    if (response.owner) {
      AddContactRecord(*response.owner, ContactSource::kIndirect, std::nullopt);
    }
    if (response.target && !VerifyNodeRecord(*response.target)) {
      response.target.reset();
    }
    if (response.target) {
      AddContactRecord(*response.target, ContactSource::kIndirect,
                       std::nullopt);
    }
    if (response.user_data && response.user_data->expires_at_ms <= Now()) {
      response.user_data.reset();
    }
    if (response.reflected && !response.reflected->bytes.empty()) {
      if (response.reflected->kind == AddressKind::kUdpIpv4 ||
          response.reflected->kind == AddressKind::kUdpIpv6) {
        AddLocalAddress(*response.reflected);
      }
      if (reflected_callback_) {
        reflected_callback_(*response.reflected);
      }
    }

    auto it = pending_.find(header.transaction_id);
    if (it == pending_.end()) {
      return;
    }
    PendingRequest pending = std::move(it->second);
    pending_.erase(it);
    if (pending.peer != NodeId{}) {
      routing_->MarkSuccess(pending.peer, Now() - pending.started_ms, Now());
    }
    if (pending.callback) {
      pending.callback(std::move(response));
    }
  }

  void MaybeAutoRegister() {
    if (!auto_register_pending_ || !started_) {
      return;
    }
    auto_register_pending_ = false;
    queue_->PostTask([this]() {
      if (started_) {
        Register(nullptr);
      }
    });
  }

  bool AddContactRecord(const NodeRecord& record,
                        ContactSource source,
                        const std::optional<TransportAddress>& observed) {
    if (!routing_) {
      return false;
    }
    if (record.node_id == identity_->node_id()) {
      return false;
    }
    std::string error;
    if (!VerifyNodeRecord(record, &error)) {
      RTC_LOG(LS_VERBOSE) << "[DHT] rejected contact: " << error;
      return false;
    }
    bool is_new = routing_->Find(record.node_id) == nullptr;
    if (!routing_->AddOrUpdate(record, source, Now(), observed)) {
      return false;
    }
    if (is_new && node_added_callback_) {
      node_added_callback_(record);
    }
    return true;
  }

  std::vector<NodeRecord> ClosestRecords(const NodeId& target) const {
    std::vector<NodeRecord> result;
    if (!routing_) {
      return result;
    }
    for (const Contact& contact : routing_->Closest(
             target, config_.max_nodes_per_response, false, Now())) {
      result.push_back(contact.record);
    }
    return result;
  }

  std::optional<NodeRecord> FindRecord(const NodeId& target) const {
    if (!routing_ || !identity_) {
      return std::nullopt;
    }
    if (target == identity_->node_id()) {
      return local_record_;
    }
    if (const Contact* contact = routing_->Find(target)) {
      return contact->record;
    }
    return std::nullopt;
  }

  std::vector<TransportAddress> ReachableAddressesFor(
      const NodeRecord& record) const {
    std::vector<TransportAddress> result;
    if (routing_) {
      if (const Contact* contact = routing_->Find(record.node_id)) {
        result = contact->ReachableAddresses(config_.max_addresses_per_record);
      }
    }
    if (result.empty()) {
      result = record.addresses;
    }
    return result;
  }

  void AddLocalAddress(const TransportAddress& address) {
    if (std::find(config_.local_addresses.begin(),
                  config_.local_addresses.end(),
                  address) != config_.local_addresses.end()) {
      return;
    }
    if (config_.local_addresses.size() >= config_.max_addresses_per_record) {
      return;
    }
    config_.local_addresses.push_back(address);
    BuildLocalRecord();
  }

  void StartLookup(Method method,
                   const NodeId& target,
                   const LinkKey& link_key,
                   std::function<void(const ResponseMessage&)> progress,
                   std::function<void(LookupOutcome&&)> done) {
    auto operation = std::make_shared<LookupOperation>();
    operation->method = method;
    operation->target = target;
    operation->link_key = link_key;
    operation->started_ms = Now();
    operation->progress = std::move(progress);
    operation->done = std::move(done);
    if (method == Method::kFindUserData) {
      auto it = user_cache_.find(target);
      if (it != user_cache_.end() && it->second.data.expires_at_ms > Now()) {
        it->second.last_access_ms = Now();
        operation->outcome.best_user_data = it->second.data;
        operation->outcome.best_owner = it->second.owner;
      }
    }
    if (method == Method::kFindNode && routing_) {
      if (const Contact* contact = routing_->Find(target)) {
        operation->outcome.found_target = contact->record;
      }
    }
    if (routing_) {
      for (const Contact& contact : routing_->Closest(
               target, config_.lookup.candidate_limit, false, Now())) {
        AddLookupCandidate(operation.get(), contact);
      }
    }
    active_lookups_.push_back(operation);
    PumpLookup(operation);
  }

  void AddLookupCandidate(LookupOperation* operation, const Contact& contact) {
    if (!operation || operation->finished || operation->cancelled) {
      return;
    }
    if (contact.record.node_id == identity_->node_id()) {
      return;
    }
    if (!operation->seen.insert(contact.record.node_id).second) {
      return;
    }
    if (operation->candidates.size() >= config_.lookup.candidate_limit) {
      auto worst = std::max_element(
          operation->candidates.begin(), operation->candidates.end(),
          [&](const LookupCandidate& a, const LookupCandidate& b) {
            return IsCloser(a.contact.record.node_id, b.contact.record.node_id,
                            operation->target);
          });
      if (worst == operation->candidates.end() || worst->queried ||
          !IsCloser(contact.record.node_id, worst->contact.record.node_id,
                    operation->target)) {
        return;
      }
      operation->seen.erase(worst->contact.record.node_id);
      *worst = LookupCandidate{contact, false, false, false};
      return;
    }
    operation->candidates.push_back(
        LookupCandidate{contact, false, false, false});
  }

  bool Queryable(const LookupCandidate& candidate) const {
    if (candidate.queried || candidate.failed) {
      return false;
    }
    if (candidate.contact.consecutive_failures >= 10) {
      return false;
    }
    return true;
  }

  void PumpLookup(const std::shared_ptr<LookupOperation>& operation) {
    if (!operation || operation->finished || operation->cancelled) {
      return;
    }
    std::sort(operation->candidates.begin(), operation->candidates.end(),
              [&](const LookupCandidate& a, const LookupCandidate& b) {
                return IsCloser(a.contact.record.node_id,
                                b.contact.record.node_id, operation->target);
              });

    while (operation->in_flight < config_.lookup.alpha &&
           operation->requests < config_.lookup.max_requests) {
      LookupCandidate* next = nullptr;
      size_t considered = 0;
      for (LookupCandidate& candidate : operation->candidates) {
        if (candidate.failed) {
          continue;
        }
        if (++considered > config_.lookup.k) {
          break;
        }
        if (Queryable(candidate)) {
          next = &candidate;
          break;
        }
      }
      if (!next) {
        break;
      }
      next->queried = true;
      ++operation->in_flight;
      ++operation->requests;
      ++operation->outcome.stats.requests_sent;
      SendLookupRequest(operation, next->contact);
    }

    if (operation->in_flight == 0 &&
        (operation->requests >= config_.lookup.max_requests ||
         !HasQueryable(operation.get()))) {
      FinishLookup(operation);
    }
  }

  bool HasQueryable(LookupOperation* operation) const {
    size_t considered = 0;
    for (const LookupCandidate& candidate : operation->candidates) {
      if (candidate.failed) {
        continue;
      }
      if (++considered > config_.lookup.k) {
        break;
      }
      if (Queryable(candidate)) {
        return true;
      }
    }
    return false;
  }

  void SendLookupRequest(const std::shared_ptr<LookupOperation>& operation,
                         const Contact& contact) {
    std::vector<TransportAddress> addresses = contact.ReachableAddresses(1);
    if (addresses.empty()) {
      OnLookupResponse(operation, contact.record.node_id, std::nullopt);
      return;
    }
    RequestPayload payload;
    switch (operation->method) {
      case Method::kFindNode:
        payload = FindNodeRequest{operation->target};
        break;
      case Method::kFindUserData:
        payload = FindUserDataRequest{operation->target};
        break;
      case Method::kFindLinks:
        payload = FindLinksRequest{operation->link_key};
        break;
      default:
        OnLookupResponse(operation, contact.record.node_id, std::nullopt);
        return;
    }
    SendPayload(addresses.front(), contact.record.node_id, std::move(payload),
                [this, operation, peer = contact.record.node_id](
                    std::optional<ResponseMessage> response) mutable {
                  OnLookupResponse(operation, peer, std::move(response));
                });
  }

  void OnLookupResponse(const std::shared_ptr<LookupOperation>& operation,
                        const NodeId& peer,
                        std::optional<ResponseMessage> response) {
    if (!operation || operation->finished || operation->cancelled) {
      return;
    }
    auto it =
        std::find_if(operation->candidates.begin(), operation->candidates.end(),
                     [&](const LookupCandidate& candidate) {
                       return candidate.contact.record.node_id == peer;
                     });
    if (it != operation->candidates.end()) {
      it->queried = true;
      if (response) {
        it->responded = true;
        it->contact.record = response->sender;
      } else {
        it->failed = true;
      }
    }
    if (operation->in_flight > 0) {
      --operation->in_flight;
    }
    if (!response) {
      ++operation->outcome.stats.timeouts;
      PumpLookup(operation);
      return;
    }
    ++operation->outcome.stats.responses_received;
    if (operation->progress) {
      operation->progress(*response);
    }
    if (operation->method == Method::kFindUserData && response->user_data) {
      if (!operation->outcome.best_user_data ||
          response->user_data->version >
              operation->outcome.best_user_data->version) {
        operation->outcome.best_user_data = response->user_data;
        if (response->owner) {
          operation->outcome.best_owner = response->owner;
        } else if (const Contact* owner = routing_->Find(operation->target)) {
          operation->outcome.best_owner = owner->record;
        }
        if (response->owner) {
          CacheUserData(operation->target, *response->user_data,
                        response->owner);
        } else {
          CacheUserData(operation->target, *response->user_data, std::nullopt);
        }
      }
    }
    if (operation->method == Method::kFindLinks) {
      for (const NodeId& link : response->links) {
        if (std::find(operation->outcome.links.begin(),
                      operation->outcome.links.end(),
                      link) == operation->outcome.links.end()) {
          operation->outcome.links.push_back(link);
        }
      }
    }
    if (response->target) {
      operation->outcome.found_target = response->target;
    }
    for (const NodeRecord& record : response->nodes) {
      if (!VerifyNodeRecord(record)) {
        continue;
      }
      if (record.node_id == identity_->node_id()) {
        continue;
      }
      Contact contact;
      contact.record = record;
      contact.last_activity_ms = Now();
      contact.online = false;
      AddLookupCandidate(operation.get(), contact);
    }
    PumpLookup(operation);
  }

  void FinishLookup(const std::shared_ptr<LookupOperation>& operation) {
    if (!operation || operation->finished) {
      return;
    }
    operation->finished = true;
    std::sort(operation->candidates.begin(), operation->candidates.end(),
              [&](const LookupCandidate& a, const LookupCandidate& b) {
                return IsCloser(a.contact.record.node_id,
                                b.contact.record.node_id, operation->target);
              });
    for (const LookupCandidate& candidate : operation->candidates) {
      if (candidate.responded && !candidate.failed) {
        operation->outcome.closest.push_back(candidate.contact);
        if (operation->outcome.closest.size() >= config_.lookup.k) {
          break;
        }
      }
    }
    operation->outcome.any_response =
        operation->outcome.stats.responses_received > 0;
    operation->outcome.stats.duration_ms = Now() - operation->started_ms;
    operation->outcome.stats.nodes_discovered = operation->candidates.size();
    auto done = std::move(operation->done);
    active_lookups_.erase(
        std::remove(active_lookups_.begin(), active_lookups_.end(), operation),
        active_lookups_.end());
    if (done && !operation->cancelled) {
      done(std::move(operation->outcome));
    }
  }

  void ReplicateUserData(const NodeId& owner,
                         UserData data,
                         ResultCallback callback) {
    StartLookup(
        Method::kFindNode, owner, LinkKey{}, [](const ResponseMessage&) {},
        [this, owner, data = std::move(data),
         callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          std::vector<Contact> contacts = outcome.closest;
          if (contacts.size() > config_.store_replication_factor) {
            contacts.resize(config_.store_replication_factor);
          }
          if (contacts.empty()) {
            Complete(std::move(callback), Result::Error(Status::kNoPeers));
            return;
          }
          auto state = std::make_shared<ReplicateState>();
          state->remaining = contacts.size();
          state->callback = std::move(callback);
          for (const Contact& contact : contacts) {
            std::vector<TransportAddress> addresses =
                contact.ReachableAddresses(1);
            if (addresses.empty()) {
              OnReplicated(state, std::nullopt);
              continue;
            }
            StoreUserDataRequest store;
            store.target = owner;
            store.user_data = data;
            SendPayload(addresses.front(), contact.record.node_id,
                        std::move(store),
                        [state, this](std::optional<ResponseMessage> response) {
                          OnReplicated(state, std::move(response));
                        });
          }
        });
  }

  struct ReplicateState {
    size_t remaining = 0;
    size_t successes = 0;
    ResultCallback callback;
  };

  void OnReplicated(const std::shared_ptr<ReplicateState>& state,
                    std::optional<ResponseMessage> response) {
    if (response && response->status == ResponseStatus::kOk) {
      ++state->successes;
    }
    if (state->remaining == 0) {
      return;
    }
    if (--state->remaining > 0) {
      return;
    }
    if (state->successes > 0) {
      Complete(std::move(state->callback), Result::Ok());
    } else {
      Complete(std::move(state->callback), Result::Error(Status::kTimeout));
    }
  }

  void AnnounceLinkInternal(LinkKey link_key,
                            std::optional<std::vector<uint8_t>> descriptor,
                            ResultCallback callback) {
    // The owner remembers its own announcement so it can answer FIND_LINKS even
    // if the announcement has not reached every replica yet.
    AddLink(link_key, identity_->node_id());
    StartLookup(
        Method::kFindNode, link_key, LinkKey{}, [](const ResponseMessage&) {},
        [this, link_key, descriptor = std::move(descriptor),
         callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          std::vector<Contact> contacts = outcome.closest;
          if (contacts.size() > config_.store_replication_factor) {
            contacts.resize(config_.store_replication_factor);
          }
          if (contacts.empty()) {
            Complete(std::move(callback), Result::Error(Status::kNoPeers));
            return;
          }
          auto state = std::make_shared<ReplicateState>();
          state->remaining = contacts.size();
          state->callback = std::move(callback);
          for (const Contact& contact : contacts) {
            std::vector<TransportAddress> addresses =
                contact.ReachableAddresses(1);
            if (addresses.empty()) {
              OnReplicated(state, std::nullopt);
              continue;
            }
            AnnounceLinkRequest announce;
            announce.link_key = link_key;
            announce.file_descriptor = descriptor;
            SendPayload(addresses.front(), contact.record.node_id,
                        std::move(announce),
                        [state, this](std::optional<ResponseMessage> response) {
                          OnReplicated(state, std::move(response));
                        });
          }
        });
  }

  void LookupUserData(
      const NodeId& target,
      std::function<void(Result, const UserData*, const NodeRecord*)>
          callback) {
    StartLookup(
        Method::kFindUserData, target, LinkKey{}, [](const ResponseMessage&) {},
        [callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          if (!outcome.best_user_data) {
            if (callback) {
              callback(Result::Error(Status::kNotFound), nullptr, nullptr);
            }
            return;
          }
          const UserData* data = &*outcome.best_user_data;
          const NodeRecord* owner =
              outcome.best_owner ? &*outcome.best_owner : nullptr;
          if (callback) {
            callback(Result::Ok(), data, owner);
          }
        });
  }

  void ResolveRecord(const NodeId& target,
                     std::function<void(std::optional<NodeRecord>,
                                        std::vector<Contact>)> callback) {
    if (target == identity_->node_id()) {
      callback(local_record_, {});
      return;
    }
    if (const Contact* contact = routing_->Find(target)) {
      callback(contact->record, {});
      return;
    }
    StartLookup(
        Method::kFindNode, target, LinkKey{}, [](const ResponseMessage&) {},
        [callback = std::move(callback)](LookupOutcome&& outcome) mutable {
          callback(outcome.found_target, std::move(outcome.closest));
        });
  }

  void DeliverToRecord(const NodeRecord& record,
                       std::vector<uint8_t> payload,
                       DeliveryCallback callback) {
    if (!started_) {
      CompleteDelivery(std::move(callback), Result::Error(Status::kNotStarted),
                       false);
      return;
    }
    std::vector<uint8_t> ciphertext;
    if (!identity_->EncryptFor(record.encryption_public_key, payload,
                               &ciphertext)) {
      CompleteDelivery(std::move(callback), Result::Error(Status::kCryptoError),
                       false);
      return;
    }
    DeliverRequest request;
    request.origin = local_record_;
    request.target = record.node_id;
    request.message_id = RandomMessageId();
    request.hops = 0;
    request.ciphertext = std::move(ciphertext);
    std::vector<TransportAddress> addresses = ReachableAddressesFor(record);
    if (addresses.size() > kMaxDeliveryAddresses) {
      addresses.resize(kMaxDeliveryAddresses);
    }
    if (addresses.empty()) {
      RelayDelivery(request, std::move(callback));
      return;
    }
    auto state = std::make_shared<DeliveryState>();
    state->remaining = addresses.size();
    state->request = request;
    state->callback = std::move(callback);
    for (const TransportAddress& address : addresses) {
      SendPayload(address, record.node_id, request,
                  [state, this](std::optional<ResponseMessage> response) {
                    OnDeliveryResponse(state, std::move(response));
                  });
    }
  }

  struct DeliveryState {
    size_t remaining = 0;
    bool done = false;
    std::optional<DeliverRequest> request;
    DeliveryCallback callback;
  };

  void OnDeliveryResponse(const std::shared_ptr<DeliveryState>& state,
                          std::optional<ResponseMessage> response) {
    if (state->done) {
      return;
    }
    if (response && (response->status == ResponseStatus::kOk ||
                     response->status == ResponseStatus::kForwarded)) {
      state->done = true;
      CompleteDelivery(std::move(state->callback), Result::Ok(),
                       response->status == ResponseStatus::kForwarded);
      return;
    }
    if (state->remaining > 0) {
      --state->remaining;
    }
    if (state->remaining == 0) {
      state->done = true;
      // The direct addresses did not answer; try relay contacts. The request
      // is re-created because the original callback state is complete.
      if (state->request) {
        RelayDelivery(*state->request, std::move(state->callback));
      } else {
        CompleteDelivery(std::move(state->callback),
                         Result::Error(Status::kNoPeers), false);
      }
    }
  }

  void RelayDelivery(const DeliverRequest& request, DeliveryCallback callback) {
    std::vector<Contact> contacts =
        routing_->Closest(request.target, config_.relay_fanout, true, Now());
    if (contacts.empty()) {
      contacts =
          routing_->Closest(request.target, config_.relay_fanout, false, Now());
    }
    if (contacts.empty()) {
      CompleteDelivery(std::move(callback), Result::Error(Status::kNoPeers),
                       false);
      return;
    }
    auto state = std::make_shared<RelayState>();
    state->remaining = contacts.size();
    state->callback = std::move(callback);
    for (const Contact& contact : contacts) {
      std::vector<TransportAddress> addresses = contact.ReachableAddresses(1);
      if (addresses.empty()) {
        OnRelayResponse(state, std::nullopt);
        continue;
      }
      SendPayload(addresses.front(), contact.record.node_id, request,
                  [state, this](std::optional<ResponseMessage> response) {
                    OnRelayResponse(state, std::move(response));
                  });
    }
  }

  struct RelayState {
    size_t remaining = 0;
    bool done = false;
    DeliveryCallback callback;
  };

  void OnRelayResponse(const std::shared_ptr<RelayState>& state,
                       std::optional<ResponseMessage> response) {
    if (state->done) {
      return;
    }
    if (response && (response->status == ResponseStatus::kForwarded ||
                     response->status == ResponseStatus::kOk)) {
      state->done = true;
      CompleteDelivery(std::move(state->callback), Result::Ok(),
                       response->status == ResponseStatus::kForwarded);
      return;
    }
    if (state->remaining > 0) {
      --state->remaining;
    }
    if (state->remaining == 0) {
      state->done = true;
      CompleteDelivery(std::move(state->callback),
                       Result::Error(Status::kTimeout), false);
    }
  }

  void AddMailboxMessage(MailboxMessage message) {
    auto it =
        std::find_if(self_data_.messages.begin(), self_data_.messages.end(),
                     [&](const MailboxMessage& existing) {
                       return existing.id == message.id;
                     });
    if (it != self_data_.messages.end()) {
      return;
    }
    self_data_.messages.push_front(std::move(message));
    while (self_data_.messages.size() > config_.max_user_data_messages) {
      self_data_.messages.pop_back();
    }
  }

  void TouchSelfData() {
    int64_t now = Now();
    self_data_.version = static_cast<uint64_t>(
        std::max<int64_t>(now, static_cast<int64_t>(self_data_.version) + 1));
    int64_t ttl = config_.user_data_ttl_ms;
    if (!self_data_.messages.empty()) {
      ttl = std::max(ttl, config_.mailbox_ttl_ms);
    }
    self_data_.expires_at_ms =
        std::max(self_data_.expires_at_ms, SaturatingAdd(now, ttl));
  }

  void MergeUserData(const UserData& other) {
    for (const auto& [key, value] : other.data) {
      if (self_data_.data.find(key) == self_data_.data.end()) {
        self_data_.data.emplace(key, value);
      }
    }
    for (const MailboxMessage& message : other.messages) {
      if (message.target != identity_->node_id()) {
        continue;
      }
      auto existing = std::find_if(
          self_data_.messages.begin(), self_data_.messages.end(),
          [&](const MailboxMessage& value) { return value.id == message.id; });
      if (existing == self_data_.messages.end()) {
        self_data_.messages.push_back(message);
      }
    }
    while (self_data_.messages.size() > config_.max_user_data_messages) {
      self_data_.messages.pop_back();
    }
    self_data_.version = std::max<uint64_t>(self_data_.version, other.version);
    self_data_.expires_at_ms =
        std::max(self_data_.expires_at_ms, other.expires_at_ms);
  }

  void CacheUserData(const NodeId& owner,
                     const UserData& data,
                     std::optional<NodeRecord> owner_record) {
    if (!routing_ || data.expires_at_ms <= Now()) {
      return;
    }
    auto it = user_cache_.find(owner);
    int64_t now = Now();
    if (it != user_cache_.end()) {
      if (data.version >= it->second.data.version) {
        it->second.data = data;
        if (owner_record) {
          it->second.owner = std::move(owner_record);
        }
        it->second.last_access_ms = now;
      }
      return;
    }
    if (user_cache_.size() >= config_.max_cached_user_data) {
      auto oldest = std::min_element(user_cache_.begin(), user_cache_.end(),
                                     [](const auto& a, const auto& b) {
                                       return a.second.last_access_ms <
                                              b.second.last_access_ms;
                                     });
      if (oldest != user_cache_.end()) {
        user_cache_.erase(oldest);
      }
    }
    CachedUserData cached;
    cached.data = data;
    cached.owner = std::move(owner_record);
    cached.stored_ms = now;
    cached.last_access_ms = now;
    user_cache_.emplace(owner, std::move(cached));
  }

  std::vector<NodeId> LocalLinks(const LinkKey& key) const {
    std::vector<NodeId> result;
    auto it = links_.find(key);
    if (it == links_.end()) {
      return result;
    }
    if (Now() - it->second.updated_ms > config_.link_ttl_ms) {
      return result;
    }
    result.assign(it->second.nodes.begin(), it->second.nodes.end());
    return result;
  }

  void AddLink(const LinkKey& key, const NodeId& node) {
    auto it = links_.find(key);
    if (it == links_.end()) {
      if (links_.size() >= config_.max_link_keys) {
        auto oldest = std::min_element(
            links_.begin(), links_.end(), [](const auto& a, const auto& b) {
              return a.second.updated_ms < b.second.updated_ms;
            });
        if (oldest != links_.end()) {
          links_.erase(oldest);
        }
      }
      LinkEntry entry;
      entry.updated_ms = Now();
      entry.nodes.push_back(node);
      links_.emplace(key, std::move(entry));
      return;
    }
    RemoveValue(&it->second.nodes, node);
    it->second.nodes.push_back(node);
    while (it->second.nodes.size() > config_.max_links_per_key) {
      it->second.nodes.pop_front();
    }
    it->second.updated_ms = Now();
  }

  void MarkDeliverySeen(const std::array<uint8_t, 16>& id) {
    if (seen_deliveries_.insert(id).second) {
      seen_delivery_order_.push_back(id);
      while (seen_delivery_order_.size() > kMaxSeenDeliveries) {
        seen_deliveries_.erase(seen_delivery_order_.front());
        seen_delivery_order_.pop_front();
      }
    }
  }

  void MarkMessageSeen(const std::array<uint8_t, 16>& id) {
    if (seen_messages_.insert(id).second) {
      seen_message_order_.push_back(id);
      while (seen_message_order_.size() > kMaxSeenMessages) {
        seen_messages_.erase(seen_message_order_.front());
        seen_message_order_.pop_front();
      }
    }
  }

  void FetchNextSender(std::shared_ptr<FetchState> state,
                       ResultCallback callback) {
    if (!state || state->index >= state->senders.size()) {
      Complete(std::move(callback), Result::Ok());
      return;
    }
    NodeId sender = state->senders[state->index++];
    LookupUserData(sender, [this, state, callback = std::move(callback)](
                               Result result, const UserData* data,
                               const NodeRecord* owner) mutable {
      if (!result.ok() || !data) {
        FetchNextSender(std::move(state), std::move(callback));
        return;
      }
      std::optional<NodeRecord> owner_record;
      if (owner) {
        owner_record = *owner;
      } else if (const Contact* contact =
                     routing_->Find(state->senders[state->index - 1])) {
        owner_record = contact->record;
      }
      if (owner_record && identity_) {
        for (const MailboxMessage& message : data->messages) {
          if (message.target != identity_->node_id()) {
            continue;
          }
          if (seen_messages_.count(message.id) > 0) {
            continue;
          }
          std::vector<uint8_t> plaintext;
          if (!identity_->DecryptFrom(owner_record->encryption_public_key,
                                      message.ciphertext, &plaintext)) {
            continue;
          }
          MarkMessageSeen(message.id);
          ++stats_.messages_delivered;
          if (message_callback_) {
            message_callback_(owner_record->login, std::move(plaintext));
          }
        }
      }
      FetchNextSender(std::move(state), std::move(callback));
    });
  }

  void SchedulePing() {
    if (!started_) {
      return;
    }
    scoped_refptr<PendingTaskSafetyFlag> flag = safety_.flag();
    queue_->PostDelayedTask(
        SafeTask(
            flag,
            [this]() {
              if (!started_) {
                return;
              }
              int64_t now = Now();
              if (routing_) {
                std::optional<Contact> candidate =
                    routing_->NextPingCandidate(now, config_.ping_interval_ms);
                if (candidate) {
                  routing_->MarkPingSent(candidate->record.node_id, now);
                  std::vector<TransportAddress> addresses =
                      candidate->ReachableAddresses(1);
                  if (!addresses.empty()) {
                    SendPayload(addresses.front(), candidate->record.node_id,
                                PingRequest{RandomU64()}, nullptr);
                  }
                }
              }
              SchedulePing();
            }),
        TimeDelta::Millis(config_.ping_interval_ms));
  }

  void ScheduleRefresh() {
    if (!started_) {
      return;
    }
    scoped_refptr<PendingTaskSafetyFlag> flag = safety_.flag();
    queue_->PostDelayedTask(SafeTask(flag,
                                     [this]() {
                                       if (!started_) {
                                         return;
                                       }
                                       OnRefresh();
                                       ScheduleRefresh();
                                     }),
                            TimeDelta::Millis(config_.refresh_interval_ms));
  }

  void ScheduleExpire() {
    if (!started_) {
      return;
    }
    scoped_refptr<PendingTaskSafetyFlag> flag = safety_.flag();
    queue_->PostDelayedTask(SafeTask(flag,
                                     [this]() {
                                       if (!started_) {
                                         return;
                                       }
                                       OnExpire();
                                       ScheduleExpire();
                                     }),
                            TimeDelta::Millis(config_.expire_interval_ms));
  }

  void OnRefresh() {
    int64_t now = Now();
    if (refresh_in_progress_) {
      return;
    }
    if (!self_data_.data.empty() || !self_data_.messages.empty() ||
        self_data_.expires_at_ms > 0) {
      int64_t threshold =
          now + std::max<int64_t>(config_.user_data_ttl_ms / 2, 1000);
      if (self_data_.expires_at_ms <= threshold) {
        refresh_in_progress_ = true;
        TouchSelfData();
        ReplicateUserData(identity_->node_id(), self_data_,
                          [this](Result) { refresh_in_progress_ = false; });
        return;
      }
    }
    if (user_cache_.empty()) {
      return;
    }
    auto oldest = std::min_element(user_cache_.begin(), user_cache_.end(),
                                   [](const auto& a, const auto& b) {
                                     return a.second.last_access_ms <
                                            b.second.last_access_ms;
                                   });
    if (oldest == user_cache_.end()) {
      return;
    }
    refresh_in_progress_ = true;
    NodeId owner = oldest->first;
    UserData data = oldest->second.data;
    oldest->second.last_access_ms = now;
    ReplicateUserData(owner, std::move(data),
                      [this](Result) { refresh_in_progress_ = false; });
  }

  void OnExpire() {
    int64_t now = Now();
    if (routing_) {
      routing_->Expire(now);
    }
    for (auto it = user_cache_.begin(); it != user_cache_.end();) {
      if (it->second.data.expires_at_ms <= now) {
        it = user_cache_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = links_.begin(); it != links_.end();) {
      if (now - it->second.updated_ms > config_.link_ttl_ms) {
        it = links_.erase(it);
      } else {
        ++it;
      }
    }
  }

  TaskQueueBase* queue_ = nullptr;
  DhtConfig config_;
  Status init_status_ = Status::kOk;
  std::string init_error_;
  std::optional<Identity> identity_;
  std::optional<RoutingTable> routing_;
  DhtTransport* transport_ = nullptr;
  bool started_ = false;
  ScopedTaskSafety safety_;
  NodeRecord local_record_;
  uint64_t sequence_ = 0;
  uint64_t next_transaction_id_ = 1;
  UserData self_data_;
  std::map<uint64_t, PendingRequest> pending_;
  std::vector<std::shared_ptr<LookupOperation>> active_lookups_;
  std::map<NodeId, CachedUserData> user_cache_;
  std::map<LinkKey, LinkEntry> links_;
  std::set<std::array<uint8_t, 16>> seen_deliveries_;
  std::deque<std::array<uint8_t, 16>> seen_delivery_order_;
  std::set<std::array<uint8_t, 16>> seen_messages_;
  std::deque<std::array<uint8_t, 16>> seen_message_order_;
  DhtStats stats_;
  bool register_in_progress_ = false;
  bool refresh_in_progress_ = false;
  bool auto_register_pending_ = false;
  MessageCallback message_callback_;
  NodeCallback node_added_callback_;
  std::function<void(const TransportAddress&)> reflected_callback_;
  std::function<void(LinkKey, const std::vector<uint8_t>&)>
      file_descriptor_callback_;
  NodeId zero_id_{};
};

DhtNode::DhtNode(TaskQueueBase* task_queue, DhtConfig config)
    : impl_(std::make_unique<Impl>(task_queue, std::move(config))) {}

DhtNode::~DhtNode() {
  if (impl_) {
    impl_->Stop();
  }
}

Result DhtNode::Start() {
  return impl_->Start();
}

void DhtNode::Stop() {
  impl_->Stop();
}

bool DhtNode::started() const {
  return impl_->started();
}

const NodeId& DhtNode::node_id() const {
  return impl_->node_id();
}

const std::string& DhtNode::login() const {
  return impl_->login();
}

const NodeRecord& DhtNode::local_record() const {
  return impl_->local_record();
}

const DhtConfig& DhtNode::config() const {
  return impl_->config();
}

void DhtNode::SetTransport(DhtTransport* transport) {
  impl_->SetTransport(transport);
}

void DhtNode::SetLocalAddresses(std::vector<TransportAddress> addresses) {
  impl_->SetLocalAddresses(std::move(addresses));
}

void DhtNode::AddBootstrapAddress(TransportAddress address) {
  impl_->AddBootstrapAddress(std::move(address));
}

bool DhtNode::AddContact(const NodeRecord& record) {
  return impl_->AddContact(record);
}

void DhtNode::OnTransportFrame(const TransportAddress& source,
                               std::span<const uint8_t> frame) {
  impl_->OnTransportFrame(source, frame);
}

void DhtNode::Register(ResultCallback callback) {
  impl_->Register(std::move(callback));
}

void DhtNode::StoreData(std::string key,
                        std::vector<uint8_t> value,
                        ResultCallback callback) {
  impl_->StoreData(std::move(key), std::move(value), std::move(callback));
}

void DhtNode::LoadData(std::string login,
                       std::string key,
                       DataCallback callback) {
  impl_->LoadData(std::move(login), std::move(key), std::move(callback));
}

void DhtNode::FindNode(std::string login, NodesCallback callback) {
  impl_->FindNode(std::move(login), std::move(callback));
}

void DhtNode::FindNodeById(NodeId target, NodesCallback callback) {
  impl_->FindNodeById(target, std::move(callback));
}

void DhtNode::FindEndpoints(std::string login, EndpointsCallback callback) {
  impl_->FindEndpoints(std::move(login), std::move(callback));
}

void DhtNode::FindEndpointsById(NodeId target, EndpointsCallback callback) {
  impl_->FindEndpointsById(target, std::move(callback));
}

void DhtNode::FindLinkedEndpoints(LinkKey link_key,
                                  EndpointsCallback callback) {
  impl_->FindLinkedEndpoints(link_key, std::move(callback));
}

void DhtNode::FindUserData(std::string login, UserDataCallback callback) {
  impl_->FindUserData(std::move(login), std::move(callback));
}

void DhtNode::SendMessage(std::string target_login,
                          std::vector<uint8_t> payload,
                          DeliveryCallback callback) {
  impl_->SendMessage(std::move(target_login), std::move(payload),
                     std::move(callback));
}

void DhtNode::SendBroadcast(std::vector<uint8_t> payload,
                            ResultCallback callback) {
  impl_->SendBroadcast(std::move(payload), std::move(callback));
}

void DhtNode::StoreOfflineMessage(std::string target_login,
                                  std::vector<uint8_t> payload,
                                  DeliveryCallback callback) {
  impl_->StoreOfflineMessage(std::move(target_login), std::move(payload),
                             std::move(callback));
}

void DhtNode::FetchOfflineMessages(ResultCallback callback) {
  impl_->FetchOfflineMessages(std::move(callback));
}

void DhtNode::AnnounceLink(LinkKey link_key,
                           std::optional<std::vector<uint8_t>> file_descriptor,
                           ResultCallback callback) {
  impl_->AnnounceLink(link_key, std::move(file_descriptor),
                      std::move(callback));
}

void DhtNode::FindLinks(LinkKey link_key, LinksCallback callback) {
  impl_->FindLinks(link_key, std::move(callback));
}

void DhtNode::Ping(std::string login, ResultCallback callback) {
  impl_->Ping(std::move(login), std::move(callback));
}

void DhtNode::SetMessageCallback(MessageCallback callback) {
  impl_->SetMessageCallback(std::move(callback));
}

void DhtNode::SetNodeAddedCallback(NodeCallback callback) {
  impl_->SetNodeAddedCallback(std::move(callback));
}

void DhtNode::SetReflectedAddressCallback(
    std::function<void(const TransportAddress&)> callback) {
  impl_->SetReflectedAddressCallback(std::move(callback));
}

void DhtNode::SetFileDescriptorCallback(
    std::function<void(LinkKey, const std::vector<uint8_t>&)> callback) {
  impl_->SetFileDescriptorCallback(std::move(callback));
}

DhtStats DhtNode::GetStats() const {
  return impl_->GetStats();
}

std::vector<NodeRecord> DhtNode::GetContacts() const {
  return impl_->GetContacts();
}

const UserData& DhtNode::local_user_data() const {
  return impl_->local_user_data();
}

}  // namespace dht
}  // namespace webrtc
