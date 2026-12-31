// Predicts the byte after an earlier match inside the same URL.
// Integer and table maths only. Costs are Q11 bits, 257 symbols, 256 = end.
#pragma once
#include <cstdint>
#include <cstring>
#include <cstddef>

namespace adaptive {

constexpr int kSym = 257, kMaxUrl = 1025;

// ---- symbol classes ----
constexpr int kCls = 17;
inline int cls_of(int s) {
  if (s >= '0' && s <= '9') return 0;
  if (s >= 'a' && s <= 'f') return 1;
  if (s >= 'g' && s <= 'z') return 2;
  if (s >= 'A' && s <= 'F') return 3;
  if (s >= 'G' && s <= 'Z') return 4;
  switch (s) {
    case '-': return 5; case '_': return 6; case '.': return 7; case '/': return 8;
    case '?': return 9; case '=': return 10; case '&': return 11; case '%': return 12;
    case '#': return 13; case 256: return 14;
  }
  return s > 32 && s < 127 ? 15 : 16;
}
struct ClassMap {
  uint8_t of[kSym];
  int size[kCls] = {};
  ClassMap() { for (int s = 0; s < kSym; s++) size[of[s] = (uint8_t)cls_of(s)]++; }
};
inline const ClassMap& class_map() { static const ClassMap m; return m; }
inline bool is_alnum(int c) { return cls_of(c) <= 4; }
inline int fold(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

inline uint32_t mix32(uint32_t h, uint32_t v) {
  h = (h ^ v) * 0x9E3779B1u;
  return h ^ (h >> 15);
}

// ---- token shape, also read by the mixer ----
enum Region { kScheme, kHost, kPath, kKey, kValue, kFrag };
struct Shape {
  int n, region, hard, soft;       // hard: run since / ? & = # . etc, soft: run since any non-alnum
  int seen, soft_seen, dashes, unders, switches, last_cls, prev_kind;
  int soft_index;                  // number of soft tokens finished inside the hard run
  int prev_soft_len, prev_soft_seen;
  bool hexish, uuid;
  int pct;                         // characters left in a %XX escape
  uint32_t key, host, hard_key, seg_hash, prev_seg;
  int slashes, depth;
  int first;                       // first characters of a numeric soft token
  int delim;                       // class of the byte that opened the hard run
  int esc_run, esc_case;           // consecutive %XX escapes, and 1 lower or 2 upper hexadecimal seen in one

  void reset() { memset(this, 0, sizeof *this); hexish = uuid = true; delim = 14; prev_kind = -1; }

  static int kind(int cl) { return cl == 0 ? 0 : cl <= 2 ? 1 : cl <= 4 ? 2 : 3; }

  void open(int cl) {
    hard = soft = seen = soft_seen = dashes = unders = switches = soft_index = 0;
    prev_soft_len = prev_soft_seen = first = 0;
    prev_kind = -1; hexish = uuid = true; delim = cl;
  }
  void close_soft() {
    prev_soft_len = soft; prev_soft_seen = soft_seen; soft_index++;
    soft = soft_seen = first = 0;
  }
  void update(int c) {
    int cl = cls_of(c);
    n++;
    last_cls = cl;
    if (region == kScheme) {
      if (c == '/' && ++slashes == 2) { region = kHost; open(cl); }
      else seg_hash = mix32(seg_hash, c);
      return;
    }
    if (pct) { pct--; if (cl == 1) esc_case = 1; if (cl == 3) esc_case = 2; }
    else esc_run = cl == 12 ? esc_run + 1 : 0;
    bool hard_break = !(cl <= 6);
    if (cl == 12) { pct = 2; }
    if (hard_break) {
      if (region == kHost && c == '/') { region = kPath; host = seg_hash; }
      if (c == '?' && region <= kPath) { region = kKey; host = region == kHost ? seg_hash : host; }
      else if (c == '&' && region != kFrag) region = kKey;
      else if (c == '=' && region == kKey) { region = kValue; }
      else if (c == '#') region = kFrag;
      if (c == '/') depth++;
      prev_seg = seg_hash;
      seg_hash = 0;
      open(cl);
      return;
    }
    seg_hash = mix32(seg_hash, c);
    // UUID groups are 8-4-4-4-12 hexadecimal characters.
    bool dash_here = hard == 8 || hard == 13 || hard == 18 || hard == 23;
    if (dash_here != (cl == 5) || hard >= 36) uuid = false;
    int bit = cl == 0 ? 1 : cl <= 2 ? 2 : cl <= 4 ? 4 : 0;
    if (cl == 2 || cl == 4 || cl == 6) { hexish = false; uuid = false; }
    if (cl == 5) dashes++;
    if (cl == 6) unders++;
    seen |= bit;
    int k = kind(cl);
    if (k < 3 && prev_kind >= 0 && prev_kind != k) switches++;
    if (k < 3) prev_kind = k; else prev_kind = -1;
    hard++;
    if (k == 3) close_soft();
    else { if (soft < 4 && cl == 0) first = first * 10 + (c - '0'); soft++; soft_seen |= bit; }
  }
  static int cap(int v, int m) { return v < m ? v : m; }
  // 0 word-like, 1 numeric, 2 hexadecimal, 3 UUID, 4 mixed ID, 5 strongly random ID, 6 inside %XX, 7 at a token start
  int opaque() const {
    if (pct) return 6;
    if (!hard) return 7;
    if (soft && soft_seen == 1 && !dashes && !unders && seen == 1) return 1;
    if (uuid && hard >= 6 && (seen & 1)) return 3;
    if (hexish && !dashes && hard >= 6 && (seen & 1) && switches >= 2) return 2;
    if (switches >= 4 || (switches >= 2 && seen == 7)) return 5;
    if (switches >= 2) return 4;
    return 0;
  }
};

// ---- match expert ----
constexpr int kMaxFeat = 16, kMatchTable = 10 * 512;
struct Feature { int sym; int ctx; };  // sym 257 means every byte that is not a letter or digit, and the end

inline int len_bucket(int l) { return l < 7 ? l : l < 9 ? 7 : l < 13 ? 8 : l < 20 ? 9 : 10; }

struct Matcher {
  Shape shape;
  uint8_t raw[kMaxUrl]; int n;
  uint16_t rlen[kMaxUrl + 1];
  uint8_t fold_at[kMaxUrl], starts[kMaxUrl], gap[kMaxUrl], src_region[kMaxUrl], raw_region[kMaxUrl]; int m;
  uint16_t flen[kMaxUrl + 1];
  int rbest, fbest, rnext, fnext, rmiss, fmiss, rhits;
  int label_start, label_len, best_label, best_label_len, id_start;
  int tok_start; bool tok_digit;

  void reset() {
    memset(this, 0, sizeof *this);
    shape.reset(); rbest = fbest = rnext = fnext = -1; best_label = id_start = -1;
  }
  void update(int c) {
    if (n >= kMaxUrl - 1) { rbest = fbest = rnext = fnext = -1; return; }
    if (rbest >= 0 && rlen[rbest] >= 2) { if (raw[rbest] == c) rhits++; else { rmiss++; rhits = 0; } }
    bool in_escape = shape.pct > 0;
    bool letter = is_alnum(c) && !in_escape;
    if (letter && fbest >= 0 && flen[fbest] >= 3 && fold_at[fbest] != fold(c)) fmiss++;
    int region = shape.region;
    shape.update(c);
    raw_region[n] = (uint8_t)region;
    raw[n++] = (uint8_t)c;
    // rlen[j]: length of the common suffix of raw[0..j) and raw[0..n), j < n.
    rbest = -1;
    rlen[n] = 0;
    for (int j = n - 1, top = 0; j >= 1; j--) {
      rlen[j] = raw[j - 1] == c ? rlen[j - 1] + 1 : 0;
      if (rlen[j] > top) { top = rlen[j]; rbest = j; }
    }
    rnext = runner_up(raw, rlen, n, rbest);
    if (region == kHost && letter) label_len++;
    if (region == kHost && !letter) {
      if (c == '.' && label_len > best_label_len && label_len > 3) { best_label_len = label_len; best_label = label_start; }
      label_start = m; label_len = 0;
    }
    if (letter) {
      bool start = m == 0 || gap[m - 1];
      if (start) { tok_start = m; tok_digit = false; }
      if (c <= '9') tok_digit = true;
      starts[m] = start; gap[m] = 0; src_region[m] = (uint8_t)region;
      fold_at[m++] = (uint8_t)fold(c);
      flen[m] = 0;
      for (int j = m - 1; j >= 1; j--) flen[j] = fold_at[j - 1] == fold(c) ? flen[j - 1] + 1 : 0;
      fbest = -1;
      for (int j = m - 1, top = 0; j >= 1; j--) if (flen[j] > top) { top = flen[j]; fbest = j; }
      fnext = runner_up(fold_at, flen, m, fbest);
    } else if (m) {
      if (!gap[m - 1] && tok_digit && m - tok_start >= 5) id_start = tok_start;
      gap[m - 1] = 1;
    }
  }
  // Longest match that predicts something else than the best one.
  static int runner_up(const uint8_t* text, const uint16_t* len, int size, int best) {
    int at = -1, top = 0;
    if (best >= 0) for (int j = size - 1; j >= 1; j--) if (len[j] > top && text[j] != text[best]) { top = len[j]; at = j; }
    return at;
  }
  int features(Feature* out) const {
    int k = 0;
    auto cap = Shape::cap;
    auto add = [&](int sym, int table, int ctx) { out[k++] = {sym, table * 512 + ctx}; };
    bool at_gap = m && gap[m - 1];
    if (rbest >= 0) {
      int c = raw[rbest], lb = len_bucket(rlen[rbest]);
      int what = cls_of(c) == 0 ? 0 : cls_of(c) <= 4 ? 1 : 2;
      add(c, 0, lb * 9 + what * 3 + cap(rmiss, 2));
      add(c, 1, (cap(lb / 2, 4) * 6 + raw_region[rbest]) * 6 + shape.region);
      add(c, 2, cap(rhits, 7) * 8 + shape.opaque());
    }
    if (fbest >= 0 && !shape.pct) {
      int c = fold_at[fbest], l = flen[fbest], lb = len_bucket(l);
      int align = starts[m - l] + starts[fbest - l];
      bool src_gap = gap[fbest - 1];
      int ctx = ((lb * 3 + align) * 2 + src_gap) * 2 + at_gap;
      int last = shape.last_cls == 3 || shape.last_cls == 4 ? 1 : shape.last_cls <= 2 ? 0 : 2;
      add(c, 3, ctx);
      add(c, 4, (cap(lb / 2, 4) * 3 + cap(fmiss, 2)) * 2 + (src_region[fbest] == kHost));
      if (c >= 'a') add(c - 32, 5, lb * 3 + last);
      if (!at_gap) add(kSym, 6, ctx / 2);
    }
    if (rnext >= 0) add(raw[rnext], 8, len_bucket(rlen[rnext]) * 11 + len_bucket(rlen[rbest]));
    if (fnext >= 0 && !shape.pct) {
      int l = flen[fnext];
      add(fold_at[fnext], 9, (len_bucket(l) * 3 + starts[m - l] + starts[fnext - l]) * 2 + at_gap);
    }
    if (at_gap && !shape.pct && !shape.soft && shape.region >= kPath) {
      int where = (shape.region - kPath) * 2 + (shape.hard == 0);
      if (best_label >= 0) add(fold_at[best_label], 7, where);
      if (id_start >= 0) add(fold_at[id_start], 7, 16 + where);
      if (id_start >= 0 && fold_at[id_start] >= 'a') add(fold_at[id_start] - 32, 7, 32 + where);
    }
    return k;
  }
};

// 2^-x for x in Q11, as Q30. Built with integer square roots only, so it is the same on every CPU.
struct Exp2 {
  uint32_t t[2049];
  static uint64_t root(unsigned __int128 x) {
    uint64_t r = 0;
    for (int b = 63; b >= 0; b--) { uint64_t q = r | 1ull << b; if ((unsigned __int128)q * q <= x) r = q; }
    return r;
  }
  Exp2() {
    uint64_t f[11];  // 2^(-1/2), 2^(-1/4), ... in Q62
    unsigned __int128 x = (unsigned __int128)1 << 61;
    for (int i = 0; i < 11; i++) { f[i] = root(x << 62); x = f[i]; }
    for (int i = 0; i <= 2048; i++) {
      unsigned __int128 p = (unsigned __int128)1 << 62;
      if (i == 2048) p >>= 1;
      else for (int b = 0; b < 11; b++) if (i >> (10 - b) & 1) p = p * f[b] >> 62;
      t[i] = (uint32_t)(p >> 32);
    }
  }
  // Q30 result, zero for very large costs.
  uint32_t operator()(int x) const { return x >= 30 << 11 ? 0 : t[x & 2047] >> (x >> 11); }
};
inline const Exp2& exp2_table() { static const Exp2 e; return e; }
// round-down log2 in Q11 for x >= 1, by binary search in the same table.
inline int log2_q11(uint64_t x) {
  int top = 63 - __builtin_clzll(x);
  uint32_t m = (uint32_t)(top >= 30 ? x >> (top - 30) : x << (30 - top));  // [2^30, 2^31)
  const uint32_t* t = exp2_table().t;  // t[i] * 2 falls from 2^31 to 2^30
  int lo = 0, hi = 2048;
  while (lo < hi) { int mid = (lo + hi) / 2; if ((t[mid] << 1) <= m) hi = mid; else lo = mid + 1; }
  return top * 2048 + 2048 - lo;
}
inline uint16_t clamp_cost(int c) { return (uint16_t)(c < 0 ? 0 : c > 65535 ? 65535 : c); }

struct MatchExpert {
  static constexpr size_t kBytes = 4 + kMatchTable * 2;
  int16_t boost[kMatchTable]; Matcher m;
  // Copies the model.
  bool load(const uint8_t* p, size_t size) {
    if (size != kBytes || memcmp(p, "MAT1", 4)) return false;
    memcpy(boost, p + 4, sizeof boost); reset(); return true;
  }
  void reset() { m.reset(); }
  void update(int byte) { if (byte < 256) m.update(byte); }
  void predict(uint16_t cost[kSym]) const {
    const ClassMap& cm = class_map(); const Exp2& e = exp2_table();
    Feature f[kMaxFeat]; int n = m.features(f), delta[kSym] = {}, group = 0, high = 0;
    for (int k = 0; k < n; k++) { int b = boost[f[k].ctx]; if (f[k].sym == kSym) group += b; else delta[f[k].sym] += b; }
    for (int s = 0; s < kSym; s++) { if (cm.of[s] > 4) delta[s] += group; if (delta[s] > high) high = delta[s]; }
    uint64_t total = 0; for (int s = 0; s < kSym; s++) total += e(high - delta[s]);
    int norm = log2_q11(total) - 30 * 2048;
    for (int s = 0; s < kSym; s++) cost[s] = clamp_cost(high - delta[s] + norm);
  }
};

}  // namespace adaptive
