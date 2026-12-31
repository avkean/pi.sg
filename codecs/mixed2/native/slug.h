// Word-level expert for URL slugs. Predicts the next URL byte from a word trie,
// word n-gram lists, separator lists and a small folded byte model.
// All arithmetic is integer; probabilities are Q32.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace slug {
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

enum { SYM_END = 0, SYM_ZW = 1 };  // separator codes for end of URL and "no separator"
enum { NK = 5 };                    // word n-gram contexts
enum { WL = 2 + NK, SL = 5, BL = 7 };   // levels in the word, separator and byte chains
enum { WT = 3 * 12 * 8 };          // weight buckets per level
enum { ET = 8 * 8 * WL * 2 };       // buckets for the word/byte blend
enum { GT = 2 * 4 * 8 * 8 };            // buckets for the glued-word blend
enum { CT = 5 * 4 * 5 * 4 * 5 };   // letter case contexts

inline u32 mixh(u32 h, u32 v) {
  h = (h ^ v) * 0x9E3779B1u;
  return h ^ (h >> 15);
}
inline int lg(u32 v) { return v ? 31 - __builtin_clz(v) : 0; }
// 8-bit float: 3 mantissa bits.
inline u32 dq8(u8 q) { return q < 8 ? q : (8u + (q & 7)) << ((q >> 3) - 1); }
inline u8 q8(u32 v) {
  if (v < 8) return (u8)v;
  int e = lg(v) - 3;
  int q = ((e + 1) << 3) | ((v >> e) & 7);
  return (u8)(q > 255 ? 255 : q);
}
static const u16 Q4[16] = {3, 4, 5, 6, 8, 11, 16, 23, 32, 48, 72, 110, 170, 300, 700, 2000};
inline bool isUp(int b) { return b >= 'A' && b <= 'Z'; }
inline bool isLow(int b) { return b >= 'a' && b <= 'z'; }
inline bool isAl(int b) { return isUp(b) || isLow(b); }
inline bool isDig(int b) { return b >= '0' && b <= '9'; }
inline int fold(int b) { return isUp(b) ? b + 32 : b; }
inline int hexv(int b) {
  return isDig(b) ? b - '0' : (fold(b) >= 'a' && fold(b) <= 'f') ? fold(b) - 'a' + 10 : -1;
}

// Splits a URL into folded words and separators, one byte at a time.
struct Tok {
  enum { MAXW = 40 };
  int zone, slashes, sep, esc, escHi, sepEsc, wtype, wl, wordCase, firstCase, prevCase, w1Case, segWords, lastEsc;
  char w[MAXW + 1];
  u32 wh, w1, w2, tld, hist, hist2;
  int ended, endSep;  // set by step() when the byte closed a word
  int endLen;
  u32 endHash, whBefore;
  int escCase;

  void reset() {
    memset(this, 0, sizeof *this);
    sep = '^';
  }
  int sepClass() const {
    switch (sep) {
      case '-': case '_': case '+': case 0xA0: return 1;
      case '.': return 2;
      case '/': return 3;
      case '=': return 4;
      case '&': case '?': case ';': return 5;
      case SYM_ZW: return 6;
      case '^': return 7;
    }
    return 0;
  }
  u32 ctxWord() const {
    if (wtype != 2) return wh;
    if (wl == 4 && ((w[0] == '1' && w[1] == '9') || (w[0] == '2' && w[1] == '0'))) return 0x5959;
    return 0x1000 + (wl > 12 ? 12 : wl);
  }
  void close(int s) {
    ended = 1;
    endSep = s;
    endLen = wl;
    endHash = wh;
    if (wl) {
      w2 = w1;
      w1 = ctxWord();
      w1Case = wordCase;
      segWords++;
    }
    wl = 0; wh = 0; wtype = 0; wordCase = 0; prevCase = 0; firstCase = 0;
    sep = s;
  }
  void push(int c) {
    if (wl < MAXW) w[wl] = (char)c;
    wl++;
    wh = mixh(wh + 1, c);
  }
  void letter(int b) {
    int cs = isUp(b) ? 2 : 1;
    if (!wtype) wtype = 1;
    if (!firstCase) { firstCase = cs; wordCase = cs == 2 ? 2 : 1; }
    else if (wordCase == 2 && prevCase == 2 && cs == 2) wordCase = 3;
    prevCase = cs;
    push(fold(b));
  }
  // True when a word character starts a new word with no separator before it.
  bool boundary(int b) const {
    if (!wl || esc) return false;
    if (isDig(b)) return wtype == 1;
    if (isUp(b)) return wtype == 2 || prevCase == 1;
    if (isLow(b)) return wtype == 2;
    return false;
  }
  void step(int b) {
    ended = 0;
    hist2 = (hist2 << 8) | (hist >> 24);
    hist = (hist << 8) | (u32)fold(b);
    if ((sepEsc || esc) && isAl(b)) escCase = isUp(b) ? 2 : 1;
    if (sepEsc) {
      int v = hexv(b);
      if (v >= 0) sep = 0x80 | (escHi << 4) | v;
      lastEsc = (escHi << 4) | (v < 0 ? 0 : v);
      sepEsc = 0;
      if (v >= 0) {
        if (sep == 0xAF) segWords = 0;
        return;
      }
    }
    if (esc == 1) {
      int v = hexv(b);
      if (v >= 8) { esc = 2; escHi = v; push(fold(b)); wtype = 1; return; }
      // The '%' was a separator after all: take it back off the word.
      wl--; wh = whBefore;
      esc = 0;
      if (!wl) { wtype = 0; }
      close('%');
      if (v >= 0) { escHi = v; sepEsc = 1; return; }
    } else if (esc == 2) {
      esc = 0;
      int v = hexv(b);
      if (v >= 0) { lastEsc = (escHi << 4) | v; push(fold(b)); return; }
    }
    if (isAl(b) || isDig(b)) {
      if (boundary(b)) close(SYM_ZW);
      if (isDig(b)) { if (!wtype) wtype = 2; push(b); }
      else letter(b);
      return;
    }
    if (b == '%') { whBefore = wh; push('%'); esc = 1; return; }
    u32 last = w1;
    if (wl) last = ctxWord();
    close(b == 0 || b == 1 ? 2 : b);
    if (zone == 0) {
      if (b == '/') {
        if (++slashes == 3) { zone = 1; tld = last; }
      } else if (slashes >= 2 && (b == '?' || b == '#')) { zone = 1; tld = last; }
    }
    if (zone) {
      if (b == '?') zone = 2;
      else if (b == '#') zone = 1;
      else if (zone >= 2 && b == '=') zone = 3;
      else if (zone >= 2 && (b == '&' || b == ';')) zone = 2;
    }
    if (b == '/' || b == '?' || b == '&' || b == '=' || b == '#') segWords = 0;
  }

  void wordKeys(u32* k) const {
    int sc = sepClass();
    k[0] = mixh(mixh(mixh(11u << 26, zone), sep), segWords ? 1 : 0);
    k[1] = mixh(mixh(12u << 26, tld), zone * 2 + (sc == 1));
    k[2] = mixh(mixh(15u << 26, w2), sc);
    k[3] = mixh(mixh(13u << 26, w1), sc);
    k[4] = mixh(mixh(mixh(14u << 26, w1), sc), w2);
  }
  void sepKeys(u32 h, int len, int type, u32* k) const {
    int l = len > 3 ? 3 : len;
    int s = segWords > 6 ? 6 : segWords;
    k[0] = mixh(mixh(21u << 26, zone), type * 4 + l);
    k[1] = mixh(mixh(mixh(22u << 26, zone * 8 + s), sep), type * 4 + l);
    k[2] = mixh(mixh(23u << 26, h), zone);
    k[3] = mixh(mixh(mixh(24u << 26, h), zone), sep);
    k[4] = mixh(mixh(mixh(25u << 26, h), w1), sep);
  }
  void byteKeys(u32* k) const {
    int st = esc ? 5 + esc : sepEsc ? 5 : wtype;
    u32 h3 = hist & 0xFFFFFF;
    k[0] = mixh(mixh(31u << 26, zone), st);
    k[1] = mixh(mixh(mixh(32u << 26, zone), st), hist & 0xFF);
    k[2] = (esc || sepEsc) ? mixh(mixh(mixh(38u << 26, st), lastEsc), hist & 0xFF) : mixh(mixh(33u << 26, zone), hist & 0xFFFF);
    k[3] = mixh(mixh(34u << 26, zone != 0), h3);
    k[4] = mixh(35u << 26, hist);
    k[5] = mixh(mixh(36u << 26, hist), hist2 & 0xFF);
    k[6] = mixh(mixh(37u << 26, hist), hist2 & 0xFFFF);
  }
  int caseCtx() const {
    int pos = wl > 3 ? 3 : wl;
    int st = esc || sepEsc ? 4 : zone;
    int sc = sepClass();
    int sg = sc == 1 ? 0 : sc == 6 ? 1 : sc == 3 ? 2 : sc == 4 ? 3 : 4;
    return (((st * 4 + pos) * 5 + (st == 4 ? escCase : wl ? prevCase + (firstCase == 2 ? 2 : 0) : w1Case)) * 4 + (wordCase & 3)) * 5 + sg;
  }
};

// Sorted hashed contexts, each with a short list of fixed-size entries.
struct Lists {
  std::vector<u32> key, off, idx;
  const u8* ent;
  bool find(u32 h, u32& a, u32& b) const {
    u32 l = idx[h >> 16], r = idx[(h >> 16) + 1];
    while (l < r) {
      u32 m = (l + r) >> 1;
      if (key[m] < h) l = m + 1; else r = m;
    }
    if (l >= key.size() || key[l] != h) { a = b = 0; return false; }
    a = off[l]; b = off[l + 1];
    return true;
  }
  // Layout: u32 count, u32 long lists, u16 keys per 16-bit prefix, u16 key ends,
  // u8 lengths (255 means the next u16 long length), long lengths, entries.
  // Every count is checked against the bytes left before anything is allocated.
  const u8* load(const u8* p, const u8* end, int width) {
    u32 n, m;
    if (!p || end - p < 8 + 131072) return 0;
    memcpy(&n, p, 4); memcpy(&m, p + 4, 4); p += 8;
    const u8 *top = p, *low = top + 131072;
    size_t left = end - low;
    if (n > left / 3 || m > (left - 3 * (size_t)n) / 2) return 0;
    const u8 *len = low + 2 * (size_t)n, *big = len + n;
    ent = big + 2 * (size_t)m;
    key.resize(n); off.resize((size_t)n + 1); idx.assign(65537, 0);
    for (int i = 0; i < 65536; i++) idx[i + 1] = idx[i] + (top[2 * i] | top[2 * i + 1] << 8);
    if (idx[65536] != n) return 0;
    for (int i = 0; i < 65536; i++)
      for (u32 k = idx[i]; k < idx[i + 1]; k++) key[k] = (u32)i << 16 | low[2 * k] | low[2 * k + 1] << 8;
    size_t total = 0, room = (size_t)(end - ent) / width;
    u32 used = 0;
    off[0] = 0;
    for (u32 i = 0; i < n; i++) {
      u32 l = len[i];
      if (l == 255) {
        if (used == m) return 0;
        l = big[2 * used] | big[2 * used + 1] << 8;
        used++;
      }
      total += l;
      if (total > room) return 0;
      off[i + 1] = (u32)total;
    }
    return used == m ? ent + total * width : 0;
  }
};

struct Node { u32 lo, hi, child; u8 n, ch, exact; };

struct Slug {
  u32 V;
  std::vector<Node> nodes;
  std::vector<u32> cum[5];  // cumulative unigram counts: four zones, then pooled
  Lists words, seps, bytes;
  u16 *ww, *sw, *bw, *ew, *gw, *cw;  // learned Q16 weights, inside the model
  const u16* lt;                // log2 table
  Tok t;
  int node;
  struct Rg { u32 a, b; } rg[NK];
  u64 P[257];

  // Words glued together ("enjoybettertea"): a few candidate splits, weights Q32.
  // Used in host names and once a word has left the trie.
  struct Hyp { int node, len; u32 h; Rg g; u64 w; };
  enum { NH = 5 };
  Hyp hyp[NH];
  int nh, glueLen;

  static int bucket(u32 n, u32 T, int depth) {
    int a = lg(n), b = lg(T);
    if (a > 11) a = 11;
    if (b > 7) b = 7;
    return ((depth > 2 ? 2 : depth) * 12 + a) * 8 + b;
  }

  enum { TABLES = 2 * ((WL + SL + BL) * WT + ET + GT + CT + 4096), HEAD = 16 };
  // Changes whenever the table layout does, so an old model file is refused.
  static u32 shape() { return mixh(mixh(mixh(mixh(mixh(3, WL), SL), BL), WT), TABLES); }

  // Keeps pointers into the model, which must stay 2-byte aligned. Returns false for a truncated, damaged or mismatched file.
  bool load(const u8* d, size_t len) {
    u32 size, sh;
    if (!d || len < (size_t)HEAD + TABLES + 4 || len > (64u << 20) || memcmp(d, "SLUG3\0\0\0", 8)) return false;
    memcpy(&size, d + 8, 4);
    memcpy(&sh, d + 12, 4);
    if (size != len || sh != shape()) return false;
    memcpy(&V, d + HEAD + TABLES, 4);
    if (!V || V >= 1u << 20 || V > (len - HEAD - TABLES - 4) / 6) return false;
    u8 *p = const_cast<u8*>(d) + HEAD, *end = const_cast<u8*>(d) + len;
    ww = (u16*)p; p += 2 * WL * WT;
    sw = (u16*)p; p += 2 * SL * WT;
    bw = (u16*)p; p += 2 * BL * WT;
    ew = (u16*)p; p += 2 * ET;
    gw = (u16*)p; p += 2 * GT;
    cw = (u16*)p; p += 2 * CT;
    lt = (const u16*)p; p += 2 * 4096;
    p += 4;
    for (const u16* w = sw; w < sw + SL * WT; w++) if (!*w) return false;
    for (const u16* w = bw; w < bw + BL * WT; w++) if (!*w) return false;
    std::vector<std::string> voc(V);
    std::string cur;
    for (int z = 0; z < 5; z++) cum[z].assign(V + 1, 0);
    for (u32 i = 0; i < V; i++) {
      if (end - p < 6) return false;
      size_t keep = p[0], add = p[1];
      if (keep > cur.size() || (size_t)(end - p) < 6 + add || keep + add > Tok::MAXW) return false;
      cur.resize(keep);
      cur.append((const char*)p + 2, add);
      p += 2 + add;
      voc[i] = cur;
      if (i && !(voc[i - 1] < cur)) return false;
      u32 all = 0;
      for (int z = 0; z < 4; z++) {
        u32 c = dq8(*p++);
        cum[z][i + 1] = cum[z][i] + c;
        all += c;
      }
      cum[4][i + 1] = cum[4][i] + all;
    }
    nodes.clear();
    nodes.push_back({0, V, 0, 0, 0, 0});
    std::vector<int> depth(1, 0);
    for (size_t i = 0; i < nodes.size(); i++) {
      u32 lo = nodes[i].lo, hi = nodes[i].hi, d0 = depth[i];
      if (lo < hi && voc[lo].size() == d0) { nodes[i].exact = 1; lo++; }
      nodes[i].child = (u32)nodes.size();
      while (lo < hi) {
        u8 c = (u8)voc[lo][d0];
        u32 e = lo + 1;
        while (e < hi && (u8)voc[e][d0] == c) e++;
        nodes.push_back({lo, e, 0, 0, c, 0});
        depth.push_back(d0 + 1);
        nodes[i].n++;
        lo = e;
      }
    }
    p = (u8*)words.load(p, end, 3);
    p = (u8*)seps.load(p, end, 2);
    p = (u8*)bytes.load(p, end, 2);
    if (p != end) return false;
    memset(kept, 0, sizeof kept);
    for (size_t k = 0; k + 1 < words.off.size(); k++)
      for (u32 i = words.off[k]; i < words.off[k + 1]; i++)
        if (entId(i) >= V || (i > words.off[k] && entId(i) <= entId(i - 1))) return false;
    reset();
    return true;
  }

  u32 entId(u32 i) const {
    const u8* e = words.ent + 3 * (size_t)i;
    return e[0] | e[1] << 8 | (e[2] & 15) << 16;
  }
  u32 entCount(u32 i) const { return Q4[words.ent[3 * (size_t)i + 2] >> 4]; }

  void root(const Tok& k, Rg* r) const {
    u32 h[NK];
    k.wordKeys(h);
    for (int i = 0; i < NK; i++) words.find(h[i], r[i].a, r[i].b);
  }
  void reset() {
    t.reset();
    node = 0;
    root(t, rg);
    nh = 0;
    glueLen = -1;
  }
  void descend(int c) {
    if (node < 0) return;
    const Node& n = nodes[node];
    for (int i = 0; i < n.n; i++) {
      const Node& m = nodes[n.child + i];
      if (m.ch != c) continue;
      node = n.child + i;
      for (int k = 0; k < NK; k++) {
        u32 a = rg[k].a, b = rg[k].b;
        while (a < b && entId(a) < m.lo) a++;
        u32 e = b;
        while (e > a && entId(e - 1) >= m.hi) e--;
        rg[k].a = a; rg[k].b = e;
      }
      return;
    }
    node = -1;
  }
  void update(int b) {
    t.step(b);
    if (t.ended) { node = 0; root(t, rg); nh = 0; glueLen = -1; }
    if (t.sepEsc) return;
    if (t.wl == 0) {
      if (!t.ended) { node = 0; root(t, rg); }
      return;
    }
    descend(fold(b));
    if (t.zone == 0 ? t.slashes < 2 : node >= 0) return;
    if (t.wtype != 1 || t.esc || t.wl > Tok::MAXW) { nh = 0; return; }
    if (nh && t.wl == glueLen + 1) stepGlue(fold(b));
    else if (glueLen < 0) {
      startGlue();
      for (int i = 0; i < t.wl && nh; i++) stepGlue((u8)t.w[i]);
    } else nh = 0;
  }
  void startGlue() {
    nh = 1;
    glueLen = 0;
    hyp[0] = {0, 0, 0, {0, 0}, (u64)1 << 32};
  }
  // Adds up the entries of one list below each child of a node; cc[N.n] is the node
  // itself. A few contexts have very long lists at the root and come up at almost
  // every step, so those sums are kept.
  struct RootCounts { u32 a, b, n, cc[260]; };
  mutable RootCounts kept[16];
  const u32* counts(int nd, const Rg& r, u32* cc, u32& n) const {
    RootCounts* const keep = nd == 0 && r.b - r.a > 32 ? &kept[mixh(r.a, 0) >> 28] : 0;
    if (keep && keep->a == r.a && keep->b == r.b) { n = keep->n; return keep->cc; }
    const Node& N = nodes[nd];
    const int m = N.n;
    memset(cc, 0, 4 * (m + 1));
    n = 0;
    int ci = 0;
    for (u32 i = r.a; i < r.b; i++) {
      u32 id = entId(i), v = entCount(i);
      n += v;
      if (N.exact && id == N.lo) { cc[m] += v; continue; }
      while (id >= nodes[N.child + ci].hi) ci++;
      cc[ci] += v;
    }
    if (keep) {
      keep->a = r.a; keep->b = r.b; keep->n = n;
      memcpy(keep->cc, cc, 4 * (m + 1));
    }
    return cc;
  }
  int glueChain(const Hyp& h, u64* q) const {
    const Node& N = nodes[h.node];
    int m = N.n;
    const std::vector<u32>& c = cum[1];
    u32 n = c[N.hi] - c[N.lo];
    if (!n) return -1;
    u64 r = ((u64)1 << 32) / n;
    u32 cc[260];
    for (int i = 0; i < m; i++) { const Node& k = nodes[N.child + i]; q[i] = r * (c[k.hi] - c[k.lo]); }
    q[m] = N.exact ? r * (c[N.lo + 1] - c[N.lo]) : 0;
    if (h.g.a < h.g.b) {
      const u32* sums = counts(h.node, h.g, cc, n);
      apply(q, sums, m, n, ww[5 * WT + bucket(n, h.g.b - h.g.a, h.len)]);
    }
    return m;
  }
  Hyp nextWord(const Hyp& h, u64 w) const {
    Hyp r = {0, 0, 0, {0, 0}, w};
    words.find(mixh(mixh(13u << 26, h.h), 1), r.g.a, r.g.b);
    return r;
  }
  void addHyp(Hyp* o, int& n, const Hyp& h, int kid, u64 w, int c) const {
    if (w < 1 << 12) return;
    int at = n;
    while (at > 0 && o[at - 1].w < w) at--;
    if (at >= NH) return;
    for (int i = (n < NH ? n : NH - 1); i > at; i--) o[i] = o[i - 1];
    if (n < NH) n++;
    const Node& m = nodes[kid];
    Rg g = h.g;
    while (g.a < g.b && entId(g.a) < m.lo) g.a++;
    while (g.b > g.a && entId(g.b - 1) >= m.hi) g.b--;
    o[at] = {kid, h.len + 1, mixh(h.h + 1, c), g, w};
  }
  int kid(int nd, int c) const {
    const Node& N = nodes[nd];
    for (int i = 0; i < N.n; i++) if (nodes[N.child + i].ch == c) return i;
    return -1;
  }
  // Share of word ends inside a glued label that are followed by another word.
  static u64 more(u64 p) { return p * 9 >> 4; }
  void stepGlue(int c) {
    Hyp o[NH];
    int n = 0;
    u64 q[260];
    for (int i = 0; i < nh; i++) {
      const Hyp& h = hyp[i];
      int m = glueChain(h, q);
      if (m < 0) continue;
      int k = kid(h.node, c);
      if (k >= 0) addHyp(o, n, h, nodes[h.node].child + k, (h.w >> 16) * (q[k] >> 8) >> 8, c);
      if (h.len > 1 && q[m]) {
        Hyp f = nextWord(h, (h.w >> 16) * (more(q[m]) >> 8) >> 8);
        k = kid(0, c);
        if (k >= 0 && f.w >> 12) {
          glueChain(f, q);
          addHyp(o, n, f, nodes[0].child + k, (f.w >> 16) * (q[k] >> 8) >> 8, c);
        }
      }
    }
    u64 sum = 0;
    for (int i = 0; i < n; i++) sum += o[i].w;
    nh = 0;
    for (int i = 0; i < n; i++) {
      hyp[nh] = o[i];
      hyp[nh++].w = (o[i].w << 24) / ((sum >> 8) + 1);
    }
    glueLen++;
  }
  // Adds the glued prediction to D; returns the blend bucket or -1.
  int glueDist(u64* D) const {
    if (!nh || t.wl != glueLen) return -1;
    u64 q[260];
    for (int i = 0; i < nh; i++) {
      const Hyp& h = hyp[i];
      int m = glueChain(h, q);
      if (m < 0) continue;
      for (int k = 0; k < m; k++) D[nodes[nodes[h.node].child + k].ch] += (h.w >> 16) * (q[k] >> 8) >> 8;
      if (!q[m]) continue;
      u64 e = (h.w >> 16) * (q[m] >> 8) >> 8;
      D[t.zone ? '/' : '.'] += e - more(e);
      if (h.len < 2 || e < 1 << 20) continue;
      Hyp f = nextWord(h, more(e));
      int r = glueChain(f, q);
      for (int k = 0; k < r; k++) D[nodes[nodes[0].child + k].ch] += (f.w >> 8) * (q[k] >> 8) >> 16;
    }
    const Node& b = nodes[hyp[0].node];
    int g = lg(cum[1][b.hi] - cum[1][b.lo]) / 2, l = hyp[0].len, w = t.wl;
    return (((t.zone != 0) * 4 + (w < 3 ? 0 : w < 6 ? 1 : w < 11 ? 2 : 3)) * 8 + (l > 7 ? 7 : l)) * 8 + (g > 7 ? 7 : g);
  }

  // d * w >> 16 for w below 2^16, without leaving 32 bits.
  static u32 scaled(u32 d, u32 w) { return (d >> 16) * w + ((d & 65535) * w >> 16); }

  // One sparse level of a chain over dense symbols. The masses add up to at most
  // 2^32 and load() refused zero weights, so no single one reaches 2^32.
  void sparse(const Lists& L, u32 h, u16* W, int depth, u32* D) const {
    u32 a, b;
    if (!L.find(h, a, b)) return;
    u32 n = 0;
    const u8* e = L.ent;
    for (u32 i = a; i < b; i++) n += dq8(e[2 * i + 1]);
    if (!n) return;
    u64 w = W[bucket(n, b - a, depth)], r = (((u64)1 << 32) / n) * (65536 - w) >> 16;
    for (int i = 0; i < 257; i++) D[i] = scaled(D[i], u32(w));
    for (u32 i = a; i < b; i++) D[e[2 * i]] += u32(r * dq8(e[2 * i + 1]));
  }

  // Word chain at one trie node: child masses in q[0..n-1], end mass in q[n].
  int wordChain(int nd, const Rg* r, const Tok& k, u64* q, int* info) const {
    const Node& N = nodes[nd];
    int m = N.n, top = 0;
    u32 lo[260];
    for (int i = 0; i < m; i++) lo[i] = nodes[N.child + i].lo;
    lo[m] = N.hi;
    int depth = k.wl;
    for (int lev = 0; lev < 2; lev++) {
      const std::vector<u32>& c = cum[lev ? k.zone : 4];
      u32 n = c[N.hi] - c[N.lo];
      if (!n) { if (!lev) return 0; continue; }
      if (!lev) info[1] = lg(n) / 2 > 7 ? 7 : lg(n) / 2;
      int T = 0;
      u32 cc[260];
      for (int i = 0; i < m; i++) { cc[i] = c[lo[i + 1]] - c[lo[i]]; T += cc[i] != 0; }
      cc[m] = N.exact ? c[N.lo + 1] - c[N.lo] : 0;
      T += cc[m] != 0;
      if (!lev) {
        u64 rr = ((u64)1 << 32) / n;
        for (int i = 0; i <= m; i++) q[i] = rr * cc[i];
        continue;
      }
      apply(q, cc, m, n, ww[lev * WT + bucket(n, T, depth)]);
      top = 1;
    }
    for (int lev = 0; lev < NK; lev++) {
      u32 a = r[lev].a, b = r[lev].b;
      if (a >= b) continue;
      u32 cc[260], n;
      const u32* sums = counts(nd, r[lev], cc, n);
      apply(q, sums, m, n, ww[(lev + 2) * WT + bucket(n, b - a, depth)]);
      top = lev + 2;
    }
    info[0] = top;
    return m;
  }
  static void apply(u64* q, const u32* cc, int m, u32 n, u64 w) {
    u64 r = (((u64)1 << 32) / n) * (65536 - w) >> 16;
    for (int i = 0; i <= m; i++) q[i] = (q[i] * w >> 16) + r * cc[i];
  }

  void sepDist(u32* D) const {
    u32 h[SL];
    t.sepKeys(t.wh, t.wl, t.wtype, h);
    for (int i = 0; i < 257; i++) D[i] = 0;
    D['-'] = D['/'] = D['.'] = D[SYM_END] = 1u << 30;
    for (int i = 0; i < SL; i++) sparse(seps, h[i], sw + i * WT, 0, D);
  }

  // Folded letter mass goes to both cases.
  void addLetter(u64* D, int c, u64 p, u32 up) const {
    if (c >= 'a' && c <= 'z') {
      u64 u = p * up >> 16;
      D[c - 32] += u;
      D[c] += p - u;
    } else D[c] += p;
  }

  void dist(u64* out) {
    // Byte chain over folded symbols; 0 stands for the end.
    u32 h[BL];
    t.byteKeys(h);
    u32 B[257];
    for (int i = 0; i < 257; i++) B[i] = (1u << 24) - (1 << 16);
    for (int i = 0; i < BL; i++) sparse(bytes, h[i], bw + i * WT, 0, B);
    u32 up = cw[t.caseCtx()];
    memset(out, 0, 257 * sizeof(u64));
    u64 W[257];
    memset(W, 0, sizeof W);
    bool useWord = node >= 0 && !t.sepEsc && t.wl <= Tok::MAXW;
    u32 e = 65536;
    if (useWord) {
      u64 q[260];
      int info[2] = {0, 0};
      const Node& N = nodes[node];
      int m = wordChain(node, rg, t, q, info);
      for (int i = 0; i < m; i++) {
        int c = nodes[N.child + i].ch;
        // After a lower-case letter an upper-case one starts a new word.
        u32 u = (t.wl && !t.esc && t.prevCase == 1 && isLow(c)) ? 0 : up;
        addLetter(W, c, q[i], u);
      }
      if (q[m] && !t.esc) {
        u32 S[257];
        sepDist(S);
        u64 zw = S[SYM_ZW] * (q[m] >> 16) >> 16;
        W[256] += S[SYM_END] * (q[m] >> 16) >> 16;
        for (int i = 2; i < 256; i++) W[i] += S[i] * (q[m] >> 16) >> 16;
        if (zw && t.wl) startAfterZW(W, zw);
      }
      int d = t.wl > 7 ? 7 : t.wl;
      e = ew[((d * 8 + info[1]) * WL + info[0]) * 2 + N.exact];
    }
    for (int i = 0; i < 256; i++) if (B[i]) {
      if (i == 0) out[256] += (u64)B[0] * e >> 16;
      else addLetter(out, i, (u64)B[i] * e >> 16, up);
    }
    if (useWord)
      for (int i = 0; i < 257; i++) out[i] += W[i] * (65536 - e) >> 16;
    memset(W, 0, sizeof W);
    int g = glueDist(W);
    if (g >= 0) {
      u64 e2 = gw[g];
      for (int i = 0; i < 257; i++) out[i] = out[i] * e2 >> 16;
      u32 u = t.zone && t.prevCase == 1 ? 0 : up;
      for (int i = 2; i < 256; i++) if (W[i]) addLetter(out, i, W[i] * (65536 - e2) >> 16, u);
    }
    for (int i = 0; i < 257; i++) out[i] = out[i] - (out[i] >> 12) + 2048;
  }

  // First letters of the next word when nothing separates it from this one.
  void startAfterZW(u64* W, u64 mass) {
    Tok k = t;
    k.close(SYM_ZW);
    Rg r[NK];
    if (mass >> 24) root(k, r); else memset(r, 0, sizeof r);
    u64 q[260];
    int info[2];
    int m = wordChain(0, r, k, q, info);
    u64 sum = 0;
    for (int i = 0; i < m; i++) {
      int c = nodes[nodes[0].child + i].ch;
      int rawc = t.wtype == 1 && isLow(c) ? c - 32 : c;
      if (c == '%' || !t.boundary(rawc)) q[i] = 0;
      sum += q[i];
    }
    if (sum < 65536) return;
    u64 scale = (mass << 16) / (sum >> 8);  // Q24
    u32 up = cw[k.caseCtx()];
    for (int i = 0; i < m; i++) if (q[i]) {
      int c = nodes[nodes[0].child + i].ch;
      u64 p = (q[i] >> 8) * scale >> 16;
      if (t.wtype == 1 && isLow(c)) W[c - 32] += p;
      else addLetter(W, c, p, up);
    }
  }

  void predict(u16* cost) {
    dist(P);
    for (int i = 0; i < 257; i++) {
      u64 p = P[i];
      int b = 63 - __builtin_clzll(p);
      u32 m = b >= 12 ? (u32)(p >> (b - 12)) & 4095 : (u32)(p << (12 - b)) & 4095;
      int c = (32 - b) * 2048 - lt[m];
      cost[i] = (u16)(c < 0 ? 0 : c > 65535 ? 65535 : c);
    }
  }
};
}  // namespace slug
