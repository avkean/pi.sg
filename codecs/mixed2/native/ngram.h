// Byte n-gram expert. Integer and table maths only, no allocation, no static state.
// load() keeps the caller's pointer, so the model bytes must outlive the struct.
#ifndef PI_NGRAM_H
#define PI_NGRAM_H
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pi_ngram {

constexpr int kSymbols = 257, kMaxOrder = 16;

inline uint64_t Mix(uint64_t x) {
  x ^= x >> 32; x *= 0xd6e8feb86659fd93ULL;
  x ^= x >> 32; x *= 0xd6e8feb86659fd93ULL;
  return x ^ (x >> 32);
}

// Tracks the text so far and names its contexts, from general to specific. The
// scheme and "www." are modelled apart, so one host has one history.
struct History {
  uint8_t tail[2 * kMaxOrder];
  uint32_t length, body, kind;
  uint64_t prefix;

  void reset() {
    std::memset(tail, 0, sizeof tail);
    length = body = kind = 0;
    prefix = 0;
  }
  bool ends(const char* text, uint32_t size) const {
    return length >= size && !std::memcmp(tail + sizeof tail - size, text, size);
  }
  void update(int byte) {
    std::memmove(tail, tail + 1, sizeof tail - 1);
    tail[sizeof tail - 1] = uint8_t(byte);
    ++length;
    prefix = Mix(prefix * 0x9e3779b97f4a7c15ULL + uint64_t(byte) + 1);
    if (length == 7 && ends("http://", 7)) start(1);
    else if (length == 8 && ends("https://", 8)) start(2);
    else if (kind && length == body + 4 && body < 9 && ends("www.", 4)) start(kind + 2);
  }
  void start(uint32_t next) { kind = next; body = length; prefix = 0; }

  // Level n is the last n bytes, with a start marker when fewer are available.
  // Level order + 1 is everything since the start.
  int count(int order) const {
    const uint32_t size = length - body;
    return size < uint32_t(order) ? int(size) + 2 : order + 2;
  }
  uint64_t context(int n, int order) const {
    if (!n) return 0;
    const uint32_t size = length - body;
    if (n > order || uint32_t(n) > size) {
      return Mix((size ? prefix : uint64_t(kind) << 32) ^ (0xa5a5a5a5ULL + (kind ? 1 : 0)));
    }
    uint64_t near = 0, far = 0;
    std::memcpy(&near, tail + sizeof tail - 8, 8);
    std::memcpy(&far, tail + sizeof tail - 16, 8);
    if (n < 8) near &= ~0ULL << (64 - 8 * n);
    if (n <= 8) far = 0;
    else if (n < 16) far &= ~0ULL << (128 - 8 * n);
    return Mix(Mix(near + uint64_t(n)) ^ (far * 0x9e3779b97f4a7c15ULL));
  }
};

struct Header {
  char magic[4];
  uint32_t order, bucket_bits, low_level, record_bytes, reserved[3];
  int32_t base[kSymbols];      // Q11 cost of every symbol with no context
  uint16_t cost[32];           // code to Q11 cost
  int16_t backoff[32];         // code to signed Q11 cost
  uint32_t exp2[2048];         // 2^31 * 2^(-i / 2048)
  uint16_t log2[4096];         // Q11 log2(1 + i / 4096)
};

inline uint32_t Bucket(uint64_t h, uint32_t bits) { return uint32_t(h >> (46 - bits)) & ((1u << bits) - 1); }
inline uint16_t Finger(uint64_t h) { return uint16_t(h); }

// A record is a 16 bit fingerprint, a byte with the backoff code (5 bits) and the entry count (3 bits,
// 0 when the count needs the next byte), then 12 bits per entry: symbol (7) and cost code (5).
struct Record {
  const uint8_t* entries;
  uint32_t count, backoff;
  explicit Record(const uint8_t* at) : entries(at + 3), count(at[2] & 7), backoff(at[2] >> 3) {
    if (!count) count = *entries++;
  }
  const uint8_t* next() const { return entries + (3 * count + 1) / 2; }
  uint32_t entry(uint32_t i) const {
    const uint8_t* p = entries + i / 2 * 3;
    return i & 1 ? uint32_t(p[1] >> 4) | uint32_t(p[2]) << 4 : uint32_t(p[0]) | uint32_t(p[1] & 15) << 8;
  }
};

struct Model {
  Header head;
  const uint8_t* offsets = nullptr;
  const uint8_t* records = nullptr;
  History history;
  int32_t state[kSymbols];
  int depth = 0;  // highest matching level of the last predict

  static uint32_t Read32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

  bool load(const uint8_t* data, size_t size) {
    if (size < sizeof(Header)) return false;
    std::memcpy(&head, data, sizeof(Header));
    if (std::memcmp(head.magic, "PNG2", 4) || !head.order || head.order > 15 ||
        head.bucket_bits > 26 || head.low_level > head.order) return false;
    const size_t table = (size_t(1) << head.bucket_bits) * 4 + 4;
    if (size != sizeof(Header) + table + head.record_bytes) return false;
    offsets = data + sizeof(Header);
    records = offsets + table;
    uint32_t last = 0;
    for (size_t i = 0; i < table; i += 4) {
      const uint32_t at = Read32(offsets + i);
      if (at < last || at > head.record_bytes) return false;
      last = at;
    }
    if (last != head.record_bytes) return false;
    reset();
    return true;
  }
  void reset() { history.reset(); }
  void update(int byte) { history.update(byte); }

  const uint8_t* find(uint64_t h) const {
    const uint32_t bucket = Bucket(h, head.bucket_bits);
    const uint8_t* at = records + Read32(offsets + 4 * size_t(bucket));
    const uint8_t* end = records + Read32(offsets + 4 * size_t(bucket) + 4);
    const uint16_t finger = Finger(h);
    while (end - at >= 4) {
      uint16_t found;
      std::memcpy(&found, at, 2);
      const uint8_t* next = Record(at).next();
      if (next > end) return nullptr;
      if (found == finger) return at;
      at = next;
    }
    return nullptr;
  }

  void normalise(uint16_t* out) const {
    int32_t least = state[0];
    for (int s = 1; s < kSymbols; ++s) if (state[s] < least) least = state[s];
    uint64_t sum = 0;
    for (int s = 0; s < kSymbols; ++s) {
      const uint32_t c = uint32_t(state[s] - least);
      if (c < 31 * 2048) sum += head.exp2[c & 2047] >> (c >> 11);
    }
    const int top = 63 - __builtin_clzll(sum);
    const uint32_t part = uint32_t((sum >> (top - 12)) & 4095);
    const int32_t shift = (top - 31) * 2048 + head.log2[part] - least;
    for (int s = 0; s < kSymbols; ++s) {
      const int32_t c = state[s] + shift;
      out[s] = uint16_t(c < 0 ? 0 : c > 65535 ? 65535 : c);
    }
  }

  void predict(uint16_t* cost) {
    const int levels = history.count(int(head.order));
    std::memcpy(state, head.base, sizeof state);
    depth = 0;
    // The records are far apart in memory, so ask for all of them first.
    uint64_t key[kMaxOrder + 2];
    for (int n = 1; n < levels; ++n) {
      key[n] = history.context(n, int(head.order));
      __builtin_prefetch(offsets + 4 * size_t(Bucket(key[n], head.bucket_bits)));
    }
    for (int n = 1; n < levels; ++n)
      __builtin_prefetch(records + Read32(offsets + 4 * size_t(Bucket(key[n], head.bucket_bits))));
    // Back-off costs add up here and state holds the difference to them. normalise()
    // only looks at differences between symbols, so the sum is never added back.
    int32_t backoff = 0;
    for (int n = 1; n < levels; ++n) {
      const uint8_t* at = find(key[n]);
      if (!at) continue;
      depth = n;
      const Record record(at);
      backoff += head.backoff[record.backoff];
      // Byte 0 cannot occur in a stored record, so its code means the end.
      for (uint32_t i = 0; i < record.count; ++i) {
        const uint32_t e = record.entry(i), symbol = e >> 5;
        state[symbol ? symbol : 256] = head.cost[e & 31] - backoff;
      }
    }
    normalise(cost);
  }
};

}  // namespace pi_ngram
#endif
