// Predicts percent-escaped and raw non-ASCII text one decoded byte at a time.
// Integer and table maths only. Outside escaped regions every symbol costs the same.
#pragma once
#include <cstdint>
#include <initializer_list>
#include <cstring>

namespace esc {

// A unit is one decoded byte. ASCII keeps its form (raw 0-127, escaped 256+byte); bytes 128-255 are one unit
// in either form. END closes the URL.
enum { END = 384, UNITS = 385, ORDERS = 10, HISTORY = 8, STEPS = 256 };

static inline uint64_t mix(uint64_t h, uint64_t v) {
  h = (h ^ v) * 0x9E3779B97F4A7C15ull;
  return h ^ (h >> 29);
}
static inline int hexValue(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Tracks decoded history. Shared by training and prediction so both see the same contexts.
struct Reader {
  uint32_t past[HISTORY];  // completed characters, newest first
  uint32_t partial;        // bytes of an unfinished UTF-8 character
  int need;                // continuation bytes still expected
  int stage;               // 0 unit start, 1 after %, 2 after % and one digit
  int high, highChar;
  int since;               // units since the last escape or raw non-ASCII byte
  int nested, slashes;     // inside an escaped link
  int form;                // 0 unknown, 1 escaped, 2 raw non-ASCII
  int hexCase;             // 0 unknown, 1 upper, 2 lower
  uint32_t label, first, hint;
  int hostState;           // 0-2 slashes seen, 3 after the host

  void reset() {
    memset(this, 0, sizeof *this);
    since = 1000;
  }
  bool active() const { return since <= 12 || nested || need; }
  void push(uint32_t c) {
    memmove(past + 1, past, sizeof past - sizeof past[0]);
    past[0] = c;
  }
  void flushPartial() {
    if (!partial) return;
    int n = partial > 0xFFFF ? 3 : partial > 0xFF ? 2 : 1;
    while (n--) push(0x1000000 | ((partial >> (8 * n)) & 255));
    partial = 0;
    need = 0;
  }
  void host(int c) {
    if (hostState == 3) return;
    if (hostState < 2) {
      if (c == '/') hostState++;
      return;
    }
    if (c == '/' || c == '?' || c == '#' || c == ':') {
      // A two-letter country or language label says which script to expect.
      uint32_t end = label < 0x10000 ? label : 0;
      hint = first && first < 0x10000 && first > 0xFF ? first : end;
      hostState = 3;
      return;
    }
    if (c == '.') {
      if (!first) first = label ? label : 1;
      label = 0;
    } else label = label > 0xFFFFFF ? 0xFFFFFFFF : (label << 8 | (c | 32));
  }
  // Consumes one unit. escaped says how it was written.
  void unit(int u, bool escaped) {
    int b = u & 255;
    if (u >= 128 && u < 256) {
      form = escaped ? 1 : 2;
      since = 0;
      if (need && b < 0xC0) {
        partial = partial << 8 | b;
        if (!--need) {
          push(0x2000000 | partial);
          partial = 0;
        }
        return;
      }
      flushPartial();
      if (b >= 0xC2 && b <= 0xF4) {
        partial = b;
        need = b < 0xE0 ? 1 : b < 0xF0 ? 2 : 3;
      } else push(0x1000000 | b);
      return;
    }
    flushPartial();
    since = u >= 256 ? 0 : since < 1000 ? since + 1 : since;
    if (u >= 256 && b == '/') slashes++; else slashes = 0;
    if (slashes == 2 && past[1] == 256 + ':') nested = 1;
    if (u == '&' || u == '#') nested = 0;
    host(u);
    push(u);
  }
  void feed(int c) {
    if (stage == 1) {
      if (hexValue(c) >= 0) { high = hexValue(c); highChar = c; stage = 2; return; }
      stage = 0;
      unit('%', false);
    } else if (stage == 2) {
      stage = 0;
      if (hexValue(c) >= 0) {
        for (int d : {highChar, c}) if (d >= 'A') hexCase = d >= 'a' ? 2 : 1;
        int b = high << 4 | hexValue(c), u = b < 128 ? 256 + b : b;
        unit(u, true);
        return;
      }
      unit('%', false);
      unit(highChar, false);
    }
    if (c == '%') { stage = 1; return; }
    unit(c, false);
  }
  static uint32_t script(uint32_t c) {
    if (c & 0x2000000) return c > 0x200FFFF ? 0x3000000 | ((c >> 12) & 0xFFF) : 0x4000000 | ((c >> 8) & 0xFF);
    if (c & 0x1000000) return 0x5000000;
    int b = c & 255, l = b | 32;
    if (l >= 'a' && l <= 'z') return 1;
    if (b >= '0' && b <= '9') return 2;
    return 0x100 | c;
  }
  // Contexts from shortest to longest. A zero key means the context does not apply.
  void contexts(uint64_t k[ORDERS]) const {
    uint32_t s0 = script(past[0]), s1 = script(past[1]), s2 = script(past[2]);
    uint64_t p = mix(0x51, partial);
    k[0] = mix(p, 1);
    uint32_t s = s0 >= 0x3000000 ? s0 : s1 >= 0x3000000 ? s1 : s2 >= 0x3000000 ? s2 : 0;
    k[1] = mix(mix(p, 2), s0);
    k[2] = mix(mix(mix(p, 3), s0), s ? s : hint);
    uint64_t h = mix(p, 4);
    for (int i = 0; i < 7; i++) {
      h = mix(h, past[i]);
      k[3 + i] = i && !past[i] ? 0 : h;
    }
  }
};

// Model file: "ESC1", bucket bits, unit/context counts, scales, buckets, contexts, entries.
struct Escapes {
  Reader r;
  const uint32_t *bucket = nullptr;
  const uint8_t *data = nullptr;
  int bits = 0;
  uint32_t scale[STEPS];
  uint16_t log2q[4097];
  uint32_t rawForm[3], lowerCase[3];
  uint16_t symbol[256];
  uint32_t p[UNITS];
  uint64_t escaped, high[16], low[16];
  bool ready;

  bool load(const uint8_t *m, size_t n) {
    if (n < 64 || memcmp(m, "ESC1", 4) || reinterpret_cast<uintptr_t>(m) % 4) return false;
    memcpy(&bits, m + 4, 4);
    size_t at = 8;
    memcpy(rawForm, m + at, 12); at += 12;
    memcpy(lowerCase, m + at, 12); at += 12;
    memcpy(scale, m + at, sizeof scale); at += sizeof scale;
    memcpy(log2q, m + at, sizeof log2q); at += sizeof log2q;
    at = (at + 3) & ~size_t(3);
    if (bits < 1 || bits > 24 || at + ((size_t(1) << bits) + 1) * 4 > n) return false;
    bucket = (const uint32_t *)(m + at);
    at += ((size_t(1) << bits) + 1) * 4;
    data = m + at;
    for (size_t i = 0; i < size_t(1) << bits; ++i)
      if (bucket[i] > bucket[i + 1]) return false;
    if (at + bucket[size_t(1) << bits] != n) return false;
    symbols(symbol);
    reset();
    return true;
  }
  void reset() { r.reset(); ready = false; }
  void update(int byte) {
    r.feed(byte);
    if (r.stage == 0) ready = false;
  }
  // 0 neutral, 1 unit start, 2 inside a UTF-8 character, 3 first hex digit, 4 second hex digit. +4 inside a nested link.
  int mode() const {
    if (r.stage) return (r.stage + 2) + (r.nested ? 4 : 0);
    if (!r.active()) return 0;
    return (r.need ? 2 : 1) + (r.nested ? 4 : 0);
  }

  const uint8_t *find(uint64_t key) const {
    uint32_t b = key >> (64 - bits);
    uint16_t check = key >> 24;
    const uint8_t *q = data + bucket[b], *end = data + bucket[b + 1];
    while (q < end) {
      uint16_t c;
      memcpy(&c, q, 2);
      if (c == check) return q;
      q += 4 + 2 * (q[2] + 1);
    }
    return nullptr;
  }
  // Interpolated counts: each longer context scales what shorter ones said and adds its own share.
  void units() {
    if (ready) return;
    uint64_t k[ORDERS];
    r.contexts(k);
    for (int i = 0; i < UNITS; i++) p[i] = (1u << 30) / UNITS;
    for (int o = 0; o < ORDERS; o++) {
      if (!k[o]) continue;
      const uint8_t *q = find(k[o]);
      if (!q) { if (o >= 3) break; continue; }
      uint32_t keep = scale[q[3]];
      for (int i = 0; i < UNITS; i++) p[i] = (uint64_t(p[i]) * keep) >> 24;
      int n = q[2] + 1;
      const uint8_t *e = q + 4;
      for (int i = 0; i < n; i++) p[symbol[e[2 * i]]] += scale[e[2 * i + 1]] << 6;
    }
    for (int i = 0; i < UNITS; i++) p[i] = p[i] + 64;
    escaped = 0;
    memset(high, 0, sizeof high);
    uint64_t f = 65536 - rawForm[r.form];
    for (int b = 0; b < 256; b++) {
      uint64_t v = b < 128 ? uint64_t(p[256 + b]) << 16 : p[b] * f;
      high[b >> 4] += v;
      escaped += v;
    }
    ready = true;
  }
  // Table symbols are one byte: 0 END, 1-32 the 32 escaped characters links use most, 33-126 raw,
  // 127 any other escape, 128-255 high bytes.
  static void symbols(uint16_t t[256]) {
    const char *common = " !\"#$%&'()*+,/:;<=>?@[\\]^`{|}~-.";
    t[0] = END;
    for (int i = 0; i < 32; i++) t[1 + i] = 256 + (unsigned char)common[i];
    for (int i = 33; i < 256; i++) t[i] = i;
    t[127] = 256 + '\n';
  }

  uint32_t logq(uint64_t v) const {  // log2(v) in Q11, v > 0
    int e = 63 - __builtin_clzll(v);
    uint64_t m = e >= 12 ? v >> (e - 12) : v << (12 - e);
    return uint32_t(e) * 2048 + log2q[m & 4095];
  }
  void predict(uint16_t cost[257]) {
    if (!r.stage && !r.active()) {
      for (int i = 0; i < 257; i++) cost[i] = 16396;  // log2(257)
      return;
    }
    units();
    uint64_t v[257], sum = 0;
    if (r.stage == 0) {
      uint64_t raw = rawForm[r.form];
      for (int i = 0; i < 128; i++) v[i] = uint64_t(p[i]) << 16;
      for (int i = 128; i < 256; i++) v[i] = p[i] * raw;
      v['%'] += escaped;
      v[256] = uint64_t(p[END]) << 16;
    } else {
      const uint64_t *digits = high;
      uint64_t floor = (uint64_t(p['%']) << 16) / 257;
      if (r.stage == 2) {
        uint64_t f = 65536 - rawForm[r.form];
        for (int d = 0; d < 16; d++) {
          int b = r.high << 4 | d;
          low[d] = b < 128 ? uint64_t(p[256 + b]) << 16 : p[b] * f;
        }
        digits = low;
        floor >>= 4;
      }
      for (int i = 0; i < 257; i++) v[i] = floor;
      int seen = r.hexCase;
      if (r.stage == 2 && r.highChar >= 'A') seen = r.highChar >= 'a' ? 2 : 1;
      uint64_t lower = lowerCase[seen];
      for (int d = 0; d < 10; d++) v['0' + d] += digits[d];
      for (int d = 10; d < 16; d++) {
        v['a' + d - 10] += (digits[d] >> 16) * lower;
        v['A' + d - 10] += (digits[d] >> 16) * (65536 - lower);
      }
    }
    for (int i = 0; i < 257; i++) sum += v[i];
    uint32_t total = logq(sum);
    for (int i = 0; i < 257; i++) {
      const int32_t c = total - logq(v[i] ? v[i] : 1);
      cost[i] = c < 0 ? 0 : c > 65535 ? 65535 : c;
    }
  }
};
}  // namespace esc
