#ifdef BENCH_HAS_CJSON

#include "../bench_common.h"
#include <cjson/cJSON.h>

#include <string.h>

static void* cj_create(void) {
    return (void*)1; // stateless
}

static void cj_destroy(void* state) {
    (void)state;
}

static void cj_walk_item(const cJSON* item, uint64_t* count) {
    (*count)++;
    if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
        for (const cJSON* child = item->child; child != NULL; child = child->next) {
            cj_walk_item(child, count);
        }
    }
}

static BenchResult cj_w1_full_parse(const char* buf, size_t len) {
    BenchResult res = {0, 0, 0.0, 0};
    cJSON* root = cJSON_ParseWithLength(buf, len);
    if (!root) return res;

    uint64_t count = 0;
    cj_walk_item(root, &count);
    cJSON_Delete(root);

    res.count = count;
    res.hash = bench_hash_u64(bench_hash_init(), count);
    res.ok = 1;
    return res;
}

static BenchResult cj_w2_selective_extract(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    cJSON* root = cJSON_ParseWithLength(buf, len);
    if (!root) return res;

    const cJSON* events = cJSON_GetObjectItemCaseSensitive(root, "events");
    if (!cJSON_IsArray(events)) {
        cJSON_Delete(root);
        return res;
    }

    for (const cJSON* ev = events->child; ev != NULL; ev = ev->next) {
        const cJSON* id_v = cJSON_GetObjectItemCaseSensitive(ev, "id");
        const cJSON* user_v = cJSON_GetObjectItemCaseSensitive(ev, "user");
        const cJSON* tier_v = user_v ? cJSON_GetObjectItemCaseSensitive(user_v, "tier") : NULL;
        const cJSON* metrics_v = cJSON_GetObjectItemCaseSensitive(ev, "metrics");
        const cJSON* lat_v = metrics_v ? cJSON_GetObjectItemCaseSensitive(metrics_v, "latency_ms") : NULL;
        if (!id_v || !tier_v || !tier_v->valuestring || !lat_v) {
            cJSON_Delete(root);
            return res;
        }
        int64_t id = (int64_t)id_v->valuedouble;
        const char* tier = tier_v->valuestring;
        double latency = lat_v->valuedouble;

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_bytes(res.hash, tier, strlen(tier));
        res.fsum += latency;
    }

    cJSON_Delete(root);
    res.ok = 1;
    return res;
}

static BenchResult cj_w3_path_lookup(const char* buf, size_t len, const BenchContext* ctx) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    cJSON* root = cJSON_ParseWithLength(buf, len);
    if (!root) return res;

    const cJSON* buckets = cJSON_GetObjectItemCaseSensitive(root, "buckets");
    const cJSON* bucket = buckets ? cJSON_GetArrayItem(buckets, (int)ctx->deep_target_index) : NULL;
    const cJSON* nested = bucket ? cJSON_GetObjectItemCaseSensitive(bucket, "nested") : NULL;
    const cJSON* target = nested ? cJSON_GetObjectItemCaseSensitive(nested, "target") : NULL;
    const cJSON* secret_v = target ? cJSON_GetObjectItemCaseSensitive(target, "secret_code") : NULL;
    const cJSON* score_v = target ? cJSON_GetObjectItemCaseSensitive(target, "score") : NULL;
    if (!secret_v || !secret_v->valuestring || !score_v) {
        cJSON_Delete(root);
        return res;
    }

    int64_t score = (int64_t)score_v->valuedouble;
    const char* secret = secret_v->valuestring;

    res.count = 1;
    res.hash = bench_hash_i64(res.hash, score);
    res.hash = bench_hash_bytes(res.hash, secret, strlen(secret));

    cJSON_Delete(root);
    res.ok = 1;
    return res;
}

static BenchResult cj_w4a_numbers_skip(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    cJSON* root = cJSON_ParseWithLength(buf, len);
    if (!root) return res;

    const cJSON* features = cJSON_GetObjectItemCaseSensitive(root, "features");
    if (!cJSON_IsArray(features)) {
        cJSON_Delete(root);
        return res;
    }

    for (const cJSON* feat = features->child; feat != NULL; feat = feat->next) {
        const cJSON* id_v = cJSON_GetObjectItemCaseSensitive(feat, "id");
        const cJSON* props_v = cJSON_GetObjectItemCaseSensitive(feat, "properties");
        const cJSON* code_v = props_v ? cJSON_GetObjectItemCaseSensitive(props_v, "code") : NULL;
        if (!id_v || !code_v) {
            cJSON_Delete(root);
            return res;
        }
        res.count++;
        res.hash = bench_hash_i64(res.hash, (int64_t)id_v->valuedouble);
        res.hash = bench_hash_i64(res.hash, (int64_t)code_v->valuedouble);
    }

    cJSON_Delete(root);
    res.ok = 1;
    return res;
}

static BenchResult cj_w4b_numbers_sum(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    cJSON* root = cJSON_ParseWithLength(buf, len);
    if (!root) return res;

    const cJSON* features = cJSON_GetObjectItemCaseSensitive(root, "features");
    if (!cJSON_IsArray(features)) {
        cJSON_Delete(root);
        return res;
    }

    double sum = 0.0;
    uint64_t pairs = 0;
    for (const cJSON* feat = features->child; feat != NULL; feat = feat->next) {
        const cJSON* geom = cJSON_GetObjectItemCaseSensitive(feat, "geometry");
        const cJSON* coords = geom ? cJSON_GetObjectItemCaseSensitive(geom, "coordinates") : NULL;
        if (!cJSON_IsArray(coords)) {
            cJSON_Delete(root);
            return res;
        }
        for (const cJSON* ring = coords->child; ring != NULL; ring = ring->next) {
            for (const cJSON* pt = ring->child; pt != NULL; pt = pt->next) {
                const cJSON* lon_v = pt->child;
                const cJSON* lat_v = lon_v ? lon_v->next : NULL;
                if (!lon_v || !lat_v) {
                    cJSON_Delete(root);
                    return res;
                }
                sum += lon_v->valuedouble + lat_v->valuedouble;
                pairs++;
            }
        }
    }

    cJSON_Delete(root);
    res.count = pairs;
    res.hash = bench_hash_u64(res.hash, pairs);
    res.fsum = sum;
    res.ok = 1;
    return res;
}

static BenchResult cj_w5_strings_decode(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    cJSON* root = cJSON_ParseWithLength(buf, len);
    if (!root) return res;

    const cJSON* records = cJSON_GetObjectItemCaseSensitive(root, "records");
    if (!cJSON_IsArray(records)) {
        cJSON_Delete(root);
        return res;
    }

    for (const cJSON* rec = records->child; rec != NULL; rec = rec->next) {
        const cJSON* clean_v = cJSON_GetObjectItemCaseSensitive(rec, "clean");
        const cJSON* utf8_v = cJSON_GetObjectItemCaseSensitive(rec, "utf8");
        const cJSON* esc_v = cJSON_GetObjectItemCaseSensitive(rec, "escaped");
        if (!clean_v || !utf8_v || !esc_v ||
            !clean_v->valuestring || !utf8_v->valuestring || !esc_v->valuestring) {
            cJSON_Delete(root);
            return res;
        }
        res.hash = bench_hash_bytes(res.hash, clean_v->valuestring, strlen(clean_v->valuestring));
        res.hash = bench_hash_bytes(res.hash, utf8_v->valuestring, strlen(utf8_v->valuestring));
        res.hash = bench_hash_bytes(res.hash, esc_v->valuestring, strlen(esc_v->valuestring));
        res.count += 3;
    }

    cJSON_Delete(root);
    res.ok = 1;
    return res;
}

static BenchResult cj_w6_jsonl_extract(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    const char* pos = buf;
    const char* end = buf + len;

    while (pos < end) {
        const char* nl = (const char*)memchr(pos, '\n', (size_t)(end - pos));
        const char* line_end = nl ? nl : end;
        size_t line_len = (size_t)(line_end - pos);
        if (line_len > 0 && pos[line_len - 1] == '\r') {
            line_len--;
        }
        if (line_len > 0) {
            cJSON* root = cJSON_ParseWithLength(pos, line_len);
            if (!root) return res;

            const cJSON* level_v = cJSON_GetObjectItemCaseSensitive(root, "level");
            if (!level_v || !level_v->valuestring) {
                cJSON_Delete(root);
                return res;
            }
            if (strcmp(level_v->valuestring, "ERROR") == 0) {
                const cJSON* ts_v = cJSON_GetObjectItemCaseSensitive(root, "ts");
                const cJSON* user_v = cJSON_GetObjectItemCaseSensitive(root, "user");
                const cJSON* uid_v = user_v ? cJSON_GetObjectItemCaseSensitive(user_v, "id") : NULL;
                const cJSON* req_v = cJSON_GetObjectItemCaseSensitive(root, "req");
                const cJSON* lat_v = req_v ? cJSON_GetObjectItemCaseSensitive(req_v, "latency_ms") : NULL;
                const cJSON* msg_v = cJSON_GetObjectItemCaseSensitive(root, "msg");
                if (!ts_v || !uid_v || !lat_v || !msg_v || !msg_v->valuestring) {
                    cJSON_Delete(root);
                    return res;
                }
                res.count++;
                res.hash = bench_hash_i64(res.hash, (int64_t)ts_v->valuedouble);
                res.hash = bench_hash_i64(res.hash, (int64_t)uid_v->valuedouble);
                res.hash = bench_hash_bytes(res.hash, msg_v->valuestring, strlen(msg_v->valuestring));
                res.fsum += lat_v->valuedouble;
            }
            cJSON_Delete(root);
        }
        if (!nl) break;
        pos = nl + 1;
    }

    res.ok = 1;
    return res;
}

static BenchResult cj_run(void* state, BenchWorkload wl, char* buf, size_t len, const BenchContext* ctx) {
    (void)state;
    switch (wl) {
        case WL_W1_FULL_PARSE:        return cj_w1_full_parse(buf, len);
        case WL_W2_SELECTIVE_EXTRACT: return cj_w2_selective_extract(buf, len);
        case WL_W3_PATH_LOOKUP:       return cj_w3_path_lookup(buf, len, ctx);
        case WL_W4A_NUMBERS_SKIP:     return cj_w4a_numbers_skip(buf, len);
        case WL_W4B_NUMBERS_SUM:      return cj_w4b_numbers_sum(buf, len);
        case WL_W5_STRINGS_DECODE:    return cj_w5_strings_decode(buf, len);
        case WL_W6_JSONL_EXTRACT:     return cj_w6_jsonl_extract(buf, len);
        default: {
            BenchResult r = {0, 0, 0.0, 0};
            return r;
        }
    }
}

static const BenchAdapter g_cjson = {
    "cjson",
    "C89",
    "DOM",
    0,
    cj_create,
    cj_destroy,
    cj_run
};

const BenchAdapter* bench_adapter_cjson(void) {
    return &g_cjson;
}

#endif // BENCH_HAS_CJSON
