# DHT2 Protocol, version 1

Status: **stable draft for the WebRTC m156 implementation in `src/dht`**.

This is the specification for a Kademlia-style DHT and messaging layer
designed to run inside WebRTC applications (native C++, browser, or a native
gateway) and, through a transport adapter, over Bluetooth Mesh.

It is **not wire compatible** with other DHT implementations. The functional
goals are similar, but the framing, serialization, identity, cryptography, and
message set are new.

---

## Contents

1. Terminology
2. Design summary
3. Cryptography
4. Transport model
5. Encoding
6. Frame format
7. Data structures
8. Methods
9. Algorithms
10. WebRTC binding
11. BLE Mesh binding
12. Versioning and extensibility
13. Security considerations
14. Test vectors
15. C++ implementation map
16. References

---

## 1. Terminology

| Term | Meaning |
| --- | --- |
| Node | One DHT participant. |
| Node ID | 256-bit BLAKE2b digest of the node's login. |
| Login | Application visible UTF-8 name. Max 255 bytes. |
| Record | Signed `NodeRecord`: id, login, keys, endpoints, capabilities. |
| Contact | A record plus local liveness/score state. |
| Link | Association between a 256-bit link key and nodes that own it. |
| UserData | Replicated record owned by one node: key/value data and mailbox. |
| Frame | One complete DHT2 protocol message. |
| Transport address | Opaque, typed address of a peer on a transport. |
| K | Number of closest nodes in a lookup / bucket size. |
| Alpha | Number of parallel requests in a lookup. |

All multi-byte integers are **big endian**. Collections and byte strings are
length-prefixed with an **unsigned LEB128** integer. There are no floats, no
JSON, and no platform-dependent layouts.

---

## 2. Design summary

* 256-bit Kademlia routing, one k-bucket per ID bit.
* Node ID is `BLAKE2b-256(UTF-8(login))`. This preserves the original
  login-addressable model and makes `find(login)` a single hash.
* Every peer record is signed with Ed25519. X25519 is used for message
  encryption. X25519 and Ed25519 keys are derived from one 32-byte seed.
* DHT messages are transport independent. One DHT frame is one datagram /
  DataChannel message / BLE Mesh access message.
* Direct messages are end-to-end encrypted. Relays only see the target node ID
  and ciphertext.
* Offline messages use a **mailbox link**: the sender stores the encrypted
  message in its own replicated `UserData` and announces a link from the
  recipient's node ID to the sender's node ID. The recipient resolves the link,
  fetches the sender's user data, and decrypts the messages addressed to it.
* `UserData` is versioned by Unix milliseconds and has an absolute expiry so
  replicas can garbage collect without a global clock protocol.
* All DHT data is public metadata except message payloads. See §13.

---

## 3. Cryptography

### 3.1 Identity derivation

Inputs:

* `login`: UTF-8 bytes, 1..255 bytes.
* `seed`: 32 bytes. Applications should persist it in secure storage.

```
ed25519_seed = HKDF-SHA256(ikm=seed, salt="DHT2/identity/v1",
                           info="ed25519", L=32)
x25519_seed  = HKDF-SHA256(ikm=seed, salt="DHT2/identity/v1",
                           info="x25519", L=32)

signing_key_pair = Ed25519(ed25519_seed)
encryption_key_pair = X25519(x25519_seed)
node_id = BLAKE2b-256(login)
```

`HKDF-SHA256` is RFC 5869. `Ed25519` is RFC 8032. `X25519` is RFC 7748.
The public keys are the raw 32-byte encodings.

The node ID is **not** derived from the public key. A record proves that its
owner controls the advertised signing key, but it does not prove that the login
belongs to that owner. Deployments that need account ownership should bind
`login -> signing key` in an authenticated directory or signaling service.
This is the same trust limitation as the original DHT, made explicit.

### 3.2 NodeRecord signature

`NodeRecord` is signed by `signing_public_key` with Ed25519. The signature is
64 bytes over the following canonical byte string:

```
string  "DHT2/record/v1"        // LEB128 length 14 + bytes
raw     node_id[32]
string  login
raw     encryption_public_key[32]
raw     signing_public_key[32]
u64     sequence
varint  address_count
repeat address_count times:
    u8      address_kind
    bytes   address_bytes       // LEB128 length + bytes
u32     capabilities
```

The signature field itself is excluded. Receivers MUST reject a record when:

* `login` is empty or longer than 255 bytes;
* `node_id != BLAKE2b-256(login)`;
* more than 8 addresses are present;
* an address is longer than 256 bytes;
* the Ed25519 signature does not verify.

### 3.3 Message envelope

Every application message (direct or mailbox) is encrypted to the recipient's
X25519 public key.

```
envelope =
    u8      version = 1
    raw     ephemeral_public_key[32]
    raw     nonce[12]
    bytes   ciphertext || tag[16]        // ChaCha20-Poly1305
```

Sender `S` encrypting for recipient `R`:

```
eph = fresh X25519 key pair
eph_shared    = X25519(eph.private, R.public)
static_shared = X25519(S.private, R.public)
ikm           = eph_shared || static_shared          // 64 bytes
salt          = S.public || R.public                 // 64 bytes
key           = HKDF-SHA256(ikm, salt, "DHT2/message/v1", 32)
aad           = "DHT2/envelope/v1" || S.public || R.public
ciphertext    = ChaCha20-Poly1305-Seal(key, nonce, aad, plaintext)
```

Recipient reverses with:

```
eph_shared    = X25519(R.private, ephemeral_public_key)
static_shared = X25519(R.private, S.public)
```

The sender's static key is mixed in, so only the holder of the sender private
key can produce an envelope that decrypts under `S.public`. The ephemeral key
provides forward secrecy for the message payload. Relays see only ciphertext.

Nonces are 12 random bytes. Keys MUST be rejected if the X25519 shared secret
is all zero (low-order point). The AEAD tag is 16 bytes.

---

## 4. Transport model

`DhtNode` does not open sockets and does not perform ICE. The application
supplies a `DhtTransport`:

```
bool Send(TransportAddress destination,
          NodeId destination_id,
          span<const uint8_t> frame);
```

and delivers received frames to:

```
DhtNode::OnTransportFrame(TransportAddress source, span<const uint8_t> frame);
```

A frame is atomic. Do not split a frame across transport messages unless a
fragmentation shim reassembles it before `OnTransportFrame` (see §12.3).

### 4.1 Address kinds

| Kind | Name | Bytes | Meaning |
| ---: | --- | --- | --- |
| 0 | `udp4` | 6 | 4-byte IPv4 + 2-byte port, big endian. |
| 1 | `udp6` | 18 | 16-byte IPv6 + 2-byte port, big endian. |
| 2 | `datachannel` | 0..256 | Application route id, usually UTF-8. |
| 3 | `opaque` | 0..256 | Application defined. |
| 4 | `blemesh` | 4 | 2-byte network id + 2-byte mesh unicast, big endian. |
| 200 | `simulated` | 8 | Test transport only. |
| 128..255 | app | 0..256 | Application defined. |

Kinds 5..127 are reserved for future versions. Receivers SHOULD keep unknown
application kinds as opaque data and let the transport decide what to do.

### 4.2 Reflection

When a request is received, the responder includes the observed source address
in the response's `reflected` field. The requester may add it to its local
address set if it is a UDP address. This is how NAT bindings are learned. A
WebRTC/BLE route id may also be reflected; the application decides whether it
is globally useful.

### 4.3 Limits

| Limit | Value |
| --- | ---: |
| Max frame | 262144 bytes (256 KiB) |
| Max login | 255 bytes |
| Max addresses per record | 8 |
| Max address bytes | 256 |
| Max records per response | 40 |
| Max links per response | 50 |
| Max data entries per UserData | 1024 |
| Max store key | 255 bytes |
| Max data value | 65536 bytes |
| Max mailbox messages | 64 |
| Max ciphertext | 131072 bytes |
| Max error text | 1024 bytes |

Implementations may impose smaller local limits, but MUST NOT exceed these
limits when sending. The C++ implementation exposes smaller practical limits
through `DhtConfig`.

---

## 5. Encoding

### 5.1 Primitives

* `u8`, `u16`, `u32`, `u64`: unsigned big endian.
* `varint`: unsigned LEB128. 7 data bits per byte, bit 7 = continuation.
  Zero is encoded as `0x00`. Values are limited to 64 bits; a decoder MUST
  reject encodings that overflow or that use more than 10 bytes.
* `bytes`: `varint length` followed by exactly `length` bytes.
* `string`: `bytes` containing UTF-8. No Unicode normalization is performed.
* `array<T>`: `varint count` followed by `count` encoded values.
* `optional<T>`: `u8 present` (`0` or `1`), followed by `T` when present.
* Enumerations are a `u8` on the wire.

Decoders MUST reject trailing bytes and unknown enum values unless explicitly
stated. This keeps version negotiation unambiguous.

### 5.2 Canonical form

There is exactly one encoding for every value. A sender MUST use the shortest
varint form, fixed-width fields as specified, and the declared field order.
Receivers are not required to re-encode values, but may treat non-canonical
input as invalid.

---

## 6. Frame format

### 6.1 Header (16 bytes)

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 4 | magic `"DHT2"` |
| 4 | 1 | version `1` |
| 5 | 1 | type: `1` = request, `2` = response |
| 6 | 2 | flags (currently 0; reserved) |
| 8 | 8 | transaction ID |
| 16 | ... | body |

Transaction IDs are 64-bit values chosen by the requester. They SHOULD be
random or monotonically increasing with a random start. Zero is allowed but
not recommended. A response MUST echo the request's transaction ID.

### 6.2 Request body

```
NodeRecord  sender
u8          method
...         method-specific payload
```

`method` values are defined in §8.

### 6.3 Response body

Every response contains all fields in this order:

```
NodeRecord              sender
u8                      status
string                  error
varint                  node_count
NodeRecord[node_count]  nodes
u8                      has_user_data
UserData                user_data            // if has_user_data = 1
u8                      has_owner
NodeRecord              owner                // if has_owner = 1
u8                      has_target
NodeRecord              target               // if has_target = 1
varint                  link_count
NodeId[link_count]      links
u8                      has_reflected
TransportAddress        reflected            // if has_reflected = 1
u8                      has_echo
u64                     echo                 // if has_echo = 1
```

Semantics:

* `nodes`: up to the configured limit, usually the closest known records to
  the request target. Sorted by XOR distance is recommended.
* `user_data`: present for `FIND_USER_DATA` when the responder owns or caches
  the target's record.
* `owner`: the record of the owner of `user_data`, when known. This is required
  for mailbox decryption when the response comes from a replica rather than
  from the owner itself.
* `target`: the record named by the request target, when the responder knows
  it. Used by `FIND_NODE` to short-circuit a lookup.
* `links`: node IDs that announced the requested link key.
* `reflected`: the source address observed by the responder.
* `echo`: PING nonce.

### 6.4 Status codes

| Code | Name | Meaning |
| ---: | --- | --- |
| 0 | `OK` | Request accepted. |
| 1 | `NOT_FOUND` | No route / target not known. |
| 2 | `INVALID_REQUEST` | Malformed or semantically invalid. |
| 3 | `FORBIDDEN` | Signature/authorization failure. |
| 4 | `LIMIT_EXCEEDED` | Local resource limit. |
| 5 | `INTERNAL_ERROR` | Unexpected local failure. |
| 6 | `FORWARDED` | DELIVER was accepted by a relay. |

Requests that receive no response are considered timed out. The reference
implementation uses a 3-second timeout by default; BLE Mesh profiles use much
longer values.

---

## 7. Data structures

### 7.1 NodeRecord

```
raw      node_id[32]
string   login
raw      encryption_public_key[32]   // X25519
raw      signing_public_key[32]      // Ed25519
u64      sequence
varint   address_count
repeat address_count times:
    u8       address_kind
    bytes    address_bytes
u32      capabilities
raw      signature[64]               // Ed25519
```

`sequence` is a per-node monotonic counter. The reference implementation sets
it to max(current Unix ms, previous + 1). A newer record replaces an older one
with the same node ID. Equal sequence records are merged only when the local
copy has no addresses and the new copy does.

Capabilities:

| Bit | Name | Meaning |
| ---: | --- | --- |
| 0 | `RELAY` | May forward DELIVER. |
| 1 | `STORE` | May store replicated UserData. |
| 2 | `MAILBOX` | Supports mailbox messages. |
| 3 | `FILE` | Supports file link descriptors. |
| 4 | `DATACHANNEL` | Reachable over WebRTC DataChannel routes. |
| 5 | `BLE_MESH` | Reachable over Bluetooth Mesh. |

Unknown bits are ignored.

### 7.2 TransportAddress

```
u8      kind
bytes   value
```

The value format for each kind is defined in §4.1.

### 7.3 UserData

```
u64      version                 // Unix ms, monotonic per owner
u64      expires_at_ms           // absolute Unix ms; 0 = no expiry
varint   data_count
repeat data_count times:
    string  key
    bytes   value
varint   message_count
repeat message_count times:
    raw     message_id[16]
    raw     target_node_id[32]
    u64     created_at_ms
    bytes   ciphertext          // §3.3 envelope
```

`version` and `expires_at_ms` are unsigned 64-bit on the wire. The reference
implementation stores them as `int64_t`; valid values are `0..INT64_MAX`.
Replicas MUST discard an entry when `expires_at_ms != 0` and the current time
is greater than or equal to it.

`data` is a sorted map on the wire; the reference implementation sorts keys
lexicographically (std::map). Receivers should treat duplicate keys as invalid.

### 7.4 MailboxMessage

The encrypted payload is addressed to `target_node_id`. `message_id` is random
and used for deduplication. For a message stored in the sender's own
`UserData`, the owner record is the sender's record; `owner` in the response
provides the sender's X25519 key.

---

## 8. Methods

All requests contain the sender's signed `NodeRecord`. All responses contain
the responder's signed record. Request and response bodies are mutually
exclusive; a response never contains a method byte.

| ID | Method | Request payload | Typical response fields |
| ---: | --- | --- | --- |
| 1 | `HELLO` | none | `nodes` closest to sender |
| 2 | `PING` | `u64 nonce` | `echo = nonce`, `nodes` |
| 3 | `FIND_NODE` | `NodeId target` | `target`, `nodes` |
| 4 | `FIND_USER_DATA` | `NodeId target` | `user_data`, `owner`, `nodes` |
| 5 | `FIND_LINKS` | `LinkKey link_key` | `links`, `nodes` |
| 6 | `STORE_USER_DATA` | `NodeId target`, `UserData` | `nodes` |
| 7 | `ANNOUNCE_LINK` | `LinkKey`, optional `bytes file_descriptor` | `nodes` |
| 8 | `DELIVER` | `NodeRecord origin`, `NodeId target`, `raw message_id[16]`, `u8 hops`, `bytes ciphertext` | status, no user data |

### 8.1 HELLO

Sent to a bootstrap address or a newly connected peer. The responder adds the
sender to its routing table and returns the closest records it knows to the
sender's node ID. `HELLO` is the peer discovery primitive; it supersedes
`PEER_DISCOVERY_REQUEST`.

### 8.2 PING

Liveness check. `echo` MUST equal the request nonce. The responder also returns
closest records. Used to update score, RTT, and online state.

### 8.3 FIND_NODE

Iterative lookup for a node. If the responder is the target, or has the target
in its routing table, it returns the target record in `target`. It always
returns up to the configured number of closest records.

### 8.4 FIND_USER_DATA

Returns the owner's replicated `UserData` when the responder is the owner or
has a cached replica. `owner` is set when known. The response is still `OK`
when no data is found; absence is represented by `has_user_data = 0`. An
implementation may use `NOT_FOUND`, but the reference implementation returns
`OK` with the closest nodes.

### 8.5 FIND_LINKS

Returns node IDs that announced `link_key`, up to local limits. An empty list
is a valid `OK` response.

### 8.6 STORE_USER_DATA

Stores a replica of `UserData` under `target` (the owner's node ID). The
responder MUST reject expired data with `INVALID_REQUEST`. If `target` equals
the responder's own node ID, it merges the data into its local record rather
than treating it as a replica. Response `nodes` are the closest records to
`target` so the sender can continue replication.

### 8.7 ANNOUNCE_LINK

Records that the sender owns `link_key`. The responder stores
`sender.node_id` in its local link table. `file_descriptor` is opaque
application data (for example a file descriptor serialized by the application)
and is not interpreted by the DHT. A file-capable node may surface it to the
application. Response `nodes` are closest to `link_key`, allowing replication
of the announcement.

Link table behavior (reference implementation):

* maximum 1000 link keys;
* maximum 50 node IDs per key;
* newest announcement moves to the back; duplicates are removed;
* entries expire after 1 hour (`link_ttl_ms`) unless refreshed.

### 8.8 DELIVER

End-to-end encrypted message delivery, direct or relayed.

* `origin`: the original sender's signed record. It MUST be preserved by
  relays.
* `target`: recipient node ID.
* `message_id`: random 16 bytes, deduplicated by the recipient.
* `hops`: starts at 0; a relay increments it.
* `ciphertext`: an envelope from §3.3, encrypted to the target's X25519 key.

On receipt:

1. Verify `origin`.
2. If `target` is this node: decrypt, deduplicate by `message_id`, invoke the
   application callback, return `OK`.
3. Otherwise, if `hops >= max_relay_hops`, return `NOT_FOUND`.
4. Otherwise find a route to `target`, forward the same `origin`,
   `message_id`, and `ciphertext` with `hops + 1`, and return `FORWARDED`.
   If no route exists, return `NOT_FOUND`.

A forwarded message produces a new DHT request with a new transaction ID. The
original requester treats `FORWARDED` as successful relay acceptance.

---

## 9. Algorithms

### 9.1 Routing table

* 256 buckets, one for each bit position.
* `bucket(target) = number of leading bits that are equal in self_id and
  target.id`. This is the position of the most significant set bit of the XOR
  distance. `self` is excluded and has index -1.
* Each bucket holds up to K = 20 live contacts.
* Up to 40 replacement contacts are kept per bucket.
* A contact has score `[-5, +5]`, `last_seen`, `last_ping`, `rtt`,
  `consecutive_failures`, `online`, advertised addresses, and observed
  addresses.
* Direct/forced contact sets `online = true` and updates `last_seen`.
  Indirect contacts are not marked online until they respond.
* Success: score `+1` (cap 5), failures 0, online true.
* Timeout: score `-1` (floor -5), failures +1. At 10 consecutive failures the
  contact is considered offline.
* A contact is online if `online && now - last_seen <= online_threshold`
  (default 10 minutes).
* A contact is expired after `contact_expiry` without activity (default 120
  hours) and is removed. Replacement contacts fill the bucket.
* `closest(target, N)` sorts live contacts by XOR distance and returns N. The
  reference implementation uses a linear scan; this is acceptable for the
  expected table sizes.

### 9.2 Iterative lookup

Configuration defaults:

| Parameter | Value |
| --- | ---: |
| K (`lookup.k`) | 13 |
| Alpha (`lookup.alpha`) | 3 |
| Max requests | 100 |
| Candidate limit | 40 |
| Response records | 20 |

Algorithm:

1. Seed candidates with the closest live routing-table records. If looking up
   user data, seed the best local cache value.
2. Keep candidates sorted by XOR distance to the target. Only the K closest
   non-failed candidates are eligible.
3. While fewer than alpha requests are in flight and the K closest set
   contains an unqueried candidate, send the lookup request.
4. On response:
   * mark the candidate responded;
   * update the routing table with the responder's record;
   * add returned nodes as candidates (deduplicated, bounded);
   * record `target`, `user_data`, `owner`, or `links` as applicable;
   * for `FIND_USER_DATA`, keep the highest `version`;
   * run the progress callback.
5. On timeout, mark the candidate failed and continue.
6. Finish when no eligible candidate remains and no request is in flight, or
   after the request limit. `closest` is the list of responders among the K
   closest candidates, sorted by distance.

A lookup that receives no response returns `no_peers`/`timeout` to the caller.

### 9.3 Bootstrap and registration

1. `Start()` builds and signs the local record and sends `HELLO` to every
   configured bootstrap address.
2. A `HELLO`/response adds the first contacts. The reference implementation
   schedules `Register()` after the first inbound contact when
   `auto_register` is true.
3. `Register()`:
   * runs `FIND_USER_DATA(self_id)`;
   * merges any remote replica into the local record (local keys win for data,
     message IDs are deduplicated);
   * bumps version and expiry;
   * runs `FIND_NODE(self_id)` and sends `STORE_USER_DATA` to up to
     `store_replication_factor` (default 8) responders;
   * announces the configured swarm link (`BLAKE2b-256("DHT2/LINK/" +
     swarm_name)`) if enabled;
   * optionally fetches offline messages.

### 9.4 Store and load data

`STORE_DATA(key, value)`:

1. Validate key/value limits.
2. Insert or replace `UserData.data[key]`.
3. Bump version and expiry (`now + user_data_ttl`, extended by mailbox TTL when
   messages exist).
4. Lookup the owner node ID and send `STORE_USER_DATA` to the closest
   responders.
5. `OK` if at least one replica accepted; `NO_PEERS` if there were no
   responders.

`LOAD_DATA(login, key)`:

1. If `login` is self, read the local record.
2. Otherwise lookup `FIND_USER_DATA(node_id(login))`, keep the highest version,
   cache it, and return `data[key]`. Missing key returns `NOT_FOUND`.

### 9.5 Links and files

`ANNOUNCE_LINK(link_key, descriptor?)` records the announcement in the owner's
local link table and looks up nodes closest to `link_key`, then sends
`ANNOUNCE_LINK` to them. The local copy lets the owner answer `FIND_LINKS`
directly. `FIND_LINKS(link_key)` merges local and lookup
results into a deduplicated node ID list.

File transfer is application-defined. The reference behavior is:

1. The application splits/encodes a file descriptor.
2. `link_key = BLAKE2b-256(descriptor_bytes)`.
3. The owner announces `link_key` with the descriptor as opaque bytes.
4. A downloader calls `FIND_LINKS(link_key)` to discover peers and connects to
   them over the same or another transport.

The DHT itself does not transfer file bytes.

### 9.6 Direct messages

`SEND_MESSAGE(target_login, payload)`:

1. Resolve the target record from the routing table or with `FIND_NODE`.
2. If not found, return `NOT_FOUND`; the sender cannot encrypt without the
   target's X25519 key.
3. Encrypt the payload to the target key; build `DELIVER` with
   `origin = self`, random `message_id`, `hops = 0`.
4. Send to up to 3 target addresses. The first `OK` or `FORWARDED` response
   wins.
5. If all direct addresses fail, relay to up to `relay_fanout` (default 3)
   closest contacts. The first `FORWARDED` or `OK` wins.
6. The callback reports `relayed = true` when a relay accepted the message.

The recipient deduplicates by `message_id` and invokes the message callback
with the origin login and plaintext.

`SEND_BROADCAST` is an application convenience: the node sends the same
encrypted DELIVER to every online contact (bounded by the implementation). It
has no separate wire message and no delivery guarantee.

### 9.7 Offline mailbox

The sender stores the message in **its own** replicated `UserData`, not in the
target's record:

1. Resolve the target record and encrypt the payload to the target key.
2. Create a `MailboxMessage` with `target = target_node_id`,
   `created_at_ms = now`, random `message_id`.
3. Add it to `self_data.messages` (newest first, max 64).
4. Bump version and expiry. Mailbox messages extend the expiry to at least
   `now + mailbox_ttl` (default 7 days).
5. Replicate `self_data` with `STORE_USER_DATA`.
6. Announce a link whose key is the target node ID and whose value is the
   sender's node ID (`ANNOUNCE_LINK(target_id)`).

Recipient fetch:

1. `FIND_LINKS(self_id)` returns sender node IDs.
2. For each sender, `FIND_USER_DATA(sender_id)` returns the sender's record
   (owner) and messages.
3. For each message with `target == self_id` and an unseen `message_id`,
   decrypt with `owner.encryption_public_key` and invoke the callback.
4. Mark the message ID seen (bounded LRU) so duplicates from multiple replicas
   are not delivered twice.

This pattern is why a sender must know the target's public key even for offline
delivery. The target record can come from a prior session, signaling, the
routing table, or a successful lookup.

### 9.8 Maintenance

Reference timers (milliseconds):

| Timer | Default | Action |
| --- | ---: | --- |
| Ping | 5 s | Ping one stale contact; update state. |
| Refresh | 30 s | Re-store one record nearing expiry; refresh cached replicas. |
| Expire | 60 s | Remove expired contacts, user data, and link keys. |

Ping load is spread over time by pinging one contact per tick. A BLE Mesh
profile should use much longer intervals (see §12.4).

---

## 10. WebRTC binding

### 10.1 DataChannel

Recommended:

* Label: `dht2`.
* `ordered = true`, `maxRetransmits = null`, `maxPacketLifeTime = null`
  (reliable ordered).
* Binary messages (`binaryType = "arraybuffer"` in JavaScript).
* Exactly one DHT frame per DataChannel message.

The DHT can tolerate loss (requests time out and lookups retry), but reliable
ordered is the simplest and avoids application-level reassembly. If the
application uses unordered/unreliable channels, it should run the DHT over
multiple channels or accept reduced lookup success.

### 10.2 Address mapping

Use `AddressKind::kDataChannel` with a stable route id per peer connection:

```
TransportAddress route = TransportAddress::DataChannel(pc_id_or_peer_id);
```

On send:

```
for (DataChannelInterface* channel : channels_for(route)) {
  if (channel->Send(DataBuffer(frame))) return true;
}
return false;
```

On receive:

```
node->OnTransportFrame(route, data);
```

The route id is local to the application. If it is shared in a `NodeRecord`,
remote peers can only use it when the application knows how to dial it. In a
star topology (browser peers connected to a native gateway), share only the
gateway route or use `kOpaque` signaling identifiers and let the gateway map
them.

### 10.3 Record exchange and signaling

A DataChannel is already authenticated by DTLS, but the DHT still verifies
Ed25519 records. Two options:

1. **Implicit**: send `HELLO` over the channel. The request carries the local
   record, the response carries the peer record. No separate signaling.
2. **Explicit**: the application exchanges `NodeRecord` bytes over its
   signaling channel and calls `DhtNode::AddContact(record)` before starting
   DHT traffic.

Both can be combined. `AddContact` rejects records whose signature or
`node_id == BLAKE2b-256(login)` check fails.

### 10.4 C++ usage

```cpp
DhtConfig config;
config.login = "alice";
config.identity_seed = LoadSeed();  // 32 bytes, stable
config.local_addresses = {
    TransportAddress::DataChannel("pc/alice"),
};
config.bootstrap_addresses = {
    TransportAddress::DataChannel("pc/gateway"),
};

DhtNode node(dht_thread, std::move(config));
node.SetTransport(data_channel_transport);  // your DhtTransport
node.SetMessageCallback([](const std::string& from,
                           std::vector<uint8_t> payload) {
  // application message
});
node.Start();
node.Register();
```

`dht_thread` is a `TaskQueueBase*` / `rtc::Thread*` owned by the application.
All `DhtNode` methods and callbacks run on that queue. DataChannel callbacks
usually arrive on a network thread; post them to the DHT queue before calling
`OnTransportFrame`.

### 10.5 Browser notes

Browsers can implement this specification with WebCrypto if X25519 and
Ed25519 are available. At the time of writing, X25519 support in WebCrypto is
not universal and Ed25519 support varies. Options:

* run the DHT node in a WASM module built from this C++ library;
* use a native gateway that terminates the browser DataChannel and speaks the
  DHT on its behalf;
* implement the crypto with a reviewed JS/WASM library.

Do not replace Ed25519/X25519 with ad-hoc crypto in production.

### 10.6 Gateway topology

A gateway is a normal DHT node with a `CompositeDhtTransport`:

```
browser A --DataChannel--\
browser B --DataChannel--- gateway --UDP/BLE Mesh-- native peers
native peer --UDP---------/
```

The gateway:

* accepts DHT frames from each transport;
* passes them to one `DhtNode` (or one node per isolated network);
* sends replies through the transport that matches the destination address
  kind;
* may translate `kDataChannel` route ids to opaque signaling ids;
* should enforce per-connection rate limits before feeding frames into
  `DhtNode`.

Because the gateway is a full peer, it can also store replicas and relay
messages. It does not need to decrypt application messages.

---

## 11. BLE Mesh binding

Bluetooth Mesh is a flood-based, non-IP bearer with its own provisioning,
network key, application keys, addresses, and segmentation. DHT2 runs on top
as an application model payload.

### 11.1 Address

Use `AddressKind::kBleMesh`:

```
bytes = network_id (u16) || unicast_address (u16)
```

* `unicast_address` is the provisioned mesh unicast address of the node
  (0x0001..0x7FFF; group/virtual addresses are not valid node IDs).
* `network_id` is an application registry value. Recommended:
  `low 16 bits of BLAKE2b-256(network_key)`, so a node can tell which mesh it is
  being asked to reach without exposing the key.
* A node's `NodeRecord.addresses` SHOULD contain its BLE Mesh address and
  `kCapabilityBleMesh`.

The adapter maps a mesh source address back to `TransportAddress::BleMesh`.
The mesh stack must expose the source unicast address of received access
messages. If it only exposes the model/application context, configure a
per-link adapter instead.

### 11.2 Vendor model

Use a vendor-defined model (3-octet company opcode + model id) in a dedicated
element, bound to an application key. The model payload is exactly one DHT2
frame, or one fragment from §11.3. Recommended model opcodes:

| Direction | Opcode | Payload |
| --- | --- | --- |
| `DHT2_DATA` | vendor `0x00` | DHT2 frame or fragment |
| reserved | vendor `0x01` | future control |

The network/application keys provide hop-by-hop confidentiality and
authentication. DHT2 message payloads are independently end-to-end encrypted,
so a mesh operator cannot read direct/mailbox payloads.

### 11.3 Segmentation and fragmentation

Bluetooth Mesh supports segmented access messages, but the maximum transport
PDU is small (384 bytes in the core specification, with practical payloads
often lower due to model/opcode overhead). A full DHT response can exceed this.

The C++ helpers are `BleMeshDhtTransport` (address parsing + send callback)
and `FragmentingDhtTransport`:

```cpp
BleMeshTransport mesh(...);                 // your platform adapter
FragmentingDhtTransport fragmenter(&mesh, 300); // model payload budget
CompositeDhtTransport transports;
transports.SetTransport(AddressKind::kBleMesh, &fragmenter);

// incoming mesh access message:
auto complete = fragmenter.OnFrame(source, payload);
if (complete) node.OnTransportFrame(source, *complete);

// outgoing: DhtNode -> transports -> fragmenter -> mesh
node.SetTransport(&transports);
```

Call `FragmentingDhtTransport::Expire()` periodically from the DHT task queue
to drop incomplete transfers. Fragmenter frame format (private, not part of
the DHT2 frame header):

```
"DHTF"       4 bytes magic
u8           version = 1
u8           flags = 0
u32          transfer id
u16          fragment index
u16          fragment count
bytes        fragment payload
```

Overhead is 14 bytes. Fragments may arrive out of order. The shim reassembles
per `(source address, transfer id)` and drops incomplete transfers after
30 seconds. It accepts at most 64 concurrent transfers. A single DHT frame is
limited to 1 MiB by the shim; the DHT2 limit of 256 KiB is lower.

For a 300-byte model payload, each fragment carries 286 bytes. A 2 KiB DHT
response becomes 8 mesh messages, which is expensive; keep responses small.

### 11.4 Discovery and bootstrap

Recommended:

* Provision all nodes into the same mesh network and application key.
* Configure a group address for discovery, for example `0xFFFF` (all-nodes) or
  an application group. Add it as a bootstrap address:
  `TransportAddress::BleMesh(network_id, kAllNodesGroup)`.
* Send `HELLO` to the group address. Replies go to the sender's unicast
  address from the received source address.
* Cache learned records; do not broadcast on every lookup.
* Configure at least one mains-powered node with `STORE`/`RELAY` capability as
  a seed.

The reference `DhtNode` sends requests to explicit addresses; group addresses
are just another `TransportAddress` for the adapter. If the mesh stack cannot
send to a group, use a known provisioner/gateway unicast as bootstrap.

### 11.5 Relay and flood interaction

BLE Mesh relays every network PDU according to its TTL and relay feature. DHT
`DELIVER` relay is therefore often redundant. Recommended profile:

* `max_relay_hops = 1` for sparse meshes, or `0` if the mesh is dense and
  unicast delivery is reliable.
* `relay_fanout = 1..2`.
* Let the mesh network TTL handle multi-hop propagation.
* Deduplicate at both layers: BLE Mesh has its own cache; DHT deduplicates
  `message_id`.
* Do not create application-level broadcast storms; DHT lookups are unicast.

### 11.6 Power and timing profile

BLE Mesh advertising intervals and relay latency are much larger than IP.
Recommended `DhtConfig` adjustments:

| Parameter | IP/WebRTC | BLE Mesh |
| --- | ---: | ---: |
| `lookup.k` | 13 | 5..8 |
| `lookup.alpha` | 3 | 1..2 |
| `lookup.candidate_limit` | 40 | 10..16 |
| `max_nodes_per_response` | 20 | 3..5 |
| `request_timeout_ms` | 3000 | 10000..30000 |
| `ping_interval_ms` | 5000 | 60000..300000 |
| `refresh_interval_ms` | 30000 | 300000..900000 |
| `expire_interval_ms` | 60000 | 60000..300000 |
| `store_replication_factor` | 8 | 2..4 (mains-powered nodes) |
| `max_data_value_bytes` | 65536 | 256..1024 |
| `max_user_data_messages` | 64 | 8..16 |
| `relay_fanout` | 3 | 1..2 |
| `max_relay_hops` | 1 | 0..1 |
| fragmenter MTU | 16 KiB (DC) | 200..350 |

Sleepy end devices should not be selected as replicas; a production
implementation can filter store candidates by capability and power state. The
reference implementation advertises capabilities but does not yet enforce a
store-capability filter; use a dedicated mains-powered node profile in the
meantime. The C++ helper `ApplyBleMeshProfile()` applies the recommended
values above and sets `kCapabilityBleMesh`.

### 11.7 Provisioning and identity

BLE Mesh provisioning assigns a unicast address and distributes network/app
keys. It does not assign a DHT login or an Ed25519/X25519 key. The application
must:

1. provision the device into the mesh;
2. provision a DHT identity seed (or derive one from a device secret);
3. publish a signed `NodeRecord` containing the BLE Mesh address;
4. optionally bind the mesh UUID/address to the DHT login in an application
   directory.

Re-provisioning can change the unicast address. Treat it as a new record with a
higher `sequence`, and keep the same DHT identity/seed so the node ID and
message keys stay stable.

---

## 12. Versioning and extensibility

* `version` is a single byte. Version 1 is described here.
* Unknown frame types, methods, status values, address kinds reserved by this
  spec, or trailing bytes MUST be rejected.
* New capabilities use previously unused capability bits; unknown bits are
  ignored.
* New address kinds use the reserved 5..127 range; app-specific kinds use
  128..255.
* New optional response fields must be appended and gated by a new version.
  Version 1 decoders reject trailing bytes, so silent extension is not
  possible.
* `flags` is reserved and must be zero. Receivers may ignore it in version 1.

---

## 13. Security considerations

* **Login ownership is not attested.** Anyone can create a record claiming a
  login and a fresh key pair. Use signaling/account binding if this matters.
* **Records are signed.** Verify every record before using it. Never trust a
  public key from an unsigned source.
* **Message payloads are end-to-end encrypted.** Relays and DHT replicas see
  ciphertext, target node IDs, sizes, and timing.
* **Metadata is public.** Routing tables, logins, endpoints, link keys, and
  UserData keys/values (unless the application encrypts them) are visible to
  peers and replicas. Do not store secrets in `data` without application-level
  encryption.
* **Replay.** Responses are matched by random transaction IDs; messages are
  deduplicated by random message IDs. Transaction IDs and message IDs must
  come from a cryptographically secure RNG.
* **DoS.** Enforce frame size, record count, message count, and per-peer rate
  limits at the transport/gateway. A signature check is cheap but not free.
* **Eclipse.** Kademlia is vulnerable to routing table poisoning. Long-lived
  identities and signed records help attribution; they do not prevent eclipse.
* **Relay abuse.** Relays should rate-limit `DELIVER` and drop messages whose
  origin record is invalid or whose target is unknown.
* **BLE Mesh keys.** Mesh network/app keys are shared by the mesh. DHT2 E2E
  encryption is still required for private payloads. Provision and rotate keys
  using the mesh stack's procedures.

---

## 14. Test vectors

BLAKE2b-256:

| Input | Digest (hex) |
| --- | --- |
| `""` | `0e5751c026e543b2e8ab2eb06099daa1d1e5df47778f7787faab45cdf12fe3a8` |
| `"abc"` | `bddd813c634239723171ef3fee98579b94964e3bb1cb3e427262c8c068d52319` |
| `"Pingy Pongenson"` | `a0412cf8581fd48b6ae1f45e4144f95e033cc86224801cd88f4575e4b45229d0` |

The third vector is the node ID of the bootstrap login, useful for
interop tests.

The unit tests (`dht/dht_unittest.cc`) cover:

* varint round trips;
* BLAKE2b vectors and distance/bucket ordering;
* deterministic identity derivation;
* Ed25519 sign/verify and X25519 envelope round trip/tamper rejection;
* NodeRecord signing and tampering;
* request/response framing;
* routing table closest ordering;
* fragmentation and composite transport dispatch;
* a six-node end-to-end integration test (bootstrap, register, store/load,
  direct message, offline mailbox).

---

## 15. C++ implementation map

| File | Responsibility |
| --- | --- |
| `dht_types.h` | Public data types, config, results, callbacks. |
| `node_id.h/.cc` | BLAKE2b node IDs, distance, bucket index, hex. |
| `wire.h/.cc` | Big-endian / LEB128 primitives. |
| `protocol.h/.cc` | Frames, methods, records, user data codec, NodeRecord signing payload. |
| `crypto.h/.cc` | Identity, Ed25519, X25519, HKDF, ChaCha20-Poly1305 envelope. |
| `routing_table.h/.cc` | Kademlia k-buckets and contact state. |
| `dht_node.h/.cc` | Lookups, replication, messaging, mailbox, maintenance. |
| `dht_transport.h/.cc` | Transport interface, composite dispatch, fragmentation. |
| `dht_unittest.cc` | Unit and integration tests. |

Build:

```bash
gn gen out/m156
autoninja -C out/m156 dht_unittest_bin
./out/m156/dht_dht_unittest_bin
```

GN dependency:

```gn
deps = [ "//dht:dht" ]
```

The library uses WebRTC's task queue, logging, checks, time utilities, and the
BoringSSL already present in the WebRTC checkout. It has no Boost, no libsodium,
and no external dependencies beyond WebRTC.

---

## 16. References

* Maymounkov, P. and Mazières, D., *Kademlia: A Peer-to-peer Information System
  Based on the XOR Metric*, IPTPS 2002.
* RFC 7693, *The BLAKE2 Cryptographic Hash and Message Authentication Code*.
* RFC 7748, *Elliptic Curves for Security* (X25519).
* RFC 8032, *Edwards-Curve Digital Signature Algorithm* (Ed25519).
* RFC 8439, *ChaCha20 and Poly1305 for IETF Protocols*.
* RFC 5869, *HMAC-based Extract-and-Expand Key Derivation Function*.
* Bluetooth SIG, *Mesh Profile Specification* and *Mesh Model Specification*.
* WebRTC `api/task_queue`, `rtc_base` and BoringSSL documentation in this tree.
