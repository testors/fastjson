#include "fastjson.h"
#include "fastjson_path.h"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_tests_run = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static char* make_padded_copy(const char* src, size_t len) {
    char* buf = (char*)malloc(len + FJ_PADDING);
    CHECK(buf != NULL);
    memcpy(buf, src, len);
    memset(buf + len, 0, FJ_PADDING);
    return buf;
}

static void test_scalars_and_modes(fj_mode mode, int padded) {
    const char* json = " { \"n\": null, \"t\": true, \"f\": false, "
                       "\"i\": -42, \"u\": 18446744073709551615, "
                       "\"imin\": -9223372036854775808, \"imax\": 9223372036854775807, "
                       "\"d1\": -122.419415, \"d2\": 0.000123, \"d3\": 1.5e10, \"d4\": 1.2345678901234567 } ";
    size_t len = strlen(json);
    char* buf = padded ? make_padded_copy(json, len) : (char*)malloc(len);
    if (!padded) memcpy(buf, json, len);

    fj_scanner s;
    if (padded) fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);
    else        fj_init(&s, buf, len, mode);

    fj_obj obj;
    CHECK(fj_obj_begin(&s, &obj) == FJ_OK);
    fj_str k;
    int seen = 0;
    while (fj_obj_next(&s, &obj, &k) == FJ_OK) {
        seen++;
        if (fj_str_eq_lit(k, "n")) {
            CHECK(fj_get_null(&s) == FJ_OK);
        } else if (fj_str_eq_lit(k, "t")) {
            bool b = false;
            CHECK(fj_get_bool(&s, &b) == FJ_OK && b == true);
        } else if (fj_str_eq_lit(k, "f")) {
            bool b = true;
            CHECK(fj_get_bool(&s, &b) == FJ_OK && b == false);
        } else if (fj_str_eq_lit(k, "i")) {
            int64_t v = 0;
            CHECK(fj_get_i64(&s, &v) == FJ_OK && v == -42);
        } else if (fj_str_eq_lit(k, "u")) {
            uint64_t v = 0;
            CHECK(fj_get_u64(&s, &v) == FJ_OK && v == UINT64_MAX);
        } else if (fj_str_eq_lit(k, "imin")) {
            int64_t v = 0;
            CHECK(fj_get_i64(&s, &v) == FJ_OK && v == INT64_MIN);
        } else if (fj_str_eq_lit(k, "imax")) {
            int64_t v = 0;
            CHECK(fj_get_i64(&s, &v) == FJ_OK && v == INT64_MAX);
        } else if (fj_str_eq_lit(k, "d1")) {
            double v = 0;
            CHECK(fj_get_f64(&s, &v) == FJ_OK && fabs(v - (-122.419415)) < 1e-12);
        } else if (fj_str_eq_lit(k, "d2")) {
            double v = 0;
            CHECK(fj_get_f64(&s, &v) == FJ_OK && fabs(v - 0.000123) < 1e-15);
        } else if (fj_str_eq_lit(k, "d3")) {
            double v = 0;
            CHECK(fj_get_f64(&s, &v) == FJ_OK && fabs(v - 1.5e10) < 1e-3);
        } else if (fj_str_eq_lit(k, "d4")) {
            double v = 0;
            CHECK(fj_get_f64(&s, &v) == FJ_OK && fabs(v - 1.2345678901234567) < 1e-15);
        } else {
            CHECK(0 && "unexpected key");
        }
    }
    CHECK(seen == 11);
    CHECK(fj_finish_root(&s) == FJ_OK);
    free(buf);
    g_tests_run++;
}

static void test_strings_inplace_vs_copy(fj_mode mode) {
    const char* json = "{\"clean\":\"hello_world_0123456789_abcdef\","
                       "\"utf8\":\"한글과🚀UTF8\","
                       "\"esc\":\"a\\\"b\\\\c\\/d\\be\\ff\\ng\\rh\\ti \\u0041\\uD55C\\uD83D\\uDE80\"}";
    const char* exp_clean = "hello_world_0123456789_abcdef";
    const char* exp_utf8  = "한글과🚀UTF8";
    const char* exp_esc   = "a\"b\\c/d\be\ff\ng\rh\ti A한🚀";

    size_t len = strlen(json);
    char* mut_buf = make_padded_copy(json, len);
    char* ro_buf  = make_padded_copy(json, len);

    fj_scanner sm, sr;
    fj_init_padded(&sm, mut_buf, len, mode, FJ_FLAG_MUTABLE);
    fj_init_padded(&sr, ro_buf, len, mode, FJ_FLAG_NONE);

    fj_obj om, or_;
    CHECK(fj_obj_begin(&sm, &om) == FJ_OK);
    CHECK(fj_obj_begin(&sr, &or_) == FJ_OK);

    char scratch[256];
    fj_str km, kr;
    while (fj_obj_next(&sm, &om, &km) == FJ_OK) {
        CHECK(fj_obj_next(&sr, &or_, &kr) == FJ_OK);
        fj_str vm, vr;
        CHECK(fj_get_str_inplace(&sm, &vm) == FJ_OK);
        CHECK(fj_get_str_copy(&sr, scratch, sizeof(scratch), &vr) == FJ_OK);

        CHECK(vm.len == vr.len && memcmp(vm.ptr, vr.ptr, vm.len) == 0);
        if (fj_str_eq_lit(km, "clean")) {
            CHECK(vm.ptr >= mut_buf && vm.ptr < mut_buf + len);
            CHECK(vr.ptr >= ro_buf && vr.ptr < ro_buf + len); // Zero-copy even in copy API!
            CHECK(fj_str_eq(vm, exp_clean, strlen(exp_clean)));
        } else if (fj_str_eq_lit(km, "utf8")) {
            CHECK(vr.ptr >= ro_buf && vr.ptr < ro_buf + len);
            CHECK(fj_str_eq(vm, exp_utf8, strlen(exp_utf8)));
        } else if (fj_str_eq_lit(km, "esc")) {
            CHECK(vm.ptr >= mut_buf && vm.ptr < mut_buf + len); // In-place
            CHECK(vr.ptr == scratch);
            CHECK(fj_str_eq(vm, exp_esc, strlen(exp_esc)));
        }
    }
    CHECK(fj_obj_next(&sr, &or_, &kr) == FJ_END);
    free(mut_buf);
    free(ro_buf);
    g_tests_run++;
}

static void test_skip_and_early_exit(fj_mode mode) {
    const char* json = "{\"items\":["
                       "{\"skip1\":{\"a\":[1,2,\"x}\\\"y]\",{\"z\":true}],\"b\":null},\"keep\":10,\"tail\":[9,8,7]},"
                       "{\"keep\":20,\"tail\":{\"nested\":{\"deep\":[1,2,3]}}},"
                       "{\"empty_obj\":{},\"empty_arr\":[],\"keep\":30}"
                       "]}";
    size_t len = strlen(json);
    char* buf = make_padded_copy(json, len);

    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_NONE);

    fj_obj root;
    CHECK(fj_obj_begin(&s, &root) == FJ_OK);
    fj_str k;
    CHECK(fj_obj_next(&s, &root, &k) == FJ_OK && fj_str_eq_lit(k, "items"));

    fj_arr arr;
    CHECK(fj_arr_begin(&s, &arr) == FJ_OK);
    int64_t sum = 0;
    while (fj_arr_next(&s, &arr) == FJ_OK) {
        fj_obj item;
        CHECK(fj_obj_begin(&s, &item) == FJ_OK);
        fj_str ik;
        while (fj_obj_next(&s, &item, &ik) == FJ_OK) {
            if (fj_str_eq_lit(ik, "keep")) {
                int64_t v = 0;
                CHECK(fj_get_i64(&s, &v) == FJ_OK);
                sum += v;
                CHECK(fj_obj_skip_rest(&s, &item) == FJ_OK);
                break;
            }
            // Deliberately do NOT call fj_skip_value: rely on VALUE_PENDING auto-skip!
        }
    }
    CHECK(sum == 60);
    CHECK(fj_obj_next(&s, &root, &k) == FJ_END);
    CHECK(fj_finish_root(&s) == FJ_OK);
    free(buf);
    g_tests_run++;
}

static void test_strict_rejections(void) {
    const char* invalid_docs[] = {
        "",
        "   ",
        "{",
        "[",
        "[1,]",
        "{\"a\":1,}",
        "{\"a\":01}",
        "{\"a\":-01}",
        "{\"a\":1.}",
        "{\"a\":1e}",
        "{\"a\":1e+}",
        "{\"a\":+1}",
        "{\"a\":.5}",
        "{\"a\":tru}",
        "{\"a\":trux}",
        "{\"a\":fals}",
        "{\"a\":nul}",
        "{\"a\":\"unterminated}",
        "{\"a\":\"bad\\qescape\"}",
        "{\"a\":\"bad\\u123\"}",
        "{\"a\":\"lone_hi\\uD800\"}",
        "{\"a\":\"lone_lo\\uDC00\"}",
        "{\"a\":\"bad_pair\\uD800\\u0041\"}",
        "{\"a\":\"ctrl\x01char\"}",
        "{\"a\":\"raw\nnewline\"}",
        "{\"a\":1} trailing",
        "[1, 2, 3]]",
        "{\"a\" 1}",
        "{1:2}",
        "{\"a\":1 \"b\":2}",
        "{\"a\":123abc}",
        "{\x01\"a\":1}",
        "[\"a\"\x01]",
        "{\"a\":\x01 1}",
    };

    for (size_t i = 0; i < sizeof(invalid_docs) / sizeof(invalid_docs[0]); i++) {
        const char* doc = invalid_docs[i];
        size_t len = strlen(doc);
        char* buf = make_padded_copy(doc, len);

        fj_scanner s;
        fj_init_padded(&s, buf, len, FJ_MODE_STRICT, FJ_FLAG_NONE);
        fj_status st = fj_skip_value(&s);
        if (st == FJ_OK) {
            st = fj_finish_root(&s);
        }
        if (st == FJ_OK) {
            fprintf(stderr, "FAIL: strict mode accepted invalid JSON: %s\n", doc);
            exit(1);
        }
        free(buf);
    }

    // Invalid UTF-8 sequences
    const char* bad_utf8[] = {
        "\"\xC0\xAF\"",         // overlong 2-byte
        "\"\xE0\x80\xAF\"",     // overlong 3-byte
        "\"\xED\xA0\x80\"",     // UTF-16 surrogate in UTF-8
        "\"\xF4\x90\x80\x80\"", // > U+10FFFF
        "\"\xE2\x82\"",         // truncated 3-byte
        "\"\x80\"",             // lone continuation byte
    };
    for (size_t i = 0; i < sizeof(bad_utf8) / sizeof(bad_utf8[0]); i++) {
        const char* doc = bad_utf8[i];
        size_t len = strlen(doc);
        fj_scanner s;
        fj_init(&s, doc, len, FJ_MODE_STRICT);
        fj_str out;
        CHECK(fj_get_raw_str(&s, &out) == FJ_ERR_INVALID_UTF8);
    }

    // Max depth enforcement
    const char* deep = "[[[[[[[[[[]]]]]]]]]]";
    fj_scanner ds;
    fj_init(&ds, deep, strlen(deep), FJ_MODE_STRICT);
    fj_set_max_depth(&ds, 8);
    CHECK(fj_skip_value(&ds) == FJ_ERR_MAX_DEPTH);

    // Integer overflow checks
    const char* ov_i64 = "9223372036854775808";
    fj_scanner os;
    fj_init(&os, ov_i64, strlen(ov_i64), FJ_MODE_STRICT);
    int64_t iv = 0;
    CHECK(fj_get_i64(&os, &iv) == FJ_ERR_NUMBER_OVERFLOW);

    const char* ov_u64 = "18446744073709551616";
    fj_init(&os, ov_u64, strlen(ov_u64), FJ_MODE_STRICT);
    uint64_t uv = 0;
    CHECK(fj_get_u64(&os, &uv) == FJ_ERR_NUMBER_OVERFLOW);

    const char* ov_f64 = "1e309";
    fj_init(&os, ov_f64, strlen(ov_f64), FJ_MODE_STRICT);
    double dv = 0;
    CHECK(fj_get_f64(&os, &dv) == FJ_ERR_NUMBER_OVERFLOW);

    g_tests_run++;
}

static void test_padding_boundaries(void) {
    // Sweep string lengths 0..80 on exact malloc'd (unpadded) buffers to catch OOB reads under ASan
    for (size_t n = 0; n <= 80; n++) {
        size_t total = n + 2;
        char* exact = (char*)malloc(total);
        CHECK(exact != NULL);
        exact[0] = '"';
        for (size_t i = 0; i < n; i++) exact[1 + i] = (char)('a' + (i % 26));
        exact[1 + n] = '"';

        for (int m = 0; m < 2; m++) {
            fj_scanner s;
            fj_init(&s, exact, total, (fj_mode)m);
            fj_str out;
            CHECK(fj_get_raw_str(&s, &out) == FJ_OK);
            CHECK(out.len == n);
            CHECK(fj_finish_root(&s) == FJ_OK);
        }
        free(exact);
    }
    g_tests_run++;
}

static void test_layer2_path(fj_mode mode) {
    const char* json = "{\"a.b\":[{\"x\":1},{\"nested\":{\"target\":\"found_it\",\"score\":777}}],"
                       "\"esc\\nkey\":{\"val\":99}}";
    size_t len = strlen(json);
    char* buf = make_padded_copy(json, len);

    // 1. Bracket-quoted key + index + dot keys
    fj_path p1;
    CHECK(fj_path_compile("[\"a.b\"][1].nested.target", &p1) == FJ_OK);
    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_NONE);
    CHECK(fj_find_compiled(&s, &p1) == FJ_OK);
    fj_str out;
    CHECK(fj_get_raw_str(&s, &out) == FJ_OK && fj_str_eq_lit(out, "found_it"));

    // 2. JSON Pointer
    fj_path p2;
    const char* ptr = "/a.b/1/nested/score";
    CHECK(fj_path_compile_pointer(ptr, strlen(ptr), &p2) == FJ_OK);
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_NONE);
    CHECK(fj_find_compiled(&s, &p2) == FJ_OK);
    int64_t score = 0;
    CHECK(fj_get_i64(&s, &score) == FJ_OK && score == 777);

    // 3. Escaped key lookup
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_NONE);
    CHECK(fj_find_path(&s, "esc\nkey.val") == FJ_OK);
    int64_t v = 0;
    CHECK(fj_get_i64(&s, &v) == FJ_OK && v == 99);

    // 4. Not found
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_NONE);
    CHECK(fj_find_path(&s, "[\"a.b\"][5].nested") == FJ_ERR_NOT_FOUND);

    free(buf);
    g_tests_run++;
}

static void test_pmull_skip_boundaries(void) {
    // Adversarial tests for 64-byte NEON/PMULL branchless container skipper:
    // place escaped quotes, double backslashes, and brackets right across byte 63/64 boundaries!
    for (int pad = 0; pad <= 72; pad++) {
        char json[512];
        int n = 0;
        n += snprintf(json + n, sizeof(json) - (size_t)n, "{\"skip\":{\"p\":\"");
        for (int i = 0; i < pad; i++) json[n++] = 'a';
        // Mix of \", \\", \\\", and fake closing braces inside strings across the 64B boundary
        n += snprintf(json + n, sizeof(json) - (size_t)n,
                      "\\\"}}}[[[\\\\\",\"k2\":\"\\\\\\\\\\\"}}}}\",\"deep\":{\"x\":[1,2,3]}},\"after\":%d}",
                      1000 + pad);

        char* buf = make_padded_copy(json, (size_t)n);
        for (int m = 0; m < 2; m++) {
            fj_scanner s;
            fj_init_padded(&s, buf, (size_t)n, (fj_mode)m, FJ_FLAG_NONE);
            fj_obj root;
            CHECK(fj_obj_begin(&s, &root) == FJ_OK);
            fj_str k;
            CHECK(fj_obj_next(&s, &root, &k) == FJ_OK && fj_str_eq_lit(k, "skip"));
            CHECK(fj_skip_value(&s) == FJ_OK);
            CHECK(fj_obj_next(&s, &root, &k) == FJ_OK && fj_str_eq_lit(k, "after"));
            int64_t val = 0;
            CHECK(fj_get_i64(&s, &val) == FJ_OK && val == 1000 + pad);
            CHECK(fj_obj_next(&s, &root, &k) == FJ_END);
            CHECK(fj_finish_root(&s) == FJ_OK);
        }
        free(buf);
    }
    g_tests_run++;
}

static void test_unified_number_and_long_utf8(fj_mode mode) {
    const char* json = "[0,-0,42,-9223372036854775808,18446744073709551615,-122.419415,1.5e10,"
                       "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
                       "\"가나다라마바사아자차카타파하日本語テスト🚀🔥⚡\"]";
    size_t len = strlen(json);
    char* buf = make_padded_copy(json, len);

    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);
    fj_arr arr;
    CHECK(fj_arr_begin(&s, &arr) == FJ_OK);

    fj_num n;
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_number(&s, &n) == FJ_OK && n.kind == FJ_NUM_I64 && n.u.i64 == 0);
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_number(&s, &n) == FJ_OK && n.kind == FJ_NUM_I64 && n.u.i64 == 0);
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_number(&s, &n) == FJ_OK && n.kind == FJ_NUM_I64 && n.u.i64 == 42);
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_number(&s, &n) == FJ_OK && n.kind == FJ_NUM_I64 && n.u.i64 == INT64_MIN);
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_number(&s, &n) == FJ_OK && n.kind == FJ_NUM_U64 && n.u.u64 == UINT64_MAX);
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_number(&s, &n) == FJ_OK && n.kind == FJ_NUM_F64 && fabs(n.u.f64 - (-122.419415)) < 1e-12);
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_number(&s, &n) == FJ_OK && n.kind == FJ_NUM_F64 && fabs(n.u.f64 - 1.5e10) < 1e-3);

    fj_str s1, s2;
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_str_inplace(&s, &s1) == FJ_OK && s1.len == 72);
    CHECK(fj_arr_next(&s, &arr) == FJ_OK && fj_get_str_inplace(&s, &s2) == FJ_OK && s2.len > 40);
    CHECK(fj_arr_next(&s, &arr) == FJ_END);
    CHECK(fj_finish_root(&s) == FJ_OK);
    free(buf);
    g_tests_run++;
}

static void test_read_val_api(fj_mode mode) {
    const char* json = "{\"s\":\"hello\",\"esc\":\"a\\nb\",\"i\":-7,\"f\":3.25,\"b\":true,\"n\":null,\"a\":[1]}";
    size_t len = strlen(json);
    char* buf = make_padded_copy(json, len);

    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);

    fj_val v;
    CHECK(fj_read_val(&s, &v) == FJ_OK && v.type == FJ_TYPE_OBJECT);
    fj_obj obj;
    CHECK(fj_obj_begin(&s, &obj) == FJ_OK);
    fj_str k;
    int seen = 0;
    while (fj_obj_next(&s, &obj, &k) == FJ_OK) {
        CHECK(fj_read_val(&s, &v) == FJ_OK);
        seen++;
        if (fj_str_eq_lit(k, "s")) {
            CHECK(v.type == FJ_TYPE_STRING && fj_str_eq_lit(v.u.str, "hello"));
        } else if (fj_str_eq_lit(k, "esc")) {
            CHECK(v.type == FJ_TYPE_STRING && fj_str_eq_lit(v.u.str, "a\nb"));
        } else if (fj_str_eq_lit(k, "i")) {
            CHECK(v.type == FJ_TYPE_NUMBER && v.u.num.kind == FJ_NUM_I64 && v.u.num.u.i64 == -7);
        } else if (fj_str_eq_lit(k, "f")) {
            CHECK(v.type == FJ_TYPE_NUMBER && v.u.num.kind == FJ_NUM_F64 && fabs(v.u.num.u.f64 - 3.25) < 1e-12);
        } else if (fj_str_eq_lit(k, "b")) {
            CHECK(v.type == FJ_TYPE_BOOL && v.u.b == true);
        } else if (fj_str_eq_lit(k, "n")) {
            CHECK(v.type == FJ_TYPE_NULL);
        } else if (fj_str_eq_lit(k, "a")) {
            CHECK(v.type == FJ_TYPE_ARRAY);
            fj_arr arr;
            CHECK(fj_arr_begin(&s, &arr) == FJ_OK);
            CHECK(fj_arr_next(&s, &arr) == FJ_OK);
            CHECK(fj_read_val(&s, &v) == FJ_OK && v.type == FJ_TYPE_NUMBER && v.u.num.u.i64 == 1);
            CHECK(fj_arr_next(&s, &arr) == FJ_END);
        }
    }
    CHECK(seen == 7);
    CHECK(fj_finish_root(&s) == FJ_OK);
    free(buf);
    g_tests_run++;
}

int main(void) {
    test_scalars_and_modes(FJ_MODE_FAST, 1);
    test_scalars_and_modes(FJ_MODE_FAST, 0);
    test_scalars_and_modes(FJ_MODE_STRICT, 1);
    test_scalars_and_modes(FJ_MODE_STRICT, 0);
    test_strings_inplace_vs_copy(FJ_MODE_FAST);
    test_strings_inplace_vs_copy(FJ_MODE_STRICT);
    test_skip_and_early_exit(FJ_MODE_FAST);
    test_skip_and_early_exit(FJ_MODE_STRICT);
    test_strict_rejections();
    test_padding_boundaries();
    test_pmull_skip_boundaries();
    test_unified_number_and_long_utf8(FJ_MODE_FAST);
    test_unified_number_and_long_utf8(FJ_MODE_STRICT);
    test_read_val_api(FJ_MODE_FAST);
    test_read_val_api(FJ_MODE_STRICT);
    test_layer2_path(FJ_MODE_FAST);
    test_layer2_path(FJ_MODE_STRICT);

    printf("All %d fastjson unit test groups passed!\n", g_tests_run);
    return 0;
}
