/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "dht/crypto.h"
#include "dht/dht_node.h"
#include "dht/dht_transport.h"
#include "dht/node_id.h"
#include "dht/protocol.h"
#include "dht/routing_table.h"
#include "dht/wire.h"
#include "rtc_base/physical_socket_server.h"
#include "rtc_base/thread.h"
#include "test/gtest.h"

namespace webrtc {
namespace dht {
namespace {

std::array<uint8_t, 32> Seed(uint8_t value) {
  std::array<uint8_t, 32> seed{};
  for (size_t i = 0; i < seed.size(); ++i) {
    seed[i] = static_cast<uint8_t>(value + i);
  }
  return seed;
}

NodeRecord MakeRecord(std::string login,
                      uint8_t seed_value,
                      uint64_t sequence,
                      std::vector<TransportAddress> addresses = {}) {
  auto identity = Identity::Create(login, Seed(seed_value));
  EXPECT_TRUE(identity.has_value());
  NodeRecord record;
  record.node_id = identity->node_id();
  record.login = std::move(login);
  record.encryption_public_key = identity->encryption_public_key();
  record.signing_public_key = identity->signing_public_key();
  record.sequence = sequence;
  record.addresses = std::move(addresses);
  record.capabilities = kCapabilityRelay | kCapabilityStore;
  EXPECT_TRUE(
      identity->Sign(NodeRecordSigningPayload(record), &record.signature));
  return record;
}

TEST(DhtWireTest, VarintRoundTrip) {
  for (uint64_t value : {uint64_t{0}, uint64_t{1}, uint64_t{127}, uint64_t{128},
                         uint64_t{16384}, uint64_t{0xffffffffffffffffULL}}) {
    ByteWriter writer;
    writer.WriteVarint(value);
    ByteReader reader(writer.data());
    uint64_t decoded = 0;
    EXPECT_TRUE(reader.ReadVarint(&decoded));
    EXPECT_EQ(value, decoded);
    EXPECT_TRUE(reader.empty());
  }
}

TEST(DhtNodeIdTest, Blake2bVector) {
  const std::string input = "abc";
  NodeId id = HashToNodeId(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(input.data()), input.size()));
  EXPECT_EQ(NodeIdToHex(id),
            "bddd813c634239723171ef3fee98579b94964e3bb1cb3e427262c8c068d52319");
}

TEST(DhtNodeIdTest, LoginAndDistance) {
  NodeId a = NodeIdFromLogin("alice");
  NodeId b = NodeIdFromLogin("bob");
  EXPECT_EQ(BucketIndex(a, a), -1);
  EXPECT_GE(BucketIndex(a, b), 0);
  EXPECT_LT(BucketIndex(a, b), 256);
  EXPECT_TRUE(IsCloser(a, b, a));
}

TEST(DhtCryptoTest, DeterministicIdentityAndSignatures) {
  auto first = Identity::Create("alice", Seed(1));
  auto second = Identity::Create("alice", Seed(1));
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(first->node_id(), second->node_id());
  EXPECT_EQ(first->encryption_public_key(), second->encryption_public_key());
  EXPECT_EQ(first->signing_public_key(), second->signing_public_key());

  std::array<uint8_t, 64> signature{};
  const std::string message = "hello";
  EXPECT_TRUE(first->Sign(
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(message.data()),
                               message.size()),
      &signature));
  EXPECT_TRUE(Identity::Verify(
      first->signing_public_key(),
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(message.data()),
                               message.size()),
      signature));
  signature[0] ^= 1;
  EXPECT_FALSE(Identity::Verify(
      first->signing_public_key(),
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(message.data()),
                               message.size()),
      signature));
}

TEST(DhtCryptoTest, EncryptDecrypt) {
  auto alice = Identity::Create("alice", Seed(1));
  auto bob = Identity::Create("bob", Seed(2));
  ASSERT_TRUE(alice.has_value());
  ASSERT_TRUE(bob.has_value());
  const std::vector<uint8_t> plaintext = {1, 2, 3, 4, 5};
  std::vector<uint8_t> envelope;
  ASSERT_TRUE(
      alice->EncryptFor(bob->encryption_public_key(), plaintext, &envelope));
  EXPECT_GT(envelope.size(), plaintext.size());
  std::vector<uint8_t> decrypted;
  ASSERT_TRUE(
      bob->DecryptFrom(alice->encryption_public_key(), envelope, &decrypted));
  EXPECT_EQ(decrypted, plaintext);
  envelope.back() ^= 1;
  EXPECT_FALSE(
      bob->DecryptFrom(alice->encryption_public_key(), envelope, &decrypted));
}

TEST(DhtProtocolTest, NodeRecordSigning) {
  NodeRecord record = MakeRecord(
      "alice", 1, 42, {TransportAddress::UdpIpv4("127.0.0.1", 9000)});
  std::string error;
  EXPECT_TRUE(VerifyNodeRecord(record, &error)) << error;

  NodeRecord tampered = record;
  tampered.sequence += 1;
  EXPECT_FALSE(VerifyNodeRecord(tampered, &error));

  NodeRecord wrong_login = record;
  wrong_login.login = "bob";
  EXPECT_FALSE(VerifyNodeRecord(wrong_login, &error));
}

TEST(DhtProtocolTest, RequestRoundTrip) {
  NodeRecord sender = MakeRecord(
      "alice", 1, 42, {TransportAddress::UdpIpv4("127.0.0.1", 9000)});
  UserData data;
  data.version = 123;
  data.expires_at_ms = 456;
  data.data["key"] = {1, 2, 3};
  MailboxMessage message;
  message.id = RandomMessageId();
  message.target = NodeIdFromLogin("bob");
  message.created_at_ms = 99;
  message.ciphertext = {4, 5, 6};
  data.messages.push_back(message);

  RequestMessage request;
  request.sender = sender;
  request.payload = StoreUserDataRequest{NodeIdFromLogin("bob"), data};
  std::vector<uint8_t> bytes;
  ASSERT_TRUE(EncodeRequest(request, 777, 0, &bytes));
  RequestMessage decoded;
  FrameHeader header;
  ASSERT_TRUE(DecodeRequest(bytes, &decoded, &header));
  EXPECT_EQ(header.transaction_id, 777u);
  EXPECT_EQ(decoded.sender.node_id, sender.node_id);
  EXPECT_EQ(decoded.method(), Method::kStoreUserData);
  const auto& store = std::get<StoreUserDataRequest>(decoded.payload);
  EXPECT_EQ(store.target, NodeIdFromLogin("bob"));
  EXPECT_EQ(store.user_data.data.at("key"), data.data.at("key"));
  ASSERT_EQ(store.user_data.messages.size(), 1u);
  EXPECT_EQ(store.user_data.messages[0].target, message.target);
}

TEST(DhtProtocolTest, ResponseRoundTrip) {
  NodeRecord sender = MakeRecord("alice", 1, 42);
  NodeRecord node = MakeRecord("bob", 2, 7);
  ResponseMessage response;
  response.sender = sender;
  response.status = ResponseStatus::kOk;
  response.nodes = {node};
  response.links = {NodeIdFromLogin("carol")};
  response.reflected = TransportAddress::UdpIpv4("127.0.0.2", 9999);
  response.echo = 55;
  std::vector<uint8_t> bytes;
  ASSERT_TRUE(EncodeResponse(response, 1234, 0, &bytes));
  ResponseMessage decoded;
  FrameHeader header;
  ASSERT_TRUE(DecodeResponse(bytes, &decoded, &header));
  EXPECT_EQ(header.transaction_id, 1234u);
  EXPECT_EQ(decoded.sender.node_id, sender.node_id);
  ASSERT_EQ(decoded.nodes.size(), 1u);
  EXPECT_EQ(decoded.nodes[0].node_id, node.node_id);
  ASSERT_EQ(decoded.links.size(), 1u);
  EXPECT_EQ(decoded.links[0], NodeIdFromLogin("carol"));
  ASSERT_TRUE(decoded.reflected.has_value());
  EXPECT_EQ(*decoded.reflected, *response.reflected);
  ASSERT_TRUE(decoded.echo.has_value());
  EXPECT_EQ(*decoded.echo, 55u);
}

TEST(DhtRoutingTableTest, AddAndClosest) {
  NodeId self = NodeIdFromLogin("self");
  RoutingTableConfig config;
  RoutingTable table(self, config);
  std::vector<NodeRecord> records;
  for (int i = 0; i < 30; ++i) {
    records.push_back(MakeRecord("node" + std::to_string(i),
                                 static_cast<uint8_t>(100 + i), 1));
  }
  for (const NodeRecord& record : records) {
    EXPECT_TRUE(
        table.AddOrUpdate(record, ContactSource::kDirect, 1000, std::nullopt));
  }
  EXPECT_EQ(table.size(), records.size());
  NodeId target = records[3].node_id;
  auto closest = table.Closest(target, 5, false, 1000);
  ASSERT_EQ(closest.size(), 5u);
  EXPECT_EQ(closest.front().record.node_id, target);
  for (size_t i = 1; i < closest.size(); ++i) {
    EXPECT_TRUE(IsCloser(closest[i - 1].record.node_id,
                         closest[i].record.node_id, target));
  }
}

namespace {

struct SimPacket {
  TransportAddress source;
  TransportAddress destination;
  std::vector<uint8_t> bytes;
};

class SimNet;

class SimTransport final : public DhtTransport {
 public:
  SimTransport(SimNet* net, TransportAddress source)
      : net_(net), source_(std::move(source)) {}

  bool Send(const TransportAddress& destination,
            const NodeId& /*destination_id*/,
            std::span<const uint8_t> frame) override;

 private:
  SimNet* net_;
  TransportAddress source_;
};

class SimNet {
 public:
  struct Entry {
    uint64_t id = 0;
    TransportAddress address;
    std::unique_ptr<DhtNode> node;
    std::unique_ptr<SimTransport> transport;
    std::unique_ptr<FragmentingDhtTransport> fragmenter;
  };

  DhtNode* AddNode(uint64_t id,
                   std::string login,
                   uint8_t seed,
                   std::vector<TransportAddress> bootstrap) {
    DhtConfig config;
    config.login = std::move(login);
    std::array<uint8_t, 32> identity_seed = Seed(seed);
    config.identity_seed.assign(identity_seed.begin(), identity_seed.end());
    config.local_addresses = {TransportAddress::Simulated(id)};
    config.bootstrap_addresses = std::move(bootstrap);
    config.auto_register = false;
    config.auto_fetch_offline = false;
    config.swarm_name.clear();
    config.ping_interval_ms = 3600 * 1000;
    config.refresh_interval_ms = 3600 * 1000;
    config.expire_interval_ms = 3600 * 1000;
    config.request_timeout_ms = 60000;
    config.lookup.k = 5;
    config.lookup.alpha = 3;
    config.lookup.candidate_limit = 20;
    config.max_relay_hops = 1;
    auto entry = std::make_unique<Entry>();
    entry->id = id;
    entry->address = TransportAddress::Simulated(id);
    entry->transport = std::make_unique<SimTransport>(this, entry->address);
    // Exercise the small-MTU path used by BLE Mesh.
    entry->fragmenter =
        std::make_unique<FragmentingDhtTransport>(entry->transport.get(), 300);
    entry->node =
        std::make_unique<DhtNode>(Thread::Current(), std::move(config));
    entry->node->SetTransport(entry->fragmenter.get());
    DhtNode* result = entry->node.get();
    entries_[id] = std::move(entry);
    return result;
  }

  void Send(const TransportAddress& source,
            const TransportAddress& destination,
            std::span<const uint8_t> frame) {
    SimPacket packet;
    packet.source = source;
    packet.destination = destination;
    packet.bytes.assign(frame.begin(), frame.end());
    queue_.push_back(std::move(packet));
  }

  void Drain() {
    size_t guard = 0;
    while (!queue_.empty() && guard++ < 10000) {
      SimPacket packet = std::move(queue_.front());
      queue_.pop_front();
      uint64_t id = AddressId(packet.destination);
      auto it = entries_.find(id);
      if (it == entries_.end()) {
        continue;
      }
      auto complete =
          it->second->fragmenter->OnFrame(packet.source, packet.bytes);
      if (complete) {
        it->second->node->OnTransportFrame(packet.source, *complete);
      }
    }
  }

  DhtNode* node(uint64_t id) {
    auto it = entries_.find(id);
    return it == entries_.end() ? nullptr : it->second->node.get();
  }

  static uint64_t AddressId(const TransportAddress& address) {
    if (address.kind != AddressKind::kSimulated || address.bytes.size() != 8) {
      return 0;
    }
    uint64_t result = 0;
    for (uint8_t byte : address.bytes) {
      result = (result << 8) | byte;
    }
    return result;
  }

 private:
  std::map<uint64_t, std::unique_ptr<Entry>> entries_;
  std::deque<SimPacket> queue_;
};

bool SimTransport::Send(const TransportAddress& destination,
                        const NodeId& /*destination_id*/,
                        std::span<const uint8_t> frame) {
  net_->Send(source_, destination, frame);
  return true;
}

}  // namespace

TEST(DhtTransportTest, BleMeshProfile) {
  DhtConfig config;
  ApplyBleMeshProfile(&config);
  EXPECT_EQ(config.lookup.k, 5u);
  EXPECT_EQ(config.lookup.alpha, 1u);
  EXPECT_LE(config.max_nodes_per_response, 3u);
  EXPECT_GE(config.request_timeout_ms, 10000);
  EXPECT_NE(config.capabilities & kCapabilityBleMesh, 0u);
}

TEST(DhtTransportTest, BleMeshAddress) {
  TransportAddress address = TransportAddress::BleMesh(0x1234, 0x0007);
  EXPECT_EQ(address.kind, AddressKind::kBleMesh);
  ASSERT_EQ(address.bytes.size(), 4u);
  EXPECT_EQ(address.ToString(), "blemesh:4660/7");
}

TEST(DhtTransportTest, BleMeshBearer) {
  uint16_t captured_network = 0;
  uint16_t captured_unicast = 0;
  std::vector<uint8_t> captured;
  BleMeshDhtTransport transport([&](uint16_t network_id, uint16_t unicast,
                                    std::span<const uint8_t> frame) {
    captured_network = network_id;
    captured_unicast = unicast;
    captured.assign(frame.begin(), frame.end());
    return true;
  });
  std::vector<uint8_t> frame = {9, 8, 7};
  EXPECT_TRUE(transport.Send(TransportAddress::BleMesh(0x1234, 0x0007),
                             NodeId{}, frame));
  EXPECT_EQ(captured_network, 0x1234);
  EXPECT_EQ(captured_unicast, 0x0007);
  EXPECT_EQ(captured, frame);
  EXPECT_FALSE(transport.Send(TransportAddress::Simulated(1), NodeId{}, frame));
}

TEST(DhtTransportTest, FragmentationRoundTrip) {
  struct CaptureTransport final : public DhtTransport {
    bool Send(const TransportAddress& /*destination*/,
              const NodeId& /*destination_id*/,
              std::span<const uint8_t> frame) override {
      frames.emplace_back(frame.begin(), frame.end());
      return true;
    }
    std::vector<std::vector<uint8_t>> frames;
  };

  CaptureTransport capture;
  FragmentingDhtTransport sender(&capture, 20);
  std::vector<uint8_t> frame;
  for (uint8_t i = 0; i < 100; ++i) {
    frame.push_back(i);
  }
  EXPECT_TRUE(sender.Send(TransportAddress::Simulated(1), NodeId{}, frame));
  ASSERT_GT(capture.frames.size(), 1u);
  for (const auto& fragment : capture.frames) {
    EXPECT_LE(fragment.size(), 20u);
  }

  FragmentingDhtTransport receiver(nullptr, 20);
  TransportAddress source = TransportAddress::Simulated(2);
  std::optional<std::vector<uint8_t>> result;
  for (auto it = capture.frames.rbegin(); it != capture.frames.rend(); ++it) {
    auto partial = receiver.OnFrame(source, *it);
    if (partial) {
      result = std::move(partial);
    }
  }
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, frame);
}

TEST(DhtTransportTest, CompositeDispatch) {
  class CountingTransport final : public DhtTransport {
   public:
    explicit CountingTransport(bool result) : result_(result) {}
    bool Send(const TransportAddress& /*destination*/,
              const NodeId& /*destination_id*/,
              std::span<const uint8_t> /*frame*/) override {
      ++calls;
      return result_;
    }
    int calls = 0;
    bool result_;
  };
  CountingTransport udp(true);
  CountingTransport ble(false);
  CompositeDhtTransport composite;
  composite.SetTransport(AddressKind::kUdpIpv4, &udp);
  composite.SetTransport(AddressKind::kBleMesh, &ble);
  std::vector<uint8_t> frame = {1, 2, 3};
  EXPECT_TRUE(composite.Send(TransportAddress::UdpIpv4("127.0.0.1", 1),
                             NodeId{}, frame));
  EXPECT_FALSE(
      composite.Send(TransportAddress::BleMesh(1, 2), NodeId{}, frame));
  EXPECT_EQ(udp.calls, 1);
  EXPECT_EQ(ble.calls, 1);
}

TEST(DhtNodeIntegrationTest, DiscoverStoreAndMessage) {
  PhysicalSocketServer socket_server;
  Thread thread(&socket_server);
  ASSERT_TRUE(thread.Start());
  thread.BlockingCall([&] {
    SimNet net;
    std::vector<TransportAddress> bootstrap = {TransportAddress::Simulated(0)};
    DhtNode* node0 = net.AddNode(0, "node0", 1, {});
    std::vector<DhtNode*> nodes = {node0};
    for (uint64_t i = 1; i < 6; ++i) {
      nodes.push_back(net.AddNode(i, "node" + std::to_string(i),
                                  static_cast<uint8_t>(i + 1), bootstrap));
    }
    for (DhtNode* node : nodes) {
      EXPECT_TRUE(node->Start().ok());
    }
    net.Drain();

    int registrations = 0;
    for (DhtNode* node : nodes) {
      node->Register([&](const Result&) { ++registrations; });
      net.Drain();
    }
    net.Drain();
    EXPECT_EQ(registrations, static_cast<int>(nodes.size()));

    std::vector<uint8_t> value = {10, 20, 30, 40};
    bool stored = false;
    nodes[0]->StoreData("profile", value,
                        [&](const Result& result) { stored = result.ok(); });
    net.Drain();
    EXPECT_TRUE(stored) << "store result was not successful";

    std::vector<uint8_t> loaded;
    bool loaded_ok = false;
    nodes[3]->LoadData("node0", "profile",
                       [&](const Result& result, std::vector<uint8_t> data) {
                         loaded_ok = result.ok();
                         loaded = std::move(data);
                       });
    net.Drain();
    EXPECT_TRUE(loaded_ok);
    EXPECT_EQ(loaded, value);

    std::vector<uint8_t> incoming;
    nodes[4]->SetMessageCallback(
        [&](const std::string& sender, std::vector<uint8_t> payload) {
          EXPECT_EQ(sender, "node0");
          incoming = std::move(payload);
        });
    bool sent = false;
    nodes[0]->SendMessage(
        "node4", {7, 8, 9},
        [&](const Result& result, bool /*relayed*/) { sent = result.ok(); });
    net.Drain();
    EXPECT_TRUE(sent);
    EXPECT_EQ(incoming, (std::vector<uint8_t>{7, 8, 9}));

    LinkKey file_key = LinkKeyFromString("file-1");
    bool announced = false;
    nodes[0]->AnnounceLink(
        file_key, std::vector<uint8_t>{1, 2, 3},
        [&](const Result& result) { announced = result.ok(); });
    net.Drain();
    EXPECT_TRUE(announced);
    std::vector<TransportAddress> linked_endpoints;
    bool linked_ok = false;
    nodes[3]->FindLinkedEndpoints(
        file_key,
        [&](const Result& result, std::vector<TransportAddress> addresses) {
          linked_ok = result.ok();
          linked_endpoints = std::move(addresses);
        });
    net.Drain();
    EXPECT_TRUE(linked_ok);
    EXPECT_NE(std::find(linked_endpoints.begin(), linked_endpoints.end(),
                        TransportAddress::Simulated(0)),
              linked_endpoints.end());

    std::vector<uint8_t> broadcast_payload;
    nodes[2]->SetMessageCallback(
        [&](const std::string& /*sender*/, std::vector<uint8_t> payload) {
          broadcast_payload = std::move(payload);
        });
    bool broadcast_ok = false;
    nodes[0]->SendBroadcast(
        {1, 1}, [&](const Result& result) { broadcast_ok = result.ok(); });
    net.Drain();
    EXPECT_TRUE(broadcast_ok);
    EXPECT_EQ(broadcast_payload, (std::vector<uint8_t>{1, 1}));

    int offline_deliveries = 0;
    std::vector<uint8_t> offline_payload;
    nodes[4]->SetMessageCallback(
        [&](const std::string& sender, std::vector<uint8_t> payload) {
          ++offline_deliveries;
          offline_payload = std::move(payload);
        });
    bool offline_stored = false;
    nodes[0]->StoreOfflineMessage("node4", {42, 43},
                                  [&](const Result& result, bool /*relayed*/) {
                                    offline_stored = result.ok();
                                  });
    net.Drain();
    EXPECT_TRUE(offline_stored);
    nodes[4]->FetchOfflineMessages([&](const Result&) {});
    net.Drain();
    EXPECT_EQ(offline_deliveries, 1);
    EXPECT_EQ(offline_payload, (std::vector<uint8_t>{42, 43}));
  });
  thread.Stop();
}

}  // namespace
}  // namespace dht
}  // namespace webrtc
