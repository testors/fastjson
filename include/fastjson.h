#ifndef FASTJSON_H
#define FASTJSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FJ_VERSION       "0.1.0"
#define FJ_VERSION_MAJOR 0
#define FJ_VERSION_MINOR 1
#define FJ_VERSION_PATCH 0

#define FJ_PADDING 64
#define FJ_DEFAULT_MAX_DEPTH 512

typedef enum {
    FJ_MODE_FAST   = 0,
    FJ_MODE_STRICT = 1
} fj_mode;

typedef enum {
    FJ_TYPE_NULL   = 0,
    FJ_TYPE_BOOL   = 1,
    FJ_TYPE_NUMBER = 2,
    FJ_TYPE_STRING = 3,
    FJ_TYPE_ARRAY  = 4,
    FJ_TYPE_OBJECT = 5
} fj_type;

typedef enum {
    FJ_NUM_I64 = 0,
    FJ_NUM_U64 = 1,
    FJ_NUM_F64 = 2
} fj_num_kind;

typedef struct {
    fj_num_kind kind;
    union {
        int64_t  i64;
        uint64_t u64;
        double   f64;
    } u;
} fj_num;

typedef enum {
    FJ_OK = 0,
    FJ_END,
    FJ_ERR_SYNTAX,
    FJ_ERR_UNEXPECTED_EOF,
    FJ_ERR_TYPE_MISMATCH,
    FJ_ERR_INVALID_ESCAPE,
    FJ_ERR_INVALID_UTF8,
    FJ_ERR_INVALID_NUMBER,
    FJ_ERR_NUMBER_OVERFLOW,
    FJ_ERR_MAX_DEPTH,
    FJ_ERR_BUFFER_TOO_SMALL,
    FJ_ERR_TRAILING_DATA,
    FJ_ERR_NOT_FOUND,
    FJ_ERR_IO,
    FJ_ERR_LINE_TOO_LONG,
    FJ_ERR_OOM
} fj_status;

enum {
    FJ_FLAG_NONE          = 0,
    FJ_FLAG_MUTABLE       = 1u << 0,
    FJ_FLAG_PADDED        = 1u << 1,
    FJ_FLAG_VALUE_PENDING = 1u << 2
};

enum {
    FJ_STR_NONE       = 0,
    FJ_STR_HAS_ESCAPE = 1u << 0,
    FJ_STR_DECODED    = 1u << 1
};

typedef struct {
    const char* ptr;
    uint32_t    len;
    uint32_t    flags;
} fj_str;

typedef struct {
    fj_type type;
    union {
        bool   b;
        fj_num num;
        fj_str str;
    } u;
} fj_val;

typedef struct {
    const char* buf;
    const char* cur;
    const char* end;
    const char* safe_end;   // Safe limit for 16-byte vector loads (== end when PADDED)
    uint32_t    depth;
    uint32_t    max_depth;
    uint8_t     mode;
    uint8_t     flags;
    uint16_t    reserved;
    fj_status   err;
    size_t      err_offset;
} fj_scanner;

typedef struct {
    uint8_t first;
    uint8_t done;
} fj_obj;

typedef struct {
    uint8_t first;
    uint8_t done;
} fj_arr;

// ============================================================================
// Internal compiler & SIMD helpers for header fast-paths
// ============================================================================

#if defined(__GNUC__) || defined(__clang__)
#define FJ_LIKELY(x)   __builtin_expect(!!(x), 1)
#define FJ_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define FJ_CTZLL(x)    __builtin_ctzll(x)
#else
#define FJ_LIKELY(x)   (x)
#define FJ_UNLIKELY(x) (x)
static inline int fj_ctzll_fallback_(uint64_t x) {
    int n = 0;
    while ((x & 1ULL) == 0) { x >>= 1; n++; }
    return n;
}
#define FJ_CTZLL(x) fj_ctzll_fallback_(x)
#endif

static inline bool fj_is_delim_(unsigned char c) {
    return c == ',' || c == ']' || c == '}' || c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == 0;
}

// Borrow-free SWAR 4-ASCII-digit parser (little-endian): converts 4 digits in ~4 cycles
static inline bool fj_parse_4digits_(const char* p, uint32_t* out) {
    uint32_t v;
    memcpy(&v, p, 4);
    uint32_t chk = ((v & 0xF0F0F0F0u) ^ 0x30303030u) |
                   (((v + 0x06060606u) & 0xF0F0F0F0u) ^ 0x30303030u);
    if (chk != 0) return false;
    uint32_t d = v - 0x30303030u;
    uint32_t pair = (d & 0x00FF00FFu) * 10u + ((d >> 8) & 0x00FF00FFu);
    *out = (pair & 0xFFFFu) * 100u + (pair >> 16);
    return true;
}

// Borrow-free 64-bit GPR SWAR scanner for 8 bytes of a clean ASCII string:
// Zero NEON->GPR cross-domain fmov AND zero dependent memory reload (q[idx])!
// Returns: 0..7 = offset of closing '"', -1 = all 8 bytes clean ASCII (keep scanning), -2 = escape/ctrl/UTF-8.
static inline int fj_swar8_ascii_str_(const char* q) {
    uint64_t w;
    memcpy(&w, q, 8);
    uint64_t hi_or_ctrl = (w | ((w & 0x7F7F7F7F7F7F7F7FULL) - 0x2020202020202020ULL)) & 0x8080808080808080ULL;
    uint64_t xq = w ^ 0x2222222222222222ULL;
    uint64_t has_q = (xq - 0x0101010101010101ULL) & ~xq & 0x8080808080808080ULL;
    uint64_t xb = w ^ 0x5C5C5C5C5C5C5C5CULL;
    uint64_t has_b = (xb - 0x0101010101010101ULL) & ~xb & 0x8080808080808080ULL;
    uint64_t bad = hi_or_ctrl | has_b;
    if ((has_q | bad) == 0) {
        return -1;
    }
    if (FJ_LIKELY(has_q != 0)) {
        uint64_t fq = has_q & (0ULL - has_q);
        if (FJ_LIKELY(bad == 0 || fq < (bad & (0ULL - bad)))) {
            return (int)(FJ_CTZLL(has_q) >> 3);
        }
    }
    return -2;
}

// Fast 0..15B clean-ASCII key scanner in pure GPR SWAR (zero SIMD domain crossing)
static inline int fj_swar_short_ascii_str_(const char* q) {
    int r0 = fj_swar8_ascii_str_(q);
    if (FJ_LIKELY(r0 >= 0)) return r0;
    if (FJ_UNLIKELY(r0 == -2)) return -1;
    int r1 = fj_swar8_ascii_str_(q + 8);
    if (FJ_LIKELY(r1 >= 0)) return 8 + r1;
    return -1;
}

// Full-length clean-ASCII string scanner in pure 2x8B unrolled GPR SWAR (100% portable C11):
// Faster than NEON for all strings < ~200B due to zero fmov exit latency!
// On non-ASCII / escape / tail, writes the resume chunk pointer to *out_resume (if non-NULL)
// so slow-path unescaping never re-scans the already-validated ASCII prefix.
static inline const char* fj_swar_scan_ascii_str_ex_(const char* q, const char* safe_end,
                                                     const char* end, const char** out_resume) {
    while (q < safe_end) {
        int r0 = fj_swar8_ascii_str_(q);
        if (r0 >= 0) {
            const char* hit_p = q + r0;
            if (FJ_LIKELY(hit_p < end)) return hit_p;
            if (out_resume) *out_resume = q;
            return NULL;
        }
        if (FJ_UNLIKELY(r0 == -2)) {
            if (out_resume) *out_resume = q;
            return NULL;
        }

        int r1 = fj_swar8_ascii_str_(q + 8);
        if (r1 >= 0) {
            const char* hit_p = q + 8 + r1;
            if (FJ_LIKELY(hit_p < end)) return hit_p;
            if (out_resume) *out_resume = q + 8;
            return NULL;
        }
        if (FJ_UNLIKELY(r1 == -2)) {
            if (out_resume) *out_resume = q + 8;
            return NULL;
        }
        q += 16;
    }
    if (out_resume) *out_resume = q;
    return NULL;
}

static inline const char* fj_swar_scan_ascii_str_(const char* q, const char* safe_end, const char* end) {
    return fj_swar_scan_ascii_str_ex_(q, safe_end, end, NULL);
}

// ============================================================================
// Inline string helpers
// ============================================================================

static inline bool fj_str_eq(fj_str s, const char* lit, size_t lit_len) {
    return (size_t)s.len == lit_len && memcmp(s.ptr, lit, lit_len) == 0;
}

#define fj_str_eq_lit(s, lit) fj_str_eq((s), (lit), sizeof(lit) - 1)

// ============================================================================
// Scanner lifecycle & slow-path declarations
// ============================================================================

void fj_init(fj_scanner* s, const char* buf, size_t len, fj_mode mode);
void fj_init_padded(fj_scanner* s, const char* buf, size_t len, fj_mode mode, uint8_t flags);
const char* fj_status_str(fj_status st);

static inline void fj_set_max_depth(fj_scanner* s, uint32_t max_depth) {
    s->max_depth = max_depth;
}

fj_status fj_finish_root(fj_scanner* s);

// Out-of-line slow-path implementations (src/fastjson.c)
fj_status fj_peek_type_slow(fj_scanner* s, fj_type* out_type);
fj_status fj_obj_begin_slow(fj_scanner* s, fj_obj* obj);
fj_status fj_obj_next_slow(fj_scanner* s, fj_obj* obj, fj_str* out_key);
fj_status fj_obj_skip_rest(fj_scanner* s, fj_obj* obj);
fj_status fj_arr_begin_slow(fj_scanner* s, fj_arr* arr);
fj_status fj_arr_next_slow(fj_scanner* s, fj_arr* arr);
fj_status fj_arr_skip_rest(fj_scanner* s, fj_arr* arr);
fj_status fj_skip_value(fj_scanner* s);
fj_status fj_get_raw_str_slow(fj_scanner* s, fj_str* out_raw);
fj_status fj_get_raw_num(fj_scanner* s, fj_str* out_raw);
fj_status fj_get_raw_value(fj_scanner* s, fj_str* out_raw);
fj_status fj_get_str_inplace_slow(fj_scanner* s, fj_str* out_str);
fj_status fj_get_str_inplace_resume(fj_scanner* s, const char* start, const char* resume, fj_str* out_str);
fj_status fj_get_str_copy(fj_scanner* s, char* scratch, size_t scratch_cap, fj_str* out_str);
fj_status fj_unescape_str_copy(fj_str raw, char* dst, size_t dst_cap, fj_str* out_str);
fj_status fj_get_number_slow(fj_scanner* s, fj_num* out_num);
fj_status fj_get_i64_slow(fj_scanner* s, int64_t* out_val);
fj_status fj_get_u64(fj_scanner* s, uint64_t* out_val);
fj_status fj_get_f64_slow(fj_scanner* s, double* out_val);
fj_status fj_get_bool_slow(fj_scanner* s, bool* out_val);
fj_status fj_get_null_slow(fj_scanner* s);
fj_status fj_read_val_slow(fj_scanner* s, fj_val* out_val);

// ============================================================================
// Core Pull/Cursor API (inlined fast-paths for common minified tokens)
// ============================================================================

static inline fj_status fj_peek_type(fj_scanner* s, fj_type* out_type) {
    const char* p = s->cur;
    if (FJ_LIKELY(p < s->end)) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') { *out_type = FJ_TYPE_STRING; return FJ_OK; }
        if (c == '-' || (unsigned char)(c - '0') <= 9) { *out_type = FJ_TYPE_NUMBER; return FJ_OK; }
        if (c == '{') { *out_type = FJ_TYPE_OBJECT; return FJ_OK; }
        if (c == '[') { *out_type = FJ_TYPE_ARRAY;  return FJ_OK; }
        if (c == 't' || c == 'f') { *out_type = FJ_TYPE_BOOL; return FJ_OK; }
        if (c == 'n') { *out_type = FJ_TYPE_NULL; return FJ_OK; }
    }
    return fj_peek_type_slow(s, out_type);
}

static inline fj_status fj_obj_begin(fj_scanner* s, fj_obj* obj) {
    const char* p = s->cur;
    if (FJ_LIKELY(p < s->safe_end && *p == '{' && s->depth < s->max_depth)) {
        s->cur = p + 1;
        s->depth++;
        s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
        obj->first = 1;
        obj->done = 0;
        return FJ_OK;
    }
    return fj_obj_begin_slow(s, obj);
}

static inline fj_status fj_obj_next(fj_scanner* s, fj_obj* obj, fj_str* out_key) {
    if (FJ_LIKELY(!obj->done)) {
        // Fast inline skip for pending short scalars in FJ_MODE_FAST
        if ((s->flags & FJ_FLAG_VALUE_PENDING) && s->mode == FJ_MODE_FAST) {
            const char* vp = s->cur;
            if (FJ_LIKELY(vp < s->safe_end)) {
                unsigned char vc = (unsigned char)*vp;
                if (vc == '"') {
                    const char* vend = fj_swar_scan_ascii_str_(vp + 1, s->safe_end, s->end);
                    if (FJ_LIKELY(vend != NULL)) {
                        s->cur = vend + 1;
                        s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
                    }
                } else if (vc == '-' || (unsigned char)(vc - '0') <= 9) {
                    const char* np = vp + 1;
                    if (FJ_LIKELY(s->flags & FJ_FLAG_PADDED)) {
                        while ((unsigned char)(*np - '0') <= 9 || *np == '.') np++;
                    } else {
                        while (np < s->end && ((unsigned char)(*np - '0') <= 9 || *np == '.')) np++;
                    }
                    if (FJ_LIKELY(np < s->end && (*np == ',' || *np == '}'))) {
                        s->cur = np;
                        s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
                    }
                } else if (vc == 't' || vc == 'n') {
                    if (FJ_LIKELY(vp + 4 <= s->end)) {
                        s->cur = vp + 4;
                        s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
                    }
                } else if (vc == 'f') {
                    if (FJ_LIKELY(vp + 5 <= s->end)) {
                        s->cur = vp + 5;
                        s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
                    }
                }
            }
        }
        if (FJ_LIKELY(!(s->flags & FJ_FLAG_VALUE_PENDING))) {
            const char* p = s->cur;
            if (FJ_LIKELY(p < s->safe_end)) {
                const char* q = NULL;
                if (obj->first) {
                    if (*p == '"') {
                        q = p + 1;
                    } else if (*p == '}') {
                        s->cur = p + 1;
                        if (s->depth > 0) s->depth--;
                        obj->first = 0;
                        obj->done = 1;
                        return FJ_END;
                    }
                } else {
                    if (FJ_LIKELY(*p == ',')) {
                        if (FJ_LIKELY(p[1] == '"')) {
                            q = p + 2;
                        }
                    } else if (*p == '}') {
                        s->cur = p + 1;
                        if (s->depth > 0) s->depth--;
                        obj->done = 1;
                        return FJ_END;
                    }
                }
                if (FJ_LIKELY(q != NULL && q < s->safe_end)) {
                    int idx = fj_swar_short_ascii_str_(q);
                    if (FJ_LIKELY(idx >= 0)) {
                        const char* k_end = q + idx;
                        if (FJ_LIKELY(k_end + 1 < s->end && k_end[1] == ':')) {
                            obj->first = 0;
                            out_key->ptr = q;
                            out_key->len = (uint32_t)idx;
                            out_key->flags = FJ_STR_NONE;
                            s->cur = k_end + 2;
                            s->flags |= FJ_FLAG_VALUE_PENDING;
                            return FJ_OK;
                        }
                    }
                }
            }
        }
    }
    return fj_obj_next_slow(s, obj, out_key);
}

static inline fj_status fj_arr_begin(fj_scanner* s, fj_arr* arr) {
    const char* p = s->cur;
    if (FJ_LIKELY(p < s->safe_end && *p == '[' && s->depth < s->max_depth)) {
        s->cur = p + 1;
        s->depth++;
        s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
        arr->first = 1;
        arr->done = 0;
        return FJ_OK;
    }
    return fj_arr_begin_slow(s, arr);
}

static inline fj_status fj_arr_next(fj_scanner* s, fj_arr* arr) {
    if (FJ_LIKELY(!(s->flags & FJ_FLAG_VALUE_PENDING) && !arr->done)) {
        const char* p = s->cur;
        if (FJ_LIKELY(p < s->safe_end)) {
            unsigned char c = (unsigned char)*p;
            if (arr->first) {
                if (FJ_LIKELY(c > ' ')) {
                    arr->first = 0;
                    if (FJ_UNLIKELY(c == ']')) {
                        s->cur = p + 1;
                        if (s->depth > 0) s->depth--;
                        arr->done = 1;
                        return FJ_END;
                    }
                    s->flags |= FJ_FLAG_VALUE_PENDING;
                    return FJ_OK;
                }
            } else {
                if (FJ_LIKELY(c == ',')) {
                    unsigned char qc = (unsigned char)p[1];
                    if (FJ_LIKELY(qc > ' ' && qc != ']')) {
                        s->cur = p + 1;
                        s->flags |= FJ_FLAG_VALUE_PENDING;
                        return FJ_OK;
                    }
                } else if (c == ']') {
                    s->cur = p + 1;
                    if (s->depth > 0) s->depth--;
                    arr->done = 1;
                    return FJ_END;
                }
            }
        }
    }
    return fj_arr_next_slow(s, arr);
}

static inline fj_status fj_get_raw_str(fj_scanner* s, fj_str* out_raw) {
    const char* p = s->cur;
    if (FJ_LIKELY(p < s->safe_end && *p == '"')) {
        const char* q = p + 1;
        const char* q_end = fj_swar_scan_ascii_str_(q, s->safe_end, s->end);
        if (FJ_LIKELY(q_end != NULL)) {
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = q_end + 1;
            if (out_raw) {
                out_raw->ptr = q;
                out_raw->len = (uint32_t)(q_end - q);
                out_raw->flags = FJ_STR_NONE;
            }
            return FJ_OK;
        }
    }
    return fj_get_raw_str_slow(s, out_raw);
}

static inline fj_status fj_get_str_inplace(fj_scanner* s, fj_str* out_str) {
    const char* p = s->cur;
    if (FJ_LIKELY(p < s->safe_end && *p == '"')) {
        const char* q = p + 1;
        const char* resume = q;
        const char* q_end = fj_swar_scan_ascii_str_ex_(q, s->safe_end, s->end, &resume);
        if (FJ_LIKELY(q_end != NULL)) {
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = q_end + 1;
            out_str->ptr = q;
            out_str->len = (uint32_t)(q_end - q);
            out_str->flags = FJ_STR_NONE;
            return FJ_OK;
        }
        return fj_get_str_inplace_resume(s, q, resume, out_str);
    }
    return fj_get_str_inplace_slow(s, out_str);
}

static inline fj_status fj_get_i64(fj_scanner* s, int64_t* out_val) {
    const char* p = s->cur;
    const char* end = s->end;
    if (FJ_LIKELY(p < end)) {
        bool neg = false;
        if (*p == '-') {
            neg = true;
            p++;
            if (FJ_UNLIKELY(p >= end)) return fj_get_i64_slow(s, out_val);
        }
        unsigned char d0 = (unsigned char)(*p - '0');
        if (FJ_LIKELY(d0 >= 1 && d0 <= 9)) {
            const char* start_d = p;
            uint64_t acc = d0;
            p++;
            if (FJ_LIKELY(s->flags & FJ_FLAG_PADDED)) {
                const char* lim = start_d + 18;
                unsigned char d;
                while (p < lim && (d = (unsigned char)(*p - '0')) <= 9) {
                    acc = acc * 10u + d;
                    p++;
                }
            } else {
                const char* lim = (start_d + 18 < end) ? (start_d + 18) : end;
                while (p < lim) {
                    unsigned char d = (unsigned char)(*p - '0');
                    if (d > 9) break;
                    acc = acc * 10u + d;
                    p++;
                }
            }
            if (FJ_LIKELY(p == end || fj_is_delim_((unsigned char)*p))) {
                s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
                s->cur = p;
                *out_val = neg ? -(int64_t)acc : (int64_t)acc;
                return FJ_OK;
            }
        }
    }
    return fj_get_i64_slow(s, out_val);
}

static inline fj_status fj_get_f64(fj_scanner* s, double* out_val) {
    static const double kPow10[16] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7,
        1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15
    };
    const char* p = s->cur;
    if (FJ_LIKELY((s->flags & FJ_FLAG_PADDED) && p < s->end)) {
        bool neg = (*p == '-');
        p += neg;
        uint64_t mant = 0;
        size_t int_d = 0;
        size_t frac_d = 0;
        unsigned char d = (unsigned char)(*p - '0');
        if (FJ_UNLIKELY(d == 0)) {
            p++;
            if (FJ_UNLIKELY((unsigned char)(*p - '0') <= 9)) {
                return fj_get_f64_slow(s, out_val);
            }
        } else if (FJ_LIKELY(d <= 9)) {
            mant = d;
            unsigned char d1 = (unsigned char)(p[1] - '0');
            if (d1 <= 9) {
                mant = mant * 10u + d1;
                unsigned char d2 = (unsigned char)(p[2] - '0');
                if (d2 <= 9) {
                    mant = mant * 10u + d2;
                    const char* is = p;
                    p += 3;
                    while ((d = (unsigned char)(*p - '0')) <= 9) {
                        mant = mant * 10u + d;
                        p++;
                    }
                    int_d = (size_t)(p - is);
                } else {
                    p += 2;
                    int_d = 2;
                }
            } else {
                p += 1;
                int_d = 1;
            }
        } else {
            return fj_get_f64_slow(s, out_val);
        }
        if (*p == '.') {
            p++;
            unsigned char fd = (unsigned char)(p[0] - '0');
            if (FJ_UNLIKELY(fd > 9)) {
                return fj_get_f64_slow(s, out_val);
            }
            mant = mant * 10u + fd;
            if ((fd = (unsigned char)(p[1] - '0')) <= 9) {
                mant = mant * 10u + fd;
                if ((fd = (unsigned char)(p[2] - '0')) <= 9) {
                    mant = mant * 10u + fd;
                    if ((fd = (unsigned char)(p[3] - '0')) <= 9) {
                        mant = mant * 10u + fd;
                        if ((fd = (unsigned char)(p[4] - '0')) <= 9) {
                            mant = mant * 10u + fd;
                            if ((fd = (unsigned char)(p[5] - '0')) <= 9) {
                                mant = mant * 10u + fd;
                                if ((fd = (unsigned char)(p[6] - '0')) <= 9) {
                                    mant = mant * 10u + fd;
                                    const char* fs = p;
                                    p += 7;
                                    while ((fd = (unsigned char)(*p - '0')) <= 9) {
                                        mant = mant * 10u + fd;
                                        p++;
                                    }
                                    frac_d = (size_t)(p - fs);
                                } else { p += 6; frac_d = 6; }
                            } else { p += 5; frac_d = 5; }
                        } else { p += 4; frac_d = 4; }
                    } else { p += 3; frac_d = 3; }
                } else { p += 2; frac_d = 2; }
            } else { p += 1; frac_d = 1; }
        }
        if (FJ_LIKELY(int_d + frac_d <= 15 && fj_is_delim_((unsigned char)*p))) {
            double v = (double)mant;
            if (frac_d > 0) v /= kPow10[frac_d];
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = p;
            *out_val = neg ? -v : v;
            return FJ_OK;
        }
    }
    return fj_get_f64_slow(s, out_val);
}

// Unified number parser: returns exact i64 for integers and f64 only when fractional/exponent
static inline fj_status fj_get_number(fj_scanner* s, fj_num* out_num) {
    static const double kPow10[16] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7,
        1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15
    };
    const char* p = s->cur;
    if (FJ_LIKELY((s->flags & FJ_FLAG_PADDED) && p < s->end)) {
        bool neg = (*p == '-');
        p += neg;
        uint64_t mant = 0;
        size_t int_d = 0;
        unsigned char d = (unsigned char)(*p - '0');
        if (d == 0) {
            p++;
            if (FJ_UNLIKELY((unsigned char)(*p - '0') <= 9)) {
                return fj_get_number_slow(s, out_num);
            }
        } else if (FJ_LIKELY(d <= 9)) {
            const char* is = p;
            mant = d;
            p++;
            while ((d = (unsigned char)(*p - '0')) <= 9) {
                mant = mant * 10u + d;
                p++;
            }
            int_d = (size_t)(p - is);
        } else {
            return fj_get_number_slow(s, out_num);
        }

        // Fast integer exit (no '.' and no 'e'/'E'): zero floating-point instructions!
        unsigned char stop = (unsigned char)*p;
        if (stop != '.') {
            if (FJ_LIKELY(int_d <= 18 && fj_is_delim_(stop))) {
                s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
                s->cur = p;
                out_num->kind = FJ_NUM_I64;
                out_num->u.i64 = neg ? -(int64_t)mant : (int64_t)mant;
                return FJ_OK;
            }
            return fj_get_number_slow(s, out_num);
        }

        // Fractional float path (unrolled fixed-offset digit ladder, zero 4-digit loop mispredict)
        p++;
        unsigned char fd = (unsigned char)(p[0] - '0');
        if (FJ_UNLIKELY(fd > 9)) {
            return fj_get_number_slow(s, out_num);
        }
        mant = mant * 10u + fd;
        size_t frac_d;
        if ((fd = (unsigned char)(p[1] - '0')) <= 9) {
            mant = mant * 10u + fd;
            if ((fd = (unsigned char)(p[2] - '0')) <= 9) {
                mant = mant * 10u + fd;
                if ((fd = (unsigned char)(p[3] - '0')) <= 9) {
                    mant = mant * 10u + fd;
                    if ((fd = (unsigned char)(p[4] - '0')) <= 9) {
                        mant = mant * 10u + fd;
                        if ((fd = (unsigned char)(p[5] - '0')) <= 9) {
                            mant = mant * 10u + fd;
                            if ((fd = (unsigned char)(p[6] - '0')) <= 9) {
                                mant = mant * 10u + fd;
                                const char* fs = p;
                                p += 7;
                                while ((fd = (unsigned char)(*p - '0')) <= 9) {
                                    mant = mant * 10u + fd;
                                    p++;
                                }
                                frac_d = (size_t)(p - fs);
                            } else { p += 6; frac_d = 6; }
                        } else { p += 5; frac_d = 5; }
                    } else { p += 4; frac_d = 4; }
                } else { p += 3; frac_d = 3; }
            } else { p += 2; frac_d = 2; }
        } else { p += 1; frac_d = 1; }
        if (FJ_LIKELY(int_d + frac_d <= 15 && fj_is_delim_((unsigned char)*p))) {
            double v = (double)mant / kPow10[frac_d];
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = p;
            out_num->kind = FJ_NUM_F64;
            out_num->u.f64 = neg ? -v : v;
            return FJ_OK;
        }
    }
    return fj_get_number_slow(s, out_num);
}

static inline fj_status fj_get_bool(fj_scanner* s, bool* out_val) {
    const char* p = s->cur;
    if (FJ_LIKELY(p < s->safe_end)) {
        if (memcmp(p, "true", 4) == 0 && p + 4 <= s->end) {
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = p + 4;
            *out_val = true;
            return FJ_OK;
        }
        if (memcmp(p, "false", 5) == 0 && p + 5 <= s->end) {
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = p + 5;
            *out_val = false;
            return FJ_OK;
        }
    }
    return fj_get_bool_slow(s, out_val);
}

static inline fj_status fj_get_null(fj_scanner* s) {
    const char* p = s->cur;
    if (FJ_LIKELY(p < s->safe_end && memcmp(p, "null", 4) == 0 && p + 4 <= s->end)) {
        s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
        s->cur = p + 4;
        return FJ_OK;
    }
    return fj_get_null_slow(s);
}

// Single-dispatch value reader for dynamic/schema-less JSON traversal:
// Inspects the next token once; consumes scalars (string/number/bool/null) into out_val,
// and reports FJ_TYPE_OBJECT / FJ_TYPE_ARRAY without consuming '{'/'[' so caller can
// call fj_obj_begin/fj_arr_begin or fj_skip_value.
static inline fj_status fj_read_val(fj_scanner* s, fj_val* out_val) {
    const char* p = s->cur;
    if (FJ_LIKELY(p < s->safe_end)) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') {
            const char* q = p + 1;
            const char* q_end = fj_swar_scan_ascii_str_(q, s->safe_end, s->end);
            if (FJ_LIKELY(q_end != NULL)) {
                s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
                s->cur = q_end + 1;
                out_val->type = FJ_TYPE_STRING;
                out_val->u.str.ptr = q;
                out_val->u.str.len = (uint32_t)(q_end - q);
                out_val->u.str.flags = FJ_STR_NONE;
                return FJ_OK;
            }
            return fj_read_val_slow(s, out_val);
        }
        if (c == '-' || (unsigned char)(c - '0') <= 9) {
            out_val->type = FJ_TYPE_NUMBER;
            return fj_get_number(s, &out_val->u.num);
        }
        if (c == '{') {
            out_val->type = FJ_TYPE_OBJECT;
            return FJ_OK;
        }
        if (c == '[') {
            out_val->type = FJ_TYPE_ARRAY;
            return FJ_OK;
        }
        if (c == 't' && memcmp(p, "true", 4) == 0 && p + 4 <= s->end) {
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = p + 4;
            out_val->type = FJ_TYPE_BOOL;
            out_val->u.b = true;
            return FJ_OK;
        }
        if (c == 'f' && memcmp(p, "false", 5) == 0 && p + 5 <= s->end) {
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = p + 5;
            out_val->type = FJ_TYPE_BOOL;
            out_val->u.b = false;
            return FJ_OK;
        }
        if (c == 'n' && memcmp(p, "null", 4) == 0 && p + 4 <= s->end) {
            s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
            s->cur = p + 4;
            out_val->type = FJ_TYPE_NULL;
            return FJ_OK;
        }
    }
    return fj_read_val_slow(s, out_val);
}

#ifdef __cplusplus
}
#endif

#endif // FASTJSON_H
