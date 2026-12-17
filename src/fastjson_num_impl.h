/*
 * Internal fast number parsing helpers (included directly into src/fastjson.c
 * to eliminate cross-TU call overhead on hot numeric loops).
 */

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>

// Exact IEEE-754 double powers of 10: 10^0 .. 10^22 (all exact because 5^22 < 2^53)
static const double FJ_POW10_EXACT[23] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
    1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
    1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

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

static fj_noinline fj_status fj_strtod_fallback(const char* start, size_t len, double* out_val) {
    char stack_buf[128];
    char* tmp = stack_buf;
    if (len >= sizeof(stack_buf)) {
        tmp = (char*)malloc(len + 1);
        if (!tmp) return FJ_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(tmp, start, len);
    tmp[len] = '\0';

    errno = 0;
    char* endp = NULL;
    double v = strtod(tmp, &endp);
    bool bad = (endp != tmp + len) || isinf(v) || isnan(v);
    if (tmp != stack_buf) {
        free(tmp);
    }
    if (bad) {
        return isinf(v) ? FJ_ERR_NUMBER_OVERFLOW : FJ_ERR_INVALID_NUMBER;
    }
    *out_val = v;
    return FJ_OK;
}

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
    size_t int_digits = 0;
    size_t frac_digits = 0;
    int exp10 = 0;

    if (*p == '0') {
        p++;
        if (strict && p < end && (unsigned char)(*p - '0') <= 9) {
            return FJ_ERR_INVALID_NUMBER;
        }
    } else {
        unsigned char d = (unsigned char)(*p - '0');
        if (fj_unlikely(d > 9)) return neg ? FJ_ERR_INVALID_NUMBER : FJ_ERR_TYPE_MISMATCH;
        const char* int_start = p;
        mant = d;
        p++;
        while (p < end) {
            d = (unsigned char)(*p - '0');
            if (d > 9) break;
            mant = mant * 10u + d;
            p++;
        }
        int_digits = (size_t)(p - int_start);
    }

    if (p < end && *p == '.') {
        p++;
        if (fj_unlikely(p >= end || (unsigned char)(*p - '0') > 9)) {
            return FJ_ERR_INVALID_NUMBER;
        }
        const char* frac_start = p;
        while (p < end) {
            unsigned char d = (unsigned char)(*p - '0');
            if (d > 9) break;
            mant = mant * 10u + d;
            p++;
        }
        frac_digits = (size_t)(p - frac_start);
        exp10 = -(int)frac_digits;
    }

    if (fj_unlikely(p < end && (*p == 'e' || *p == 'E'))) {
        p++;
        bool exp_neg = false;
        if (p < end && (*p == '+' || *p == '-')) {
            exp_neg = (*p == '-');
            p++;
        }
        if (fj_unlikely(p >= end || (unsigned char)(*p - '0') > 9)) {
            return FJ_ERR_INVALID_NUMBER;
        }
        int e = 0;
        while (p < end) {
            unsigned char d = (unsigned char)(*p - '0');
            if (d > 9) break;
            if (e < 10000) e = e * 10 + d;
            p++;
        }
        exp10 += exp_neg ? -e : e;
    }

    if (strict && fj_unlikely(p < end && !(FJ_CHAR_CLASS[(unsigned char)*p] & FJ_CC_NUM_STOP))) {
        return FJ_ERR_INVALID_NUMBER;
    }

    *out_end = p;

    // Clinger's exact fast path: total digits <= 15 guarantees mant < 10^15 < 2^53
    if (fj_likely(int_digits + frac_digits <= 15 && exp10 >= -22 && exp10 <= 22)) {
        double v = (double)mant;
        if (exp10 < 0) {
            v /= FJ_POW10_EXACT[-exp10];
        } else if (exp10 > 0) {
            v *= FJ_POW10_EXACT[exp10];
        }
        *out_val = neg ? -v : v;
        return FJ_OK;
    }

    return fj_strtod_fallback(start, (size_t)(p - start), out_val);
}
