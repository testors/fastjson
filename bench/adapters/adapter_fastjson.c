#ifdef BENCH_HAS_FASTJSON

#include "../bench_common.h"
#include "fastjson.h"
#include "fastjson_path.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    fj_mode mode;
} FastjsonState;

static void* fj_create_fast(void) {
    FastjsonState* st = (FastjsonState*)malloc(sizeof(FastjsonState));
    if (st) st->mode = FJ_MODE_FAST;
    return st;
}

static void* fj_create_strict(void) {
    FastjsonState* st = (FastjsonState*)malloc(sizeof(FastjsonState));
    if (st) st->mode = FJ_MODE_STRICT;
    return st;
}

static void fj_destroy(void* state) {
    free(state);
}

static BenchResult fj_w1_full_parse(fj_mode mode, char* buf, size_t len) {
    BenchResult res = {0, 0, 0.0, 0};
    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);

    struct {
        uint8_t is_obj;
        union {
            fj_obj obj;
            fj_arr arr;
        } u;
    } stack[FJ_DEFAULT_MAX_DEPTH];
    int sp = 0;

    uint64_t count = 0;
    for (;;) {
        fj_val v;
        if (fj_read_val(&s, &v) != FJ_OK) return res;
        count++;

        if (v.type == FJ_TYPE_OBJECT) {
            if (sp >= FJ_DEFAULT_MAX_DEPTH) return res;
            stack[sp].is_obj = 1;
            if (fj_obj_begin(&s, &stack[sp].u.obj) != FJ_OK) return res;
            sp++;
        } else if (v.type == FJ_TYPE_ARRAY) {
            if (sp >= FJ_DEFAULT_MAX_DEPTH) return res;
            stack[sp].is_obj = 0;
            if (fj_arr_begin(&s, &stack[sp].u.arr) != FJ_OK) return res;
            sp++;
        }

        // Advance to next sibling value (popping finished containers)
        while (sp > 0) {
            if (stack[sp - 1].is_obj) {
                fj_str k;
                fj_status st = fj_obj_next(&s, &stack[sp - 1].u.obj, &k);
                if (st == FJ_OK) break;
                if (st != FJ_END) return res;
                sp--;
            } else {
                fj_status st = fj_arr_next(&s, &stack[sp - 1].u.arr);
                if (st == FJ_OK) break;
                if (st != FJ_END) return res;
                sp--;
            }
        }
        if (sp == 0) break;
    }

    if (mode == FJ_MODE_STRICT && fj_finish_root(&s) != FJ_OK) return res;

    res.count = count;
    res.hash = bench_hash_u64(bench_hash_init(), count);
    res.ok = 1;
    return res;
}

static BenchResult fj_w2_selective_extract(fj_mode mode, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);

    if (fj_find_path(&s, "events") != FJ_OK) return res;

    fj_arr events;
    if (fj_arr_begin(&s, &events) != FJ_OK) return res;

    fj_status ast;
    while ((ast = fj_arr_next(&s, &events)) == FJ_OK) {
        fj_obj ev;
        if (fj_obj_begin(&s, &ev) != FJ_OK) return res;

        int64_t id = 0;
        double latency = 0.0;
        fj_str tier = {NULL, 0, 0};
        int found_mask = 0;
        fj_str k;
        fj_status st;

        while ((st = fj_obj_next(&s, &ev, &k)) == FJ_OK) {
            if (fj_str_eq_lit(k, "id")) {
                if (fj_get_i64(&s, &id) != FJ_OK) return res;
                found_mask |= 1;
            } else if (fj_str_eq_lit(k, "user")) {
                fj_obj uobj;
                if (fj_obj_begin(&s, &uobj) != FJ_OK) return res;
                fj_str uk;
                fj_status ust;
                while ((ust = fj_obj_next(&s, &uobj, &uk)) == FJ_OK) {
                    if (fj_str_eq_lit(uk, "tier")) {
                        if (fj_get_str_inplace(&s, &tier) != FJ_OK) return res;
                        found_mask |= 2;
                        if (fj_obj_skip_rest(&s, &uobj) != FJ_OK) return res;
                        break;
                    }
                }
                if (ust != FJ_OK && ust != FJ_END) return res;
            } else if (fj_str_eq_lit(k, "metrics")) {
                fj_obj mobj;
                if (fj_obj_begin(&s, &mobj) != FJ_OK) return res;
                fj_str mk;
                fj_status mst;
                while ((mst = fj_obj_next(&s, &mobj, &mk)) == FJ_OK) {
                    if (fj_str_eq_lit(mk, "latency_ms")) {
                        if (fj_get_f64(&s, &latency) != FJ_OK) return res;
                        found_mask |= 4;
                        if (fj_obj_skip_rest(&s, &mobj) != FJ_OK) return res;
                        break;
                    }
                }
                if (mst != FJ_OK && mst != FJ_END) return res;
            }
            if (found_mask == 7) {
                if (fj_obj_skip_rest(&s, &ev) != FJ_OK) return res;
                break;
            }
        }
        if (st != FJ_OK && st != FJ_END) return res;
        if (found_mask != 7) return res;

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_bytes(res.hash, tier.ptr, tier.len);
        res.fsum += latency;
    }
    if (ast != FJ_END) return res;

    res.ok = 1;
    return res;
}

static BenchResult fj_w3_path_lookup(fj_mode mode, char* buf, size_t len, const BenchContext* ctx) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);

    fj_path path;
    if (fj_path_compile_pointer(ctx->deep_target_pointer, ctx->deep_target_pointer_len, &path) != FJ_OK) {
        return res;
    }
    if (fj_find_compiled(&s, &path) != FJ_OK) return res;

    fj_obj target;
    if (fj_obj_begin(&s, &target) != FJ_OK) return res;

    int64_t score = 0;
    fj_str secret = {NULL, 0, 0};
    int found_mask = 0;
    fj_str k;
    fj_status st;

    while ((st = fj_obj_next(&s, &target, &k)) == FJ_OK) {
        if (fj_str_eq_lit(k, "secret_code")) {
            if (fj_get_str_inplace(&s, &secret) != FJ_OK) return res;
            found_mask |= 1;
        } else if (fj_str_eq_lit(k, "score")) {
            if (fj_get_i64(&s, &score) != FJ_OK) return res;
            found_mask |= 2;
        }
        if (found_mask == 3) break; // Early exit: do not even touch remaining buckets!
    }
    if (found_mask != 3) return res;

    res.count = 1;
    res.hash = bench_hash_i64(res.hash, score);
    res.hash = bench_hash_bytes(res.hash, secret.ptr, secret.len);
    res.ok = 1;
    return res;
}

static BenchResult fj_w4a_numbers_skip(fj_mode mode, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);

    if (fj_find_path(&s, "features") != FJ_OK) return res;
    fj_arr features;
    if (fj_arr_begin(&s, &features) != FJ_OK) return res;

    fj_status ast;
    while ((ast = fj_arr_next(&s, &features)) == FJ_OK) {
        fj_obj feat;
        if (fj_obj_begin(&s, &feat) != FJ_OK) return res;

        int64_t id = 0, code = 0;
        int found_mask = 0;
        fj_str k;
        fj_status st;

        while ((st = fj_obj_next(&s, &feat, &k)) == FJ_OK) {
            if (fj_str_eq_lit(k, "id")) {
                if (fj_get_i64(&s, &id) != FJ_OK) return res;
                found_mask |= 1;
            } else if (fj_str_eq_lit(k, "properties")) {
                fj_obj props;
                if (fj_obj_begin(&s, &props) != FJ_OK) return res;
                fj_str pk;
                fj_status pst;
                while ((pst = fj_obj_next(&s, &props, &pk)) == FJ_OK) {
                    if (fj_str_eq_lit(pk, "code")) {
                        if (fj_get_i64(&s, &code) != FJ_OK) return res;
                        found_mask |= 2;
                        if (fj_obj_skip_rest(&s, &props) != FJ_OK) return res;
                        break;
                    }
                }
                if (pst != FJ_OK && pst != FJ_END) return res;
            }
            if (found_mask == 3) {
                if (fj_obj_skip_rest(&s, &feat) != FJ_OK) return res;
                break;
            }
        }
        if (st != FJ_OK && st != FJ_END) return res;
        if (found_mask != 3) return res;

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_i64(res.hash, code);
    }
    if (ast != FJ_END) return res;

    res.ok = 1;
    return res;
}

static BenchResult fj_w4b_numbers_sum(fj_mode mode, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);

    if (fj_find_path(&s, "features") != FJ_OK) return res;
    fj_arr features;
    if (fj_arr_begin(&s, &features) != FJ_OK) return res;

    double sum = 0.0;
    uint64_t pairs = 0;
    fj_status fast;
    while ((fast = fj_arr_next(&s, &features)) == FJ_OK) {
        fj_obj feat;
        if (fj_obj_begin(&s, &feat) != FJ_OK) return res;
        fj_str k;
        fj_status st;
        while ((st = fj_obj_next(&s, &feat, &k)) == FJ_OK) {
            if (fj_str_eq_lit(k, "geometry")) {
                fj_obj geom;
                if (fj_obj_begin(&s, &geom) != FJ_OK) return res;
                fj_str gk;
                fj_status gst;
                while ((gst = fj_obj_next(&s, &geom, &gk)) == FJ_OK) {
                    if (fj_str_eq_lit(gk, "coordinates")) {
                        fj_arr rings;
                        if (fj_arr_begin(&s, &rings) != FJ_OK) return res;
                        fj_status rst;
                        while ((rst = fj_arr_next(&s, &rings)) == FJ_OK) {
                            fj_arr ring;
                            if (fj_arr_begin(&s, &ring) != FJ_OK) return res;
                            fj_status pst;
                            while ((pst = fj_arr_next(&s, &ring)) == FJ_OK) {
                                fj_arr pt;
                                if (fj_arr_begin(&s, &pt) != FJ_OK) return res;
                                double lon = 0.0, lat = 0.0;
                                if (fj_arr_next(&s, &pt) != FJ_OK || fj_get_f64(&s, &lon) != FJ_OK) return res;
                                if (fj_arr_next(&s, &pt) != FJ_OK || fj_get_f64(&s, &lat) != FJ_OK) return res;
                                if (fj_arr_next(&s, &pt) != FJ_END) return res;
                                sum += lon + lat;
                                pairs++;
                            }
                            if (pst != FJ_END) return res;
                        }
                        if (rst != FJ_END) return res;
                        if (fj_obj_skip_rest(&s, &geom) != FJ_OK) return res;
                        break;
                    }
                }
                if (gst != FJ_OK && gst != FJ_END) return res;
                if (fj_obj_skip_rest(&s, &feat) != FJ_OK) return res;
                break;
            }
        }
        if (st != FJ_OK && st != FJ_END) return res;
    }
    if (fast != FJ_END) return res;

    res.count = pairs;
    res.hash = bench_hash_u64(res.hash, pairs);
    res.fsum = sum;
    res.ok = 1;
    return res;
}

static BenchResult fj_w5_strings_decode(fj_mode mode, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    fj_scanner s;
    fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);

    if (fj_find_path(&s, "records") != FJ_OK) return res;
    fj_arr records;
    if (fj_arr_begin(&s, &records) != FJ_OK) return res;

    fj_status ast;
    while ((ast = fj_arr_next(&s, &records)) == FJ_OK) {
        fj_obj rec;
        if (fj_obj_begin(&s, &rec) != FJ_OK) return res;

        fj_str clean_sv = {NULL, 0, 0}, utf8_sv = {NULL, 0, 0}, esc_sv = {NULL, 0, 0};
        int found_mask = 0;
        fj_str k;
        fj_status st;
        while ((st = fj_obj_next(&s, &rec, &k)) == FJ_OK) {
            if (fj_str_eq_lit(k, "clean")) {
                if (fj_get_str_inplace(&s, &clean_sv) != FJ_OK) return res;
                found_mask |= 1;
            } else if (fj_str_eq_lit(k, "utf8")) {
                if (fj_get_str_inplace(&s, &utf8_sv) != FJ_OK) return res;
                found_mask |= 2;
            } else if (fj_str_eq_lit(k, "escaped")) {
                if (fj_get_str_inplace(&s, &esc_sv) != FJ_OK) return res;
                found_mask |= 4;
            }
            if (found_mask == 7) {
                if (fj_obj_skip_rest(&s, &rec) != FJ_OK) return res;
                break;
            }
        }
        if (st != FJ_OK && st != FJ_END) return res;
        if (found_mask != 7) return res;

        res.hash = bench_hash_bytes(res.hash, clean_sv.ptr, clean_sv.len);
        res.hash = bench_hash_bytes(res.hash, utf8_sv.ptr, utf8_sv.len);
        res.hash = bench_hash_bytes(res.hash, esc_sv.ptr, esc_sv.len);
        res.count += 3;
    }
    if (ast != FJ_END) return res;

    res.ok = 1;
    return res;
}

static BenchResult fj_w6_jsonl_extract(fj_mode mode, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    char* pos = buf;
    char* end = buf + len;

    while (pos < end) {
        char* nl = (char*)memchr(pos, '\n', (size_t)(end - pos));
        char* line_end = nl ? nl : end;
        size_t line_len = (size_t)(line_end - pos);
        if (line_len > 0 && pos[line_len - 1] == '\r') {
            line_len--;
        }
        if (line_len > 0) {
            fj_scanner s;
            // Buffer tail has 64B padding, so 16B NEON loads from any line < end are always in-bounds
            fj_init_padded(&s, pos, line_len, mode, FJ_FLAG_MUTABLE);

            fj_obj obj;
            if (fj_obj_begin(&s, &obj) != FJ_OK) return res;

            int64_t ts = 0;
            int64_t uid = 0;
            double latency = 0.0;
            fj_str msg = {NULL, 0, 0};
            bool is_error = false;
            bool level_seen = false;
            int found_mask = 0;

            fj_str k;
            fj_status st;
            while ((st = fj_obj_next(&s, &obj, &k)) == FJ_OK) {
                if (fj_str_eq_lit(k, "level")) {
                    fj_str lv;
                    if (fj_get_raw_str(&s, &lv) != FJ_OK) return res;
                    level_seen = true;
                    is_error = fj_str_eq_lit(lv, "ERROR");
                    if (!is_error) {
                        // In fast mode, jump straight to next line without scanning the rest of this line!
                        if (mode == FJ_MODE_STRICT && fj_obj_skip_rest(&s, &obj) != FJ_OK) return res;
                        break;
                    }
                } else if (fj_str_eq_lit(k, "ts")) {
                    if (fj_get_i64(&s, &ts) != FJ_OK) return res;
                    found_mask |= 1;
                } else if (fj_str_eq_lit(k, "user")) {
                    fj_obj uobj;
                    if (fj_obj_begin(&s, &uobj) != FJ_OK) return res;
                    fj_str uk;
                    fj_status ust;
                    while ((ust = fj_obj_next(&s, &uobj, &uk)) == FJ_OK) {
                        if (fj_str_eq_lit(uk, "id")) {
                            if (fj_get_i64(&s, &uid) != FJ_OK) return res;
                            found_mask |= 2;
                            if (fj_obj_skip_rest(&s, &uobj) != FJ_OK) return res;
                            break;
                        }
                    }
                    if (ust != FJ_OK && ust != FJ_END) return res;
                } else if (fj_str_eq_lit(k, "req")) {
                    fj_obj robj;
                    if (fj_obj_begin(&s, &robj) != FJ_OK) return res;
                    fj_str rk;
                    fj_status rst;
                    while ((rst = fj_obj_next(&s, &robj, &rk)) == FJ_OK) {
                        if (fj_str_eq_lit(rk, "latency_ms")) {
                            if (fj_get_f64(&s, &latency) != FJ_OK) return res;
                            found_mask |= 4;
                            if (fj_obj_skip_rest(&s, &robj) != FJ_OK) return res;
                            break;
                        }
                    }
                    if (rst != FJ_OK && rst != FJ_END) return res;
                } else if (fj_str_eq_lit(k, "msg")) {
                    if (fj_get_str_inplace(&s, &msg) != FJ_OK) return res;
                    found_mask |= 8;
                }
                if (level_seen && is_error && found_mask == 15) {
                    if (mode == FJ_MODE_STRICT && fj_obj_skip_rest(&s, &obj) != FJ_OK) return res;
                    break;
                }
            }
            if (st != FJ_OK && st != FJ_END) return res;
            if (mode == FJ_MODE_STRICT && fj_finish_root(&s) != FJ_OK) return res;

            if (is_error) {
                if (found_mask != 15) return res;
                res.count++;
                res.hash = bench_hash_i64(res.hash, ts);
                res.hash = bench_hash_i64(res.hash, uid);
                res.hash = bench_hash_bytes(res.hash, msg.ptr, msg.len);
                res.fsum += latency;
            }
        }
        if (!nl) break;
        pos = nl + 1;
    }

    res.ok = 1;
    return res;
}

static BenchResult fj_run(void* state, BenchWorkload wl, char* buf, size_t len, const BenchContext* ctx) {
    fj_mode mode = ((FastjsonState*)state)->mode;
    switch (wl) {
        case WL_W1_FULL_PARSE:        return fj_w1_full_parse(mode, buf, len);
        case WL_W2_SELECTIVE_EXTRACT: return fj_w2_selective_extract(mode, buf, len);
        case WL_W3_PATH_LOOKUP:       return fj_w3_path_lookup(mode, buf, len, ctx);
        case WL_W4A_NUMBERS_SKIP:     return fj_w4a_numbers_skip(mode, buf, len);
        case WL_W4B_NUMBERS_SUM:      return fj_w4b_numbers_sum(mode, buf, len);
        case WL_W5_STRINGS_DECODE:    return fj_w5_strings_decode(mode, buf, len);
        case WL_W6_JSONL_EXTRACT:     return fj_w6_jsonl_extract(mode, buf, len);
        default: {
            BenchResult r = {0, 0, 0.0, 0};
            return r;
        }
    }
}

static const BenchAdapter g_fastjson_fast = {
    "fastjson_fast",
    "C11 (NEON)",
    "Pull (fast)",
    1,
    fj_create_fast,
    fj_destroy,
    fj_run
};

static const BenchAdapter g_fastjson_strict = {
    "fastjson_strict",
    "C11 (NEON)",
    "Pull (strict)",
    1,
    fj_create_strict,
    fj_destroy,
    fj_run
};

const BenchAdapter* bench_adapter_fastjson_fast(void) {
    return &g_fastjson_fast;
}

const BenchAdapter* bench_adapter_fastjson_strict(void) {
    return &g_fastjson_strict;
}

#endif // BENCH_HAS_FASTJSON
