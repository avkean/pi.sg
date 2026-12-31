#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pi::mixed2 {

// The live window is 56 bits. After renormalising, range is at least 2^48, so
// a total of at most 2^20 always leaves 28 bits of precision per symbol.
constexpr uint64_t kTop = uint64_t{1} << 56;
constexpr uint64_t kFloor = uint64_t{1} << 48;

// Tracks the exact interval [low, low + range) / 2^(8 * head.size() + 56).
struct Interval {
  std::vector<uint8_t> head;
  uint64_t low = 0;
  uint64_t range = kTop;

  void Reset() {
    head.clear();
    low = 0;
    range = kTop;
  }

  void Narrow(uint32_t start, uint32_t end, uint32_t total) {
    const uint64_t unit = range / total;
    low += unit * start;
    range = unit * (end - start);
    if (low >= kTop) {
      low -= kTop;
      for (size_t i = head.size(); i-- > 0 && ++head[i] == 0;) {
      }
    }
    while (range < kFloor) {
      head.push_back(static_cast<uint8_t>(low >> 48));
      low = (low << 8) & (kTop - 1);
      range <<= 8;
    }
  }
};

// Follows a point through the same intervals. `offset` is point minus low.
struct Reader {
  const uint8_t* data;
  size_t size;
  size_t at = 0;
  uint64_t offset = 0;
  uint64_t range = kTop;

  Reader(const uint8_t* bytes, size_t length) : data(bytes), size(length) {
    for (int i = 0; i < 7; ++i) offset = (offset << 8) | Next();
  }

  uint8_t Next() { return at < size ? data[at++] : 0; }

  // Returns total when the point lies in the rounding gap above the last symbol.
  uint32_t Target(uint32_t total) const {
    const uint64_t target = offset / (range / total);
    return target < total ? static_cast<uint32_t>(target) : total;
  }

  void Consume(uint32_t start, uint32_t end, uint32_t total) {
    const uint64_t unit = range / total;
    offset -= unit * start;
    range = unit * (end - start);
    while (range < kFloor) {
      offset = (offset << 8) | Next();
      range <<= 8;
    }
  }
};

}  // namespace pi::mixed2
