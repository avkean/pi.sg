// Host expert: P(next byte | URL so far), sharp inside "scheme://host" and in
// well known first path segments, uniform elsewhere. Integer arithmetic only.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace hosts {

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;

static const u64 ONE = 1u << 30;
static const int SYMS = 40, S_DOT = 37, S_END = 38, S_OTHER = 39, PAD = 40;
static const u8 ESC = 255;

// Q11 log2 by repeated squaring, so no table file and no libm.
inline u32 slowLog2(u64 x) {
  int top = 63 - __builtin_clzll(x);
  u64 m = top >= 31 ? x >> (top - 31) : x << (31 - top);
  u32 r = 0;
  for (int i = 0; i < 12; i++) {
    m = (m * m) >> 31;
    r <<= 1;
    if (m >> 32) r |= 1, m >>= 1;
  }
  return (top * 4096 + r + 1) >> 1;
}

inline u32 get32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
inline u64 get64(const u8 *p) { u64 v; memcpy(&v, p, 8); return v; }

// A byte range of the model file, checked before use. Nothing is copied.
struct File {
  const u8 *p;
  size_t size;
  bool ok = true;
  const u8 *part(u64 from, u64 length) {
    if (from > size || length > size - from) { ok = false; return p; }
    return p + from;
  }
};

struct Shared {
  u32 weight[256];
  u8 length[256];
  char token[256][64];
};

// Sorted strings, front coded in blocks and read in place. A trie node is an
// index range plus a depth, so no separate node structure is needed.
struct List {
  static const u32 BLOCK = 32, SUM = 64;
  const Shared *common;
  const u8 *codes, *index, *sums, *text;
  u32 rows;
  struct Kids { int n; u8 byte[96]; u32 end[96]; };
  std::vector<std::pair<u64, Kids>> cache;

  struct Cursor {
    const List *list;
    const u8 *p;
    u32 row;
    int size;
    char word[352];
    void read() {
      u32 sizes = *p++, drop = sizes >> 4, add = sizes & 15;
      if (drop == 15) drop += *p++;
      if (add == 15) add += *p++;
      size -= drop;
      for (; add; add--) {
        u8 t = *p++;
        memcpy(word + size, list->common->token[t], 64);
        size += list->common->length[t];
      }
    }
    void head(u32 block) {
      p = list->text + get32(list->index + 4 * block);
      row = block * BLOCK;
      size = 0;
      read();
    }
    void next() {
      if (++row % BLOCK) read(); else head(row / BLOCK);
    }
    void seek(u32 i) {
      head(i / BLOCK);
      while (row < i) next();
    }
    int at(int depth) const { return depth < size ? (u8)word[depth] : 0; }
  };

  u32 size() const { return rows; }
  int byteAt(u32 i, int depth) const {
    Cursor c{this};
    c.seek(i);
    return c.at(depth);
  }
  void scan(u32 lo, u32 hi, int depth, Kids &k) const {
    k.n = 0;
    Cursor cur{this}, probe{this};
    cur.seek(lo);
    for (;;) {
      int c = cur.at(depth);
      // Skip whole blocks that still start with this byte.
      u32 good = cur.row / BLOCK, bad = (hi - 1) / BLOCK + 1, from = good, step = 1;
      while (good + 1 < bad) {
        u32 mid = step ? std::min(good + step, bad - 1) : good + (bad - good) / 2;
        probe.head(mid);
        if (probe.at(depth) == c) good = mid, step *= 2; else bad = mid, step = 0;
      }
      if (good != from) cur.head(good);
      do {
        if (cur.row + 1 >= hi) {
          k.byte[k.n] = c;
          k.end[k.n++] = hi;
          return;
        }
        cur.next();
      } while (cur.at(depth) == c);
      k.byte[k.n] = c;
      k.end[k.n++] = cur.row;
      if (k.n == 96) return;
    }
  }
  void warm(u32 lo, u32 hi, int depth) {
    if (hi - lo < 2048) return;
    Kids k;
    scan(lo, hi, depth, k);
    cache.push_back({((u64)lo << 32) | depth, k});
    u32 from = lo;
    for (int i = 0; i < k.n; i++) {
      if (k.byte[i]) warm(from, k.end[i], depth + 1);
      from = k.end[i];
    }
  }
  void finish() {
    warm(0, size(), 0);
    std::sort(cache.begin(), cache.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  }
  const Kids &kids(u32 lo, u32 hi, int depth, Kids &scratch) const {
    if (hi - lo >= 2048) {
      u64 key = ((u64)lo << 32) | depth;
      auto it = std::lower_bound(cache.begin(), cache.end(), key, [](const auto &a, u64 b) { return a.first < b; });
      if (it != cache.end() && it->first == key) return it->second;
    }
    if (lo < hi) scan(lo, hi, depth, scratch); else scratch.n = 0;
    return scratch;
  }
  u64 before(u32 i) const {
    u64 sum = get64(sums + 8 * (i / SUM));
    for (u32 j = i / SUM * SUM; j < i; j++) sum += common->weight[codes[j]];
    return sum;
  }
  u64 mass(u32 lo, u32 hi) const { return before(hi) - before(lo); }
};

// Interpolated Kneser-Ney over host characters. The counts form a trie over
// n-grams: an entry of one order is a context of the next. Each entry is a byte
// with the symbol, a last-sibling bit and a bit for counts above one. Rare
// n-grams are pruned, so a bitmap marks entries that lead to no longer context
// and each context keeps the share it hands to the shorter one.
struct Chars {
  static const u32 BLOCK = 128;
  static const u8 LAST = 64, MANY = 128;
  struct Order {
    const u8 *entry, *dir, *count, *big, *leaf, *away;
    u32 entries, bigs, pads, contexts;

    bool isLeaf(u32 i) const { return leaf[i / 8] >> i % 8 & 1; }
    u32 leaves(u32 i) const {
      u32 b = i / BLOCK, n = get32(dir + 12 * b), r = i % BLOCK;
      const u8 *w = leaf + BLOCK / 8 * b;
      if (r >= 64) n += __builtin_popcountll(get64(w)), w += 8, r -= 64;
      return n + __builtin_popcountll(get64(w) & ((1ull << r) - 1));
    }
    u32 many(u32 i) const {
      u32 b = i / BLOCK, n = get32(dir + 12 * b + 8);
      for (u32 j = b * BLOCK; j < i; j++) n += entry[j] >> 7;
      return n;
    }
    u32 lasts(u32 b) const { return get32(dir + 12 * b + 4); }
    // First entry of a context, which follows the last entry of the one before.
    u32 start(u32 context) const {
      if (!context) return 0;
      u32 lo = 0, hi = entries / BLOCK + 1;
      while (lo + 1 < hi) {
        u32 mid = (lo + hi) / 2;
        if (lasts(mid) < context) lo = mid; else hi = mid;
      }
      u32 need = context - lasts(lo), i = lo * BLOCK;
      while (need) need -= entry[i++] >> 6 & 1;
      return i;
    }
    bool find(u32 &i, u32 symbol) const {
      for (;; i++) {
        if ((entry[i] & 63) == symbol) return true;
        if (entry[i] & LAST) return false;
      }
    }
    u32 countAt(u32 nth) const {
      if (count[nth] < 255) return count[nth];
      u32 lo = 0, hi = bigs;
      while (lo + 1 < hi) {
        u32 mid = (lo + hi) / 2;
        if (get32(big + 8 * mid) <= nth) lo = mid; else hi = mid;
      }
      return get32(big + 8 * lo + 4);
    }
  };
  std::vector<Order> orders;
  int K = 0;
  u32 discount = 12;

  // Walks from the oldest symbol to the newest. False when never seen.
  bool locate(u64 history, int o, u32 &at, u32 &context) const {
    int t = 0;
    while (t < o && (history >> 6 * (o - 1 - t) & 63) == PAD) t++;
    at = t ? orders[t].pads : 0;
    context = t ? orders[t].contexts - 1 : 0;
    for (; t < o; t++) {
      if (!orders[t].find(at, history >> 6 * (o - 1 - t) & 63)) return false;
      if (orders[t].isLeaf(at)) return false;
      context = at - orders[t].leaves(at);
      at = orders[t + 1].start(context);
    }
    return true;
  }
  void predict(u64 history, u32 p[SYMS]) const {
    for (int s = 0; s < SYMS; s++) p[s] = ONE / SYMS;
    for (int o = 0; o <= K; o++) {
      const Order &t = orders[o];
      u32 at, context, n = 0, sum = 0, count[SYMS];
      if (!locate(history, o, at, context)) return;
      u32 nth = t.many(at);
      do {
        count[n] = t.entry[at + n] & MANY ? t.countAt(nth++) : 1;
        sum += count[n];
      } while (!(t.entry[at + n++] & LAST));
      u64 away = t.away[context], all = (u64)sum * 16 - discount * n;
      for (int s = 0; s < SYMS; s++) p[s] = (u64)p[s] * away >> 8;
      for (u32 i = 0; i < n; i++) p[t.entry[at + i] & 63] += ((u64)count[i] * 16 - discount) * (ONE / 256 * (256 - away)) / all;
    }
  }
};

struct Params {
  u32 startPrefix, startDomain;      // Q16 share of a new host, rest is characters
  u32 knownDomain, knownShared;      // after a listed prefix such as "docs."
  u32 looseDomain, looseShared;      // after any other label
  u32 novel;                         // Q8 escape count per seen child
  u32 discount, order;               // character model
  u32 ends[5];                       // Q16 for '/', end, '?', ':', '#'
};

struct Model {
  List whole, domain, shared, prefix;
  Chars chars;
  Params par;
  Shared common;
  std::vector<u16> logs;

  static u32 weight(u8 code) {
    // 2^(code/8) * 16 from an integer table of the eight fractional steps.
    static const u32 step[8] = {65536, 71468, 77936, 84990, 92682, 101070, 110218, 120194};
    u64 w = ((u64)step[code & 7] << (code >> 3)) >> 12;
    return w > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)w;
  }
  static int symbol(int b) {
    if (b >= 'a' && b <= 'z') return b - 'a';
    if (b >= '0' && b <= '9') return b - '0' + 26;
    return b == '-' ? 36 : b == '.' ? S_DOT : S_OTHER;
  }
  static u64 digest(const u8 *p, size_t n) {
    u64 h = n;
    for (; n >= 8; p += 8, n -= 8) h = (h ^ get64(p)) * 0x9E3779B97F4A7C15ull, h ^= h >> 29;
    for (; n; p++, n--) h = (h ^ *p) * 0x9E3779B97F4A7C15ull, h ^= h >> 29;
    return h;
  }

  // Reads in place: the caller keeps the bytes alive and unchanged. The digest
  // rejects any damaged file, so the tables are trusted after it.
  static const u32 HEAD = 16 + sizeof(Params) + 4 + 768 + 4 * 5 * 4 + 7 * 10 * 4;
  bool load(const u8 *p, size_t size) {
    if (size < HEAD || memcmp(p, "PHX4", 4) || get64(p + 8) != digest(p + 16, size - 16)) return false;
    memcpy(&par, p + 16, sizeof par);
    const u8 *q = p + 16 + sizeof par;
    u32 tokens = get32(q);
    q += 4;
    if (tokens > 256 || par.order < 1 || par.order > 6) return false;
    for (int i = 0; i < 256; i++) common.weight[i] = weight(i), common.length[i] = 1, common.token[i][0] = i;
    for (u32 i = 0; i < tokens; i++) {
      u8 t = q[3 * i], a = q[3 * i + 1], b = q[3 * i + 2];
      if (common.length[a] + common.length[b] > 64) return false;
      char joined[64];
      memcpy(joined, common.token[a], common.length[a]);
      memcpy(joined + common.length[a], common.token[b], common.length[b]);
      common.length[t] = common.length[a] + common.length[b];
      memcpy(common.token[t], joined, common.length[t]);
    }
    q += 768;
    File f{p, size};
    for (List *l : {&domain, &shared, &prefix, &whole}) {
      u32 n = l->rows = get32(q);
      l->common = &common;
      l->codes = f.part(get32(q + 4), n);
      l->index = f.part(get32(q + 8), 4 * ((u64)n / List::BLOCK + 1));
      l->sums = f.part(get32(q + 12), 8 * ((u64)n / List::SUM + 1));
      l->text = f.part(get32(q + 16), n);
      if (!n) return false;
      q += 20;
    }
    chars.K = par.order;
    chars.discount = par.discount;
    chars.orders.resize(7);
    for (Chars::Order &o : chars.orders) {
      o.entries = get32(q);
      o.entry = f.part(get32(q + 4), o.entries);
      o.dir = f.part(get32(q + 8), 12 * ((u64)o.entries / Chars::BLOCK + 1));
      o.count = f.part(get32(q + 12), 0);
      o.bigs = get32(q + 16);
      o.big = f.part(get32(q + 20), 8 * (u64)o.bigs);
      o.pads = get32(q + 24);
      o.contexts = get32(q + 36);
      o.leaf = f.part(get32(q + 28), 16 * ((u64)o.entries / Chars::BLOCK + 1));
      o.away = f.part(get32(q + 32), o.contexts);
      q += 40;
    }
    if (!f.ok) return false;
    for (List *l : {&whole, &domain, &shared, &prefix}) l->finish();
    logs.resize(4096);
    for (int i = 0; i < 4096; i++) logs[i] = slowLog2(4096 + i) - 12 * 2048;
    return true;
  }
  u32 log2q(u64 x) const {
    int top = 63 - __builtin_clzll(x);
    u32 m = top >= 12 ? (x >> (top - 12)) & 4095 : (x << (12 - top)) & 4095;
    return top * 2048 + logs[m];
  }
};

enum Flag { NEUTRAL = 0, KNOWN = 1, LISTED = 2, SPELLED = 3, PATH = 4 };

struct Expert {
  const Model *m = 0;
  struct Slot { const List *list; u32 lo, hi; int depth; u64 w; };
  Slot slots[40];
  int used;
  Slot whole;
  u64 rest;             // Q30 weight of the composed host model
  u64 spelled;          // Q30 weight of the character model inside it
  u64 history;
  enum Phase { SCHEME, HOST, AFTER } phase;
  int length;
  u8 head[8];
  u64 composed[257], out[257];
  u32 cp[SYMS];
  bool ready;
  u64 total;
  List::Kids scratch[41];
  const List::Kids *seen[41];

  void init(const Model *model) { m = model; reset(); }
  void reset() {
    phase = SCHEME;
    length = 0;
    used = 0;
    whole = {&m->whole, 0, (u32)m->whole.size(), 0, ONE};
    rest = spelled = 0;
    ready = false;
  }

  void spawn(const List *l, u64 w) {
    if (w && used < 40) slots[used++] = {l, 0, (u32)l->size(), 0, w};
  }
  static u64 blank() {
    u64 h = 0;
    for (int i = 0; i < 10; i++) h = h << 6 | PAD;
    return h;
  }
  void startHost() {
    phase = HOST;
    used = 0;
    history = blank();
    const Params &p = m->par;
    spawn(&m->prefix, ONE / 65536 * p.startPrefix);
    spawn(&m->domain, ONE / 65536 * p.startDomain);
    spelled = ONE / 65536 * (65536 - p.startPrefix - p.startDomain);
  }

  static int endOf(int b) {
    switch (b) { case '/': return 0; case 256: return 1; case '?': return 2; case ':': return 3; case '#': return 4; }
    return -1;
  }
  void addEnd(u64 *p, u64 mass) const {
    static const int bytes[5] = {'/', 256, '?', ':', '#'};
    for (int i = 0; i < 5; i++) p[bytes[i]] += mass * m->par.ends[i] >> 16;
  }

  void compose() {
    memset(composed, 0, sizeof composed);
    if (phase != HOST) {
      for (int b = 0; b < 257; b++) composed[b] = ONE / 257;
      return;
    }
    for (int i = 0; i < used; i++) {
      Slot &s = slots[i];
      u64 total = s.list->mass(s.lo, s.hi);
      const List::Kids &k = s.list->kids(s.lo, s.hi, s.depth, scratch[i]);
      seen[i] = &k;
      u32 from = s.lo;
      for (int j = 0; j < k.n; j++) {
        u64 p = share(s.w, s.list->mass(from, k.end[j]), total);
        if (k.byte[j]) composed[k.byte[j]] += p; else addEnd(composed, p);
        from = k.end[j];
      }
    }
    m->chars.predict(history, cp);
    for (int b = 0; b < 26; b++) composed['a' + b] += spelled * cp[b] >> 30;
    for (int b = 0; b < 10; b++) composed['0' + b] += spelled * cp[26 + b] >> 30;
    composed['-'] += spelled * cp[36] >> 30;
    composed['.'] += spelled * cp[S_DOT] >> 30;
    addEnd(composed, spelled * cp[S_END] >> 30);
    u64 floor = (spelled * cp[S_OTHER] >> 38) + 1024;
    for (int b = 0; b < 257; b++) composed[b] += floor;
  }
  // w * part / total without overflow, for weights below 2^31.
  static u64 share(u64 w, u64 part, u64 total) {
    int s = 64 - __builtin_clzll(total | 1);
    if (s > 32) part >>= s - 32, total >>= s - 32;
    return total ? w * part / total : 0;
  }

  // Mass that leaves the whole-string list at this node, and its scale.
  u64 escape(const List::Kids &k, u64 total, u64 &scale) const {
    u64 lost = 0;
    int kept = 0;
    u32 from = whole.lo;
    for (int j = 0; j < k.n; j++) {
      if (k.byte[j] == ESC) lost = whole.list->mass(from, k.end[j]); else kept++;
      from = k.end[j];
    }
    u64 fresh = (u64)(kept + 1) * m->par.novel >> 4;
    scale = total + fresh;
    return lost + fresh;
  }

  // Marks the bytes the whole-string list knows here. Returns the composed mass of the others.
  u64 unlisted(const List::Kids &k, bool (&isKid)[257]) const {
    u64 left = 0;
    std::fill_n(isKid, 257, false);
    for (int j = 0; j < k.n; j++) if (k.byte[j] != ESC) isKid[k.byte[j] ? k.byte[j] : 256] = true;
    for (int b = 0; b < 257; b++) if (!isKid[b]) left += composed[b];
    return left;
  }

  void compute() {
    compose();
    u64 sum = 0;
    for (int b = 0; b < 257; b++) out[b] = rest * composed[b] >> 30;
    if (whole.w) {
      const List::Kids &k = whole.list->kids(whole.lo, whole.hi, whole.depth, scratch[40]);
      seen[40] = &k;
      u64 scale, lost = escape(k, whole.list->mass(whole.lo, whole.hi), scale);
      bool isKid[257];
      const u64 left = unlisted(k, isKid);
      u64 leave = share(whole.w, lost, scale);
      for (int b = 0; b < 257; b++) if (!isKid[b]) out[b] += leave * composed[b] / left;
      u32 from = whole.lo;
      for (int j = 0; j < k.n; j++) {
        if (k.byte[j] != ESC)
          out[k.byte[j] ? k.byte[j] : 256] += share(whole.w, whole.list->mass(from, k.end[j]), scale);
        from = k.end[j];
      }
    }
    for (int b = 0; b < 257; b++) sum += out[b] += 512;
    total = sum;
    ready = true;
  }

  int flag() const {
    if (phase == SCHEME) return whole.w ? KNOWN : NEUTRAL;
    if (phase == AFTER) return whole.w > ONE / 4 ? PATH : NEUTRAL;
    if (whole.w > ONE / 2) return KNOWN;
    return spelled < ONE / 2 ? LISTED : SPELLED;
  }

  void predict(u16 cost[257]) {
    if (phase != HOST && !whole.w) {
      // Nothing is known here, so every byte costs the same. update() does not
      // need the composed table in this state either.
      u64 each = (rest * (ONE / 257) >> 30) + 512;
      u32 all = m->log2q(257 * each), one = m->log2q(each);
      std::fill_n(cost, 257, u16(one < all ? all - one : 0));
      return;
    }
    if (!ready) compute();
    u32 all = m->log2q(total), last = 0;
    u64 seen = 0;
    for (int b = 0; b < 257; b++) {
      if (out[b] != seen) {
        seen = out[b];
        u32 l = m->log2q(seen);
        last = l < all ? all - l : 0;
        if (last > 65535) last = 65535;
      }
      cost[b] = last;
    }
  }

  static void step(Slot &s, const List::Kids &k, int b) {
    u32 from = s.lo;
    int want = b == 256 ? 0 : b;
    for (int j = 0; j < k.n; j++) {
      if (k.byte[j] == want) { s.lo = from; s.hi = k.end[j]; s.depth++; return; }
      from = k.end[j];
    }
    s.lo = s.hi = 0;
  }

  void update(int b) {
    if (!ready && (phase == HOST || whole.w)) compute();
    ready = false;
    if (whole.w) {
      u64 stay = 0, gone = rest * composed[b] >> 30;
      const List::Kids &k = *seen[40];
      u64 before = whole.list->mass(whole.lo, whole.hi), scale;
      u64 lost = escape(k, before, scale);
      Slot next = whole;
      if (b != ESC) step(next, k, b); else next.lo = next.hi = 0;
      if (next.lo < next.hi) stay = share(whole.w, whole.list->mass(next.lo, next.hi), scale);
      else {
        bool isKid[257];
        const u64 left = unlisted(k, isKid);
        gone += share(whole.w, lost, scale) * composed[b] / left;
      }
      whole = next;
      u64 both = stay + gone;
      whole.w = both ? ((stay << 30) / both) : 0;
      rest = ONE - whole.w;
    }
    if (phase == HOST) updateHost(b);
    else if (phase == SCHEME) {
      if (length < 8) head[length] = b;
      length++;
      if ((length == 7 && !memcmp(head, "http://", 7)) || (length == 8 && !memcmp(head, "https://", 8))) startHost();
      else if (length >= 8) phase = AFTER;
    }
  }

  void updateHost(int b) {
    if (endOf(b) >= 0) { phase = AFTER; used = 0; return; }
    int s = Model::symbol(b), n = 0;
    u64 opened = 0;
    for (int i = 0; i < used; i++) {
      Slot x = slots[i];
      u64 before = x.list->mass(x.lo, x.hi);
      step(x, *seen[i], b);
      if (x.lo >= x.hi) continue;
      x.w = share(x.w, x.list->mass(x.lo, x.hi), before);
      if (x.list == &m->prefix && b == '.' && !x.list->byteAt(x.lo, x.depth)) {
        u64 done = share(x.w, x.list->mass(x.lo, x.lo + 1), x.list->mass(x.lo, x.hi));
        opened += done;
        x.w -= done;
        x.lo++;
      }
      if (x.lo < x.hi && x.w) slots[n++] = x;
    }
    used = n;
    spelled = spelled * cp[s] >> (s == S_OTHER ? 38 : 30);
    history = history << 6 | s;
    if (b == '.') {
      const Params &p = m->par;
      // After "www." and the like a name starts afresh.
      if (opened) history = blank();
      u64 loose = spelled;
      spawn(&m->domain, (opened * p.knownDomain + loose * p.looseDomain) >> 16);
      spawn(&m->shared, (opened * p.knownShared + loose * p.looseShared) >> 16);
      spelled = (opened * (65536 - p.knownDomain - p.knownShared) + loose * (65536 - p.looseDomain - p.looseShared)) >> 16;
    }
    u64 sum = spelled;
    for (int i = 0; i < used; i++) sum += slots[i].w;
    if (!sum) { spelled = ONE; used = 0; return; }
    for (int i = 0; i < used; i++) slots[i].w = (slots[i].w << 30) / sum;
    spelled = (spelled << 30) / sum;
    if (!spelled) spelled = 1;
  }
};

}  // namespace hosts
