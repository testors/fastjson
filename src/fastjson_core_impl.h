/*
 * Dual-included core implementation template for fastjson.
 * Included twice from src/fastjson.c:
 *   1) #define FJ_STRICT 0  -> generates *_fast functions (zero validation branches)
 *   2) #define FJ_STRICT 1  -> generates *_strict functions (full RFC 8259 + UTF-8)
 */

#ifndef FJ_STRICT
#error "FJ_STRICT must be defined as 0 or 1 before including fastjson_core_impl.h"
#endif

#if FJ_STRICT
#define FJ_FN(name) name##_strict
#else
#define FJ_FN(name) name##_fast
#endif

// ============================================================================
// Whitespace skipping (fast 1-byte exit + NEON / SWAR for runs)
// ============================================================================

static inline const char* FJ_FN(skip_ws)(const char* p, const char* end, const char* safe_end) {
    // Common case in minified JSON: 0 whitespace bytes
    if (fj_unlikely(p >= end)) return p;
    if (fj_likely(!(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS))) {
        return p;
    }
    p++;
    if (fj_unlikely(p >= end)) return p;
    if (fj_likely(!(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS))) {
        return p;
    }

#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t v_sp = vdupq_n_u8(' ');
    const uint8x16_t v_tb = vdupq_n_u8('\t');
    const uint8x16_t v_lf = vdupq_n_u8('\n');
    const uint8x16_t v_cr = vdupq_n_u8('\r');
    while (p < safe_end) {
        uint8x16_t v = vld1q_u8((const uint8_t*)p);
        uint8x16_t is_ws = vorrq_u8(vorrq_u8(vceqq_u8(v, v_sp), vceqq_u8(v, v_tb)),
                                    vorrq_u8(vceqq_u8(v, v_lf), vceqq_u8(v, v_cr)));
        uint8x16_t not_ws = vmvnq_u8(is_ws);
        uint64_t mask = fj_neon_movemask(not_ws);
        if (mask != 0) {
            const char* hit = p + (fj_ctzll(mask) >> 2);
            return hit < end ? hit : end;
        }
        p += 16;
    }
#endif

    while (p < end && (FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS)) {
        p++;
    }
    return p;
}

// ============================================================================
// String scanning: expects *p == '"', advances cur past closing '"'
// ============================================================================

static inline fj_status FJ_FN(scan_string)(fj_scanner* s, fj_str* out_raw) {
    const char* p = s->cur;
    const char* end = s->end;
    const char* safe_end = s->safe_end;

    if (fj_unlikely(p >= end || *p != '"')) {
        return fj_fail(s, p >= end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_TYPE_MISMATCH, p);
    }
    p++;
    const char* start = p;
    uint32_t str_flags = FJ_STR_NONE;

#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t v_quote = vdupq_n_u8('"');
    const uint8x16_t v_bs    = vdupq_n_u8('\\');
#if FJ_STRICT
    const int8x16_t  v_sctrl = vdupq_n_s8(0x20); // signed < 0x20 catches BOTH [0x00..0x1F] AND [0x80..0xFF]
#else
    const uint8x16_t v_ctrl  = vdupq_n_u8(0x20);
#endif
#endif

    for (;;) {
#if defined(__ARM_NEON) || defined(__aarch64__)
        while (p < safe_end) {
            uint8x16_t v = vld1q_u8((const uint8_t*)p);
#if FJ_STRICT
            uint8x16_t hit = vorrq_u8(
                vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bs)),
                vcltq_s8(vreinterpretq_s8_u8(v), v_sctrl)
            );
#else
            uint8x16_t hit = vorrq_u8(vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bs)),
                                      vcltq_u8(v, v_ctrl));
#endif
            uint64_t mask = fj_neon_movemask(hit);
            if (mask != 0) {
                p += (fj_ctzll(mask) >> 2);
                goto handle_special;
            }
            p += 16;
        }
#else
        // 64-bit SWAR fallback (portable C11)
        while (p + 8 <= end) {
            uint64_t w;
            memcpy(&w, p, 8);
#if FJ_STRICT
            if (w & 0x8080808080808080ULL) break;
#endif
            // Detect '"', '\\', or bytes < 0x20
            uint64_t has_lt20 = (w - 0x2020202020202020ULL) & ~w & 0x8080808080808080ULL;
            uint64_t xq = w ^ 0x2222222222222222ULL;
            uint64_t has_q = (xq - 0x0101010101010101ULL) & ~xq & 0x8080808080808080ULL;
            uint64_t xb = w ^ 0x5C5C5C5C5C5C5C5CULL;
            uint64_t has_b = (xb - 0x0101010101010101ULL) & ~xb & 0x8080808080808080ULL;
            uint64_t any = has_lt20 | has_q | has_b;
            if (any != 0) {
                p += (fj_ctzll(any) >> 3);
                goto handle_special;
            }
            p += 8;
        }
#endif

        // Scalar tail
        while (p < end) {
            unsigned char c = (unsigned char)*p;
#if FJ_STRICT
            if (c == '"' || c == '\\' || c < 0x20 || c >= 0x80) goto handle_special;
#else
            if (c == '"' || c == '\\') goto handle_special;
#endif
            p++;
        }
        return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);

    handle_special:
        if (fj_unlikely(p >= end)) {
            return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        }
        unsigned char c = (unsigned char)*p;
        if (c == '"') {
            if (out_raw) {
                out_raw->ptr = start;
                out_raw->len = (uint32_t)(p - start);
                out_raw->flags = str_flags;
            }
            s->cur = p + 1;
            return FJ_OK;
        }
        if (c == '\\') {
            str_flags |= FJ_STR_HAS_ESCAPE;
            p++;
            if (fj_unlikely(p >= end)) {
                return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
            }
#if FJ_STRICT
            unsigned char esc = (unsigned char)*p;
            if (esc == 'u') {
                uint32_t cp1 = 0;
                if (p + 5 > end || !fj_parse_hex4(p + 1, &cp1)) {
                    return fj_fail(s, FJ_ERR_INVALID_ESCAPE, p);
                }
                p += 5;
                if (cp1 >= 0xD800 && cp1 <= 0xDBFF) {
                    uint32_t cp2 = 0;
                    if (p + 6 > end || p[0] != '\\' || p[1] != 'u' ||
                        !fj_parse_hex4(p + 2, &cp2) || cp2 < 0xDC00 || cp2 > 0xDFFF) {
                        return fj_fail(s, FJ_ERR_INVALID_ESCAPE, p);
                    }
                    p += 6;
                } else if (cp1 >= 0xDC00 && cp1 <= 0xDFFF) {
                    return fj_fail(s, FJ_ERR_INVALID_ESCAPE, p);
                }
                continue;
            }
            if (!(FJ_CHAR_CLASS[esc] & FJ_CC_VALID_ESC)) {
                return fj_fail(s, FJ_ERR_INVALID_ESCAPE, p);
            }
            p++;
#else
            p++;
#endif
            continue;
        }
#if FJ_STRICT
        if (c < 0x20) {
            return fj_fail(s, FJ_ERR_SYNTAX, p);
        }
        // Validate consecutive UTF-8 multi-byte characters with 4B word bitmasks
        p = fj_validate_utf8_run(p, end, (s->flags & FJ_FLAG_PADDED) != 0);
        if (fj_unlikely(!p)) {
            return fj_fail(s, FJ_ERR_INVALID_UTF8, s->cur);
        }
#else
        // In fast mode, control char hit from NEON (< 0x20): check if EOF sentinel
        if (c == 0 && p >= end) {
            return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        }
        p++;
#endif
    }
}

// ============================================================================
// 1-Pass Combined String Scan + In-Place Unescape (zero double-scanning!)
// Expects [start, p) already validated clean ASCII; returns zero-copy if no '\'.
// ============================================================================

static fj_status FJ_FN(scan_string_inplace)(fj_scanner* s, const char* start, const char* p,
                                            fj_str* out_str) {
    const char* const end = s->end;
    const char* const safe_end = s->safe_end;

#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t v_quote = vdupq_n_u8('"');
    const uint8x16_t v_bs    = vdupq_n_u8('\\');
#if FJ_STRICT
    const int8x16_t  v_sctrl = vdupq_n_s8(0x20);
#else
    const uint8x16_t v_ctrl  = vdupq_n_u8(0x20);
#endif
#endif

    // Phase A: Zero-copy scan until closing '"' or first '\'
    for (;;) {
#if defined(__ARM_NEON) || defined(__aarch64__)
        while (p < safe_end) {
            uint8x16_t v = vld1q_u8((const uint8_t*)p);
#if FJ_STRICT
            uint8x16_t hit = vorrq_u8(
                vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bs)),
                vcltq_s8(vreinterpretq_s8_u8(v), v_sctrl)
            );
#else
            uint8x16_t hit = vorrq_u8(vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bs)),
                                      vcltq_u8(v, v_ctrl));
#endif
            uint64_t mask = fj_neon_movemask(hit);
            if (mask != 0) {
                p += (fj_ctzll(mask) >> 2);
                goto phase_a_special;
            }
            p += 16;
        }
#else
        while (p + 8 <= end) {
            uint64_t w;
            memcpy(&w, p, 8);
#if FJ_STRICT
            if (w & 0x8080808080808080ULL) break;
#endif
            uint64_t has_lt20 = (w - 0x2020202020202020ULL) & ~w & 0x8080808080808080ULL;
            uint64_t xq = w ^ 0x2222222222222222ULL;
            uint64_t has_q = (xq - 0x0101010101010101ULL) & ~xq & 0x8080808080808080ULL;
            uint64_t xb = w ^ 0x5C5C5C5C5C5C5C5CULL;
            uint64_t has_b = (xb - 0x0101010101010101ULL) & ~xb & 0x8080808080808080ULL;
            uint64_t any = has_lt20 | has_q | has_b;
            if (any != 0) {
                p += (fj_ctzll(any) >> 3);
                goto phase_a_special;
            }
            p += 8;
        }
#endif
        while (p < end) {
            unsigned char c = (unsigned char)*p;
#if FJ_STRICT
            if (c == '"' || c == '\\' || c < 0x20 || c >= 0x80) goto phase_a_special;
#else
            if (c == '"' || c == '\\') goto phase_a_special;
#endif
            p++;
        }
        return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);

    phase_a_special:
        if (fj_unlikely(p >= end)) {
            return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        }
        unsigned char c = (unsigned char)*p;
        if (c == '"') {
            out_str->ptr = start;
            out_str->len = (uint32_t)(p - start);
            out_str->flags = FJ_STR_NONE;
            s->cur = p + 1;
            return FJ_OK;
        }
        if (c == '\\') {
            goto phase_b_enter;
        }
#if FJ_STRICT
        if (c < 0x20) {
            return fj_fail(s, FJ_ERR_SYNTAX, p);
        }
        p = fj_validate_utf8_run(p, end, (s->flags & FJ_FLAG_PADDED) != 0);
        if (fj_unlikely(!p)) {
            return fj_fail(s, FJ_ERR_INVALID_UTF8, s->cur);
        }
#else
        if (c == 0 && p >= end) {
            return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        }
        p++;
#endif
    }

phase_b_enter:
    if (fj_unlikely(!(s->flags & FJ_FLAG_MUTABLE))) {
        return fj_fail(s, FJ_ERR_BUFFER_TOO_SMALL, start);
    }

    // Phase B: Single-pass scan + in-place unescape starting directly at first '\'
    {
        char* w = (char*)(uintptr_t)p;
        goto phase_b_esc;

        for (;;) {
#if defined(__ARM_NEON) || defined(__aarch64__)
            while (p < safe_end) {
                uint8x16_t v = vld1q_u8((const uint8_t*)p);
#if FJ_STRICT
                uint8x16_t hit = vorrq_u8(
                    vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bs)),
                    vcltq_s8(vreinterpretq_s8_u8(v), v_sctrl)
                );
#else
                uint8x16_t hit = vorrq_u8(vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bs)),
                                          vcltq_u8(v, v_ctrl));
#endif
                uint64_t mask = fj_neon_movemask(hit);
                if (mask == 0) {
                    // Safe in-place SIMD copy: w < p and all 16 bytes are strictly before closing '"'
                    vst1q_u8((uint8_t*)w, v);
                    p += 16;
                    w += 16;
                    continue;
                }
                size_t adv = fj_ctzll(mask) >> 2;
                const char* stop = p + adv;
                if (fj_unlikely(stop > end)) stop = end;
                while (p < stop) *w++ = *p++;
                goto phase_b_special;
            }
#endif
            while (p < end) {
                unsigned char c = (unsigned char)*p;
#if FJ_STRICT
                if (c == '"' || c == '\\' || c < 0x20 || c >= 0x80) goto phase_b_special;
#else
                if (c == '"' || c == '\\') goto phase_b_special;
#endif
                *w++ = (char)c;
                p++;
            }
            return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);

        phase_b_special:
            if (fj_unlikely(p >= end)) {
                return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
            }
            {
                unsigned char c = (unsigned char)*p;
                if (c == '"') {
                    out_str->ptr = start;
                    out_str->len = (uint32_t)(w - start);
                    out_str->flags = FJ_STR_DECODED;
                    s->cur = p + 1;
                    return FJ_OK;
                }
                if (c == '\\') {
                phase_b_esc:
                    p++;
                    if (fj_unlikely(p >= end)) {
                        return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
                    }
                    unsigned char esc = (unsigned char)*p;
                    uint8_t mapped = FJ_ESC_MAP[esc];
                    if (fj_likely(mapped != 0)) {
                        *w++ = (char)mapped;
                        p++;
                        continue;
                    }
                    if (fj_likely(esc == 'u')) {
                        p++;
                        uint32_t cp1 = 0;
                        if (fj_unlikely(p + 4 > end || !fj_parse_hex4(p, &cp1))) {
                            return fj_fail(s, FJ_ERR_INVALID_ESCAPE, p);
                        }
                        p += 4;
                        if (cp1 >= 0xD800 && cp1 <= 0xDBFF) {
                            uint32_t cp2 = 0;
                            if (fj_unlikely(p + 6 > end || p[0] != '\\' || p[1] != 'u' ||
                                            !fj_parse_hex4(p + 2, &cp2) ||
                                            cp2 < 0xDC00 || cp2 > 0xDFFF)) {
                                return fj_fail(s, FJ_ERR_INVALID_ESCAPE, p);
                            }
                            p += 6;
                            uint32_t cp = 0x10000u + (((cp1 - 0xD800u) << 10) | (cp2 - 0xDC00u));
                            w += fj_encode_utf8(cp, w);
                        } else if (fj_unlikely(cp1 >= 0xDC00 && cp1 <= 0xDFFF)) {
                            return fj_fail(s, FJ_ERR_INVALID_ESCAPE, p);
                        } else {
                            w += fj_encode_utf8(cp1, w);
                        }
                        continue;
                    }
                    return fj_fail(s, FJ_ERR_INVALID_ESCAPE, p);
                }
#if FJ_STRICT
                if (c < 0x20) {
                    return fj_fail(s, FJ_ERR_SYNTAX, p);
                }
                {
                    const char* next_p = fj_validate_utf8_run(p, end, (s->flags & FJ_FLAG_PADDED) != 0);
                    if (fj_unlikely(!next_p)) {
                        return fj_fail(s, FJ_ERR_INVALID_UTF8, p);
                    }
                    size_t ulen = (size_t)(next_p - p);
                    memmove(w, p, ulen);
                    w += ulen;
                    p = next_p;
                }
#else
                if (c == 0 && p >= end) {
                    return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
                }
                *w++ = (char)c;
                p++;
#endif
            }
        }
    }
}

// ============================================================================
// Number scanning (returns raw slice without converting)
// ============================================================================

static inline fj_status FJ_FN(scan_number)(fj_scanner* s, fj_str* out_raw) {
    const char* p = s->cur;
    const char* end = s->end;
    const char* start = p;

    if (fj_unlikely(p >= end)) {
        return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    }

#if FJ_STRICT
    if (*p == '-') {
        p++;
        if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
    }
    if (*p == '0') {
        p++;
        if (p < end && (unsigned char)(*p - '0') <= 9) {
            return fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
        }
    } else if ((unsigned char)(*p - '1') <= 8) {
        p++;
        while (p < end && (unsigned char)(*p - '0') <= 9) p++;
    } else {
        return fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
    }
    if (p < end && *p == '.') {
        p++;
        if (fj_unlikely(p >= end || (unsigned char)(*p - '0') > 9)) {
            return fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
        }
        p++;
        while (p < end && (unsigned char)(*p - '0') <= 9) p++;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if (fj_unlikely(p >= end || (unsigned char)(*p - '0') > 9)) {
            return fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
        }
        p++;
        while (p < end && (unsigned char)(*p - '0') <= 9) p++;
    }
#else
    if (fj_unlikely(*p != '-' && (unsigned char)(*p - '0') > 9)) {
        return fj_fail(s, FJ_ERR_TYPE_MISMATCH, p);
    }
    p++;
    while (p < end && !(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_NUM_STOP)) {
        p++;
    }
#endif

    if (out_raw) {
        out_raw->ptr = start;
        out_raw->len = (uint32_t)(p - start);
        out_raw->flags = FJ_STR_NONE;
    }
    s->cur = p;
    return FJ_OK;
}

// ============================================================================
// Skip value / skip rest of container
// ============================================================================

#if !FJ_STRICT

// Fast-mode single-sweep container skipper: starts right AFTER opening '{' or '[' (or anywhere
// inside an open container at current relative depth = 1) and lands right AFTER its matching '}' or ']'.
// Uses 64-byte NEON + branchless PMULL prefix-XOR string masking to eliminate quote branch mispredicts.
static fj_status fj_skip_container_rest_fast(fj_scanner* s) {
    const char* p = s->cur;
    const char* end = s->end;
    uint32_t rel_depth = 1;
    uint64_t prev_in_string = 0; // 0 or ~0ULL
    uint64_t prev_escaped = 0;   // 0 or 1

#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t v_quote = vdupq_n_u8('"');
    const uint8x16_t v_bs    = vdupq_n_u8('\\');
    const uint8x16_t v_mask  = vdupq_n_u8(0xDF);
    const uint8x16_t v_open  = vdupq_n_u8(0x5B); // '[' (0x5B) and '{' (0x7B)
    const uint8x16_t v_close = vdupq_n_u8(0x5D); // ']' (0x5D) and '}' (0x7D)

    while (p + 64 <= end) {
        uint8x16_t v0 = vld1q_u8((const uint8_t*)(p + 0));
        uint8x16_t v1 = vld1q_u8((const uint8_t*)(p + 16));
        uint8x16_t v2 = vld1q_u8((const uint8_t*)(p + 32));
        uint8x16_t v3 = vld1q_u8((const uint8_t*)(p + 48));

        uint64_t qmask = fj_neon_movemask_64(
            vceqq_u8(v0, v_quote), vceqq_u8(v1, v_quote),
            vceqq_u8(v2, v_quote), vceqq_u8(v3, v_quote));
        uint8x16_t b0 = vceqq_u8(v0, v_bs);
        uint8x16_t b1 = vceqq_u8(v1, v_bs);
        uint8x16_t b2 = vceqq_u8(v2, v_bs);
        uint8x16_t b3 = vceqq_u8(v3, v_bs);
        uint8x16_t any_bs = vorrq_u8(vorrq_u8(b0, b1), vorrq_u8(b2, b3));

        uint64_t unesc_q;
        if (fj_likely(prev_escaped == 0 && vmaxvq_u8(any_bs) == 0)) {
            unesc_q = qmask;
        } else {
            uint64_t bsmask = fj_neon_movemask_64(b0, b1, b2, b3);
            uint64_t escaped = fj_compute_escaped(bsmask, &prev_escaped);
            unesc_q = qmask & ~escaped;
        }

        uint64_t in_str = fj_prefix_xor(unesc_q) ^ prev_in_string;
        prev_in_string = (uint64_t)((int64_t)in_str >> 63);
        uint64_t out_str = ~in_str;

        uint8x16_t m0 = vandq_u8(v0, v_mask);
        uint8x16_t m1 = vandq_u8(v1, v_mask);
        uint8x16_t m2 = vandq_u8(v2, v_mask);
        uint8x16_t m3 = vandq_u8(v3, v_mask);

        uint64_t opens = fj_neon_movemask_64(
            vceqq_u8(m0, v_open), vceqq_u8(m1, v_open),
            vceqq_u8(m2, v_open), vceqq_u8(m3, v_open)) & out_str;
        uint64_t closes = fj_neon_movemask_64(
            vceqq_u8(m0, v_close), vceqq_u8(m1, v_close),
            vceqq_u8(m2, v_close), vceqq_u8(m3, v_close)) & out_str;

        uint32_t close_cnt = (uint32_t)__builtin_popcountll(closes);
        if (rel_depth > close_cnt) {
            rel_depth = rel_depth + (uint32_t)__builtin_popcountll(opens) - close_cnt;
            p += 64;
            continue;
        }

        uint64_t brackets = opens | closes;
        while (brackets != 0) {
            uint64_t bit = brackets & (0ULL - brackets);
            if (opens & bit) {
                rel_depth++;
            } else {
                if (--rel_depth == 0) {
                    s->cur = p + fj_ctzll(brackets) + 1;
                    return FJ_OK;
                }
            }
            brackets ^= bit;
        }
        p += 64;
    }
#endif

    // Scalar tail (< 64 bytes remaining, preserves in-string and escaped state across boundary)
    bool in_str = (prev_in_string != 0);
    bool esc = (prev_escaped != 0);
    while (p < end) {
        unsigned char c = (unsigned char)*p++;
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
        } else {
            if (c == '"') {
                in_str = true;
            } else if (c == '{' || c == '[') {
                rel_depth++;
            } else if (c == '}' || c == ']') {
                if (--rel_depth == 0) {
                    s->cur = p;
                    return FJ_OK;
                }
            }
        }
    }
    return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
}

static fj_status fj_skip_value_fast(fj_scanner* s) {
    const char* p = skip_ws_fast(s->cur, s->end, s->safe_end);
    s->cur = p;
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;

    if (fj_unlikely(p >= s->end)) {
        return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    }

    unsigned char c = (unsigned char)*p;
    if (c == '"') {
        return scan_string_fast(s, NULL);
    }
    if (c == '{' || c == '[') {
        s->cur = p + 1;
        return fj_skip_container_rest_fast(s);
    }
    if (c == 't' || c == 'n') {
        if (fj_unlikely(p + 4 > s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        s->cur = p + 4;
        return FJ_OK;
    }
    if (c == 'f') {
        if (fj_unlikely(p + 5 > s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        s->cur = p + 5;
        return FJ_OK;
    }
    return scan_number_fast(s, NULL);
}

#else // FJ_STRICT == 1

static inline const char* fj_skip_str_strict_fastpath(fj_scanner* s, const char* p,
                                                      const char* end, const char* safe_end) {
    if (fj_unlikely(p >= end || *p != '"')) {
        fj_fail(s, p >= end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_TYPE_MISMATCH, p);
        return NULL;
    }
    const char* q_end = fj_swar_scan_ascii_str_(p + 1, safe_end, end);
    if (fj_likely(q_end != NULL)) {
        return q_end + 1;
    }
    s->cur = p;
    if (fj_unlikely(scan_string_strict(s, NULL) != FJ_OK)) {
        return NULL;
    }
    return s->cur;
}

static inline const char* fj_skip_num_strict_ptr(fj_scanner* s, const char* p,
                                                 const char* end, bool padded) {
    if (*p == '-') {
        p++;
        if (fj_unlikely(p >= end)) { fj_fail(s, FJ_ERR_INVALID_NUMBER, p); return NULL; }
    }
    if (*p == '0') {
        p++;
        if (fj_unlikely(p < end && (unsigned char)(*p - '0') <= 9)) {
            fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
            return NULL;
        }
    } else if (fj_likely((unsigned char)(*p - '1') <= 8)) {
        p++;
        if (fj_likely(padded)) {
            while ((unsigned char)(*p - '0') <= 9) p++;
        } else {
            while (p < end && (unsigned char)(*p - '0') <= 9) p++;
        }
    } else {
        fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
        return NULL;
    }
    if (p < end && *p == '.') {
        p++;
        if (fj_unlikely(p >= end || (unsigned char)(*p - '0') > 9)) {
            fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
            return NULL;
        }
        p++;
        if (fj_likely(padded)) {
            while ((unsigned char)(*p - '0') <= 9) p++;
        } else {
            while (p < end && (unsigned char)(*p - '0') <= 9) p++;
        }
    }
    if (fj_unlikely(p < end && (*p == 'e' || *p == 'E'))) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if (fj_unlikely(p >= end || (unsigned char)(*p - '0') > 9)) {
            fj_fail(s, FJ_ERR_INVALID_NUMBER, p);
            return NULL;
        }
        p++;
        if (fj_likely(padded)) {
            while ((unsigned char)(*p - '0') <= 9) p++;
        } else {
            while (p < end && (unsigned char)(*p - '0') <= 9) p++;
        }
    }
    return p;
}

typedef enum {
    FJ_FSM_VALUE = 0,
    FJ_FSM_OBJ_KEY_FIRST,
    FJ_FSM_OBJ_VAL,
    FJ_FSM_OBJ_VAL_END,
    FJ_FSM_ARR_VAL_FIRST,
    FJ_FSM_ARR_VAL,
    FJ_FSM_ARR_VAL_END
} fj_strict_fsm_entry;

// PC-as-State goto FSM for strict RFC 8259 skipping (Zero-DOM, zero recursion, no per-token in_obj branch)
static fj_status fj_strict_skip_fsm(fj_scanner* s, fj_strict_fsm_entry entry) {
    uint64_t kind_stack[64];
    const uint32_t max_d = s->max_depth < 4096 ? s->max_depth : 4096;
    const uint32_t start_depth = s->depth;
    uint32_t rel_depth = 0;

    const char* p = s->cur;
    const char* const end = s->end;
    const char* const safe_end = s->safe_end;
    const bool padded = (s->flags & FJ_FLAG_PADDED) != 0;

    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;

    switch (entry) {
        case FJ_FSM_VALUE:
            goto root_val;
        case FJ_FSM_OBJ_KEY_FIRST:
            kind_stack[0] = 1ULL;
            rel_depth = 1;
            goto obj_key_first;
        case FJ_FSM_OBJ_VAL:
            kind_stack[0] = 1ULL;
            rel_depth = 1;
            goto obj_val_begin;
        case FJ_FSM_OBJ_VAL_END:
            kind_stack[0] = 1ULL;
            rel_depth = 1;
            goto obj_val_end;
        case FJ_FSM_ARR_VAL_FIRST:
            kind_stack[0] = 0ULL;
            rel_depth = 1;
            goto arr_val_first;
        case FJ_FSM_ARR_VAL:
            kind_stack[0] = 0ULL;
            rel_depth = 1;
            goto arr_val_begin;
        case FJ_FSM_ARR_VAL_END:
            kind_stack[0] = 0ULL;
            rel_depth = 1;
            goto arr_val_end;
    }

root_val:
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (fj_unlikely((unsigned char)*p <= ' ')) {
        p = skip_ws_strict(p, end, safe_end);
        if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    }
    {
        unsigned char c = (unsigned char)*p;
        if (c == '{') { p++; goto obj_push; }
        if (c == '[') { p++; goto arr_push; }
        if (c == '"') {
            p = fj_skip_str_strict_fastpath(s, p, end, safe_end);
            if (fj_unlikely(!p)) return s->err;
            s->cur = p;
            return FJ_OK;
        }
        if (c == '-' || (unsigned char)(c - '0') <= 9) {
            p = fj_skip_num_strict_ptr(s, p, end, padded);
            if (fj_unlikely(!p)) return s->err;
            s->cur = p;
            return FJ_OK;
        }
        if (c == 't') {
            if (fj_unlikely(p + 4 > end || memcmp(p, "true", 4) != 0))
                return fj_fail(s, p + 4 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            s->cur = p + 4;
            return FJ_OK;
        }
        if (c == 'f') {
            if (fj_unlikely(p + 5 > end || memcmp(p, "false", 5) != 0))
                return fj_fail(s, p + 5 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            s->cur = p + 5;
            return FJ_OK;
        }
        if (c == 'n') {
            if (fj_unlikely(p + 4 > end || memcmp(p, "null", 4) != 0))
                return fj_fail(s, p + 4 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            s->cur = p + 4;
            return FJ_OK;
        }
        return fj_fail(s, FJ_ERR_SYNTAX, p);
    }

// ---------------- Object states ----------------
obj_push:
    if (fj_unlikely(start_depth + rel_depth + 1 > max_d)) {
        return fj_fail(s, FJ_ERR_MAX_DEPTH, p - 1);
    }
    kind_stack[rel_depth >> 6] |= (1ULL << (rel_depth & 63));
    rel_depth++;

obj_key_first:
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (fj_likely(*p == '"')) goto obj_key_scan;
    if (*p == '}') { p++; goto container_pop; }
    if (FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS) {
        p = skip_ws_strict(p, end, safe_end);
        if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        if (*p == '}') { p++; goto container_pop; }
        if (fj_likely(*p == '"')) goto obj_key_scan;
    }
    return fj_fail(s, FJ_ERR_SYNTAX, p);

obj_key_after_comma:
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (fj_unlikely(*p != '"')) {
        if (FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS) {
            p = skip_ws_strict(p, end, safe_end);
            if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        }
        if (fj_unlikely(*p != '"')) return fj_fail(s, FJ_ERR_SYNTAX, p);
    }

obj_key_scan:
    p = fj_skip_str_strict_fastpath(s, p, end, safe_end);
    if (fj_unlikely(!p)) return s->err;
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (fj_unlikely(*p != ':')) {
        if (FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS) {
            p = skip_ws_strict(p, end, safe_end);
            if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        }
        if (fj_unlikely(*p != ':')) return fj_fail(s, FJ_ERR_SYNTAX, p);
    }
    p++;

obj_val_begin:
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    {
        unsigned char c = (unsigned char)*p;
        if (c == '"') {
            p = fj_skip_str_strict_fastpath(s, p, end, safe_end);
            if (fj_unlikely(!p)) return s->err;
            goto obj_val_end;
        }
        if (c == '-' || (unsigned char)(c - '0') <= 9) {
            p = fj_skip_num_strict_ptr(s, p, end, padded);
            if (fj_unlikely(!p)) return s->err;
            goto obj_val_end;
        }
        if (c == '{') { p++; goto obj_push; }
        if (c == '[') { p++; goto arr_push; }
        if (c == 't') {
            if (fj_unlikely(p + 4 > end || memcmp(p, "true", 4) != 0))
                return fj_fail(s, p + 4 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            p += 4;
            goto obj_val_end;
        }
        if (c == 'f') {
            if (fj_unlikely(p + 5 > end || memcmp(p, "false", 5) != 0))
                return fj_fail(s, p + 5 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            p += 5;
            goto obj_val_end;
        }
        if (c == 'n') {
            if (fj_unlikely(p + 4 > end || memcmp(p, "null", 4) != 0))
                return fj_fail(s, p + 4 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            p += 4;
            goto obj_val_end;
        }
        if (FJ_CHAR_CLASS[c] & FJ_CC_WS) {
            p = skip_ws_strict(p, end, safe_end);
            goto obj_val_begin;
        }
        return fj_fail(s, FJ_ERR_SYNTAX, p);
    }

obj_val_end:
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (fj_likely(*p == ',')) { p++; goto obj_key_after_comma; }
    if (fj_likely(*p == '}')) { p++; goto container_pop; }
    if (FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS) {
        p = skip_ws_strict(p, end, safe_end);
        goto obj_val_end;
    }
    return fj_fail(s, FJ_ERR_SYNTAX, p);

// ---------------- Array states ----------------
arr_push:
    if (fj_unlikely(start_depth + rel_depth + 1 > max_d)) {
        return fj_fail(s, FJ_ERR_MAX_DEPTH, p - 1);
    }
    kind_stack[rel_depth >> 6] &= ~(1ULL << (rel_depth & 63));
    rel_depth++;

arr_val_first:
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (*p == ']') { p++; goto container_pop; }
    if (fj_unlikely(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS)) {
        p = skip_ws_strict(p, end, safe_end);
        if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        if (*p == ']') { p++; goto container_pop; }
    }

arr_val_begin:
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    {
        unsigned char c = (unsigned char)*p;
        if (c == '-' || (unsigned char)(c - '0') <= 9) {
            p = fj_skip_num_strict_ptr(s, p, end, padded);
            if (fj_unlikely(!p)) return s->err;
            goto arr_val_end;
        }
        if (c == '"') {
            p = fj_skip_str_strict_fastpath(s, p, end, safe_end);
            if (fj_unlikely(!p)) return s->err;
            goto arr_val_end;
        }
        if (c == '[') { p++; goto arr_push; }
        if (c == '{') { p++; goto obj_push; }
        if (c == 't') {
            if (fj_unlikely(p + 4 > end || memcmp(p, "true", 4) != 0))
                return fj_fail(s, p + 4 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            p += 4;
            goto arr_val_end;
        }
        if (c == 'f') {
            if (fj_unlikely(p + 5 > end || memcmp(p, "false", 5) != 0))
                return fj_fail(s, p + 5 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            p += 5;
            goto arr_val_end;
        }
        if (c == 'n') {
            if (fj_unlikely(p + 4 > end || memcmp(p, "null", 4) != 0))
                return fj_fail(s, p + 4 > end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
            p += 4;
            goto arr_val_end;
        }
        if (FJ_CHAR_CLASS[c] & FJ_CC_WS) {
            p = skip_ws_strict(p, end, safe_end);
            goto arr_val_begin;
        }
        return fj_fail(s, FJ_ERR_SYNTAX, p);
    }

arr_val_end:
    if (fj_unlikely(p >= end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (fj_likely(*p == ',')) { p++; goto arr_val_begin; }
    if (fj_likely(*p == ']')) { p++; goto container_pop; }
    if (FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_WS) {
        p = skip_ws_strict(p, end, safe_end);
        goto arr_val_end;
    }
    return fj_fail(s, FJ_ERR_SYNTAX, p);

container_pop:
    if (--rel_depth == 0) {
        s->cur = p;
        return FJ_OK;
    }
    {
        uint32_t top = rel_depth - 1;
        if ((kind_stack[top >> 6] >> (top & 63)) & 1ULL) {
            goto obj_val_end;
        }
        goto arr_val_end;
    }
}

static fj_status fj_skip_value_strict(fj_scanner* s) {
    return fj_strict_skip_fsm(s, FJ_FSM_VALUE);
}

#endif // FJ_STRICT

// ============================================================================
// Object & Array Pull/Cursor operations
// ============================================================================

static fj_status FJ_FN(obj_begin)(fj_scanner* s, fj_obj* obj) {
    const char* p = FJ_FN(skip_ws)(s->cur, s->end, s->safe_end);
    s->cur = p;
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;

    if (fj_unlikely(p >= s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (fj_unlikely(*p != '{')) return fj_fail(s, FJ_ERR_TYPE_MISMATCH, p);
    if (fj_unlikely(s->depth + 1 > s->max_depth)) return fj_fail(s, FJ_ERR_MAX_DEPTH, p);

    s->cur = p + 1;
    s->depth++;
    obj->first = 1;
    obj->done = 0;
    return FJ_OK;
}

static fj_status FJ_FN(obj_next)(fj_scanner* s, fj_obj* obj, fj_str* out_key) {
    if (fj_unlikely(obj->done)) return FJ_END;

    if (s->flags & FJ_FLAG_VALUE_PENDING) {
        fj_status st = FJ_FN(fj_skip_value)(s);
        if (fj_unlikely(st != FJ_OK)) return st;
    }

    const char* p = FJ_FN(skip_ws)(s->cur, s->end, s->safe_end);
    if (fj_unlikely(p >= s->end)) {
        return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    }

    if (obj->first) {
        obj->first = 0;
        if (*p == '}') {
            s->cur = p + 1;
            if (s->depth > 0) s->depth--;
            obj->done = 1;
            return FJ_END;
        }
    } else {
        if (*p == ',') {
            p = FJ_FN(skip_ws)(p + 1, s->end, s->safe_end);
            if (fj_unlikely(p >= s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
        } else if (*p == '}') {
            s->cur = p + 1;
            if (s->depth > 0) s->depth--;
            obj->done = 1;
            return FJ_END;
        } else {
            return fj_fail(s, FJ_ERR_SYNTAX, p);
        }
    }

    s->cur = p;
    fj_status st = FJ_FN(scan_string)(s, out_key);
    if (fj_unlikely(st != FJ_OK)) return st;

    p = FJ_FN(skip_ws)(s->cur, s->end, s->safe_end);
    if (fj_unlikely(p >= s->end || *p != ':')) {
        return fj_fail(s, p >= s->end ? FJ_ERR_UNEXPECTED_EOF : FJ_ERR_SYNTAX, p);
    }
    s->cur = p + 1;
    s->flags |= FJ_FLAG_VALUE_PENDING;
    return FJ_OK;
}

static fj_status FJ_FN(obj_skip_rest)(fj_scanner* s, fj_obj* obj) {
    if (obj->done) return FJ_OK;
#if !FJ_STRICT
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    fj_status st = fj_skip_container_rest_fast(s);
    if (fj_unlikely(st != FJ_OK)) return st;
    if (s->depth > 0) s->depth--;
    obj->done = 1;
    return FJ_OK;
#else
    fj_strict_fsm_entry entry = (s->flags & FJ_FLAG_VALUE_PENDING)
        ? FJ_FSM_OBJ_VAL
        : (obj->first ? FJ_FSM_OBJ_KEY_FIRST : FJ_FSM_OBJ_VAL_END);
    fj_status st = fj_strict_skip_fsm(s, entry);
    if (fj_unlikely(st != FJ_OK)) return st;
    if (s->depth > 0) s->depth--;
    obj->first = 0;
    obj->done = 1;
    return FJ_OK;
#endif
}

static fj_status FJ_FN(arr_begin)(fj_scanner* s, fj_arr* arr) {
    const char* p = FJ_FN(skip_ws)(s->cur, s->end, s->safe_end);
    s->cur = p;
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;

    if (fj_unlikely(p >= s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    if (fj_unlikely(*p != '[')) return fj_fail(s, FJ_ERR_TYPE_MISMATCH, p);
    if (fj_unlikely(s->depth + 1 > s->max_depth)) return fj_fail(s, FJ_ERR_MAX_DEPTH, p);

    s->cur = p + 1;
    s->depth++;
    arr->first = 1;
    arr->done = 0;
    return FJ_OK;
}

static fj_status FJ_FN(arr_next)(fj_scanner* s, fj_arr* arr) {
    if (fj_unlikely(arr->done)) return FJ_END;

    if (s->flags & FJ_FLAG_VALUE_PENDING) {
        fj_status st = FJ_FN(fj_skip_value)(s);
        if (fj_unlikely(st != FJ_OK)) return st;
    }

    const char* p = FJ_FN(skip_ws)(s->cur, s->end, s->safe_end);
    if (fj_unlikely(p >= s->end)) {
        return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
    }

    if (arr->first) {
        arr->first = 0;
        if (*p == ']') {
            s->cur = p + 1;
            if (s->depth > 0) s->depth--;
            arr->done = 1;
            return FJ_END;
        }
    } else {
        if (*p == ',') {
            p = FJ_FN(skip_ws)(p + 1, s->end, s->safe_end);
            if (fj_unlikely(p >= s->end)) return fj_fail(s, FJ_ERR_UNEXPECTED_EOF, p);
#if FJ_STRICT
            if (fj_unlikely(*p == ']')) return fj_fail(s, FJ_ERR_SYNTAX, p);
#endif
        } else if (*p == ']') {
            s->cur = p + 1;
            if (s->depth > 0) s->depth--;
            arr->done = 1;
            return FJ_END;
        } else {
            return fj_fail(s, FJ_ERR_SYNTAX, p);
        }
    }

    s->cur = p;
    s->flags |= FJ_FLAG_VALUE_PENDING;
    return FJ_OK;
}

static fj_status FJ_FN(arr_skip_rest)(fj_scanner* s, fj_arr* arr) {
    if (arr->done) return FJ_OK;
#if !FJ_STRICT
    s->flags &= (uint8_t)~FJ_FLAG_VALUE_PENDING;
    fj_status st = fj_skip_container_rest_fast(s);
    if (fj_unlikely(st != FJ_OK)) return st;
    if (s->depth > 0) s->depth--;
    arr->done = 1;
    return FJ_OK;
#else
    fj_strict_fsm_entry entry = (s->flags & FJ_FLAG_VALUE_PENDING)
        ? FJ_FSM_ARR_VAL
        : (arr->first ? FJ_FSM_ARR_VAL_FIRST : FJ_FSM_ARR_VAL_END);
    fj_status st = fj_strict_skip_fsm(s, entry);
    if (fj_unlikely(st != FJ_OK)) return st;
    if (s->depth > 0) s->depth--;
    arr->first = 0;
    arr->done = 1;
    return FJ_OK;
#endif
}

#undef FJ_FN
