/*
 * Internal fast, 100% locale-independent number parsing helpers
 * (included directly into src/fastjson.c to eliminate cross-TU call overhead).
 *
 * Floating-point conversion uses a 3-tier exact IEEE-754 pipeline (zero strtod):
 *   1) Clinger exact double fast-path (mant < 2^53, exp10 in [-22, 22])
 *   2) Eisel-Lemire 128-bit power-of-5 fast-path (<= 19 sig digits, exp10 in [-342, 308])
 *   3) Exact multi-precision decimal-shift fallback (up to 800 digits + sticky bit)
 */

#include <limits.h>
#include <stdlib.h>

#include "fastjson_pow5_tab.h"

// Exact IEEE-754 double powers of 10: 10^0 .. 10^22 (all exact because 5^22 < 2^53)
static const double FJ_POW10_EXACT[23] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
    1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
    1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

static inline int32_t fj_clzll(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_clzll(x);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
    unsigned long idx = 0;
    _BitScanReverse64(&idx, x);
    return (int32_t)(63u - idx);
#else
    int32_t n = 0;
    if ((x & 0xFFFFFFFF00000000ULL) == 0) { n += 32; x <<= 32; }
    if ((x & 0xFFFF000000000000ULL) == 0) { n += 16; x <<= 16; }
    if ((x & 0xFF00000000000000ULL) == 0) { n += 8;  x <<= 8;  }
    if ((x & 0xF000000000000000ULL) == 0) { n += 4;  x <<= 4;  }
    if ((x & 0xC000000000000000ULL) == 0) { n += 2;  x <<= 2;  }
    if ((x & 0x8000000000000000ULL) == 0) { n += 1; }
    return n;
#endif
}

static inline void fj_u64_mul128(uint64_t a, uint64_t b, uint64_t* hi, uint64_t* lo) {
#if defined(__SIZEOF_INT128__)
    __uint128_t p = (__uint128_t)a * (__uint128_t)b;
    *hi = (uint64_t)(p >> 64);
    *lo = (uint64_t)p;
#elif defined(_MSC_VER) && defined(_M_X64)
    *lo = _umul128(a, b, hi);
#elif defined(_MSC_VER) && defined(_M_ARM64)
    *lo = a * b;
    *hi = __umulh(a, b);
#else
    uint64_t a0 = (uint32_t)a, a1 = a >> 32;
    uint64_t b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t p00 = a0 * b0;
    uint64_t p01 = a0 * b1;
    uint64_t p10 = a1 * b0;
    uint64_t p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    *lo = (p00 & 0xFFFFFFFFULL) | (mid << 32);
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
}

// Exact floor(q * log2(10)) for q in [-342, 308], UB-free for negative q
static inline int32_t fj_floor_log2_pow10(int32_t q) {
    int64_t t = (int64_t)q * 217706LL;
    return (int32_t)(t >= 0 ? (t >> 16) : -(((-t) + 65535LL) >> 16));
}

// ============================================================================
// Integer Parsers (i64 / u64)
// ============================================================================

static inline fj_status fj_parse_i64_direct(const char* p, const char* end, int strict,
                                            int64_t* out_val, const char** out_end) {
    if (fj_unlikely(p >= end)) return FJ_ERR_UNEXPECTED_EOF;

    bool neg = false;
    if (*p == '-') {
        neg = true;
        p++;
        if (fj_unlikely(p >= end)) return FJ_ERR_INVALID_NUMBER;
    }

    if (*p == '0') {
        p++;
        if (fj_unlikely(p < end && !(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_NUM_STOP))) {
            if (*p == '.' || *p == 'e' || *p == 'E') return FJ_ERR_TYPE_MISMATCH;
            return FJ_ERR_INVALID_NUMBER;
        }
        *out_val = 0;
        *out_end = p;
        return FJ_OK;
    }

    unsigned char d0 = (unsigned char)(*p - '0');
    if (fj_unlikely(d0 > 9)) return neg ? FJ_ERR_INVALID_NUMBER : FJ_ERR_TYPE_MISMATCH;

    const char* start_digits = p;
    uint64_t acc = d0;
    p++;

    // Branchless fast accumulation for <= 18 digits (cannot overflow int64_t)
    const char* fast_lim = (start_digits + 18 < end) ? (start_digits + 18) : end;
    while (p < fast_lim) {
        unsigned char d = (unsigned char)(*p - '0');
        if (d > 9) goto done_digits;
        acc = acc * 10u + d;
        p++;
    }

    // Slow overflow-checked path for 19+ digits
    {
        uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1ULL) : (uint64_t)INT64_MAX;
        while (p < end) {
            unsigned char d = (unsigned char)(*p - '0');
            if (d > 9) break;
            if (acc > (limit - d) / 10u) return FJ_ERR_NUMBER_OVERFLOW;
            acc = acc * 10u + d;
            p++;
        }
    }

done_digits:
    if (fj_unlikely(p < end && !(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_NUM_STOP))) {
        (void)strict;
        if (*p == '.' || *p == 'e' || *p == 'E') return FJ_ERR_TYPE_MISMATCH;
        return FJ_ERR_INVALID_NUMBER;
    }

    if (neg) {
        *out_val = (acc == ((uint64_t)INT64_MAX + 1ULL)) ? INT64_MIN : -(int64_t)acc;
    } else {
        *out_val = (int64_t)acc;
    }
    *out_end = p;
    return FJ_OK;
}

static inline fj_status fj_parse_u64_direct(const char* p, const char* end, int strict,
                                            uint64_t* out_val, const char** out_end) {
    (void)strict;
    if (fj_unlikely(p >= end)) return FJ_ERR_UNEXPECTED_EOF;
    if (fj_unlikely(*p == '-')) return FJ_ERR_NUMBER_OVERFLOW;

    if (*p == '0') {
        p++;
        if (fj_unlikely(p < end && !(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_NUM_STOP))) {
            if (*p == '.' || *p == 'e' || *p == 'E') return FJ_ERR_TYPE_MISMATCH;
            return FJ_ERR_INVALID_NUMBER;
        }
        *out_val = 0;
        *out_end = p;
        return FJ_OK;
    }

    unsigned char d0 = (unsigned char)(*p - '0');
    if (fj_unlikely(d0 > 9)) return FJ_ERR_TYPE_MISMATCH;

    const char* start_digits = p;
    uint64_t acc = d0;
    p++;

    const char* fast_lim = (start_digits + 19 < end) ? (start_digits + 19) : end;
    while (p < fast_lim) {
        unsigned char d = (unsigned char)(*p - '0');
        if (d > 9) goto done_udigits;
        acc = acc * 10u + d;
        p++;
    }

    while (p < end) {
        unsigned char d = (unsigned char)(*p - '0');
        if (d > 9) break;
        if (acc > (UINT64_MAX - d) / 10u) return FJ_ERR_NUMBER_OVERFLOW;
        acc = acc * 10u + d;
        p++;
    }

done_udigits:
    if (fj_unlikely(p < end && !(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_NUM_STOP))) {
        if (*p == '.' || *p == 'e' || *p == 'E') return FJ_ERR_TYPE_MISMATCH;
        return FJ_ERR_INVALID_NUMBER;
    }

    *out_val = acc;
    *out_end = p;
    return FJ_OK;
}

// ============================================================================
// Tier 2: Eisel-Lemire 128-bit Exact IEEE-754 Converter
// ============================================================================

static inline bool fj_eisel_lemire(uint64_t mant, int32_t exp10, bool neg,
                                   double* out_val, fj_status* out_err) {
    if (mant == 0) {
        uint64_t bits = neg ? (1ULL << 63) : 0ULL;
        memcpy(out_val, &bits, sizeof(bits));
        *out_err = FJ_OK;
        return true;
    }
    if (exp10 < FJ_POW5_MIN_EXP || exp10 > FJ_POW5_MAX_EXP) {
        return false;
    }

    int32_t lz = fj_clzll(mant);
    uint64_t w = mant << lz;

    const uint64_t* p5 = FJ_POW5_TAB[exp10 - FJ_POW5_MIN_EXP];
    uint64_t hi1, lo1;
    fj_u64_mul128(w, p5[0], &hi1, &lo1);

    int32_t exp2_base = fj_floor_log2_pow10(exp10) + 63 - lz + 1023;
    uint64_t rem9 = hi1 & 0x1FFULL;

    if (fj_unlikely(rem9 == 0x1FFULL || rem9 == 0ULL)) {
        uint64_t hi2, lo2;
        fj_u64_mul128(w, p5[1], &hi2, &lo2);
        lo1 += hi2;
        if (lo1 < hi2) {
            hi1++;
            if (fj_unlikely(hi1 == 0)) {
                hi1 = 1ULL << 63;
                exp2_base++;
            }
        }
        // Carry from (lo2 + truncation error) could bump hi1 by +1
        if (fj_unlikely(lo1 == UINT64_MAX)) {
            return false;
        }
        uint32_t upperbit = (uint32_t)(hi1 >> 63);
        uint32_t shift = 9u + upperbit;
        uint64_t m54 = hi1 >> shift;
        uint64_t sticky_mask = (1ULL << shift) - 1ULL;
        if (fj_unlikely((m54 & 1ULL) != 0 && (hi1 & sticky_mask) == 0 && lo1 == 0)) {
            return false; // exact or near-exact halfway tie -> exact decimal fallback
        }
        int32_t biased_exp = exp2_base + (int32_t)upperbit;
        if (fj_unlikely(biased_exp <= 0)) {
            return false; // subnormal / underflow -> exact decimal fallback
        }
        uint64_t sig53 = (m54 >> 1) + (m54 & 1ULL);
        if (fj_unlikely(sig53 == (1ULL << 53))) {
            sig53 >>= 1;
            biased_exp++;
        }
        if (fj_unlikely(biased_exp >= 2047)) {
            *out_err = FJ_ERR_NUMBER_OVERFLOW;
            return true;
        }
        uint64_t bits = ((uint64_t)neg << 63) |
                        ((uint64_t)biased_exp << 52) |
                        (sig53 & ((1ULL << 52) - 1ULL));
        memcpy(out_val, &bits, sizeof(bits));
        *out_err = FJ_OK;
        return true;
    }

    // 99.6% fast path: rem9 in [1..510], guaranteed no carry into bit 9 and non-zero sticky
    uint32_t upperbit = (uint32_t)(hi1 >> 63);
    uint64_t m54 = hi1 >> (9u + upperbit);
    int32_t biased_exp = exp2_base + (int32_t)upperbit;
    if (fj_unlikely(biased_exp <= 0)) {
        return false; // subnormal / underflow -> exact decimal fallback
    }
    uint64_t sig53 = (m54 >> 1) + (m54 & 1ULL);
    if (fj_unlikely(sig53 == (1ULL << 53))) {
        sig53 >>= 1;
        biased_exp++;
    }
    if (fj_unlikely(biased_exp >= 2047)) {
        *out_err = FJ_ERR_NUMBER_OVERFLOW;
        return true;
    }
    uint64_t bits = ((uint64_t)neg << 63) |
                    ((uint64_t)biased_exp << 52) |
                    (sig53 & ((1ULL << 52) - 1ULL));
    memcpy(out_val, &bits, sizeof(bits));
    *out_err = FJ_OK;
    return true;
}

// ============================================================================
// Tier 3: Exact Multi-Precision Decimal-Shift Fallback (Zero strtod, Zero malloc)
// ============================================================================

#define FJ_DEC_MAX_DIGITS 800

typedef struct {
    uint8_t digits[FJ_DEC_MAX_DIGITS]; // value = 0.d[0]d[1]... * 10^dp
    int32_t num_digits;
    int32_t dp;
    bool    truncated;
} fj_dec;

static void fj_dec_trim(fj_dec* d) {
    while (d->num_digits > 0 && d->digits[d->num_digits - 1] == 0) {
        d->num_digits--;
    }
    if (d->num_digits == 0) d->dp = 0;
}

// Divide exact decimal by 2^k (1 <= k <= 29)
static void fj_dec_rshift(fj_dec* d, uint32_t k) {
    if (d->num_digits == 0) return;
    uint64_t rem = 0;
    int32_t r = 0;
    int32_t w = 0;
    int32_t leading_zeros = 0;
    const uint64_t mask = (1ULL << k) - 1ULL;

    while (r < d->num_digits) {
        rem = rem * 10u + d->digits[r++];
        uint64_t q = rem >> k;
        rem &= mask;
        if (w > 0 || q != 0) {
            d->digits[w++] = (uint8_t)q;
        } else {
            leading_zeros++;
        }
    }
    while (rem != 0) {
        rem *= 10u;
        uint64_t q = rem >> k;
        rem &= mask;
        if (w > 0 || q != 0) {
            if (w < FJ_DEC_MAX_DIGITS) {
                d->digits[w++] = (uint8_t)q;
            } else {
                d->truncated = true;
                break;
            }
        } else {
            leading_zeros++;
        }
    }
    d->dp -= leading_zeros;
    d->num_digits = w;
    fj_dec_trim(d);
}

// Multiply exact decimal by 2^k (1 <= k <= 29)
static void fj_dec_lshift(fj_dec* d, uint32_t k) {
    if (d->num_digits == 0) return;
    uint8_t tmp[FJ_DEC_MAX_DIGITS + 12];
    int32_t pos = (int32_t)sizeof(tmp);
    uint64_t carry = 0;

    for (int32_t i = d->num_digits - 1; i >= 0; i--) {
        uint64_t v = ((uint64_t)d->digits[i] << k) + carry;
        tmp[--pos] = (uint8_t)(v % 10u);
        carry = v / 10u;
    }
    int32_t extra = 0;
    while (carry > 0) {
        tmp[--pos] = (uint8_t)(carry % 10u);
        carry /= 10u;
        extra++;
    }

    int32_t total = (int32_t)sizeof(tmp) - pos;
    d->dp += extra;
    if (total > FJ_DEC_MAX_DIGITS) {
        for (int32_t i = FJ_DEC_MAX_DIGITS; i < total; i++) {
            if (tmp[pos + i] != 0) {
                d->truncated = true;
                break;
            }
        }
        total = FJ_DEC_MAX_DIGITS;
    }
    memcpy(d->digits, tmp + pos, (size_t)total);
    d->num_digits = total;
    fj_dec_trim(d);
}

static fj_noinline fj_status fj_parse_f64_exact_decimal(const char* start, size_t len, double* out_val) {
    const char* p = start;
    const char* end = start + len;
    bool neg = false;
    if (p < end && *p == '-') {
        neg = true;
        p++;
    }

    fj_dec dec;
    dec.num_digits = 0;
    dec.dp = 0;
    dec.truncated = false;

    bool seen_dot = false;
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c == '.') {
            seen_dot = true;
            p++;
            continue;
        }
        if (c == 'e' || c == 'E') {
            p++;
            bool exp_neg = false;
            if (p < end && (*p == '+' || *p == '-')) {
                exp_neg = (*p == '-');
                p++;
            }
            int32_t e = 0;
            while (p < end) {
                unsigned char d = (unsigned char)(*p - '0');
                if (d > 9) break;
                if (e < 1000000) e = e * 10 + (int32_t)d;
                p++;
            }
            dec.dp += exp_neg ? -e : e;
            break;
        }
        unsigned char d = (unsigned char)(c - '0');
        if (d > 9) break;
        if (dec.num_digits == 0) {
            if (d == 0) {
                if (seen_dot) dec.dp--;
            } else {
                dec.digits[dec.num_digits++] = d;
                if (!seen_dot) dec.dp++;
            }
        } else {
            if (!seen_dot) dec.dp++;
            if (dec.num_digits < FJ_DEC_MAX_DIGITS) {
                dec.digits[dec.num_digits++] = d;
            } else if (d != 0) {
                dec.truncated = true;
            }
        }
        p++;
    }

    fj_dec_trim(&dec);

    // Zero or clear underflow (< 2^-1075 ~ 2.47e-324)
    if (dec.num_digits == 0 || dec.dp <= -324) {
        uint64_t bits = neg ? (1ULL << 63) : 0ULL;
        memcpy(out_val, &bits, sizeof(bits));
        return FJ_OK;
    }
    // Clear overflow (> 1e309 > DBL_MAX ~ 1.797e308)
    if (dec.dp >= 310) {
        return FJ_ERR_NUMBER_OVERFLOW;
    }

    // Normalize dec into [1.0, 2.0): value_orig = dec * 2^exp2
    int32_t exp2 = 0;
    while (dec.dp > 1 || (dec.dp == 1 && dec.digits[0] >= 2)) {
        uint32_t k;
        if (dec.dp > 10)      k = 29u;
        else if (dec.dp > 4)  k = 10u;
        else if (dec.dp > 1)  k = 3u;
        else                  k = 1u;
        fj_dec_rshift(&dec, k);
        exp2 += (int32_t)k;
    }
    while (dec.dp <= 0) {
        uint32_t k;
        if (dec.dp < -9)      k = 29u;
        else if (dec.dp < -3) k = 10u;
        else if (dec.dp < 0)  k = 3u;
        else                  k = 1u;
        fj_dec_lshift(&dec, k);
        exp2 -= (int32_t)k;
    }

    if (exp2 > 1023) {
        return FJ_ERR_NUMBER_OVERFLOW;
    }
    if (exp2 < -1075) {
        uint64_t bits = neg ? (1ULL << 63) : 0ULL;
        memcpy(out_val, &bits, sizeof(bits));
        return FJ_OK;
    }

    int32_t biased_exp;
    int32_t shift_bits;
    if (exp2 >= -1022) {
        biased_exp = exp2 + 1023;
        shift_bits = 52;
    } else {
        biased_exp = 0;
        shift_bits = exp2 + 1074; // in [-1 .. 51]
    }

    if (shift_bits > 0) {
        int32_t rem = shift_bits;
        while (rem > 0) {
            uint32_t step = (rem > 26) ? 26u : (uint32_t)rem;
            fj_dec_lshift(&dec, step);
            rem -= (int32_t)step;
        }
    } else if (shift_bits < 0) {
        fj_dec_rshift(&dec, (uint32_t)(-shift_bits));
    }

    // Extract integer significand from digits[0..dp-1]
    uint64_t mant = 0;
    for (int32_t i = 0; i < dec.dp; i++) {
        uint8_t dig = (i < dec.num_digits) ? dec.digits[i] : 0;
        mant = mant * 10u + dig;
    }

    // Exact round-to-nearest-even from fractional part digits[dp..num_digits-1] + truncated
    bool round_up = false;
    if (dec.dp < dec.num_digits) {
        uint8_t first_frac = dec.digits[dec.dp];
        if (first_frac > 5) {
            round_up = true;
        } else if (first_frac == 5) {
            bool any_more = dec.truncated;
            for (int32_t i = dec.dp + 1; !any_more && i < dec.num_digits; i++) {
                if (dec.digits[i] != 0) any_more = true;
            }
            if (any_more || (mant & 1ULL) != 0) {
                round_up = true;
            }
        }
    } else if (dec.dp == dec.num_digits && dec.truncated) {
        // Fractional value strictly in (0, 10^-(...)) < 0.5 -> round down
    }

    if (round_up) {
        mant++;
    }

    if (biased_exp == 0) {
        if (mant == (1ULL << 52)) {
            biased_exp = 1;
            mant = 0;
        }
    } else {
        if (mant == (1ULL << 53)) {
            mant >>= 1;
            biased_exp++;
            if (biased_exp >= 2047) {
                return FJ_ERR_NUMBER_OVERFLOW;
            }
        }
    }

    uint64_t bits = ((uint64_t)neg << 63) |
                    ((uint64_t)biased_exp << 52) |
                    (mant & ((1ULL << 52) - 1ULL));
    memcpy(out_val, &bits, sizeof(bits));
    return FJ_OK;
}

// ============================================================================
// Floating-Point Parser Entry Point (f64)
// ============================================================================

static inline fj_status fj_parse_f64_direct(const char* start, const char* end, int strict,
                                            double* out_val, const char** out_end) {
    const char* p = start;
    if (fj_unlikely(p >= end)) return FJ_ERR_UNEXPECTED_EOF;

    bool neg = false;
    if (*p == '-') {
        neg = true;
        p++;
        if (fj_unlikely(p >= end)) return FJ_ERR_INVALID_NUMBER;
    }

    uint64_t mant = 0;
    size_t sig_digits = 0;
    bool truncated = false;
    int32_t exp10 = 0;

    if (*p == '0') {
        p++;
        if (strict && p < end && (unsigned char)(*p - '0') <= 9) {
            return FJ_ERR_INVALID_NUMBER;
        }
    } else {
        unsigned char d = (unsigned char)(*p - '0');
        if (fj_unlikely(d > 9)) return neg ? FJ_ERR_INVALID_NUMBER : FJ_ERR_TYPE_MISMATCH;
        mant = d;
        sig_digits = 1;
        p++;
        while (p < end) {
            d = (unsigned char)(*p - '0');
            if (d > 9) break;
            if (sig_digits < 19) {
                mant = mant * 10u + d;
                sig_digits++;
            } else {
                if (d != 0) truncated = true;
                if (exp10 < 100000) exp10++;
            }
            p++;
        }
    }

    if (p < end && *p == '.') {
        p++;
        if (fj_unlikely(p >= end || (unsigned char)(*p - '0') > 9)) {
            return FJ_ERR_INVALID_NUMBER;
        }
        while (p < end) {
            unsigned char d = (unsigned char)(*p - '0');
            if (d > 9) break;
            if (sig_digits == 0) {
                if (d != 0) {
                    mant = d;
                    sig_digits = 1;
                }
                if (exp10 > -100000) exp10--;
            } else if (sig_digits < 19) {
                mant = mant * 10u + d;
                sig_digits++;
                if (exp10 > -100000) exp10--;
            } else {
                if (d != 0) truncated = true;
            }
            p++;
        }
    }

    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        bool exp_neg = false;
        if (p < end && (*p == '+' || *p == '-')) {
            exp_neg = (*p == '-');
            p++;
        }
        if (fj_unlikely(p >= end || (unsigned char)(*p - '0') > 9)) {
            return FJ_ERR_INVALID_NUMBER;
        }
        int32_t e = 0;
        while (p < end) {
            unsigned char d = (unsigned char)(*p - '0');
            if (d > 9) break;
            if (e < 100000) e = e * 10 + (int32_t)d;
            p++;
        }
        exp10 += exp_neg ? -e : e;
    }

    if (strict && fj_unlikely(p < end && !(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_NUM_STOP))) {
        return FJ_ERR_INVALID_NUMBER;
    }

    *out_end = p;

    // Tier 1: Clinger exact fast-path (mant < 2^53 and |exp10| <= 22)
    if (fj_likely(!truncated && mant < (1ULL << 53) && exp10 >= -22 && exp10 <= 22)) {
        double v = (double)mant;
        if (exp10 < 0) {
            v /= FJ_POW10_EXACT[-exp10];
        } else if (exp10 > 0) {
            v *= FJ_POW10_EXACT[exp10];
        }
        *out_val = neg ? -v : v;
        return FJ_OK;
    }

    // Tier 2: Eisel-Lemire 128-bit fast-path (<= 19 significant digits, exp10 in [-342, 308])
    if (fj_likely(!truncated)) {
        fj_status el_err = FJ_OK;
        if (fj_likely(fj_eisel_lemire(mant, exp10, neg, out_val, &el_err))) {
            return el_err;
        }
    }

    // Tier 3: Exact multi-precision decimal fallback (zero strtod, 100% locale-independent)
    return fj_parse_f64_exact_decimal(start, (size_t)(p - start), out_val);
}
