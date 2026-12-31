// Integer mixer: K expert cost arrays (Q11 bits, 257 symbols) + byte history -> CDF.
// Same integers on every CPU: no floating point, tables come from the model file.
//
//   pi::Mixer m; m.load(bytes, size);
//   m.reset();                                  // once per URL
//   extra = {ngram depth (0-15), adaptive Shape::opaque() (0-7), escapes mode() (0-15),
//            hosts flag() (0-4)}, each read after predict() and before the symbol is known
//   for each step:
//     uint32_t total = m.mix(cost, cdf, extra); // cost[k] -> uint16_t[257], cdf[258]
//     ... code symbol with cdf[s], cdf[s + 1], total ...
//     m.update(s);                              // the same cost arrays must still be valid
#pragma once
#include <cstdint>
#include <cstring>

namespace pi {

struct Mixer {
  static constexpr int S = 257, MAXK = 8, MAXH = 128, SETS = 11, NUM = 5;
  static constexpr int SIZE[SETS] = {66, 258, 99, 66, 121, 16, 11, 16, 8, 16, 8};
  static constexpr int BIAS_SETS = 2;            // sets 0 and 1 also carry a per-symbol bias

  int k = 0, hidden = 0;
  uint32_t scale = 0;
  const int32_t *exp2 = nullptr;                 // 2048 entries, round(2^(-i/2048) * 2^30)
  const int32_t *hiddenBias = nullptr;           // [hidden] Q20
  const int32_t *hiddenNum = nullptr;            // [k * NUM][hidden] Q12
  const int32_t *hiddenSet[SETS] = {};           // [SIZE][hidden] Q20
  const int32_t *outBias = nullptr;              // [k] Q20
  const int32_t *outHidden = nullptr;            // [hidden][k] Q12
  const int32_t *outSet[SETS] = {};              // [SIZE][k] Q20
  const int16_t *symbolBias[BIAS_SETS] = {};     // [SIZE][257] Q11

  // Byte history, reduced to what the features need.
  int part, slashes, pos, fieldPos, run, runFlags, letters;
  int last[3];
  int32_t slow[MAXK], fast[MAXK];                // recent cost per expert, Q15
  const uint16_t *seen[MAXK];
  int set[SETS];
  int32_t num[MAXK * NUM];                       // Q8
  int32_t weight[MAXK];                          // Q14
  bool flat[MAXK];                               // every symbol costs the same, so it cannot move the CDF

  // File: "MIX4", k, hidden, scale (uint32 LE), then the arrays in the order above.
  bool load(const uint8_t *data, size_t size) {
    uint32_t head[4];
    if (size < 16) return false;
    std::memcpy(head, data, 16);
    if (head[0] != 0x3458494d || head[1] < 1 || head[1] > MAXK || head[2] > MAXH ||
        head[3] < 1024 || head[3] > (1u << 20))
      return false;
    k = head[1]; hidden = head[2]; scale = head[3];
    size_t rows = 0;
    for (int n : SIZE) rows += n;
    size_t words = 2048 + hidden + size_t(k) * NUM * hidden + rows * hidden + k + size_t(hidden) * k + rows * k;
    size_t biases = size_t(SIZE[0] + SIZE[1]) * S;
    if (size != 16 + words * 4 + biases * 2 || reinterpret_cast<uintptr_t>(data) % 4) return false;
    auto p = reinterpret_cast<const int32_t *>(data + 16);
    auto take = [&](size_t n) { auto q = p; p += n; return q; };
    exp2 = take(2048);
    hiddenBias = take(hidden);
    hiddenNum = take(size_t(k) * NUM * hidden);
    for (int s = 0; s < SETS; s++) hiddenSet[s] = take(size_t(SIZE[s]) * hidden);
    outBias = take(k);
    outHidden = take(size_t(hidden) * k);
    for (int s = 0; s < SETS; s++) outSet[s] = take(size_t(SIZE[s]) * k);
    auto b = reinterpret_cast<const int16_t *>(p);
    symbolBias[0] = b;
    symbolBias[1] = b + size_t(SIZE[0]) * S;
    reset();
    return true;
  }

  void reset() {
    part = slashes = pos = fieldPos = run = letters = 0;
    runFlags = 63;
    last[0] = last[1] = last[2] = 256;
    std::memset(slow, 0, sizeof slow);
    std::memset(fast, 0, sizeof fast);
  }

  static int byteClass(int c) {
    if (c == 256) return 0;
    if (c >= '0' && c <= '9') return 1;
    if (c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u') return 2;
    if (c >= 'a' && c <= 'z') return 3;
    if (c >= 'A' && c <= 'Z') return 4;
    if (c == '-' || c == '_' || c == '+') return 5;
    if (c == '/') return 6;
    if (c == '.' || c == ':') return 7;
    if (c == '%') return 8;
    if (c == '=' || c == '&' || c == '?' || c == '#') return 9;
    return 10;
  }
  static int bucket(int n) {
    return n < 5 ? n : n < 8 ? 5 : n < 12 ? 6 : n < 16 ? 7 : n < 24 ? 8 : n < 32 ? 9 : 10;
  }
  static int posBucket(int n) {
    return n < 8 ? n : n < 12 ? 8 : n < 16 ? 9 : n < 24 ? 10 : n < 32 ? 11 : n < 48 ? 12 : n < 64 ? 13 : n < 96 ? 14 : 15;
  }
  int runClass() const {                         // digits lower upper hex HEX lower-token token
    if (!run) return 0;
    for (int i = 0; i < 6; i++)
      if (runFlags >> i & 1) return i + 1;
    return 7;
  }

  void features(const uint16_t *const *cost, const uint8_t *extra) {
    int c0 = byteClass(last[0]), c1 = byteClass(last[1]), c2 = byteClass(last[2]);
    set[0] = part * 11 + c0;
    set[1] = last[0] == 256 ? 0 : last[0] + 1;
    set[2] = runClass() * 11 + bucket(run);
    set[3] = part * 11 + bucket(fieldPos);
    set[4] = c1 * 11 + c2;
    set[5] = posBucket(pos);
    set[6] = bucket(letters);
    set[7] = extra[0] & 15;
    set[8] = extra[1] & 7;
    set[9] = extra[2] & 15;
    set[10] = extra[3] & 7;
    int top[MAXK];
    int64_t slowSum = 0, fastSum = 0;
    for (int e = 0; e < k; e++) {
      const uint16_t *c = cost[e];
      uint16_t low = 65535, next = 65535, high = 0;
      int at = 0;
      for (int s = 0; s < S; s++) {
        low = c[s] < low ? c[s] : low;
        high = c[s] > high ? c[s] : high;
      }
      while (c[at] != low) at++;
      for (int s = 0; s < at; s++) next = c[s] < next ? c[s] : next;
      for (int s = at + 1; s < S; s++) next = c[s] < next ? c[s] : next;
      flat[e] = low == high;
      top[e] = at;
      int gap = next - low;
      num[e * NUM] = (low > 16383 ? 16383 : low) >> 6;
      num[e * NUM + 1] = (gap > 16383 ? 16383 : gap) >> 6;
      slowSum += slow[e];
      fastSum += fast[e];
    }
    int32_t slowMean = int32_t(slowSum / k), fastMean = int32_t(fastSum / k);
    for (int e = 0; e < k; e++) {
      int same = 0;
      for (int j = 0; j < k; j++) same += top[j] == top[e];
      num[e * NUM + 2] = same * 256 / k;
      num[e * NUM + 3] = clamp((slow[e] - slowMean) / 512, -512, 512);
      num[e * NUM + 4] = clamp((fast[e] - fastMean) / 512, -512, 512);
      seen[e] = cost[e];
    }
  }

  static int32_t clamp(int64_t v, int32_t lo, int32_t hi) { return int32_t(v < lo ? lo : v > hi ? hi : v); }

  void weights() {
    int64_t h[MAXH], w[MAXK];
    for (int j = 0; j < hidden; j++) h[j] = hiddenBias[j];
    for (int s = 0; s < SETS; s++) {
      const int32_t *row = hiddenSet[s] + size_t(set[s]) * hidden;
      for (int j = 0; j < hidden; j++) h[j] += row[j];
    }
    for (int i = 0; i < k * NUM; i++) {
      const int32_t *row = hiddenNum + size_t(i) * hidden, x = num[i];
      for (int j = 0; j < hidden; j++) h[j] += int64_t(row[j]) * x;
    }
    for (int e = 0; e < k; e++) w[e] = int64_t(outBias[e]) * 16;
    for (int s = 0; s < SETS; s++) {
      const int32_t *row = outSet[s] + size_t(set[s]) * k;
      for (int e = 0; e < k; e++) w[e] += int64_t(row[e]) * 16;
    }
    for (int j = 0; j < hidden; j++) {
      int64_t v = h[j] <= 0 ? 0 : h[j] >> 8;     // ReLU, Q12, capped at 16
      if (v > 65536) v = 65536;
      const int32_t *row = outHidden + size_t(j) * k;
      for (int e = 0; e < k; e++) w[e] += v * row[e];
    }
    for (int e = 0; e < k; e++) weight[e] = clamp((w[e] + 512) >> 10, -(2 << 14), 4 << 14);
  }

  uint32_t mix(const uint16_t *const *cost, uint32_t *cdf, const uint8_t *extra) {
    features(cost, extra);
    weights();
    int64_t sum[S];
    const int16_t *b0 = symbolBias[0] + size_t(set[0]) * S, *b1 = symbolBias[1] + size_t(set[1]) * S;
    for (int s = 0; s < S; s++) sum[s] = int64_t(b0[s] + b1[s]) * 16384;
    for (int e = 0; e < k; e++) {
      if (flat[e]) continue;
      const uint16_t *c = cost[e];
      const int32_t w = weight[e];
      for (int s = 0; s < S; s++) sum[s] += int64_t(w) * int32_t(c[s]);
    }
    int64_t low = sum[0];
    for (int s = 1; s < S; s++) low = sum[s] < low ? sum[s] : low;
    uint64_t mass[S], all = 0;
    for (int s = 0; s < S; s++) {
      uint64_t d = uint64_t(sum[s] - low + 8192) >> 14;
      uint64_t whole = d >> 11;
      mass[s] = whole > 30 ? 0 : uint64_t(exp2[d & 2047]) >> whole;
      all += mass[s];
    }
    // Divides by multiplying: the estimate is exact or one too small.
    const uint64_t inverse = ~uint64_t(0) / all, share = scale - S;
    uint32_t at = 0;
    for (int s = 0; s < S; s++) {
      const uint64_t part = mass[s] * share;
      const uint64_t quotient = uint64_t(static_cast<unsigned __int128>(part) * inverse >> 64);
      cdf[s] = at;
      at += 1 + uint32_t(quotient) + (part - quotient * all >= all);
    }
    cdf[S] = at;
    return at;
  }

  void update(int c) {
    for (int e = 0; e < k; e++) {
      int32_t v = seen[e][c];
      v = (v > 24576 ? 24576 : v) << 4;
      slow[e] += (v - slow[e]) / 8;
      fast[e] += (v - fast[e]) / 2;
    }
    if (c == 256) return;
    last[2] = last[1]; last[1] = last[0]; last[0] = c;
    pos++;
    fieldPos++;
    bool digit = c >= '0' && c <= '9', lower = c >= 'a' && c <= 'z', upper = c >= 'A' && c <= 'Z';
    bool dash = c == '-' || c == '_';
    if (digit || lower || upper || dash) {
      if (!run) runFlags = 63;
      run++;
      runFlags &= int(digit) | int(lower) << 1 | int(upper) << 2 | int(digit || (c >= 'a' && c <= 'f')) << 3 |
                  int(digit || (c >= 'A' && c <= 'F')) << 4 | int(digit || lower || dash) << 5;
    } else {
      run = 0;
    }
    letters = lower || upper ? letters + 1 : 0;
    int next = part;
    if (part == 0) { slashes = c == '/' ? slashes + 1 : 0; if (slashes == 2) next = 1; }
    else if (part < 5 && c == '#') next = 5;
    else if (part <= 2 && c == '?') next = 3;
    else if (part <= 2 && c == '/') { next = 2; fieldPos = 0; }
    else if (part == 3 && c == '=') next = 4;
    else if (part == 4 && c == '&') next = 3;
    if (c == '&' && part == 3) fieldPos = 0;
    if (next != part) { part = next; fieldPos = 0; }
  }
};

}  // namespace pi
