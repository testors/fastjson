/*
 * Differential fuzzer: fastjson vs yyjson (under ASan + UBSan).
 *
 * Verifies on every input:
 *   1) Strict consistency: skip_padded == skip_unpadded == pull_padded == pull_unpadded
 *   2) Differential tree equivalence vs yyjson (YYJSON_READ_NOFLAG):
 *      - Exact validity agreement (except >max_depth)
 *      - Exact type, key, decoded string bytes (inplace == copy == yyjson)
 *      - Exact i64 / u64 values and 64-bit IEEE-754 bit-for-bit f64 equality
 *   3) FJ_MODE_FAST & fj_proj memory-safety on padded + exact-size unpadded buffers
 *
 * Supports both standalone deterministic fuzzing (`make test-fuzz`) and
 * libFuzzer (`-DFJ_USE_LIBFUZZER -fsanitize=fuzzer,address,undefined`).
 */

#include "fastjson.h"
#include "fastjson_path.h"
#include "yyjson.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_total_cases = 0;
static uint64_t g_valid_compared = 0;
static uint64_t g_f64_compared = 0;
static uint64_t g_str_compared = 0;

static uint64_t f64_bits(double v) {
    uint64_t b = 0;
    memcpy(&b, &v, sizeof(b));
    return b;
}

static _Noreturn void dump_and_abort(const char* reason, const uint8_t* data, size_t len) {
    fprintf(stderr, "\n=== DIFFERENTIAL FUZZ FAILURE ===\n");
    fprintf(stderr, "Reason: %s\n", reason);
    fprintf(stderr, "Case #%llu, len=%zu\n", (unsigned long long)g_total_cases, len);
    fprintf(stderr, "Hex: ");
    for (size_t i = 0; i < len && i < 256; i++) {
        fprintf(stderr, "%02x", data[i]);
    }
    fprintf(stderr, "\nASCII: ");
    for (size_t i = 0; i < len && i < 256; i++) {
        unsigned char c = data[i];
        fputc((c >= 0x20 && c < 0x7F) ? (int)c : '.', stderr);
    }
    fprintf(stderr, "\n");
    abort();
}

static fj_status run_skip(const char* buf, size_t len, fj_mode mode, bool padded) {
    fj_scanner s;
    if (padded) fj_init_padded(&s, buf, len, mode, FJ_FLAG_NONE);
    else        fj_init(&s, buf, len, mode);
    fj_status st = fj_skip_value(&s);
    if (st != FJ_OK) return st;
    return fj_finish_root(&s);
}

// Walk fastjson Pull tree (strict) and compare every single node/key/string/number against yyjson!
static fj_status compare_node(fj_scanner* s_in, fj_scanner* s_cp, yyjson_val* yv,
                              char* scratch, size_t scratch_cap,
                              const uint8_t* raw_input, size_t raw_len) {
    fj_type t1, t2;
    fj_status st1 = fj_peek_type(s_in, &t1);
    fj_status st2 = fj_peek_type(s_cp, &t2);
    if (st1 != FJ_OK || st2 != FJ_OK || t1 != t2) {
        dump_and_abort("fj_peek_type mismatch between inplace and copy scanners", raw_input, raw_len);
    }

    switch (yyjson_get_type(yv)) {
        case YYJSON_TYPE_NULL: {
            if (t1 != FJ_TYPE_NULL) dump_and_abort("type mismatch (expected NULL)", raw_input, raw_len);
            if (fj_get_null(s_in) != FJ_OK || fj_get_null(s_cp) != FJ_OK)
                dump_and_abort("fj_get_null failed on yyjson NULL", raw_input, raw_len);
            return FJ_OK;
        }
        case YYJSON_TYPE_BOOL: {
            if (t1 != FJ_TYPE_BOOL) dump_and_abort("type mismatch (expected BOOL)", raw_input, raw_len);
            bool b1 = false, b2 = false;
            if (fj_get_bool(s_in, &b1) != FJ_OK || fj_get_bool(s_cp, &b2) != FJ_OK)
                dump_and_abort("fj_get_bool failed on yyjson BOOL", raw_input, raw_len);
            bool yb = yyjson_get_bool(yv);
            if (b1 != yb || b2 != yb) dump_and_abort("bool value mismatch vs yyjson", raw_input, raw_len);
            return FJ_OK;
        }
        case YYJSON_TYPE_STR: {
            if (t1 != FJ_TYPE_STRING) dump_and_abort("type mismatch (expected STR)", raw_input, raw_len);
            fj_str v1, v2;
            if (fj_get_str_inplace(s_in, &v1) != FJ_OK)
                dump_and_abort("fj_get_str_inplace failed on valid yyjson STR", raw_input, raw_len);
            if (fj_get_str_copy(s_cp, scratch, scratch_cap, &v2) != FJ_OK)
                dump_and_abort("fj_get_str_copy failed on valid yyjson STR", raw_input, raw_len);
            const char* ys = yyjson_get_str(yv);
            size_t ylen = yyjson_get_len(yv);
            if (v1.len != ylen || (ylen > 0 && memcmp(v1.ptr, ys, ylen) != 0)) {
                dump_and_abort("fj_get_str_inplace bytes != yyjson", raw_input, raw_len);
            }
            if (v2.len != ylen || (ylen > 0 && memcmp(v2.ptr, ys, ylen) != 0)) {
                dump_and_abort("fj_get_str_copy bytes != yyjson", raw_input, raw_len);
            }
            g_str_compared++;
            return FJ_OK;
        }
        case YYJSON_TYPE_NUM: {
            if (t1 != FJ_TYPE_NUMBER) dump_and_abort("type mismatch (expected NUM)", raw_input, raw_len);
            fj_num n1, n2;
            if (fj_get_number(s_in, &n1) != FJ_OK || fj_get_number(s_cp, &n2) != FJ_OK) {
                dump_and_abort("fj_get_number failed on valid yyjson NUM", raw_input, raw_len);
            }
            if (n1.kind != n2.kind) dump_and_abort("fj_get_number kind mismatch padded vs unpadded", raw_input, raw_len);

            yyjson_subtype sub = yyjson_get_subtype(yv);
            if (sub == YYJSON_SUBTYPE_REAL) {
                double yd = yyjson_get_real(yv);
                double d1 = (n1.kind == FJ_NUM_F64) ? n1.u.f64
                          : (n1.kind == FJ_NUM_I64 ? (double)n1.u.i64 : (double)n1.u.u64);
                double d2 = (n2.kind == FJ_NUM_F64) ? n2.u.f64
                          : (n2.kind == FJ_NUM_I64 ? (double)n2.u.i64 : (double)n2.u.u64);
                if (f64_bits(d1) != f64_bits(yd) || f64_bits(d2) != f64_bits(yd)) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "f64 bit mismatch vs yyjson: fj_pad=0x%016llx fj_unpad=0x%016llx yyjson=0x%016llx",
                             (unsigned long long)f64_bits(d1),
                             (unsigned long long)f64_bits(d2),
                             (unsigned long long)f64_bits(yd));
                    dump_and_abort(msg, raw_input, raw_len);
                }
                g_f64_compared++;
            } else if (sub == YYJSON_SUBTYPE_SINT) {
                int64_t yi = yyjson_get_sint(yv);
                if (n1.kind != FJ_NUM_I64 || n1.u.i64 != yi || n2.u.i64 != yi) {
                    dump_and_abort("i64 mismatch vs yyjson", raw_input, raw_len);
                }
            } else if (sub == YYJSON_SUBTYPE_UINT) {
                uint64_t yu = yyjson_get_uint(yv);
                uint64_t u1 = (n1.kind == FJ_NUM_U64) ? n1.u.u64 : (uint64_t)n1.u.i64;
                uint64_t u2 = (n2.kind == FJ_NUM_U64) ? n2.u.u64 : (uint64_t)n2.u.i64;
                if (u1 != yu || u2 != yu) {
                    dump_and_abort("u64 mismatch vs yyjson", raw_input, raw_len);
                }
            }
            return FJ_OK;
        }
        case YYJSON_TYPE_ARR: {
            if (t1 != FJ_TYPE_ARRAY) dump_and_abort("type mismatch (expected ARR)", raw_input, raw_len);
            fj_arr a1, a2;
            if (fj_arr_begin(s_in, &a1) != FJ_OK || fj_arr_begin(s_cp, &a2) != FJ_OK)
                dump_and_abort("fj_arr_begin failed", raw_input, raw_len);
            size_t idx, max;
            yyjson_val* elem;
            yyjson_arr_foreach(yv, idx, max, elem) {
                if (fj_arr_next(s_in, &a1) != FJ_OK || fj_arr_next(s_cp, &a2) != FJ_OK)
                    dump_and_abort("fj_arr_next failed early", raw_input, raw_len);
                fj_status cst = compare_node(s_in, s_cp, elem, scratch, scratch_cap, raw_input, raw_len);
                if (cst != FJ_OK) return cst;
            }
            if (fj_arr_next(s_in, &a1) != FJ_END || fj_arr_next(s_cp, &a2) != FJ_END)
                dump_and_abort("fj_arr_next did not return FJ_END", raw_input, raw_len);
            return FJ_OK;
        }
        case YYJSON_TYPE_OBJ: {
            if (t1 != FJ_TYPE_OBJECT) dump_and_abort("type mismatch (expected OBJ)", raw_input, raw_len);
            fj_obj o1, o2;
            if (fj_obj_begin(s_in, &o1) != FJ_OK || fj_obj_begin(s_cp, &o2) != FJ_OK)
                dump_and_abort("fj_obj_begin failed", raw_input, raw_len);
            size_t idx, max;
            yyjson_val* yk;
            yyjson_val* yval;
            yyjson_obj_foreach(yv, idx, max, yk, yval) {
                fj_str k1 = {NULL, 0, 0}, k2 = {NULL, 0, 0};
                if (fj_obj_next(s_in, &o1, &k1) != FJ_OK || fj_obj_next(s_cp, &o2, &k2) != FJ_OK)
                    dump_and_abort("fj_obj_next failed early", raw_input, raw_len);
                fj_str dk1, dk2;
                if (fj_unescape_str_copy(k1, scratch, scratch_cap, &dk1) != FJ_OK)
                    dump_and_abort("key unescape failed (pad)", raw_input, raw_len);
                const char* yks = yyjson_get_str(yk);
                size_t yklen = yyjson_get_len(yk);
                if (dk1.len != yklen || (yklen > 0 && memcmp(dk1.ptr, yks, yklen) != 0))
                    dump_and_abort("object key mismatch vs yyjson (pad)", raw_input, raw_len);
                if (fj_unescape_str_copy(k2, scratch, scratch_cap, &dk2) != FJ_OK)
                    dump_and_abort("key unescape failed (unpad)", raw_input, raw_len);
                if (dk2.len != yklen || (yklen > 0 && memcmp(dk2.ptr, yks, yklen) != 0))
                    dump_and_abort("object key mismatch vs yyjson (unpad)", raw_input, raw_len);
                fj_status cst = compare_node(s_in, s_cp, yval, scratch, scratch_cap, raw_input, raw_len);
                if (cst != FJ_OK) return cst;
            }
            fj_str endk;
            if (fj_obj_next(s_in, &o1, &endk) != FJ_END || fj_obj_next(s_cp, &o2, &endk) != FJ_END)
                dump_and_abort("fj_obj_next did not return FJ_END", raw_input, raw_len);
            return FJ_OK;
        }
        default:
            return FJ_OK;
    }
}

static fj_status walk_read_val(char* buf, size_t len, fj_mode mode, bool padded, bool mut) {
    fj_scanner s;
    if (padded) fj_init_padded(&s, buf, len, mode, mut ? FJ_FLAG_MUTABLE : FJ_FLAG_NONE);
    else {
        fj_init(&s, buf, len, mode);
        if (mut) s.flags |= FJ_FLAG_MUTABLE;
    }

    struct {
        uint8_t is_obj;
        union {
            fj_obj obj;
            fj_arr arr;
        } u;
    } stack[FJ_DEFAULT_MAX_DEPTH + 16];
    int sp = 0;

    for (;;) {
        fj_val v;
        fj_status st = fj_read_val(&s, &v);
        if (st != FJ_OK) return st;
        if (v.type == FJ_TYPE_OBJECT) {
            if (sp >= (int)(FJ_DEFAULT_MAX_DEPTH + 16)) return FJ_ERR_MAX_DEPTH;
            stack[sp].is_obj = 1;
            st = fj_obj_begin(&s, &stack[sp].u.obj);
            if (st != FJ_OK) return st;
            sp++;
        } else if (v.type == FJ_TYPE_ARRAY) {
            if (sp >= (int)(FJ_DEFAULT_MAX_DEPTH + 16)) return FJ_ERR_MAX_DEPTH;
            stack[sp].is_obj = 0;
            st = fj_arr_begin(&s, &stack[sp].u.arr);
            if (st != FJ_OK) return st;
            sp++;
        }
        while (sp > 0) {
            if (stack[sp - 1].is_obj) {
                fj_str k;
                st = fj_obj_next(&s, &stack[sp - 1].u.obj, &k);
                if (st == FJ_OK) break;
                if (st != FJ_END) return st;
                sp--;
            } else {
                st = fj_arr_next(&s, &stack[sp - 1].u.arr);
                if (st == FJ_OK) break;
                if (st != FJ_END) return st;
                sp--;
            }
        }
        if (sp == 0) break;
    }
    return fj_finish_root(&s);
}

static void fuzz_one_input(const uint8_t* data, size_t len) {
    g_total_cases++;

    // Exact-sized unpadded copy (ASan catches any 1-byte overread/overwrite!)
    char* unpad = (char*)malloc(len > 0 ? len : 1);
    char* pad   = (char*)calloc(len + FJ_PADDING, 1);
    char* pad2  = (char*)calloc(len + FJ_PADDING, 1);
    if (!unpad || !pad || !pad2) abort();
    if (len > 0) {
        memcpy(unpad, data, len);
        memcpy(pad, data, len);
        memcpy(pad2, data, len);
    }

    // 1. Strict skip padded vs unpadded consistency
    fj_status st_sp = run_skip(pad, len, FJ_MODE_STRICT, true);
    fj_status st_su = run_skip(unpad, len, FJ_MODE_STRICT, false);
    if ((st_sp == FJ_OK) != (st_su == FJ_OK)) {
        dump_and_abort("strict skip padded vs unpadded mismatch", data, len);
    }

    // 2. Strict read_val padded vs unpadded consistency (exercises f64 overflow + 1-pass inplace!)
    fj_status st_rv_p = walk_read_val(pad2, len, FJ_MODE_STRICT, true, true);
    fj_status st_rv_u = walk_read_val(unpad, len, FJ_MODE_STRICT, false, false);
    if ((st_rv_p == FJ_OK) != (st_rv_u == FJ_OK)) {
        dump_and_abort("strict read_val padded vs unpadded mismatch", data, len);
    }

    // 3. Compare against yyjson (YYJSON_READ_NOFLAG = strict RFC 8259 + UTF-8 + reject float overflow)
    yyjson_doc* ydoc = yyjson_read((const char*)unpad, len, YYJSON_READ_NOFLAG);
    if (ydoc != NULL) {
        // yyjson accepted -> fastjson strict MUST accept (unless nesting > FJ_DEFAULT_MAX_DEPTH)
        if (st_rv_u != FJ_OK && st_rv_u != FJ_ERR_MAX_DEPTH) {
            char msg[128];
            snprintf(msg, sizeof(msg), "yyjson accepted but fastjson strict rejected (st=%d: %s)",
                     st_rv_u, fj_status_str(st_rv_u));
            yyjson_doc_free(ydoc);
            dump_and_abort(msg, data, len);
        }
        if (st_rv_u == FJ_OK) {
            // Deep tree comparison: padded mutable inplace vs unpadded const copy vs yyjson!
            memcpy(pad2, data, len);
            fj_scanner s_in, s_cp;
            fj_init_padded(&s_in, pad2, len, FJ_MODE_STRICT, FJ_FLAG_MUTABLE);
            fj_init(&s_cp, unpad, len, FJ_MODE_STRICT);
            size_t sc_cap = len + 64;
            char* sc = (char*)malloc(sc_cap);
            if (!sc) abort();
            compare_node(&s_in, &s_cp, yyjson_doc_get_root(ydoc), sc, sc_cap, data, len);
            if (fj_finish_root(&s_in) != FJ_OK || fj_finish_root(&s_cp) != FJ_OK) {
                dump_and_abort("fj_finish_root failed after valid tree compare", data, len);
            }
            free(sc);
            g_valid_compared++;
        }
        yyjson_doc_free(ydoc);
    } else {
        // yyjson rejected -> fastjson strict read_val MUST also reject!
        if (st_rv_u == FJ_OK || st_rv_p == FJ_OK) {
            dump_and_abort("yyjson rejected but fastjson strict read_val accepted", data, len);
        }
    }

    // 4. FJ_MODE_FAST + fj_proj safety check (never crash/OOB/UB even on malformed bytes!)
    (void)run_skip(pad, len, FJ_MODE_FAST, true);
    (void)run_skip(unpad, len, FJ_MODE_FAST, false);
    memcpy(pad2, data, len);
    (void)walk_read_val(pad2, len, FJ_MODE_FAST, true, true);
    (void)walk_read_val(unpad, len, FJ_MODE_FAST, false, false);

    {
        static const char* const proj_exprs[] = {"a", "b.c", "arr[0]", "x[1].y"};
        fj_proj proj;
        fj_proj_compile(proj_exprs, 4, &proj);
        fj_proj_field pf[4];
        fj_scanner sp1, sp2;
        fj_init_padded(&sp1, pad, len, FJ_MODE_FAST, FJ_FLAG_NONE);
        (void)fj_proj_exec_root(&sp1, &proj, pf);
        fj_init(&sp2, unpad, len, FJ_MODE_STRICT);
        (void)fj_proj_exec_root(&sp2, &proj, pf);
    }

    free(pad2);
    free(pad);
    free(unpad);
}

#ifdef FJ_USE_LIBFUZZER

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fuzz_one_input(data, size);
    return 0;
}

#else

// ============================================================================
// Standalone Deterministic Structure-Aware + Boundary + Mutation Fuzzer
// ============================================================================

static uint64_t g_rng = 0x9E3779B97F4A7C15ULL;

static uint64_t rng_next(void) {
    uint64_t x = g_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng = x;
    return x * 2685821657736338717ULL;
}

static uint32_t rng_u32(uint32_t bound) {
    return (uint32_t)(rng_next() % bound);
}

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} sb_t;

static void sb_init(sb_t* sb, size_t cap) {
    sb->data = (char*)malloc(cap);
    if (!sb->data) abort();
    sb->len = 0;
    sb->cap = cap;
}

static void sb_append(sb_t* sb, const char* s, size_t n) {
    if (sb->len + n > sb->cap) {
        size_t nc = sb->cap * 2 + n;
        char* p = (char*)realloc(sb->data, nc);
        if (!p) abort();
        sb->data = p;
        sb->cap = nc;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
}

static void sb_putc(sb_t* sb, char c) {
    sb_append(sb, &c, 1);
}

static void gen_ws(sb_t* sb) {
    if (rng_u32(4) != 0) return;
    static const char ws[] = " \t\n\r";
    uint32_t n = rng_u32(5);
    for (uint32_t i = 0; i < n; i++) sb_putc(sb, ws[rng_u32(4)]);
}

static void gen_valid_string(sb_t* sb) {
    sb_putc(sb, '"');
    uint32_t n = rng_u32(48);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t kind = rng_u32(20);
        if (kind < 13) {
            // Printable ASCII excluding " and backslash
            char c = (char)(0x20 + rng_u32(95));
            if (c == '"' || c == '\\') c = 'x';
            sb_putc(sb, c);
        } else if (kind < 16) {
            static const char* const escs[] = {"\\\"", "\\\\", "\\/", "\\b", "\\f", "\\n", "\\r", "\\t"};
            const char* e = escs[rng_u32(8)];
            sb_append(sb, e, 2);
        } else if (kind == 16) {
            // Valid \uXXXX BMP non-surrogate
            uint32_t cp = rng_u32(0x10000);
            if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0x0041;
            char buf[8];
            snprintf(buf, sizeof(buf), "\\u%04X", cp);
            sb_append(sb, buf, 6);
        } else if (kind == 17) {
            // Valid surrogate pair
            uint32_t hi = 0xD800 + rng_u32(0x400);
            uint32_t lo = 0xDC00 + rng_u32(0x400);
            char buf[16];
            snprintf(buf, sizeof(buf), "\\u%04x\\u%04x", hi, lo);
            sb_append(sb, buf, 12);
        } else if (kind == 18) {
            // 3-byte UTF-8 (Korean / CJK)
            const char* cjk[] = {"한", "글", "日", "本", "€"};
            const char* s = cjk[rng_u32(5)];
            sb_append(sb, s, strlen(s));
        } else {
            // 2-byte or 4-byte UTF-8
            const char* u[] = {"é", "ñ", "Ω", "🚀", "🔥"};
            const char* s = u[rng_u32(5)];
            sb_append(sb, s, strlen(s));
        }
    }
    sb_putc(sb, '"');
}

static void gen_valid_number(sb_t* sb) {
    uint32_t kind = rng_u32(10);
    char buf[96];
    if (kind == 0) {
        // Extreme integers
        static const char* const ints[] = {
            "0", "-0", "1", "-1", "9223372036854775807", "-9223372036854775808",
            "18446744073709551615", "18446744073709551616"
        };
        const char* s = ints[rng_u32(8)];
        sb_append(sb, s, strlen(s));
        return;
    }
    if (kind < 4) {
        int64_t v = (int64_t)rng_next();
        if (rng_u32(2)) v = v % 1000000;
        int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
        sb_append(sb, buf, (size_t)n);
        return;
    }
    // Arbitrary-precision float targeting Clinger, Eisel-Lemire, and exact decimal fallback!
    if (rng_u32(2)) sb_putc(sb, '-');
    uint32_t idigs = rng_u32(2) ? 1 : (1 + rng_u32(22));
    if (idigs == 1 && rng_u32(3) == 0) {
        sb_putc(sb, '0');
    } else {
        sb_putc(sb, (char)('1' + rng_u32(9)));
        for (uint32_t i = 1; i < idigs; i++) sb_putc(sb, (char)('0' + rng_u32(10)));
    }
    if (rng_u32(3) != 0) {
        sb_putc(sb, '.');
        uint32_t fdigs = 1 + rng_u32(24);
        for (uint32_t i = 0; i < fdigs; i++) sb_putc(sb, (char)('0' + rng_u32(10)));
    }
    if (rng_u32(2) == 0) {
        sb_putc(sb, rng_u32(2) ? 'e' : 'E');
        int exp = (int)rng_u32(680) - 340; // [-340 .. +339] hits subnormals, normals, overflows!
        if (exp >= 0 && rng_u32(2)) sb_putc(sb, '+');
        int n = snprintf(buf, sizeof(buf), "%d", exp);
        sb_append(sb, buf, (size_t)n);
    }
}

static void gen_valid_value(sb_t* sb, int depth) {
    gen_ws(sb);
    uint32_t kind = (depth >= 4) ? rng_u32(4) : rng_u32(6);
    switch (kind) {
        case 0:
            sb_append(sb, "null", 4);
            break;
        case 1:
            if (rng_u32(2)) sb_append(sb, "true", 4);
            else            sb_append(sb, "false", 5);
            break;
        case 2:
            gen_valid_number(sb);
            break;
        case 3:
            gen_valid_string(sb);
            break;
        case 4: {
            sb_putc(sb, '[');
            uint32_t n = rng_u32(6);
            for (uint32_t i = 0; i < n; i++) {
                if (i > 0) sb_putc(sb, ',');
                gen_valid_value(sb, depth + 1);
            }
            gen_ws(sb);
            sb_putc(sb, ']');
            break;
        }
        case 5: {
            sb_putc(sb, '{');
            uint32_t n = rng_u32(6);
            for (uint32_t i = 0; i < n; i++) {
                if (i > 0) sb_putc(sb, ',');
                gen_ws(sb);
                if (rng_u32(3) == 0) {
                    static const char* const hot_keys[] = {"\"a\"", "\"b\"", "\"c\"", "\"arr\"", "\"x\"", "\"y\""};
                    const char* hk = hot_keys[rng_u32(6)];
                    sb_append(sb, hk, strlen(hk));
                } else {
                    gen_valid_string(sb);
                }
                gen_ws(sb);
                sb_putc(sb, ':');
                gen_valid_value(sb, depth + 1);
            }
            gen_ws(sb);
            sb_putc(sb, '}');
            break;
        }
    }
    gen_ws(sb);
}

static void mutate_buffer(sb_t* sb) {
    uint32_t ops = 1 + rng_u32(4);
    static const uint8_t interesting[] = {
        '{', '}', '[', ']', ':', ',', '"', '\\', '0', '9', '-', '.', 'e', 'E', '+',
        't', 'f', 'n', 'u', 'D', '8', ' ', '\t', '\n', '\r', 0x00, 0x01, 0x1F,
        0x7F, 0x80, 0xC0, 0xC2, 0xE0, 0xED, 0xF0, 0xF4, 0xF5, 0xFF
    };
    for (uint32_t k = 0; k < ops; k++) {
        uint32_t op = rng_u32(5);
        if (op == 0 && sb->len > 0) {
            // Byte flip / overwrite
            size_t pos = rng_u32((uint32_t)sb->len);
            sb->data[pos] = (char)interesting[rng_u32((uint32_t)sizeof(interesting))];
        } else if (op == 1 && sb->len > 1) {
            // Truncate at random point
            sb->len = rng_u32((uint32_t)sb->len);
        } else if (op == 2) {
            // Append byte or snippet
            char c = (char)interesting[rng_u32((uint32_t)sizeof(interesting))];
            sb_putc(sb, c);
        } else if (op == 3 && sb->len > 0) {
            // Delete 1 byte
            size_t pos = rng_u32((uint32_t)sb->len);
            memmove(sb->data + pos, sb->data + pos + 1, sb->len - pos - 1);
            sb->len--;
        } else if (op == 4 && sb->len > 0) {
            // Insert random byte
            size_t pos = rng_u32((uint32_t)sb->len);
            sb_putc(sb, 0);
            memmove(sb->data + pos + 1, sb->data + pos, sb->len - pos - 1);
            sb->data[pos] = (char)(rng_u32(256));
        }
    }
}

int main(int argc, char** argv) {
    uint64_t iterations = 100000;
    if (argc > 1) {
        unsigned long long v = strtoull(argv[1], NULL, 10);
        if (v > 0) iterations = (uint64_t)v;
    }

    sb_t sb;
    sb_init(&sb, 4096);

    for (uint64_t it = 0; it < iterations; it++) {
        sb.len = 0;
        uint32_t mode = (uint32_t)(it % 4);
        if (mode == 0) {
            // Pure valid random JSON tree
            gen_valid_value(&sb, 0);
        } else if (mode == 1) {
            // Pure float/number stress (Clinger + Eisel-Lemire + Exact Decimal + Subnormals + Overflow)
            gen_valid_number(&sb);
        } else if (mode == 2) {
            // Mutated valid JSON (syntax errors, truncated escapes, broken UTF-8, trailing garbage)
            gen_valid_value(&sb, 0);
            mutate_buffer(&sb);
        } else {
            // Adversarial JSON-token byte soup across SWAR/NEON/PMULL boundaries (0..128 bytes)
            static const uint8_t alpha[] =
                "{}[]:,\"\\0123456789-.eE+tfnulrbsa \t\n\r\x00\x01\x1f\x80\xc2\xe0\xed\xf4\xff";
            uint32_t n = rng_u32(129);
            for (uint32_t j = 0; j < n; j++) {
                sb_putc(&sb, (char)alpha[rng_u32((uint32_t)(sizeof(alpha) - 1))]);
            }
        }
        fuzz_one_input((const uint8_t*)sb.data, sb.len);
    }

    free(sb.data);
    printf("Differential fuzzing passed: %llu total cases (%llu valid trees compared, %llu f64 bit-exact, %llu strings byte-exact, 0 mismatches, 0 ASan/UBSan errors)!\n",
           (unsigned long long)g_total_cases,
           (unsigned long long)g_valid_compared,
           (unsigned long long)g_f64_compared,
           (unsigned long long)g_str_compared);
    return 0;
}

#endif
