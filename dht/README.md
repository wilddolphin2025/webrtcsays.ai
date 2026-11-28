# DHT2 for WebRTC m156

A transport-neutral C++ DHT and messaging library for WebRTC m156. It is built
from the WebRTC m156 task queue, logging, checks, time utilities, and BoringSSL.
There is **no Boost**, no libsodium, and no custom serialization DSL.

The authoritative wire specification is [PROTOCOL.md](PROTOCOL.md).

## What is implemented

* 256-bit Kademlia routing with one bucket per ID bit.
* Node IDs derived from logins with BLAKE2b-256.
* Signed `NodeRecord` identities (Ed25519) and record verification.
* Iterative lookups (`k = 13`, `alpha = 3` by default).
* Replicated user data: arbitrary key/value pairs, versioned and expiring.
* Link announcements for file/resource discovery.
* End-to-end encrypted direct messages with relay support.
* Offline mailbox messages stored in the sender's replicated user data.
* Bootstrap, registration, ping/refresh/expiry maintenance.
* Transport abstraction with:
  * WebRTC DataChannel route addresses;
  * UDP IPv4/IPv6 address encoding;
  * Bluetooth Mesh address encoding;
  * composite dispatch and fragmentation for small-MTU bearers.
* Unit and six-node end-to-end tests.

Not implemented in this library: the actual UDP socket, ICE/DataChannel
plumbing, BLE provisioning, and a BLE Mesh stack. Those are application
adapters; the interfaces and recommended profiles are in the protocol document.

## Build

From the WebRTC checkout root (`src/`):

```bash
gn gen out/m156
autoninja -C out/m156 dht_unittest_bin
./out/m156/dht_dht_unittest_bin
```

Use in a GN target:

```gn
deps = [ "//dht:dht" ]
```

Headers:

```cpp
#include "dht/dht_node.h"
#include "dht/dht_transport.h"
```

## Minimal integration

A `DhtNode` must be created, used, and destroyed on one task queue. All
callbacks run on that queue.

```cpp
#include "dht/dht_node.h"

using namespace webrtc::dht;

class App {
 public:
  explicit App(TaskQueueBase* queue) : node_(queue, MakeConfig()) {
    node_.SetTransport(&transport_);
    node_.SetMessageCallback([](const std::string& from,
                                std::vector<uint8_t> payload) {
      // Application message from `from`.
    });
  }

  void Start() {
    auto result = node_.Start();
    if (result.ok()) {
      node_.Register();
    }
  }

  DhtConfig MakeConfig() {
    DhtConfig config;
    config.login = "alice";
    config.identity_seed = LoadStableSeed();  // 32 bytes
    config.local_addresses = {
        TransportAddress::DataChannel("pc/alice"),
    };
    config.bootstrap_addresses = {
        TransportAddress::DataChannel("pc/gateway"),
    };
    return config;
  }

 private:
  FunctionalDhtTransport transport_{
      [](const TransportAddress& destination, const NodeId&,
         std::span<const uint8_t> frame) {
        // Map `destination` to a DataChannel / UDP socket / BLE mesh model and
        // send one frame.
        return SendOnMyTransport(destination, frame);
      }};
  DhtNode node_;
};
```

Incoming transport messages:

```cpp
void OnDataChannelMessage(const TransportAddress& route,
                          std::span<const uint8_t> frame) {
  // Must be called on the DHT task queue.
  node_.OnTransportFrame(route, frame);
}
```

If a DataChannel message arrives on a network thread, post it:

```cpp
network_thread_->PostTask(
    SafeTask(safety_.flag(), [this, route, frame = std::vector<uint8_t>(
                                                 frame.begin(), frame.end())] {
      node_.OnTransportFrame(route, frame);
    }));
```

## WebRTC DataChannel mapping

Recommended channel settings:

* label `dht2`;
* reliable, ordered, binary messages;
* one DHT frame per message.

Use a stable route id per peer connection:

```cpp
TransportAddress route = TransportAddress::DataChannel(peer_connection_id);
```

`DhtTransport::Send` looks up the data channel for that route and calls
`DataChannelInterface::Send(DataBuffer(frame))`. On receive, call
`OnTransportFrame` with the same route. If the route is not globally dialable,
do not advertise it in a `NodeRecord`, or run a native gateway that maps route
ids to signaling identities.

A gateway is just a `DhtNode` with a `CompositeDhtTransport`:

```cpp
CompositeDhtTransport transports;
transports.SetTransport(AddressKind::kDataChannel, &data_channel_transport);
transports.SetTransport(AddressKind::kUdpIpv4, &udp_transport);
transports.SetTransport(AddressKind::kBleMesh, &ble_transport);
node.SetTransport(&transports);
```

## Bluetooth Mesh

BLE Mesh is supported as a bearer, not as a replacement for the DHT algorithm:

```cpp
BleMeshDhtTransport mesh(
    [](uint16_t network_id, uint16_t unicast,
       std::span<const uint8_t> frame) {
      return MyMeshModelSend(network_id, unicast, frame);
    });
FragmentingDhtTransport fragmenter(&mesh, 300);  // model payload budget
CompositeDhtTransport transports;
transports.SetTransport(AddressKind::kBleMesh, &fragmenter);
node.SetTransport(&transports);

// Incoming mesh model message:
auto complete = fragmenter.OnFrame(source, payload);
if (complete) node.OnTransportFrame(source, *complete);

// From a periodic DHT-queue task:
fragmenter.Expire(TimeMillis());

// Advertise the mesh address:
config.local_addresses.push_back(
    TransportAddress::BleMesh(network_id, unicast_address));
ApplyBleMeshProfile(&config);  // timers, K/alpha, response sizes, limits
```

Recommended mesh tuning is in PROTOCOL.md §11.6. A native gateway with both a
WebRTC DataChannel transport and a BLE Mesh transport lets browser peers reach
a mesh network without putting a BLE stack in the browser.

## Threading and lifetime

* `DhtNode` is not internally locked. Call every public method on the task
  queue passed to the constructor.
* All callbacks run on that queue.
* Do not destroy `DhtNode` from one of its own callbacks. Call `Stop()` and
  destroy it on the queue (for example from a posted task).
* `DhtTransport` and the objects it references must outlive `DhtNode` or be
  detached with `SetTransport(nullptr)` first.

## API overview

```cpp
Result Start();
void Stop();

void SetTransport(DhtTransport* transport);
void SetLocalAddresses(std::vector<TransportAddress> addresses);
void AddBootstrapAddress(TransportAddress address);
bool AddContact(const NodeRecord& record);
void OnTransportFrame(const TransportAddress& source,
                      std::span<const uint8_t> frame);

void Register(ResultCallback callback = nullptr);

void StoreData(std::string key, std::vector<uint8_t> value,
               ResultCallback callback = nullptr);
void LoadData(std::string login, std::string key, DataCallback callback);

void FindNode(std::string login, NodesCallback callback);
void FindNodeById(NodeId target, NodesCallback callback);
void FindEndpoints(std::string login, EndpointsCallback callback);
void FindEndpointsById(NodeId target, EndpointsCallback callback);
void FindLinkedEndpoints(LinkKey link_key, EndpointsCallback callback);
void FindUserData(std::string login, UserDataCallback callback);

void SendMessage(std::string target_login, std::vector<uint8_t> payload,
                 DeliveryCallback callback = nullptr);
void SendBroadcast(std::vector<uint8_t> payload,
                   ResultCallback callback = nullptr);
void StoreOfflineMessage(std::string target_login,
                         std::vector<uint8_t> payload,
                         DeliveryCallback callback = nullptr);
void FetchOfflineMessages(ResultCallback callback = nullptr);

void AnnounceLink(LinkKey link_key,
                  std::optional<std::vector<uint8_t>> file_descriptor,
                  ResultCallback callback = nullptr);
void FindLinks(LinkKey link_key, LinksCallback callback);

void Ping(std::string login, ResultCallback callback = nullptr);

void SetMessageCallback(MessageCallback callback);
void SetNodeAddedCallback(NodeCallback callback);
void SetReflectedAddressCallback(
    std::function<void(const TransportAddress&)> callback);
void SetFileDescriptorCallback(
    std::function<void(LinkKey, const std::vector<uint8_t>&)> callback);

DhtStats GetStats() const;
std::vector<NodeRecord> GetContacts() const;
const UserData& local_user_data() const;
```

## Feature mapping

| Feature | DHT2 status |
| --- | --- |
| Kademlia routing / bucket pings | Implemented. |
| Bootstrap from fixed nodes | Implemented (`bootstrap_addresses` + HELLO). |
| BitTorrent/mDNS/local discovery | Not in the core; use the application's bootstrapper and `AddBootstrapAddress` / `AddContact`. |
| User data store/load | Implemented with versioning and expiry. |
| Offline messages | Implemented with the mailbox-link pattern. |
| Encrypted direct messages | Implemented (X25519 + ChaCha20-Poly1305). |
| Relay | Implemented (`max_relay_hops`, `relay_fanout`). |
| Broadcast | Implemented as repeated encrypted DELIVER (`SendBroadcast`). |
| Link/file announcements | Implemented; file transfer itself is application code. |
| Download manager / CDN | Out of scope for this library; build it on top of links and your transport. |
| LAN contact discovery | Not included; use signaling, mDNS, or a bootstrap node. |
| WebRTC DataChannel transport | Adapter interface documented; provide a `DhtTransport` over `DataChannelInterface`. |
| Bluetooth Mesh transport | Adapter interface + address kind + fragmentation + tuning profile documented. |

## Design and compatibility

This library is an independent specification and implementation:

* canonical binary framing (`DHT2`, version 1);
* NodeRecord format and Ed25519 signatures;
* X25519 + HKDF-SHA256 + ChaCha20-Poly1305 envelopes (BoringSSL);
* WebRTC task queues and time utilities instead of Boost.Asio;
* BLAKE2b-256 via BoringSSL instead of libsodium;
* no wire compatibility with other DHT implementations.

The protocol is documented first so browser, WebRTC, and BLE Mesh
implementations can interoperate without reading the C++ code.
