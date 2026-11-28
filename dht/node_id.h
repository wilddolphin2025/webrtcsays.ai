/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef DHT_NODE_ID_H_
#define DHT_NODE_ID_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "dht/dht_types.h"
#include "rtc_base/system/rtc_export.h"

namespace webrtc {
namespace dht {

// BLAKE2b-256.
RTC_EXPORT NodeId HashToNodeId(std::span<const uint8_t> data);
RTC_EXPORT LinkKey HashToLinkKey(std::span<const uint8_t> data);

// Node id of a login. Logins are hashed byte-for-byte as UTF-8; no case
// folding or Unicode normalization is performed.
RTC_EXPORT NodeId NodeIdFromLogin(std::string_view login);

// Convenience helper for protocol-defined link keys.
RTC_EXPORT LinkKey LinkKeyFromString(std::string_view value);

RTC_EXPORT std::string NodeIdToHex(const NodeId& id);
RTC_EXPORT std::string LinkKeyToHex(const LinkKey& key);
RTC_EXPORT bool NodeIdFromHex(std::string_view hex, NodeId* id);
RTC_EXPORT bool LinkKeyFromHex(std::string_view hex, LinkKey* key);

// Number of leading equal bits, i.e. the position of the most significant bit
// in a XOR b. Returns -1 when a == b.
RTC_EXPORT int CommonPrefixLength(const NodeId& a, const NodeId& b);

// Index of the bucket for `target` in the routing table of `self`, or -1 for
// self. The index is in [0, 255].
RTC_EXPORT int BucketIndex(const NodeId& self, const NodeId& target);

// Lexicographic comparison of the XOR distance to `target`.
RTC_EXPORT bool IsCloser(const NodeId& a,
                         const NodeId& b,
                         const NodeId& target);

}  // namespace dht
}  // namespace webrtc

#endif  // DHT_NODE_ID_H_
