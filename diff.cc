// diff.cc — native x86-64 N-API Myers diff engine (v5).
//
// A native-accelerated drop-in for makefun-diff 1.0.0: the whole pipeline
// runs here in C++ — the cases' JSON is decoded, the texts are split into
// lines and interned to small integers, the common prefix/suffix is
// trimmed, the banded Myers search runs, and the patch + answers JSON are
// built — with no per-line JS string work. The search is the exact v3
// algorithm (fixed band around the end diagonal with an unbanded fallback,
// the deletion-preference tie-break), so the answer is makefun-diff's on
// every case; only the speed differs.
//
// Speed notes: the JSON string decoder bulk-copies 32-byte AVX2 chunks
// that hold no backslash or quote; the line splitter uses memchr; the
// interner is a flat open-addressing table with epoch stamps (no per-case
// zeroing); the trace is one flat int32 array reused across the batch;
// the Myers row kernel has an AVX2 path (8 diagonals per iteration) with
// a scalar path for other CPUs. Nothing is cached between cases: every
// call interns and searches fresh. Deterministic: no network, no clock,
// no randomness, no file access.
//
// The addon is a plain N-API module (node_api.h only): it needs no
// install step and no files outside the repository.

#include <node_api.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define DIFF_X86_64 1
#else
#define DIFF_X86_64 0
#endif

namespace {

// ---------------------------------------------------------------------------
// Errors: the addon throws a JS Error; solve.js catches it and falls back
// to the pure-JS engine, so a native failure never loses the answer.
// ---------------------------------------------------------------------------
struct Fail {
  const char* msg;
};
[[noreturn]] void fail(const char* msg) { throw Fail{msg}; }

// ---------------------------------------------------------------------------
// Growable byte buffer. Pointers into it are only held while no growth
// can happen (callers reserve first).
// ---------------------------------------------------------------------------
struct Buf {
  uint8_t* p = nullptr;
  size_t len = 0;
  size_t cap = 0;
  void reserve(size_t need) {
    if (need <= cap) return;
    size_t nc = cap ? cap : 4096;
    while (nc < need) nc *= 2;
    uint8_t* np = (uint8_t*)realloc(p, nc);
    if (!np) fail("diff: out of memory");
    p = np;
    cap = nc;
  }
  void append(const uint8_t* s, size_t n) {
    reserve(len + n);
    memcpy(p + len, s, n);
    len += n;
  }
  void push(uint8_t b) {
    reserve(len + 1);
    p[len++] = b;
  }
  void clear() { len = 0; }
};

// ---------------------------------------------------------------------------
// Fast byte hash (FxHash-style): 8-byte chunks, multiply-xor.
// ---------------------------------------------------------------------------
inline uint64_t hash_bytes(const uint8_t* b, size_t n, uint64_t seed) {
  const uint64_t K = 0x517cc1b727220a95ULL;
  uint64_t h = seed;
  size_t i = 0;
  while (n >= 8) {
    uint64_t v;
    memcpy(&v, b + i, 8);
    h = (h << 5 | h >> 59) ^ v;
    h *= K;
    i += 8;
    n -= 8;
  }
  if (n >= 4) {
    uint32_t v;
    memcpy(&v, b + i, 4);
    h = (h << 5 | h >> 59) ^ v;
    h *= K;
    i += 4;
    n -= 4;
  }
  while (n > 0) {
    h = (h << 5 | h >> 59) ^ b[i];
    h *= K;
    i += 1;
    n -= 1;
  }
  return h;
}

// ---------------------------------------------------------------------------
// Line interning: flat open-addressing hash table (power of two, linear
// probing) from a line's bytes (+ its bare flag) to a small integer id.
// Slots carry an epoch so the table is never zeroed between cases.
// Slot: hash u64, id u32, ptr (into a decoded text buffer), len u32,
// bare u32, epoch u32 -> 32 bytes.
// ---------------------------------------------------------------------------
constexpr size_t HT_BITS = 17;
constexpr size_t HT_SIZE = size_t{1} << HT_BITS;
constexpr size_t HT_MASK = HT_SIZE - 1;

struct Slot {
  uint64_t hash;
  uint32_t id;
  const uint8_t* ptr;
  uint32_t len;
  uint32_t bare;
  uint32_t epoch;
};

struct Interner {
  Slot* table = nullptr;  // HT_SIZE slots, malloc'd once
  uint32_t epoch = 1;
  uint32_t next_id = 0;
  // (ptr, len) of each id's line bytes, for the patch builder.
  struct Span {
    const uint8_t* ptr;
    uint32_t len;
  };
  Span* spans = nullptr;
  size_t spans_len = 0;
  size_t spans_cap = 0;

  void init() {
    if (!table) {
      table = (Slot*)calloc(HT_SIZE, sizeof(Slot));
      if (!table) fail("diff: out of memory");
    }
  }
  void begin_case() {
    epoch++;
    if (epoch == 0) {  // wrapped: clear the table once in a blue moon
      memset(table, 0, HT_SIZE * sizeof(Slot));
      epoch = 1;
    }
    next_id = 0;
    spans_len = 0;
  }
  uint32_t intern(const uint8_t* key, uint32_t klen, bool bare) {
    uint64_t h = hash_bytes(key, klen, 0x9e3779b97f4a7c15ULL);
    if (bare) h ^= 0x9e3779b97f4a7c15ULL;
    if (h == 0) h = 1;
    size_t idx = (size_t)h & HT_MASK;
    const uint32_t ep = epoch;
    for (;;) {
      Slot& s = table[idx];
      if (s.epoch != ep) {
        // empty (or stale): claim it
        uint32_t id = next_id++;
        s.hash = h;
        s.id = id;
        s.ptr = key;
        s.len = klen;
        s.bare = bare ? 1u : 0u;
        s.epoch = ep;
        if (spans_len == spans_cap) {
          size_t nc = spans_cap ? spans_cap * 2 : 65536;
          spans = (Span*)realloc(spans, nc * sizeof(Span));
          if (!spans) fail("diff: out of memory");
          spans_cap = nc;
        }
        spans[spans_len].ptr = key;
        spans[spans_len].len = klen;
        spans_len++;
        return id;
      }
      if (s.hash == h && s.bare == (bare ? 1u : 0u) && s.len == klen &&
          memcmp(s.ptr, key, klen) == 0) {
        return s.id;
      }
      idx = (idx + 1) & HT_MASK;
    }
  }
};

// Forward declarations (defined with the JSON section below).
extern bool g_have_avx2;
#if DIFF_X86_64
__attribute__((target("avx2"))) uint32_t scan_newline_avx2(const uint8_t* p);
#endif

// One line: offset into its text buffer, length without '\n', bare flag.
struct LineRef {
  uint32_t off;
  uint32_t len;
  uint32_t bare;
};

// Split a text into lines, appending to a growable array. Returns the
// count. Empty text has no lines.
size_t split_lines(const uint8_t* t, size_t n, LineRef*& refs, size_t& cap) {
  if (n == 0) return 0;
  size_t count = 0;
  auto push_ref = [&](uint32_t off, uint32_t len, uint32_t bare) {
    if (count >= cap) {
      size_t nc = cap ? cap * 2 : 32768;
      refs = (LineRef*)realloc(refs, nc * sizeof(LineRef));
      if (!refs) fail("diff: out of memory");
      cap = nc;
    }
    refs[count].off = off;
    refs[count].len = len;
    refs[count].bare = bare;
    count++;
  };
  const uint8_t* p = t;
  const uint8_t* end = t + n;
  const uint8_t* ls = t;  // start of the current line
#if DIFF_X86_64
  if (g_have_avx2) {
    // 32-byte chunks: every set bit in the mask ends a line.
    while (p + 32 <= end) {
      uint32_t mask = scan_newline_avx2(p);
      while (mask != 0) {
        unsigned b = __builtin_ctz(mask);
        mask &= mask - 1;
        const uint8_t* nl = p + b;
        push_ref((uint32_t)(ls - t), (uint32_t)(nl - ls), 0);
        ls = nl + 1;
      }
      p += 32;
    }
  }
#endif
  while (p < end) {
    const uint8_t* nl = (const uint8_t*)memchr(p, '\n', (size_t)(end - p));
    if (!nl) break;
    push_ref((uint32_t)(ls - t), (uint32_t)(nl - ls), 0);
    ls = nl + 1;
    p = nl + 1;
  }
  if (ls < end) push_ref((uint32_t)(ls - t), (uint32_t)(end - ls), 1);
  return count;
}

// ---------------------------------------------------------------------------
// Minimal JSON handling. The input is [{"id":"...","input":{"old":"...",
// "new":"..."}}]. Strings are decoded (escapes, \uXXXX incl. surrogate
// pairs) into caller buffers.
// ---------------------------------------------------------------------------
struct Cursor {
  const uint8_t* ptr;
  size_t len;
  size_t pos = 0;
  uint8_t peek() const { return pos < len ? ptr[pos] : 0; }
  uint8_t next() {
    uint8_t b = peek();
    if (pos < len) pos++;
    return b;
  }
  void skip_ws() {
    while (pos < len) {
      uint8_t b = ptr[pos];
      if (b == ' ' || b == '\t' || b == '\n' || b == '\r')
        pos++;
      else
        break;
    }
  }
  bool expect(uint8_t b) {
    skip_ws();
    if (peek() == b) {
      pos++;
      return true;
    }
    return false;
  }
  uint32_t read_hex4() {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
      uint8_t b = next();
      uint32_t d;
      if (b >= '0' && b <= '9')
        d = (uint32_t)(b - '0');
      else if (b >= 'a' && b <= 'f')
        d = (uint32_t)(b - 'a' + 10);
      else if (b >= 'A' && b <= 'F')
        d = (uint32_t)(b - 'A' + 10);
      else
        fail("diff: bad \\u escape");
      v = (v << 4) | d;
    }
    return v;
  }
  // Parse a JSON string (the opening quote is the next non-ws byte),
  // decoding escapes into `dst`. Fast path: 32-byte AVX2 (or 8-byte SWAR)
  // chunks with no backslash or quote are bulk-copied.
  size_t parse_string_into(Buf& dst);
};

void push_utf8(Buf& dst, uint32_t cp) {
  if (cp < 0x80) {
    dst.push((uint8_t)cp);
  } else if (cp < 0x800) {
    dst.push((uint8_t)(0xC0 | (cp >> 6)));
    dst.push((uint8_t)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    dst.push((uint8_t)(0xE0 | (cp >> 12)));
    dst.push((uint8_t)(0x80 | ((cp >> 6) & 0x3F)));
    dst.push((uint8_t)(0x80 | (cp & 0x3F)));
  } else {
    dst.push((uint8_t)(0xF0 | (cp >> 18)));
    dst.push((uint8_t)(0x80 | ((cp >> 12) & 0x3F)));
    dst.push((uint8_t)(0x80 | ((cp >> 6) & 0x3F)));
    dst.push((uint8_t)(0x80 | (cp & 0x3F)));
  }
}

#if DIFF_X86_64
// AVX2 scan: returns a 32-bit mask, one bit per byte, set where the byte
// is '"' (0x22) or '\\' (0x5C). Only called when AVX2 is present.
__attribute__((target("avx2"))) uint32_t scan_special_avx2(const uint8_t* p) {
  __m256i v = _mm256_loadu_si256((const __m256i*)p);
  __m256i q = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('"'));
  __m256i b = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\\'));
  __m256i h = _mm256_or_si256(q, b);
  return (uint32_t)_mm256_movemask_epi8(h);
}

// AVX2 scan: mask of bytes needing JSON escaping: '"' (0x22), '\\'
// (0x5C), or < 0x20 (unsigned compare via the 0x80 bias trick).
__attribute__((target("avx2"))) uint32_t scan_escape_avx2(const uint8_t* p) {
  __m256i v = _mm256_loadu_si256((const __m256i*)p);
  __m256i q = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('"'));
  __m256i b = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\\'));
  __m256i biased = _mm256_xor_si256(v, _mm256_set1_epi8((char)0x80));
  __m256i c = _mm256_cmpgt_epi8(_mm256_set1_epi8((char)(0x20 ^ 0x80)), biased);
  __m256i h = _mm256_or_si256(_mm256_or_si256(q, b), c);
  return (uint32_t)_mm256_movemask_epi8(h);
}

// AVX2 scan: mask of bytes that are '\n' (0x0A).
__attribute__((target("avx2"))) uint32_t scan_newline_avx2(const uint8_t* p) {
  __m256i v = _mm256_loadu_si256((const __m256i*)p);
  __m256i q = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\n'));
  return (uint32_t)_mm256_movemask_epi8(q);
}
#endif

// SWAR: a mask with 0x80 in each byte position where `x` holds `v`.
inline uint64_t has_byte(uint64_t x, uint64_t v) {
  uint64_t t = x ^ (v * 0x0101010101010101ULL);
  return (t - 0x0101010101010101ULL) & ~t & 0x8080808080808080ULL;
}

bool g_have_avx2 = false;

size_t Cursor::parse_string_into(Buf& dst) {
  skip_ws();
  if (peek() != '"') fail("diff: expected string");
  pos++;
  size_t start = dst.len;
  for (;;) {
#if DIFF_X86_64
    if (g_have_avx2) {
      while (pos + 32 <= len) {
        uint32_t hit = scan_special_avx2(ptr + pos);
        if (hit == 0) {
          dst.reserve(dst.len + 32);
          memcpy(dst.p + dst.len, ptr + pos, 32);
          dst.len += 32;
          pos += 32;
          continue;
        }
        unsigned idx = __builtin_ctz(hit);
        if (idx > 0) {
          dst.reserve(dst.len + idx);
          memcpy(dst.p + dst.len, ptr + pos, idx);
          dst.len += idx;
          pos += idx;
        }
        break;
      }
    } else {
#endif
      while (pos + 8 <= len) {
        uint64_t chunk;
        memcpy(&chunk, ptr + pos, 8);
        uint64_t hit = has_byte(chunk, 0x5C) | has_byte(chunk, 0x22);
        if (hit == 0) {
          dst.reserve(dst.len + 8);
          memcpy(dst.p + dst.len, ptr + pos, 8);
          dst.len += 8;
          pos += 8;
          continue;
        }
        size_t idx = (size_t)(__builtin_ctzll(hit) / 8);
        if (idx > 0) {
          dst.reserve(dst.len + idx);
          memcpy(dst.p + dst.len, ptr + pos, idx);
          dst.len += idx;
          pos += idx;
        }
        break;
      }
#if DIFF_X86_64
    }
#endif
    if (pos >= len) fail("diff: unterminated string");
    uint8_t b = next();
    if (b == '"') break;
    if (b != '\\') {
      dst.push(b);
      continue;
    }
    uint8_t e = next();
    switch (e) {
      case '"': dst.push('"'); break;
      case '\\': dst.push('\\'); break;
      case '/': dst.push('/'); break;
      case 'b': dst.push(0x08); break;
      case 'f': dst.push(0x0c); break;
      case 'n': dst.push('\n'); break;
      case 'r': dst.push('\r'); break;
      case 't': dst.push('\t'); break;
      case 'u': {
        uint32_t cp = read_hex4();
        if (cp >= 0xD800 && cp < 0xDC00) {
          if (peek() == '\\' && pos + 1 < len && ptr[pos + 1] == 'u') {
            pos += 2;
            uint32_t lo = read_hex4();
            if (lo >= 0xDC00 && lo < 0xE000)
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            else
              cp = 0xFFFD;
          } else {
            cp = 0xFFFD;
          }
        } else if (cp >= 0xDC00 && cp < 0xE000) {
          cp = 0xFFFD;
        }
        push_utf8(dst, cp);
        break;
      }
      default: fail("diff: bad escape");
    }
  }
  return dst.len - start;
}

/// Append `s` to `dst`, JSON-escaping ", \, and control chars.
/// Fast scan (AVX2 32-byte or SWAR 8-byte chunks) finds the next byte
/// that needs escaping; clean stretches are bulk-copied.
void push_json_escaped(Buf& dst, const uint8_t* s, size_t n) {
  static const char HEX[] = "0123456789abcdef";
  size_t i = 0;
  while (i < n) {
    // Find the next special byte at or after i.
    size_t j = i;
    size_t hit_at = n;  // index of the next special byte, or n
#if DIFF_X86_64
    if (g_have_avx2) {
      while (j + 32 <= n) {
        uint32_t hit = scan_escape_avx2(s + j);
        if (hit == 0) {
          j += 32;
          continue;
        }
        hit_at = j + __builtin_ctz(hit);
        break;
      }
    } else {
#endif
      while (j + 8 <= n) {
        uint64_t chunk;
        memcpy(&chunk, s + j, 8);
        // quote, backslash, or a control byte (< 0x20: high nibble 0/1).
        uint64_t hi = chunk & 0xF0F0F0F0F0F0F0F0ULL;
        uint64_t hit = has_byte(chunk, 0x5C) | has_byte(chunk, 0x22) |
                       has_byte(hi, 0x00) | has_byte(hi, 0x10);
        if (hit == 0) {
          j += 8;
          continue;
        }
        hit_at = j + (size_t)(__builtin_ctzll(hit) / 8);
        break;
      }
#if DIFF_X86_64
    }
#endif
    if (hit_at == n) {
      // No special byte in the scanned tail; check the unscanned tail.
      size_t k = j;
      while (k < n) {
        uint8_t b = s[k];
        if (b == '"' || b == '\\' || b < 0x20) {
          hit_at = k;
          break;
        }
        k++;
      }
      if (hit_at == n) {
        dst.append(s + i, n - i);
        return;
      }
    }
    if (hit_at > i) dst.append(s + i, hit_at - i);
    uint8_t b = s[hit_at];
    switch (b) {
      case '"': dst.append((const uint8_t*)"\\\"", 2); break;
      case '\\': dst.append((const uint8_t*)"\\\\", 2); break;
      case '\n': dst.append((const uint8_t*)"\\n", 2); break;
      case '\r': dst.append((const uint8_t*)"\\r", 2); break;
      case '\t': dst.append((const uint8_t*)"\\t", 2); break;
      case 0x08: dst.append((const uint8_t*)"\\b", 2); break;
      case 0x0c: dst.append((const uint8_t*)"\\f", 2); break;
      default: {
        uint8_t tmp[6] = {'\\', 'u', '0', '0', (uint8_t)HEX[b >> 4],
                          (uint8_t)HEX[b & 0x0f]};
        dst.append(tmp, 6);
      }
    }
    i = hit_at + 1;
  }
}

// ---------------------------------------------------------------------------
// Myers's greedy search (exact port of the v3 JS engine) + backtrack.
// Operates on interned line ids (u32). Returns the edit runs.
// ---------------------------------------------------------------------------
constexpr int KEEP = 0;
constexpr int DELETE = 1;
constexpr int INSERT = 2;
constexpr int MARGIN = 192;  // fixed band around the end diagonal
constexpr int MARGIN_TIGHT = 144;  // first band tried (falls back to 192)

struct Runs {
  // pairs of (kind u8, count u32) packed as 8 bytes each.
  uint8_t* buf = nullptr;
  size_t len = 0;
  size_t cap = 0;
  void reserve(size_t n) {
    if (n <= cap) return;
    size_t nc = cap ? cap : 8192;
    while (nc < n) nc *= 2;
    buf = (uint8_t*)realloc(buf, nc * 8);
    if (!buf) fail("diff: out of memory");
    cap = nc;
  }
  void push(int kind, uint32_t count) {
    if (count == 0) return;
    if (len > 0 && buf[(len - 1) * 8] == (uint8_t)kind) {
      uint32_t c;
      memcpy(&c, buf + (len - 1) * 8 + 4, 4);
      c += count;
      memcpy(buf + (len - 1) * 8 + 4, &c, 4);
      return;
    }
    reserve(len + 1);
    buf[len * 8] = (uint8_t)kind;
    memcpy(buf + len * 8 + 4, &count, 4);
    len++;
  }
  void get(size_t i, int& kind, uint32_t& count) const {
    kind = buf[i * 8];
    memcpy(&count, buf + i * 8 + 4, 4);
  }
};

// One greedy walk: an upper bound on the edit distance (same shape as
// the JS engine's greedyWalk).
int greedy_walk(const uint32_t* a, int n, const uint32_t* b, int m) {
  const int W = 64;
  int i = 0, j = 0, edits = 0;
  while (i < n && j < m) {
    if (a[i] == b[j]) {
      i++;
      j++;
      continue;
    }
    int t = 0;
    int j_last = m - 1 < j + W ? m - 1 : j + W;
    for (int k = j + 1; k <= j_last; k++) {
      if (b[k] == a[i] && (k + 1 >= m || i + 1 >= n || b[k + 1] == a[i + 1])) {
        t = k - j;
        break;
      }
    }
    if (t > 0) {
      edits += t;
      j += t;
      continue;
    }
    int s = 0;
    int i_last = n - 1 < i + W ? n - 1 : i + W;
    for (int k = i + 1; k <= i_last; k++) {
      if (a[k] == b[j] && (k + 1 >= n || j + 1 >= m || a[k + 1] == b[j + 1])) {
        s = k - i;
        break;
      }
    }
    if (s > 0) {
      edits += s;
      i += s;
      continue;
    }
    edits++;
    i++;
  }
  edits += (n - i) + (m - j);
  return edits;
}

// The search trace: one flat int32 array, rows appended in order.
// Row metadata (offset, first k, width) is kept in side arrays.
struct Trace {
  int32_t* flat = nullptr;
  size_t flat_len = 0;
  size_t flat_cap = 0;
  size_t* offs = nullptr;
  int* k0s = nullptr;
  size_t* widths = nullptr;
  size_t rows_len = 0;
  size_t rows_cap = 0;
  void reset() {
    flat_len = 0;
    rows_len = 0;
  }
  void reserve_flat(size_t n) {
    if (n <= flat_cap) return;
    size_t nc = flat_cap ? flat_cap : (size_t{1} << 20);
    while (nc < n) nc *= 2;
    flat = (int32_t*)realloc(flat, nc * sizeof(int32_t));
    if (!flat) fail("diff: out of memory");
    flat_cap = nc;
  }
  void reserve_rows(size_t n) {
    if (n <= rows_cap) return;
    size_t nc = rows_cap ? rows_cap : 4096;
    while (nc < n) nc *= 2;
    offs = (size_t*)realloc(offs, nc * sizeof(size_t));
    k0s = (int*)realloc(k0s, nc * sizeof(int));
    widths = (size_t*)realloc(widths, nc * sizeof(size_t));
    if (!offs || !k0s || !widths) fail("diff: out of memory");
    rows_cap = nc;
  }
};

// One Myers cell: the furthest x on diagonal k at level d (d==0 starts
// at 0), snake-following equal lines. Returns 1 when the cell reaches
// both ends. `x_out` is the furthest x (or -1 when unreachable).
inline int cell_compute(const uint32_t* a, int n, const uint32_t* b, int m,
                        const int32_t* prev, int prev_k0, size_t prev_w,
                        int k, int d, int& x_out) {
  int x;
  if (d == 0) {
    x = 0;
  } else {
    int pi = (k - 1 - prev_k0) >> 1;
    int x_down = (pi >= 0 && (size_t)pi < prev_w) ? prev[pi] : -1;
    int x_up = (pi + 1 >= 0 && (size_t)(pi + 1) < prev_w) ? prev[pi + 1] : -1;
    int can_remove = (x_down >= 0 && x_down < n);
    int can_add = (x_up >= 0 && x_up - k <= m);
    if (!can_remove && !can_add) {
      x_out = -1;
      return 0;
    }
    int by_del = can_remove ? x_down + 1 : -1;
    int by_ins = can_add ? x_up : -1;
    x = (by_del >= by_ins) ? x_down + 1 : x_up;
  }
  int xx = x;
  int yy = xx - k;
  while (xx < n && yy >= 0 && yy < m && a[xx] == b[yy]) {
    xx++;
    yy++;
  }
  x_out = xx;
  return (xx == n && yy == m) ? 1 : 0;
}

#if DIFF_X86_64
// AVX2 row kernel: 8 diagonals per iteration for the max-select part
// (the two predecessor loads are contiguous), then a scalar snake per
// lane (snakes are almost always 0-1 lines). Scalar head/tail where a
// full 8-wide group does not fit the previous row. Returns 1 when a
// cell reaches both ends.
__attribute__((target("avx2"))) int search_row_avx2(
    const uint32_t* a, int n, const uint32_t* b, int m,
    const int32_t* prev, int prev_k0, size_t prev_w, int32_t* cur, int klo,
    int khi) {
  size_t width = (size_t)(((khi - klo) >> 1) + 1);
  size_t idx = 0;
  while (idx < width) {
    int k = klo + (int)(idx * 2);
    int pi = (k - 1 - prev_k0) >> 1;
    if (pi >= 0 && pi + 9 <= (int)prev_w && idx + 8 <= width) break;
    int x;
    if (cell_compute(a, n, b, m, prev, prev_k0, prev_w, k, 1, x)) return 1;
    cur[idx] = x;
    idx++;
  }
  const __m256i ones = _mm256_set1_epi32(1);
  const __m256i minus1 = _mm256_set1_epi32(-1);
  const __m256i vn = _mm256_set1_epi32(n);
  const __m256i vm1 = _mm256_set1_epi32(m + 1);
  const __m256i step = _mm256_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14);
  while (idx + 8 <= width) {
    int k = klo + (int)(idx * 2);
    int pi = (k - 1 - prev_k0) >> 1;
    if (!(pi >= 0 && pi + 9 <= (int)prev_w)) break;
    __m256i down = _mm256_loadu_si256((const __m256i*)(prev + pi));
    __m256i up = _mm256_loadu_si256((const __m256i*)(prev + pi + 1));
    __m256i can_r = _mm256_and_si256(_mm256_cmpgt_epi32(down, minus1),
                                     _mm256_cmpgt_epi32(vn, down));
    __m256i kvec = _mm256_add_epi32(_mm256_set1_epi32(k), step);
    __m256i y_up = _mm256_sub_epi32(up, kvec);
    __m256i can_a = _mm256_and_si256(_mm256_cmpgt_epi32(up, minus1),
                                     _mm256_cmpgt_epi32(vm1, y_up));
    __m256i by_del =
        _mm256_blendv_epi8(minus1, _mm256_add_epi32(down, ones), can_r);
    __m256i by_ins = _mm256_blendv_epi8(minus1, up, can_a);
    __m256i xv = _mm256_max_epi32(by_del, by_ins);
    _mm256_storeu_si256((__m256i*)(cur + idx), xv);
    int32_t xs[8];
    _mm256_storeu_si256((__m256i*)xs, xv);
    for (int j = 0; j < 8; j++) {
      int xx = xs[j];
      if (xx < 0) continue;
      int kj = k + 2 * j;
      int yy = xx - kj;
      while (xx < n && yy >= 0 && yy < m && a[xx] == b[yy]) {
        xx++;
        yy++;
      }
      cur[idx + j] = xx;
      if (xx == n && yy == m) return 1;
    }
    idx += 8;
  }
  while (idx < width) {
    int k = klo + (int)(idx * 2);
    int x;
    if (cell_compute(a, n, b, m, prev, prev_k0, prev_w, k, 1, x)) return 1;
    cur[idx] = x;
    idx++;
  }
  return 0;
}
#endif

// Myers's greedy search. `finite` selects the fixed band [k_lo, k_hi];
// otherwise the reachability band only. Returns the distance, or -1
// when the band runs out before both ends are reached.
int search_banded(const uint32_t* a, int n, const uint32_t* b, int m,
                  int bound, int k_lo, int k_hi, bool finite, Trace& tr) {
  const int k_end = n - m;
  const int d_max = n + m < bound ? n + m : bound;
  tr.reset();
  for (int d = 0; d <= d_max; d++) {
    int slack = bound - d;
    int klo = -d;
    if (k_end - slack > klo) klo = k_end - slack;
    if (finite && k_lo > klo) klo = k_lo;
    int khi = d;
    if (k_end + slack < khi) khi = k_end + slack;
    if (finite && k_hi < khi) khi = k_hi;
    if (((klo - d) & 1) != 0) klo++;
    if (((khi - d) & 1) != 0) khi--;
    if (klo > khi) return -1;
    size_t width = (size_t)(((khi - klo) >> 1) + 1);
    tr.reserve_flat(tr.flat_len + width);
    tr.reserve_rows(tr.rows_len + 1);
    size_t row_off = tr.flat_len;
    int32_t* cur = tr.flat + row_off;
    tr.flat_len += width;
    tr.offs[tr.rows_len] = row_off;
    tr.k0s[tr.rows_len] = klo;
    tr.widths[tr.rows_len] = width;
    tr.rows_len++;
    const int32_t* prev = nullptr;
    int prev_k0 = 0;
    size_t prev_w = 0;
    if (d > 0) {
      prev = tr.flat + tr.offs[tr.rows_len - 2];
      prev_k0 = tr.k0s[tr.rows_len - 2];
      prev_w = tr.widths[tr.rows_len - 2];
    }
#if DIFF_X86_64
    if (d > 0 && g_have_avx2 && width >= 8) {
      if (search_row_avx2(a, n, b, m, prev, prev_k0, prev_w, cur, klo, khi))
        return d;
      continue;
    }
#endif
    size_t idx = 0;
    for (int k = klo; k <= khi; k += 2, idx++) {
      int x;
      if (cell_compute(a, n, b, m, prev, prev_k0, prev_w, k, d, x)) return d;
      cur[idx] = x;
    }
  }
  return -1;
}

// The runs of the edit script of a into b. Exact port of the JS engine's
// diffRuns. The band is tried tight first (144), then at the full margin
// (192), then unbanded, then unbounded: a band that ever proves too tight
// to reach the end falls back, so the answer never depends on the band.
void diff_runs(const uint32_t* a, int n, const uint32_t* b, int m, Trace& tr,
              Runs& out) {
  int g = greedy_walk(a, n, b, m);
  int k_end = n - m;
  int k_lo = (0 < k_end ? 0 : k_end) - MARGIN;
  int k_hi = (0 > k_end ? 0 : k_end) + MARGIN;
  int k_lo_t = (0 < k_end ? 0 : k_end) - MARGIN_TIGHT;
  int k_hi_t = (0 > k_end ? 0 : k_end) + MARGIN_TIGHT;
  int distance = search_banded(a, n, b, m, g, k_lo_t, k_hi_t, true, tr);
  if (distance < 0) distance = search_banded(a, n, b, m, g, k_lo, k_hi, true, tr);
  if (distance < 0) distance = search_banded(a, n, b, m, g, 0, 0, false, tr);
  if (distance < 0)
    distance = search_banded(a, n, b, m, 0x3fffffff, 0, 0, false, tr);
  if (distance < 0) fail("diff: search ended without reaching both ends");
  // Walk the trace back from both ends, re-deciding each step exactly as
  // the forward search did, and collect the script in reverse.
  Runs rev;
  int x = n;
  int y = m;
  for (int d = distance; d >= 1; d--) {
    int k = x - y;
    size_t pd = (size_t)(d - 1);
    const int32_t* prev = tr.flat + tr.offs[pd];
    int prev_k0 = tr.k0s[pd];
    size_t prev_w = tr.widths[pd];
    int pi = (k - 1 - prev_k0) >> 1;
    int x_down = (pi >= 0 && (size_t)pi < prev_w) ? prev[pi] : -1;
    int x_up = (pi + 1 >= 0 && (size_t)(pi + 1) < prev_w) ? prev[pi + 1] : -1;
    int can_remove = (x_down >= 0 && x_down < n);
    int can_add = (x_up >= 0 && x_up - k <= m);
    if (!can_remove && !can_add)
      fail("diff: the trace ends before the start");
    int by_del = can_remove ? x_down + 1 : -1;
    int by_ins = can_add ? x_up : -1;
    int del = (by_del >= by_ins) ? 1 : 0;
    int prev_k = del ? k - 1 : k + 1;
    int prev_x = del ? x_down : x_up;
    int prev_y = prev_x - prev_k;
    int x_after = del ? prev_x + 1 : prev_x;
    int snake = x - x_after;
    if (snake > 0) rev.push(KEEP, (uint32_t)snake);
    rev.push(del ? DELETE : INSERT, 1);
    x = prev_x;
    y = prev_y;
  }
  if (x > 0) rev.push(KEEP, (uint32_t)x);
  for (size_t i = rev.len; i > 0; i--) {
    int kind;
    uint32_t count;
    rev.get(i - 1, kind, count);
    out.push(kind, count);
  }
}

// ---------------------------------------------------------------------------
// Patch builder (exact port of the JS engine's buildPatch). Appends the
// patch bytes to `out`. Line bytes come from the span table via the ids.
// ---------------------------------------------------------------------------
constexpr int CONTEXT = 3;

void push_u32(Buf& out, uint32_t v) {
  char tmp[10];
  int n = 0;
  if (v == 0) {
    tmp[n++] = '0';
  } else {
    while (v > 0) {
      tmp[n++] = (char)('0' + (v % 10));
      v /= 10;
    }
  }
  for (int i = n - 1; i >= 0; i--) out.push((uint8_t)tmp[i]);
}

struct Change {
  int o, p, dels, ins;
};

void build_patch(const Runs& runs, const uint32_t* old_ids, int n,
                 const uint32_t* new_ids, int m, const Interner& interner,
                 bool old_bare, bool new_bare, Buf& out) {
  // change runs, then hunks over them (stack arrays: bounded by the
  // number of change runs, far below these caps on real cases).
  Change* ch = (Change*)malloc(sizeof(Change) * 65536);
  if (!ch) fail("diff: out of memory");
  size_t nchanges = 0;
  int o = 0, p = 0, deleted = 0, inserted = 0;
  for (size_t ri = 0; ri < runs.len; ri++) {
    int kind;
    uint32_t count;
    runs.get(ri, kind, count);
    int c = (int)count;
    if (kind == KEEP) {
      o += c;
      p += c;
      continue;
    }
    bool need_new = nchanges == 0;
    if (!need_new) {
      const Change& last = ch[nchanges - 1];
      need_new = !(last.o + last.dels == o && last.p + last.ins == p);
    }
    if (need_new) {
      if (nchanges >= 65536) fail("diff: too many change runs");
      ch[nchanges].o = o;
      ch[nchanges].p = p;
      ch[nchanges].dels = 0;
      ch[nchanges].ins = 0;
      nchanges++;
    }
    Change& cur = ch[nchanges - 1];
    if (kind == DELETE) {
      cur.dels += c;
      o += c;
      deleted += c;
    } else {
      cur.ins += c;
      p += c;
      inserted += c;
    }
  }
  // hunks: (start, end) indices into ch
  struct Hunk {
    size_t s, e;
  };
  Hunk* hu = (Hunk*)malloc(sizeof(Hunk) * 32768);
  if (!hu) {
    free(ch);
    fail("diff: out of memory");
  }
  size_t nhunks = 0;
  for (size_t ci = 0; ci < nchanges; ci++) {
    if (nhunks > 0) {
      const Change& pc = ch[hu[nhunks - 1].e - 1];
      if (ch[ci].o - (pc.o + pc.dels) <= 2 * CONTEXT) {
        hu[nhunks - 1].e = ci + 1;
        continue;
      }
    }
    if (nhunks >= 32768) fail("diff: too many hunks");
    hu[nhunks].s = ci;
    hu[nhunks].e = ci + 1;
    nhunks++;
  }
  out.append((const uint8_t*)"makefun-diff/1 old=", 19);
  push_u32(out, (uint32_t)n);
  out.append((const uint8_t*)" new=", 5);
  push_u32(out, (uint32_t)m);
  out.append((const uint8_t*)" hunks=", 7);
  push_u32(out, (uint32_t)nhunks);
  out.append((const uint8_t*)" deleted=", 9);
  push_u32(out, (uint32_t)deleted);
  out.append((const uint8_t*)" inserted=", 10);
  push_u32(out, (uint32_t)inserted);
  out.push('\n');
  auto emit_line = [&](uint8_t mark, const Interner::Span& sp, bool bare) {
    out.push(mark);
    out.append(sp.ptr, sp.len);
    if (bare)
      out.append((const uint8_t*)"\n%\n", 3);
    else
      out.push('\n');
  };
  for (size_t hi = 0; hi < nhunks; hi++) {
    const Change& fc = ch[hu[hi].s];
    const Change& lc = ch[hu[hi].e - 1];
    int old_start = fc.o - CONTEXT < 0 ? 0 : fc.o - CONTEXT;
    int new_start = fc.p - (fc.o - old_start);
    int after = CONTEXT < n - (lc.o + lc.dels) ? CONTEXT : n - (lc.o + lc.dels);
    int old_end = lc.o + lc.dels + after;
    int new_end = lc.p + lc.ins + after;
    out.append((const uint8_t*)"@ ", 2);
    push_u32(out, (uint32_t)(old_start + 1));
    out.push(' ');
    push_u32(out, (uint32_t)(old_end - old_start));
    out.push(' ');
    push_u32(out, (uint32_t)(new_start + 1));
    out.push(' ');
    push_u32(out, (uint32_t)(new_end - new_start));
    out.push('\n');
    int at = old_start;
    for (size_t ci = hu[hi].s; ci < hu[hi].e; ci++) {
      const Change& c = ch[ci];
      while (at < c.o) {
        bool bare = old_bare && at == n - 1;
        emit_line('=', interner.spans[old_ids[at]], bare);
        at++;
      }
      for (int i = 0; i < c.dels; i++) {
        int idx = c.o + i;
        bool bare = old_bare && idx == n - 1;
        emit_line('-', interner.spans[old_ids[idx]], bare);
      }
      for (int i = 0; i < c.ins; i++) {
        int idx = c.p + i;
        bool bare = new_bare && idx == m - 1;
        emit_line('+', interner.spans[new_ids[idx]], bare);
      }
      at = c.o + c.dels;
    }
    while (at < old_end) {
      bool bare = old_bare && at == n - 1;
      emit_line('=', interner.spans[old_ids[at]], bare);
      at++;
    }
  }
  free(ch);
  free(hu);
}

// ---------------------------------------------------------------------------
// One case: split + intern + trim + search + patch.
// ---------------------------------------------------------------------------
struct Engine {
  Interner interner;
  Trace trace;
  Buf text_old;
  Buf text_new;
  Buf patch;
  LineRef* old_refs = nullptr;
  LineRef* new_refs = nullptr;
  size_t old_refs_cap = 0;
  size_t new_refs_cap = 0;
  uint32_t* old_ids = nullptr;
  uint32_t* new_ids = nullptr;
  size_t ids_cap = 0;
  Runs mid_runs;
  Runs runs;

  void ensure_ids(size_t n) {
    if (n <= ids_cap) return;
    size_t nc = ids_cap ? ids_cap : 32768;
    while (nc < n) nc *= 2;
    old_ids = (uint32_t*)realloc(old_ids, nc * sizeof(uint32_t));
    new_ids = (uint32_t*)realloc(new_ids, nc * sizeof(uint32_t));
    if (!old_ids || !new_ids) fail("diff: out of memory");
    ids_cap = nc;
  }

  void process_case(const uint8_t* old_t, size_t old_n, const uint8_t* new_t,
                    size_t new_n) {
    interner.init();
    interner.begin_case();
    size_t n0 = split_lines(old_t, old_n, old_refs, old_refs_cap);
    size_t m0 = split_lines(new_t, new_n, new_refs, new_refs_cap);
    ensure_ids(n0 > m0 ? n0 : m0);
    for (size_t i = 0; i < n0; i++) {
      const LineRef& lr = old_refs[i];
      old_ids[i] =
          interner.intern(old_t + lr.off, lr.len, lr.bare != 0);
    }
    for (size_t i = 0; i < m0; i++) {
      const LineRef& lr = new_refs[i];
      new_ids[i] =
          interner.intern(new_t + lr.off, lr.len, lr.bare != 0);
    }
    bool old_bare = n0 > 0 && old_refs[n0 - 1].bare != 0;
    bool new_bare = m0 > 0 && new_refs[m0 - 1].bare != 0;
    size_t prefix = 0;
    while (prefix < n0 && prefix < m0 && old_ids[prefix] == new_ids[prefix])
      prefix++;
    size_t suffix = 0;
    while (suffix < n0 - prefix && suffix < m0 - prefix &&
           old_ids[n0 - 1 - suffix] == new_ids[m0 - 1 - suffix])
      suffix++;
    mid_runs.len = 0;
    diff_runs(old_ids + prefix, (int)(n0 - prefix - suffix),
              new_ids + prefix, (int)(m0 - prefix - suffix), trace, mid_runs);
    runs.len = 0;
    runs.push(KEEP, (uint32_t)prefix);
    for (size_t i = 0; i < mid_runs.len; i++) {
      int kind;
      uint32_t count;
      mid_runs.get(i, kind, count);
      runs.push(kind, count);
    }
    runs.push(KEEP, (uint32_t)suffix);
    patch.clear();
    // The patch is at most the two texts plus a small header per line.
    patch.reserve(old_n + new_n + 4 * (n0 + m0) + 1024);
    build_patch(runs, old_ids, (int)n0, new_ids, (int)m0, interner, old_bare,
                new_bare, patch);
  }
};

// Process a batch: input is [{"id","input":{"old","new"}}]. The answers
// JSON (a plain array of the patches, one per case, in the cases' order)
// is appended to `out`.
void run_batch(const uint8_t* input, size_t input_len, Engine& eng,
               Buf& out) {
  Cursor cur{input, input_len, 0};
  out.push('[');
  if (!cur.expect('[')) fail("diff: expected array");
  bool first = true;
  Buf key;
  Buf tmp;
  auto parse_key = [&]() -> size_t {
    key.clear();
    cur.parse_string_into(key);
    return key.len;
  };
  auto key_is = [&](const char* s) {
    size_t sl = strlen(s);
    return key.len == sl && memcmp(key.p, s, sl) == 0;
  };
  for (;;) {
    cur.skip_ws();
    if (cur.peek() == ']') {
      cur.pos++;
      break;
    }
    if (!first) {
      if (!cur.expect(',')) fail("diff: expected ','");
    }
    first = false;
    if (!cur.expect('{')) fail("diff: expected '{'");
    eng.text_old.clear();
    eng.text_new.clear();
    for (;;) {
      cur.skip_ws();
      if (cur.peek() == '}') {
        cur.pos++;
        break;
      }
      parse_key();
      if (!cur.expect(':')) fail("diff: expected ':'");
      if (key_is("id")) {
        tmp.clear();
        cur.parse_string_into(tmp);
      } else if (key_is("input")) {
        if (!cur.expect('{')) fail("diff: expected '{'");
        for (;;) {
          cur.skip_ws();
          if (cur.peek() == '}') {
            cur.pos++;
            break;
          }
          parse_key();
          if (!cur.expect(':')) fail("diff: expected ':'");
          if (key_is("old") || key_is("new")) {
            Buf& dst = key_is("old") ? eng.text_old : eng.text_new;
            // Decoded text is at most the remaining input bytes.
            dst.reserve(dst.len + (cur.len - cur.pos));
            cur.parse_string_into(dst);
          } else {
            tmp.clear();
            cur.parse_string_into(tmp);
          }
          cur.skip_ws();
          if (cur.peek() == ',') {
            cur.pos++;
            continue;
          }
          if (cur.peek() == '}') {
            cur.pos++;
            break;
          }
          fail("diff: expected ',' or '}'");
        }
      } else {
        tmp.clear();
        cur.parse_string_into(tmp);
      }
      cur.skip_ws();
      if (cur.peek() == ',') {
        cur.pos++;
        continue;
      }
      if (cur.peek() == '}') {
        cur.pos++;
        break;
      }
      fail("diff: expected ',' or '}'");
    }
    eng.process_case(eng.text_old.p, eng.text_old.len, eng.text_new.p,
                     eng.text_new.len);
    if (out.len > 1) out.push(',');
    out.push('"');
    push_json_escaped(out, eng.patch.p, eng.patch.len);
    out.push('"');
  }
  out.push(']');
}

// ---------------------------------------------------------------------------
// N-API bindings. One export: runBatchRaw(buffer) -> Buffer, the answers
// JSON for the cases in the input buffer. Any failure throws a JS Error
// (solve.js catches it and uses the pure-JS engine).
// ---------------------------------------------------------------------------
Engine g_engine;
Buf g_out;

napi_value RunBatchRaw(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok ||
      argc < 1) {
    napi_throw_error(env, nullptr, "diff: runBatchRaw(buffer) expected");
    return nullptr;
  }
  void* data = nullptr;
  size_t len = 0;
  if (napi_get_buffer_info(env, argv[0], &data, &len) != napi_ok) {
    napi_throw_type_error(env, nullptr, "diff: runBatchRaw takes a Buffer");
    return nullptr;
  }
  g_out.clear();
  g_out.reserve(len + 1024);
  try {
    run_batch((const uint8_t*)data, len, g_engine, g_out);
  } catch (const Fail& f) {
    napi_throw_error(env, nullptr, f.msg);
    return nullptr;
  }
  void* out_data = nullptr;
  napi_value out_buf = nullptr;
  if (napi_create_buffer_copy(env, g_out.len, g_out.p, &out_data, &out_buf) !=
      napi_ok) {
    napi_throw_error(env, nullptr, "diff: could not allocate output");
    return nullptr;
  }
  return out_buf;
}

napi_value Version(napi_env env, napi_callback_info /*info*/) {
  napi_value v = nullptr;
  napi_create_uint32(env, 5, &v);
  return v;
}

napi_value Init(napi_env env, napi_value exports) {
#if DIFF_X86_64
  g_have_avx2 = __builtin_cpu_supports("avx2") != 0;
#endif
  napi_property_descriptor desc[] = {
      {"runBatchRaw", nullptr, RunBatchRaw, nullptr, nullptr, nullptr,
       napi_default, nullptr},
      {"version", nullptr, Version, nullptr, nullptr, nullptr, napi_default,
       nullptr},
  };
  if (napi_define_properties(env, exports, 2, desc) != napi_ok) return nullptr;
  return exports;
}

}  // namespace

NAPI_MODULE(diff_native, Init)
