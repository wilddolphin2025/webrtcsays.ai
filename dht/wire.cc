/*
 *  Copyright 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "dht/wire.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include "rtc_base/checks.h"

namespace webrtc {
namespace dht {

ByteWriter::ByteWriter(size_t reserve_bytes) {
  data_.reserve(reserve_bytes);
}

void ByteWriter::WriteU8(uint8_t value) {
  data_.push_back(value);
}

void ByteWriter::WriteU16(uint16_t value) {
  data_.push_back(static_cast<uint8_t>(value >> 8));
  data_.push_back(static_cast<uint8_t>(value));
}

void ByteWriter::WriteU32(uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    data_.push_back(static_cast<uint8_t>(value >> shift));
  }
}

void ByteWriter::WriteU64(uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    data_.push_back(static_cast<uint8_t>(value >> shift));
  }
}

void ByteWriter::WriteVarint(uint64_t value) {
  do {
    uint8_t byte = static_cast<uint8_t>(value & 0x7f);
    value >>= 7;
    if (value != 0) {
      byte |= 0x80;
    }
    data_.push_back(byte);
  } while (value != 0);
}

void ByteWriter::WriteRaw(std::span<const uint8_t> value) {
  data_.insert(data_.end(), value.begin(), value.end());
}

void ByteWriter::WriteBytes(std::span<const uint8_t> value) {
  WriteVarint(value.size());
  WriteRaw(value);
}

void ByteWriter::WriteString(std::string_view value) {
  WriteBytes(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(value.data()), value.size()));
}

bool ByteReader::ReadU8(uint8_t* value) {
  if (remaining() < 1) {
    return false;
  }
  *value = data_[offset_++];
  return true;
}

bool ByteReader::ReadU16(uint16_t* value) {
  if (remaining() < 2) {
    return false;
  }
  *value = static_cast<uint16_t>(data_[offset_]) << 8 |
           static_cast<uint16_t>(data_[offset_ + 1]);
  offset_ += 2;
  return true;
}

bool ByteReader::ReadU32(uint32_t* value) {
  if (remaining() < 4) {
    return false;
  }
  uint32_t result = 0;
  for (int i = 0; i < 4; ++i) {
    result = (result << 8) | data_[offset_ + i];
  }
  offset_ += 4;
  *value = result;
  return true;
}

bool ByteReader::ReadU64(uint64_t* value) {
  if (remaining() < 8) {
    return false;
  }
  uint64_t result = 0;
  for (int i = 0; i < 8; ++i) {
    result = (result << 8) | data_[offset_ + i];
  }
  offset_ += 8;
  *value = result;
  return true;
}

bool ByteReader::ReadVarint(uint64_t* value) {
  uint64_t result = 0;
  int shift = 0;
  for (int i = 0; i < 10; ++i) {
    uint8_t byte = 0;
    if (!ReadU8(&byte)) {
      return false;
    }
    if (i == 9 && (byte & 0xfe) != 0) {
      return false;
    }
    result |= static_cast<uint64_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0) {
      *value = result;
      return true;
    }
    shift += 7;
  }
  return false;
}

bool ByteReader::ReadBytes(size_t size, std::span<const uint8_t>* value) {
  if (size > remaining()) {
    return false;
  }
  *value = data_.subspan(offset_, size);
  offset_ += size;
  return true;
}

bool ByteReader::ReadByteVector(size_t max_size, std::vector<uint8_t>* value) {
  uint64_t size = 0;
  if (!ReadVarint(&size) || size > max_size ||
      size > std::numeric_limits<size_t>::max()) {
    return false;
  }
  std::span<const uint8_t> bytes;
  if (!ReadBytes(static_cast<size_t>(size), &bytes)) {
    return false;
  }
  value->assign(bytes.begin(), bytes.end());
  return true;
}

bool ByteReader::ReadString(size_t max_size, std::string* value) {
  uint64_t size = 0;
  if (!ReadVarint(&size) || size > max_size ||
      size > std::numeric_limits<size_t>::max()) {
    return false;
  }
  std::span<const uint8_t> bytes;
  if (!ReadBytes(static_cast<size_t>(size), &bytes)) {
    return false;
  }
  value->assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  return true;
}

}  // namespace dht
}  // namespace webrtc
