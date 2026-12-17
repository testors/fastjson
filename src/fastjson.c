#include "fastjson.h"

#if !defined(FJ_NO_SIMD) && (defined(__ARM_NEON) || defined(__aarch64__))
#define FJ_HAS_NEON 1
#include <arm_neon.h>
#else
#define FJ_HAS_NEON 0
#endif

#if defined(__GNUC__) || defined(__clang__)
#define fj_likely(x)   __builtin_expect(!!(x), 1)
#define fj_unlikely(x) __builtin_expect(!!(x), 0)
#define fj_noinline    __attribute__((noinline))
#define fj_ctzll(x)    __builtin_ctzll(x)
#elif defined(_MSC_VER)
#define fj_likely(x)   (x)
#define fj_unlikely(x) (x)
#define fj_noinline    __declspec(noinline)
#define fj_ctzll(x)    FJ_CTZLL(x)
#else
#define fj_likely(x)   (x)
#define fj_unlikely(x) (x)
#define fj_noinline
#define fj_ctzll(x)    FJ_CTZLL(x)
#endif

#if FJ_HAS_NEON
static inline uint64_t fj_neon_movemask(uint8x16_t cmp) {
    uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(cmp), 4);
    return vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
}

static inline uint64_t fj_neon_movemask_64(uint8x16_t p0, uint8x16_t p1,
                                           uint8x16_t p2, uint8x16_t p3) {
    static const uint8_t kBitMask[16] = {
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
    };
    const uint8x16_t bm = vld1q_u8(kBitMask);
    uint8x16_t t0 = vandq_u8(p0, bm);
    uint8x16_t t1 = vandq_u8(p1, bm);
    uint8x16_t t2 = vandq_u8(p2, bm);
    uint8x16_t t3 = vandq_u8(p3, bm);
    uint8x16_t sum0 = vpaddq_u8(t0, t1);
    uint8x16_t sum1 = vpaddq_u8(t2, t3);
    sum0 = vpaddq_u8(sum0, sum1);
    sum0 = vpaddq_u8(sum0, sum0);
    return vgetq_lane_u64(vreinterpretq_u64_u8(sum0), 0);
}

static inline uint64_t fj_prefix_xor(uint64_t bitmask) {
#if defined(__ARM_FEATURE_CRYPTO)
    return (uint64_t)vmull_p64(bitmask, ~0ULL);
#else
    bitmask ^= bitmask << 1;
    bitmask ^= bitmask << 2;
    bitmask ^= bitmask << 4;
    bitmask ^= bitmask << 8;
    bitmask ^= bitmask << 16;
    bitmask ^= bitmask << 32;
    return bitmask;
#endif
}

static inline uint64_t fj_compute_escaped(uint64_t bs, uint64_t* prev_escaped) {
    const uint64_t EVEN_BITS = 0x5555555555555555ULL;
    const uint64_t ODD_BITS  = 0xAAAAAAAAAAAAAAAAULL;

    uint64_t bs_eff = bs & ~(*prev_escaped);
    uint64_t starts = bs_eff & ~(bs_eff << 1);
    uint64_t even_starts = starts & EVEN_BITS;
    uint64_t odd_starts  = starts & ODD_BITS;

    uint64_t even_end = even_starts + bs_eff;
    uint64_t odd_end = odd_starts + bs_eff;
    bool odd_overflow = (odd_end < odd_starts);

    uint64_t escaped = (*prev_escaped) | ((even_end & ODD_BITS) | (odd_end & EVEN_BITS));
    *prev_escaped = odd_overflow ? 1ULL : 0ULL;
    return escaped;
}
#endif

// Character class bitflags
enum {
    FJ_CC_WS        = 1u << 0, // ' ', '\t', '\n', '\r'
    FJ_CC_NUM_STOP  = 1u << 1, // WS | ',' | ']' | '}' | '\0'
    FJ_CC_VALID_ESC = 1u << 2  // '"', '\\', '/', 'b', 'f', 'n', 'r', 't'
};

// 256-byte character classification table (stays hot in L1 cache; explicit layout for C11/C++17/MSVC)
// Bits: 1=WS, 2=NUM_STOP, 3=WS|NUM_STOP, 4=VALID_ESC
static const uint8_t FJ_CHAR_CLASS[256] = {
    2,0,0,0, 0,0,0,0, 0,3,3,0, 0,3,0,0, /* 0x00..0x0F: \0, \t, \n, \r */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, /* 0x10..0x1F */
    3,0,4,0, 0,0,0,0, 0,0,0,0, 2,0,0,4, /* 0x20..0x2F: ' ', '"', ',', '/' */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, /* 0x30..0x3F */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, /* 0x40..0x4F */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 4,2,0,0, /* 0x50..0x5F: '\\', ']' */
    0,0,4,0, 0,0,4,0, 0,0,0,0, 0,0,4,0, /* 0x60..0x6F: 'b', 'f', 'n' */
    0,0,4,0, 4,0,0,0, 0,0,0,0, 0,2,0,0, /* 0x70..0x7F: 'r', 't', '}' */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0
};

// Single-table hex decoder: 0..15 for valid hex digits, -1 for invalid
static const int8_t FJ_HEX_VAL[256] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
     0, 1, 2, 3, 4, 5, 6, 7, 8, 9,-1,-1,-1,-1,-1,-1,
    -1,10,11,12,13,14,15,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,10,11,12,13,14,15,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
};

// Direct 1-byte escape lookup table (0 = not a 1-byte escape; explicit layout for C11/C++17/MSVC)
static const uint8_t FJ_ESC_MAP[256] = {
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,       /* 0x00..0x0F */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,       /* 0x10..0x1F */
    0,0,'"',0, 0,0,0,0, 0,0,0,0, 0,0,0,'/',   /* 0x20..0x2F: '"', '/' */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,       /* 0x30..0x3F */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,       /* 0x40..0x4F */
    0,0,0,0, 0,0,0,0, 0,0,0,0, '\\',0,0,0,    /* 0x50..0x5F: '\\' */
    0,0,'\b',0, 0,0,'\f',0, 0,0,0,0, 0,0,'\n',0, /* 0x60..0x6F: 'b', 'f', 'n' */
    0,0,'\r',0, '\t',0,0,0, 0,0,0,0, 0,0,0,0, /* 0x70..0x7F: 'r', 't' */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0
};

static inline fj_status fj_fail(fj_scanner* s, fj_status err, const char* pos) {
    s->err = err;
    s->err_offset = (pos >= s->buf) ? (size_t)(pos - s->buf) : 0;
    return err;
}

static inline bool fj_parse_hex4(const char* p, uint32_t* out_cp) {
    int8_t h0 = FJ_HEX_VAL[(unsigned char)p[0]];
    int8_t h1 = FJ_HEX_VAL[(unsigned char)p[1]];
    int8_t h2 = FJ_HEX_VAL[(unsigned char)p[2]];
    int8_t h3 = FJ_HEX_VAL[(unsigned char)p[3]];
    if (fj_unlikely((h0 | h1 | h2 | h3) < 0)) {
        return false;
    }
    *out_cp = ((uint32_t)h0 << 12) |
              ((uint32_t)h1 << 8)  |
              ((uint32_t)h2 << 4)  |
              ((uint32_t)h3);
    return true;
}

static inline int fj_encode_utf8(uint32_t cp, char* dst) {
    if (cp <= 0x7F) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7FF) {
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp <= 0xFFFF) {
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    dst[0] = (char)(0xF0 | (cp >> 18));
    dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    dst[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

// RFC 3629 strict UTF-8 multi-byte character validator (expects (uint8_t)*p >= 0x80)
static inline const char* fj_validate_utf8_char(const char* p, const char* end) {
    unsigned char b0 = (unsigned char)p[0];
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (p + 2 > end) return NULL;
        unsigned char b1 = (unsigned char)p[1];
        if ((b1 & 0xC0) != 0x80) return NULL;
        return p + 2;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (p + 3 > end) return NULL;
        unsigned char b1 = (unsigned char)p[1];
        unsigned char b2 = (unsigned char)p[2];
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return NULL;
        if (b0 == 0xE0 && b1 < 0xA0) return NULL; // overlong
        if (b0 == 0xED && b1 >= 0xA0) return NULL; // UTF-16 surrogates U+D800..U+DFFF
        return p + 3;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (p + 4 > end) return NULL;
        unsigned char b1 = (unsigned char)p[1];
        unsigned char b2 = (unsigned char)p[2];
        unsigned char b3 = (unsigned char)p[3];
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return NULL;
        if (b0 == 0xF0 && b1 < 0x90) return NULL; // overlong
        if (b0 == 0xF4 && b1 > 0x8F) return NULL; // > U+10FFFF
        return p + 4;
    }
    return NULL;
}

// Fast 4-byte word UTF-8 run validator (borrowed from yyjson's bitmask approach,
// optimized for consecutive 3-byte CJK sequences on little-endian architectures).
static inline const char* fj_validate_utf8_run(const char* p, const char* end, bool padded) {
#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || defined(_WIN32)
    const uint32_t b2_mask = 0x0000C0E0u, b2_patt = 0x000080C0u, b2_requ = 0x0000001Eu;
    const uint32_t b3_mask = 0x00C0C0F0u, b3_patt = 0x008080E0u, b3_requ = 0x0000200Fu, b3_erro = 0x0000200Du;
    const uint32_t b4_mask = 0xC0C0C0F8u, b4_patt = 0x808080F0u, b4_requ = 0x00003007u;
    const uint32_t b4_err0 = 0x00000004u, b4_err1 = 0x00003003u;

    const char* word_end = padded ? end : ((size_t)(end - p) >= 4 ? end - 4 : p);
    while (p < word_end && (unsigned char)*p >= 0x80) {
        uint32_t uni, tmp;
        memcpy(&uni, p, 4);
        if (((uni & b3_mask) == b3_patt) && (tmp = (uni & b3_requ)) && (tmp != b3_erro)) {
            do {
                p += 3;
                if (fj_unlikely(p >= word_end)) break;
                memcpy(&uni, p, 4);
            } while (((uni & b3_mask) == b3_patt) && (tmp = (uni & b3_requ)) && (tmp != b3_erro));
            if (fj_unlikely(p > end)) return NULL;
            continue;
        }
        if (((uni & b2_mask) == b2_patt) && (uni & b2_requ)) {
            p += 2;
            if (fj_unlikely(p > end)) return NULL;
            continue;
        }
        if (((uni & b4_mask) == b4_patt) && (tmp = (uni & b4_requ)) &&
            ((tmp & b4_err0) == 0 || (tmp & b4_err1) == 0)) {
            p += 4;
            if (fj_unlikely(p > end)) return NULL;
            continue;
        }
        return NULL;
    }
#else
    (void)padded;
#endif
    while (p < end && (unsigned char)*p >= 0x80) {
        p = fj_validate_utf8_char(p, end);
        if (fj_unlikely(!p)) return NULL;
    }
    return p;
}

// Fast number parsing helpers (inlined in same TU)
#include "fastjson_num_impl.h"

// Instantiate fast path (zero strict checks)
#define FJ_STRICT 0
#include "fastjson_core_impl.h"
#undef FJ_STRICT

// Instantiate strict path (full RFC 8259 + UTF-8)
#define FJ_STRICT 1
#include "fastjson_core_impl.h"
#undef FJ_STRICT

// ============================================================================
// String unescaping (in-place and scratch-copy)
// ============================================================================

static fj_noinline fj_status fj_unescape_range(const char* src, size_t len, char* dst, uint32_t* out_len) {
    const char* p = src;
    const char* end = src + len;
    char* w = dst;

    // Jump straight to the first backslash once, then tight direct copy without per-escape memchr/memmove
    const char* first_bs = (const char*)memchr(p, '\\', len);
    if (!first_bs) {
        if (w != p && len > 0) memcpy(w, p, len);
        *out_len = (uint32_t)len;
        return FJ_OK;
    }
    size_t prefix = (size_t)(first_bs - p);
    if (w != p && prefix > 0) memcpy(w, p, prefix);
    w += prefix;
    p = first_bs;

    while (p < end) {
        char c = *p++;
        if (c != '\\') {
            *w++ = c;
            continue;
        }
        if (fj_unlikely(p >= end)) return FJ_ERR_INVALID_ESCAPE;

        unsigned char esc = (unsigned char)*p++;
        uint8_t mapped = FJ_ESC_MAP[esc];
        if (fj_likely(mapped != 0)) {
            *w++ = (char)mapped;
            continue;
        }
        if (fj_likely(esc == 'u')) {
            uint32_t cp1 = 0;
            if (fj_unlikely(p + 4 > end || !fj_parse_hex4(p, &cp1))) {
                return FJ_ERR_INVALID_ESCAPE;
            }
            p += 4;
            if (cp1 >= 0xD800 && cp1 <= 0xDBFF) {
                uint32_t cp2 = 0;
                if (fj_unlikely(p + 6 > end || p[0] != '\\' || p[1] != 'u' ||
                                !fj_parse_hex4(p + 2, &cp2) ||
                                cp2 < 0xDC00 || cp2 > 0xDFFF)) {
                    return FJ_ERR_INVALID_ESCAPE;
                }
                p += 6;
                uint32_t cp = 0x10000u + (((cp1 - 0xD800u) << 10) | (cp2 - 0xDC00u));
                w += fj_encode_utf8(cp, w);
            } else if (fj_unlikely(cp1 >= 0xDC00 && cp1 <= 0xDFFF)) {
                return FJ_ERR_INVALID_ESCAPE;
            } else {
                w += fj_encode_utf8(cp1, w);
            }
            continue;
        }
        return FJ_ERR_INVALID_ESCAPE;
    }

    *out_len = (uint32_t)(w - dst);
    return FJ_OK;
}

// ============================================================================
// Public Lifecycle API
// ============================================================================

void fj_init(fj_scanner* s, const char* buf, size_t len, fj_mode mode) {
    s->buf = buf;
    s->cur = buf;
    s->end = buf + len;
    s->safe_end = (len >= 16) ? (buf + len - 16) : buf;
    s->depth = 0;
    s->max_depth = FJ_DEFAULT_MAX_DEPTH;
    s->mode = (uint8_t)mode;
    s->flags = FJ_FLAG_NONE;
    s->reserved = 0;
    s->err = FJ_OK;
    s->err_offset = 0;
}

void fj_init_padded(fj_scanner* s, const char* buf, size_t len, fj_mode mode, uint8_t flags) {
    s->buf = buf;
    s->cur = buf;
    s->end = buf + len;
    s->safe_end = buf + len; // Caller guarantees >= FJ_PADDING (64B) zero tail
    s->depth = 0;
    s->max_depth = FJ_DEFAULT_MAX_DEPTH;
    s->mode = (uint8_t)mode;
    s->flags = (uint8_t)((flags & FJ_FLAG_MUTABLE) | FJ_FLAG_PADDED);
    s->reserved = 0;
    s->err = FJ_OK;
    s->err_offset = 0;
}

fj_status fj_finish_root(fj_scanner* s) {
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    s->cur = p;
    if (p != s->end) {
        return fj_fail(s, FJ_ERR_TRAILING_DATA, p);
    }
    return FJ_OK;
}

const char* fj_status_str(fj_status st) {
    switch (st) {
        case FJ_OK:                   return "OK";
        case FJ_END:                  return "END";
        case FJ_ERR_SYNTAX:           return "syntax error";
        case FJ_ERR_UNEXPECTED_EOF:   return "unexpected EOF";
        case FJ_ERR_TYPE_MISMATCH:    return "type mismatch";
        case FJ_ERR_INVALID_ESCAPE:   return "invalid escape sequence";
        case FJ_ERR_INVALID_UTF8:     return "invalid UTF-8";
        case FJ_ERR_INVALID_NUMBER:   return "invalid number";
        case FJ_ERR_NUMBER_OVERFLOW:  return "number overflow";
        case FJ_ERR_MAX_DEPTH:        return "maximum nesting depth exceeded";
        case FJ_ERR_BUFFER_TOO_SMALL: return "buffer too small";
        case FJ_ERR_TRAILING_DATA:    return "trailing data after root value";
        case FJ_ERR_NOT_FOUND:        return "not found";
        case FJ_ERR_IO:               return "I/O error";
        case FJ_ERR_LINE_TOO_LONG:    return "JSONL line exceeds max_line_bytes";
        case FJ_ERR_OOM:              return "out of memory";
    }
    return "unknown error";
}

// ============================================================================
// Public Pull/Cursor API (slow-path entry points called from fastjson.h inlines)
// ============================================================================

fj_status fj_peek_type_slow(fj_scanner* s, fj_type* out_type) {
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    s->cur = p;
    if (fj_unlikely(p >= s->end)) {
        return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    }
    unsigned char c = (unsigned char)*p;
    switch (c) {
        case '{': *out_type = FJ_TYPE_OBJECT; return FJ_OK;
        case '[': *out_type = FJ_TYPE_ARRAY;  return FJ_OK;
        case '"': *out_type = FJ_TYPE_STRING; return FJ_OK;
        case 't':
        case 'f': *out_type = FJ_TYPE_BOOL;   return FJ_OK;
        case 'n': *out_type = FJ_TYPE_NULL;   return FJ_OK;
        default:
            if (c == '-' || (unsigned char)(c - '0') <= 9) {
                *out_type = FJ_TYPE_NUMBER;
                return FJ_OK;
            }
            return fj_fail(s, FJ_ERR_SYNTAX, p);
    }
}

fj_status fj_obj_begin_slow(fj_scanner* s, fj_obj* obj) {
    return (s->mode == FJ_MODE_FAST) ? obj_begin_fast(s, obj) : obj_begin_strict(s, obj);
}

fj_status fj_obj_next_slow(fj_scanner* s, fj_obj* obj, fj_str* out_key) {
    return (s->mode == FJ_MODE_FAST) ? obj_next_fast(s, obj, out_key) : obj_next_strict(s, obj, out_key);
}

fj_status fj_obj_skip_rest(fj_scanner* s, fj_obj* obj) {
    return (s->mode == FJ_MODE_FAST) ? obj_skip_rest_fast(s, obj) : obj_skip_rest_strict(s, obj);
}

fj_status fj_arr_begin_slow(fj_scanner* s, fj_arr* arr) {
    return (s->mode == FJ_MODE_FAST) ? arr_begin_fast(s, arr) : arr_begin_strict(s, arr);
}

fj_status fj_arr_next_slow(fj_scanner* s, fj_arr* arr) {
    return (s->mode == FJ_MODE_FAST) ? arr_next_fast(s, arr) : arr_next_strict(s, arr);
}

fj_status fj_arr_skip_rest(fj_scanner* s, fj_arr* arr) {
    return (s->mode == FJ_MODE_FAST) ? arr_skip_rest_fast(s, arr) : arr_skip_rest_strict(s, arr);
}

fj_status fj_skip_value(fj_scanner* s) {
    return (s->mode == FJ_MODE_FAST) ? fj_skip_value_fast(s) : fj_skip_value_strict(s);
}

fj_status fj_get_raw_str_slow(fj_scanner* s, fj_str* out_raw) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    if (s->mode == FJ_MODE_FAST) {
        s->cur = skip_ws_fast(s->cur, s->end, s->safe_end);
        return scan_string_fast(s, out_raw);
    }
    s->cur = skip_ws_strict(s->cur, s->end, s->safe_end);
    return scan_string_strict(s, out_raw);
}

fj_status fj_get_raw_num(fj_scanner* s, fj_str* out_raw) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    if (s->mode == FJ_MODE_FAST) {
        s->cur = skip_ws_fast(s->cur, s->end, s->safe_end);
        return scan_number_fast(s, out_raw);
    }
    s->cur = skip_ws_strict(s->cur, s->end, s->safe_end);
    return scan_number_strict(s, out_raw);
}

fj_status fj_get_raw_value(fj_scanner* s, fj_str* out_raw) {
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    s->cur = p;
    fj_status st = fj_skip_value(s);
    if (fj_unlikely(st != FJ_OK)) return st;
    if (out_raw) {
        out_raw->ptr = p;
        out_raw->len = (uint32_t)(s->cur - p);
        out_raw->flags = FJ_STR_NONE;
    }
    return FJ_OK;
}

fj_status fj_get_str_inplace_resume(fj_scanner* s, const char* start, const char* resume, fj_str* out_str) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    if (s->mode == FJ_MODE_FAST) {
        return scan_string_inplace_fast(s, start, resume, out_str);
    }
    return scan_string_inplace_strict(s, start, resume, out_str);
}

fj_status fj_get_str_inplace_slow(fj_scanner* s, fj_str* out_str) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    s->cur = p;
    if (fj_unlikely(p >= s->end || *p != '"')) {
        return fj_fail(s, p >= s->end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_TYPE_MISMATCH, p);
    }
    const char* start = p + 1;
    if (s->mode == FJ_MODE_FAST) {
        return scan_string_inplace_fast(s, start, start, out_str);
    }
    return scan_string_inplace_strict(s, start, start, out_str);
}

fj_status fj_get_str_copy(fj_scanner* s, char* scratch, size_t scratch_cap, fj_str* out_str) {
    fj_str raw;
    fj_status st = fj_get_raw_str(s, &raw);
    if (fj_unlikely(st != FJ_OK)) return st;

    if (fj_likely(!(raw.flags & FJ_STR_HAS_ESCAPE))) {
        *out_str = raw;
        return FJ_OK;
    }
    return fj_unescape_str_copy(raw, scratch, scratch_cap, out_str);
}

fj_status fj_unescape_str_copy(fj_str raw, char* dst, size_t dst_cap, fj_str* out_str) {
    if (fj_likely(!(raw.flags & FJ_STR_HAS_ESCAPE))) {
        *out_str = raw;
        return FJ_OK;
    }
    // Decoded UTF-8 length is always <= raw.len
    if (fj_unlikely(dst_cap < raw.len)) {
        return FJ_ERR_BUFFER_TOO_SMALL;
    }
    uint32_t decoded_len = 0;
    fj_status st = fj_unescape_range(raw.ptr, raw.len, dst, &decoded_len);
    if (fj_unlikely(st != FJ_OK)) return st;
    if (decoded_len < dst_cap) {
        dst[decoded_len] = '\0';
    }
    out_str->ptr = dst;
    out_str->len = decoded_len;
    out_str->flags = FJ_STR_DECODED;
    return FJ_OK;
}

fj_status fj_get_number_slow(fj_scanner* s, fj_num* out_num) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    const char* next = p;
    int strict = (s->mode == FJ_MODE_STRICT);

    // Try exact int64 first; on unsigned overflow try uint64; on float/big int parse f64
    int64_t iv = 0;
    fj_status st = fj_parse_i64_direct(p, s->end, strict, &iv, &next);
    if (st == FJ_OK) {
        s->cur = next;
        out_num->kind = FJ_NUM_I64;
        out_num->u.i64 = iv;
        return FJ_OK;
    }
    if (st == FJ_ERR_NUMBER_OVERFLOW && p < s->end && *p != '-') {
        uint64_t uv = 0;
        fj_status ust = fj_parse_u64_direct(p, s->end, strict, &uv, &next);
        if (ust == FJ_OK) {
            s->cur = next;
            out_num->kind = FJ_NUM_U64;
            out_num->u.u64 = uv;
            return FJ_OK;
        }
    }
    if (st == FJ_ERR_TYPE_MISMATCH || st == FJ_ERR_NUMBER_OVERFLOW) {
        double dv = 0.0;
        fj_status fst = fj_parse_f64_direct(p, s->end, strict, &dv, &next);
        if (fst == FJ_OK) {
            s->cur = next;
            out_num->kind = FJ_NUM_F64;
            out_num->u.f64 = dv;
            return FJ_OK;
        }
        return fj_fail(s, fst, p);
    }
    return fj_fail(s, st, p);
}

fj_status fj_get_i64_slow(fj_scanner* s, int64_t* out_val) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    const char* next = p;
    fj_status st = fj_parse_i64_direct(p, s->end, s->mode == FJ_MODE_STRICT, out_val, &next);
    if (fj_unlikely(st != FJ_OK)) return fj_fail(s, st, p);
    s->cur = next;
    return FJ_OK;
}

fj_status fj_get_u64(fj_scanner* s, uint64_t* out_val) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    const char* next = p;
    fj_status st = fj_parse_u64_direct(p, s->end, s->mode == FJ_MODE_STRICT, out_val, &next);
    if (fj_unlikely(st != FJ_OK)) return fj_fail(s, st, p);
    s->cur = next;
    return FJ_OK;
}

fj_status fj_get_f64_slow(fj_scanner* s, double* out_val) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    const char* next = p;
    fj_status st = fj_parse_f64_direct(p, s->end, s->mode == FJ_MODE_STRICT, out_val, &next);
    if (fj_unlikely(st != FJ_OK)) return fj_fail(s, st, p);
    s->cur = next;
    return FJ_OK;
}

fj_status fj_get_bool_slow(fj_scanner* s, bool* out_val) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    s->cur = p;
    if (fj_unlikely(p >= s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);

    if (*p == 't') {
        if (fj_unlikely(p + 4 > s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        if (s->mode == FJ_MODE_STRICT && memcmp(p, "true", 4) != 0) {
            return fj_fail(s, FJ_ERR_SYNTAX, p);
        }
        s->cur = p + 4;
        *out_val = true;
        return FJ_OK;
    }
    if (*p == 'f') {
        if (fj_unlikely(p + 5 > s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        if (s->mode == FJ_MODE_STRICT && memcmp(p, "false", 5) != 0) {
            return fj_fail(s, FJ_ERR_SYNTAX, p);
        }
        s->cur = p + 5;
        *out_val = false;
        return FJ_OK;
    }
    return fj_fail(s, FJ_ERR_TYPE_MISMATCH, p);
}

fj_status fj_get_null_slow(fj_scanner* s) {
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    const char* p = (s->mode == FJ_MODE_FAST)
        ? skip_ws_fast(s->cur, s->end, s->safe_end)
        : skip_ws_strict(s->cur, s->end, s->safe_end);
    s->cur = p;
    if (fj_unlikely(p >= s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);

    if (*p == 'n') {
        if (fj_unlikely(p + 4 > s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        if (s->mode == FJ_MODE_STRICT && memcmp(p, "null", 4) != 0) {
            return fj_fail(s, FJ_ERR_SYNTAX, p);
        }
        s->cur = p + 4;
        return FJ_OK;
    }
    return fj_fail(s, FJ_ERR_TYPE_MISMATCH, p);
}

fj_status fj_read_val_slow(fj_scanner* s, fj_val* out_val) {
    fj_type t;
    fj_status st = fj_peek_type_slow(s, &t);
    if (fj_unlikely(st != FJ_OK)) return st;
    out_val->type = t;
    switch (t) {
        case FJ_TYPE_OBJECT:
        case FJ_TYPE_ARRAY:
            return FJ_OK;
        case FJ_TYPE_STRING:
            if (s->flags & FJ_FLAG_MUTABLE) {
                return fj_get_str_inplace_slow(s, &out_val->u.str);
            }
            return fj_get_raw_str_slow(s, &out_val->u.str);
        case FJ_TYPE_NUMBER:
            return fj_get_number_slow(s, &out_val->u.num);
        case FJ_TYPE_BOOL:
            return fj_get_bool_slow(s, &out_val->u.b);
        case FJ_TYPE_NULL:
            return fj_get_null_slow(s);
    }
    return FJ_ERR_SYNTAX;
}
