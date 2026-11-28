/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef DHT_WIRE_H_
#define DHT_WIRE_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "rtc_base/system/rtc_export.h"

namespace webrtc {
namespace dht {

// Canonical DHT2 encoding primitives.
//
// All fixed-width integers are big endian. Variable length byte strings and
// collections are prefixed with an unsigned LEB128 integer. The encoding is
// deliberately small and easy to implement in JavaScript / TypeScript for
// browser peers.
class RTC_EXPORT ByteWriter {
 public:
  ByteWriter() = default;
  explicit ByteWriter(size_t reserve_bytes);

  void WriteU8(uint8_t value);
  void WriteU16(uint16_t value);
  void WriteU32(uint32_t value);
  void WriteU64(uint64_t value);
  void WriteVarint(uint64_t value);
  void WriteBytes(std::span<const uint8_t> value);
  void WriteString(std::string_view value);
  void WriteRaw(std::span<const uint8_t> value);

  const std::vector<uint8_t>& data() const { return data_; }
  std::vector<uint8_t> Take() { return std::move(data_); }
  size_t size() const { return data_.size(); }
  bool empty() const { return data_.empty(); }

 private:
  std::vector<uint8_t> data_;
};

class RTC_EXPORT ByteReader {
 public:
  explicit ByteReader(std::span<const uint8_t> data) : data_(data) {}

  bool ReadU8(uint8_t* value);
  bool ReadU16(uint16_t* value);
  bool ReadU32(uint32_t* value);
  bool ReadU64(uint64_t* value);
  bool ReadVarint(uint64_t* value);
  bool ReadBytes(size_t size, std::span<const uint8_t>* value);
  bool ReadByteVector(size_t max_size, std::vector<uint8_t>* value);
  bool ReadString(size_t max_size, std::string* value);

  size_t remaining() const { return data_.size() - offset_; }
  bool empty() const { return remaining() == 0; }
  std::span<const uint8_t> remaining_data() const {
    return data_.subspan(offset_);
  }

 private:
  std::span<const uint8_t> data_;
  size_t offset_ = 0;
};

}  // namespace dht
}  // namespace webrtc

#endif  // DHT_WIRE_H_
