#ifdef BENCH_HAS_YYJSON

#include "../bench_common.h"
#include "yyjson.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    yyjson_read_flag read_flag;
    char*            jsonl_pool;
    size_t           jsonl_pool_size;
} YyjsonState;

static void* yy_create_common(yyjson_read_flag flag) {
    YyjsonState* st = (YyjsonState*)calloc(1, sizeof(YyjsonState));
    if (!st) return NULL;
    st->read_flag = flag;
    st->jsonl_pool_size = 64 * 1024;
    st->jsonl_pool = (char*)malloc(st->jsonl_pool_size);
    return st;
}

static void* yy_create_std(void) {
    return yy_create_common(0);
}

static void* yy_create_insitu(void) {
    return yy_create_common(YYJSON_READ_INSITU);
}

static void yy_destroy(void* state) {
    YyjsonState* st = (YyjsonState*)state;
    if (!st) return;
    free(st->jsonl_pool);
    free(st);
}

static void yy_walk_val(yyjson_val* val, uint64_t* count) {
    (*count)++;
    if (yyjson_is_obj(val)) {
        size_t idx, max;
        yyjson_val *k, *v;
        yyjson_obj_foreach(val, idx, max, k, v) {
            (void)k;
            yy_walk_val(v, count);
        }
    } else if (yyjson_is_arr(val)) {
        size_t idx, max;
        yyjson_val* v;
        yyjson_arr_foreach(val, idx, max, v) {
            yy_walk_val(v, count);
        }
    }
}

static BenchResult yy_w1_full_parse(YyjsonState* st, char* buf, size_t len) {
    BenchResult res = {0, 0, 0.0, 0};
    yyjson_doc* doc = yyjson_read_opts(buf, len, st->read_flag, NULL, NULL);
    if (!doc) return res;

    uint64_t count = 0;
    yy_walk_val(yyjson_doc_get_root(doc), &count);
    yyjson_doc_free(doc);

    res.count = count;
    res.hash = bench_hash_u64(bench_hash_init(), count);
    res.ok = 1;
    return res;
}

static BenchResult yy_w2_selective_extract(YyjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    yyjson_doc* doc = yyjson_read_opts(buf, len, st->read_flag, NULL, NULL);
    if (!doc) return res;

    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* events = yyjson_obj_get(root, "events");
    if (!yyjson_is_arr(events)) {
        yyjson_doc_free(doc);
        return res;
    }

    size_t idx, max;
    yyjson_val* ev;
    yyjson_arr_foreach(events, idx, max, ev) {
        yyjson_val* id_v = yyjson_obj_get(ev, "id");
        yyjson_val* user_v = yyjson_obj_get(ev, "user");
        yyjson_val* tier_v = user_v ? yyjson_obj_get(user_v, "tier") : NULL;
        yyjson_val* metrics_v = yyjson_obj_get(ev, "metrics");
        yyjson_val* lat_v = metrics_v ? yyjson_obj_get(metrics_v, "latency_ms") : NULL;
        if (!id_v || !tier_v || !lat_v) {
            yyjson_doc_free(doc);
            return res;
        }
        int64_t id = yyjson_get_sint(id_v);
        const char* tier = yyjson_get_str(tier_v);
        size_t tier_len = yyjson_get_len(tier_v);
        double latency = yyjson_get_num(lat_v);

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_bytes(res.hash, tier, tier_len);
        res.fsum += latency;
    }

    yyjson_doc_free(doc);
    res.ok = 1;
    return res;
}

static BenchResult yy_w3_path_lookup(YyjsonState* st, char* buf, size_t len, const BenchContext* ctx) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    yyjson_doc* doc = yyjson_read_opts(buf, len, st->read_flag, NULL, NULL);
    if (!doc) return res;

    yyjson_val* target = yyjson_doc_ptr_getn(doc, ctx->deep_target_pointer, ctx->deep_target_pointer_len);
    if (!yyjson_is_obj(target)) {
        yyjson_doc_free(doc);
        return res;
    }

    yyjson_val* secret_v = yyjson_obj_get(target, "secret_code");
    yyjson_val* score_v = yyjson_obj_get(target, "score");
    if (!secret_v || !score_v) {
        yyjson_doc_free(doc);
        return res;
    }

    int64_t score = yyjson_get_sint(score_v);
    const char* secret = yyjson_get_str(secret_v);
    size_t secret_len = yyjson_get_len(secret_v);

    res.count = 1;
    res.hash = bench_hash_i64(res.hash, score);
    res.hash = bench_hash_bytes(res.hash, secret, secret_len);

    yyjson_doc_free(doc);
    res.ok = 1;
    return res;
}

static BenchResult yy_w4a_numbers_skip(YyjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    yyjson_doc* doc = yyjson_read_opts(buf, len, st->read_flag, NULL, NULL);
    if (!doc) return res;

    yyjson_val* features = yyjson_obj_get(yyjson_doc_get_root(doc), "features");
    if (!yyjson_is_arr(features)) {
        yyjson_doc_free(doc);
        return res;
    }

    size_t idx, max;
    yyjson_val* feat;
    yyjson_arr_foreach(features, idx, max, feat) {
        yyjson_val* id_v = yyjson_obj_get(feat, "id");
        yyjson_val* props_v = yyjson_obj_get(feat, "properties");
        yyjson_val* code_v = props_v ? yyjson_obj_get(props_v, "code") : NULL;
        if (!id_v || !code_v) {
            yyjson_doc_free(doc);
            return res;
        }
        res.count++;
        res.hash = bench_hash_i64(res.hash, yyjson_get_sint(id_v));
        res.hash = bench_hash_i64(res.hash, yyjson_get_sint(code_v));
    }

    yyjson_doc_free(doc);
    res.ok = 1;
    return res;
}

static BenchResult yy_w4b_numbers_sum(YyjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    yyjson_doc* doc = yyjson_read_opts(buf, len, st->read_flag, NULL, NULL);
    if (!doc) return res;

    yyjson_val* features = yyjson_obj_get(yyjson_doc_get_root(doc), "features");
    if (!yyjson_is_arr(features)) {
        yyjson_doc_free(doc);
        return res;
    }

    double sum = 0.0;
    uint64_t pairs = 0;
    size_t fi, fm;
    yyjson_val* feat;
    yyjson_arr_foreach(features, fi, fm, feat) {
        yyjson_val* geom = yyjson_obj_get(feat, "geometry");
        yyjson_val* coords = geom ? yyjson_obj_get(geom, "coordinates") : NULL;
        if (!yyjson_is_arr(coords)) {
            yyjson_doc_free(doc);
            return res;
        }
        size_t ri, rm;
        yyjson_val* ring;
        yyjson_arr_foreach(coords, ri, rm, ring) {
            size_t pi, pm;
            yyjson_val* pt;
            yyjson_arr_foreach(ring, pi, pm, pt) {
                yyjson_val* lon_v = yyjson_arr_get_first(pt);
                yyjson_val* lat_v = lon_v ? unsafe_yyjson_get_next(lon_v) : NULL;
                if (!lon_v || !lat_v) {
                    yyjson_doc_free(doc);
                    return res;
                }
                sum += yyjson_get_num(lon_v) + yyjson_get_num(lat_v);
                pairs++;
            }
        }
    }

    yyjson_doc_free(doc);
    res.count = pairs;
    res.hash = bench_hash_u64(res.hash, pairs);
    res.fsum = sum;
    res.ok = 1;
    return res;
}

static BenchResult yy_w5_strings_decode(YyjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    yyjson_doc* doc = yyjson_read_opts(buf, len, st->read_flag, NULL, NULL);
    if (!doc) return res;

    yyjson_val* records = yyjson_obj_get(yyjson_doc_get_root(doc), "records");
    if (!yyjson_is_arr(records)) {
        yyjson_doc_free(doc);
        return res;
    }

    size_t idx, max;
    yyjson_val* rec;
    yyjson_arr_foreach(records, idx, max, rec) {
        yyjson_val* clean_v = yyjson_obj_get(rec, "clean");
        yyjson_val* utf8_v = yyjson_obj_get(rec, "utf8");
        yyjson_val* esc_v = yyjson_obj_get(rec, "escaped");
        if (!clean_v || !utf8_v || !esc_v) {
            yyjson_doc_free(doc);
            return res;
        }
        res.hash = bench_hash_bytes(res.hash, yyjson_get_str(clean_v), yyjson_get_len(clean_v));
        res.hash = bench_hash_bytes(res.hash, yyjson_get_str(utf8_v), yyjson_get_len(utf8_v));
        res.hash = bench_hash_bytes(res.hash, yyjson_get_str(esc_v), yyjson_get_len(esc_v));
        res.count += 3;
    }

    yyjson_doc_free(doc);
    res.ok = 1;
    return res;
}

static BenchResult yy_w6_jsonl_extract(YyjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    char* pos = buf;
    char* end = buf + len;
    yyjson_alc alc;

    while (pos < end) {
        char* nl = (char*)memchr(pos, '\n', (size_t)(end - pos));
        char* line_end = nl ? nl : end;
        size_t line_len = (size_t)(line_end - pos);
        if (line_len > 0 && pos[line_len - 1] == '\r') {
            line_len--;
        }
        if (line_len > 0) {
            char saved_pad[YYJSON_PADDING_SIZE];
            int is_insitu = (st->read_flag & YYJSON_READ_INSITU) != 0;
            if (is_insitu) {
                memcpy(saved_pad, pos + line_len, YYJSON_PADDING_SIZE);
                memset(pos + line_len, 0, YYJSON_PADDING_SIZE);
            }
            yyjson_alc_pool_init(&alc, st->jsonl_pool, st->jsonl_pool_size);
            yyjson_doc* doc = yyjson_read_opts(pos, line_len, st->read_flag, &alc, NULL);
            if (!doc) {
                if (is_insitu) memcpy(pos + line_len, saved_pad, YYJSON_PADDING_SIZE);
                return res;
            }

            yyjson_val* root = yyjson_doc_get_root(doc);
            yyjson_val* level_v = yyjson_obj_get(root, "level");
            if (!level_v) {
                if (is_insitu) memcpy(pos + line_len, saved_pad, YYJSON_PADDING_SIZE);
                return res;
            }

            if (yyjson_get_len(level_v) == 5 && memcmp(yyjson_get_str(level_v), "ERROR", 5) == 0) {
                yyjson_val* ts_v = yyjson_obj_get(root, "ts");
                yyjson_val* user_v = yyjson_obj_get(root, "user");
                yyjson_val* uid_v = user_v ? yyjson_obj_get(user_v, "id") : NULL;
                yyjson_val* req_v = yyjson_obj_get(root, "req");
                yyjson_val* lat_v = req_v ? yyjson_obj_get(req_v, "latency_ms") : NULL;
                yyjson_val* msg_v = yyjson_obj_get(root, "msg");
                if (!ts_v || !uid_v || !lat_v || !msg_v) {
                    if (is_insitu) memcpy(pos + line_len, saved_pad, YYJSON_PADDING_SIZE);
                    return res;
                }

                res.count++;
                res.hash = bench_hash_i64(res.hash, yyjson_get_sint(ts_v));
                res.hash = bench_hash_i64(res.hash, yyjson_get_sint(uid_v));
                res.hash = bench_hash_bytes(res.hash, yyjson_get_str(msg_v), yyjson_get_len(msg_v));
                res.fsum += yyjson_get_num(lat_v);
            }
            if (is_insitu) {
                memcpy(pos + line_len, saved_pad, YYJSON_PADDING_SIZE);
            }
            // Pool allocator owns doc memory; no free needed per line
        }
        if (!nl) break;
        pos = nl + 1;
    }

    res.ok = 1;
    return res;
}

static BenchResult yy_run(void* state, BenchWorkload wl, char* buf, size_t len, const BenchContext* ctx) {
    YyjsonState* st = (YyjsonState*)state;
    switch (wl) {
        case WL_W1_FULL_PARSE:        return yy_w1_full_parse(st, buf, len);
        case WL_W2_SELECTIVE_EXTRACT: return yy_w2_selective_extract(st, buf, len);
        case WL_W3_PATH_LOOKUP:       return yy_w3_path_lookup(st, buf, len, ctx);
        case WL_W4A_NUMBERS_SKIP:     return yy_w4a_numbers_skip(st, buf, len);
        case WL_W4B_NUMBERS_SUM:      return yy_w4b_numbers_sum(st, buf, len);
        case WL_W5_STRINGS_DECODE:    return yy_w5_strings_decode(st, buf, len);
        case WL_W6_JSONL_EXTRACT:     return yy_w6_jsonl_extract(st, buf, len);
        default: {
            BenchResult r = {0, 0, 0.0, 0};
            return r;
        }
    }
}

static const BenchAdapter g_yyjson_std = {
    "yyjson",
    "C99",
    "DOM",
    0,
    yy_create_std,
    yy_destroy,
    yy_run
};

static const BenchAdapter g_yyjson_insitu = {
    "yyjson_insitu",
    "C99",
    "DOM (in-situ)",
    1,
    yy_create_insitu,
    yy_destroy,
    yy_run
};

const BenchAdapter* bench_adapter_yyjson(void) {
    return &g_yyjson_std;
}

const BenchAdapter* bench_adapter_yyjson_insitu(void) {
    return &g_yyjson_insitu;
}

#endif // BENCH_HAS_YYJSON
