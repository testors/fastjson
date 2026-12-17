#ifdef BENCH_HAS_SIMDJSON

#include "../bench_common.h"
#include <simdjson.h>

#include <cstring>
#include <string>
#include <string_view>

using namespace simdjson;

// ============================================================================
// Adapter 1: simdjson On-Demand (Zero-DOM, SIMD)
// ============================================================================

struct SimdjsonOndemandState {
    ondemand::parser parser;
};

static void* od_create(void) {
    return new SimdjsonOndemandState();
}

static void od_destroy(void* state) {
    delete static_cast<SimdjsonOndemandState*>(state);
}

static bool od_walk_value(ondemand::value val, uint64_t& count) {
    ondemand::json_type t;
    if (val.type().get(t) != SUCCESS) {
        return false;
    }
    count++;
    switch (t) {
        case ondemand::json_type::object: {
            ondemand::object obj;
            if (val.get_object().get(obj) != SUCCESS) return false;
            for (auto field : obj) {
                std::string_view k;
                if (field.unescaped_key().get(k) != SUCCESS) return false;
                ondemand::value child;
                if (field.value().get(child) != SUCCESS) return false;
                if (!od_walk_value(child, count)) return false;
            }
            return true;
        }
        case ondemand::json_type::array: {
            ondemand::array arr;
            if (val.get_array().get(arr) != SUCCESS) return false;
            for (auto elem : arr) {
                ondemand::value child;
                if (elem.get(child) != SUCCESS) return false;
                if (!od_walk_value(child, count)) return false;
            }
            return true;
        }
        case ondemand::json_type::string: {
            std::string_view sv;
            return val.get_string().get(sv) == SUCCESS;
        }
        case ondemand::json_type::number: {
            ondemand::number num;
            return val.get_number().get(num) == SUCCESS;
        }
        case ondemand::json_type::boolean: {
            bool b = false;
            return val.get_bool().get(b) == SUCCESS;
        }
        case ondemand::json_type::null: {
            bool is_null = false;
            return val.is_null().get(is_null) == SUCCESS && is_null;
        }
        case ondemand::json_type::unknown:
        default:
            return false;
    }
}

static BenchResult od_w1_full_parse(SimdjsonOndemandState* st, const char* buf, size_t len) {
    BenchResult res = {0, 0, 0.0, 0};
    padded_string_view view(buf, len, len + FJ_BENCH_PADDING);
    ondemand::document doc;
    if (st->parser.iterate(view).get(doc) != SUCCESS) return res;

    ondemand::object root;
    if (doc.get_object().get(root) != SUCCESS) return res;
    uint64_t count = 1;
    for (auto field : root) {
        std::string_view k;
        if (field.unescaped_key().get(k) != SUCCESS) return res;
        ondemand::value child;
        if (field.value().get(child) != SUCCESS) return res;
        if (!od_walk_value(child, count)) return res;
    }
    res.count = count;
    res.hash = bench_hash_u64(bench_hash_init(), count);
    res.ok = 1;
    return res;
}

static BenchResult od_w2_selective_extract(SimdjsonOndemandState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    padded_string_view view(buf, len, len + FJ_BENCH_PADDING);
    ondemand::document doc;
    if (st->parser.iterate(view).get(doc) != SUCCESS) return res;

    ondemand::array events;
    if (doc["events"].get_array().get(events) != SUCCESS) return res;

    for (auto elem : events) {
        ondemand::object ev;
        if (elem.get_object().get(ev) != SUCCESS) return res;

        int64_t id = 0;
        double latency = 0.0;
        char tier_buf[32];
        size_t tier_len = 0;
        int found_mask = 0;

        for (auto field : ev) {
            ondemand::raw_json_string k;
            if (field.key().get(k) != SUCCESS) return res;
            if (k == "id") {
                if (field.value().get_int64().get(id) != SUCCESS) return res;
                found_mask |= 1;
            } else if (k == "user") {
                ondemand::object uobj;
                if (field.value().get_object().get(uobj) != SUCCESS) return res;
                for (auto uf : uobj) {
                    ondemand::raw_json_string uk;
                    if (uf.key().get(uk) != SUCCESS) return res;
                    if (uk == "tier") {
                        std::string_view sv;
                        if (uf.value().get_string().get(sv) != SUCCESS) return res;
                        tier_len = sv.size() < sizeof(tier_buf) ? sv.size() : sizeof(tier_buf);
                        std::memcpy(tier_buf, sv.data(), tier_len);
                        found_mask |= 2;
                        break;
                    }
                }
            } else if (k == "metrics") {
                ondemand::object mobj;
                if (field.value().get_object().get(mobj) != SUCCESS) return res;
                for (auto mf : mobj) {
                    ondemand::raw_json_string mk;
                    if (mf.key().get(mk) != SUCCESS) return res;
                    if (mk == "latency_ms") {
                        if (mf.value().get_double().get(latency) != SUCCESS) return res;
                        found_mask |= 4;
                        break;
                    }
                }
            }
            if (found_mask == 7) {
                break;
            }
        }
        if (found_mask != 7) return res;

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_bytes(res.hash, tier_buf, tier_len);
        res.fsum += latency;
    }

    res.ok = 1;
    return res;
}

static BenchResult od_w3_path_lookup(SimdjsonOndemandState* st, const char* buf, size_t len,
                                     const BenchContext* ctx) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    padded_string_view view(buf, len, len + FJ_BENCH_PADDING);
    ondemand::document doc;
    if (st->parser.iterate(view).get(doc) != SUCCESS) return res;

    ondemand::object target;
    std::string_view ptr(ctx->deep_target_pointer, ctx->deep_target_pointer_len);
    if (doc.at_pointer(ptr).get_object().get(target) != SUCCESS) return res;

    int64_t score = 0;
    char secret_buf[128];
    size_t secret_len = 0;
    int found_mask = 0;

    for (auto field : target) {
        ondemand::raw_json_string k;
        if (field.key().get(k) != SUCCESS) return res;
        if (k == "secret_code") {
            std::string_view sv;
            if (field.value().get_string().get(sv) != SUCCESS) return res;
            secret_len = sv.size() < sizeof(secret_buf) ? sv.size() : sizeof(secret_buf);
            std::memcpy(secret_buf, sv.data(), secret_len);
            found_mask |= 1;
        } else if (k == "score") {
            if (field.value().get_int64().get(score) != SUCCESS) return res;
            found_mask |= 2;
        }
        if (found_mask == 3) break;
    }
    if (found_mask != 3) return res;

    res.count = 1;
    res.hash = bench_hash_i64(res.hash, score);
    res.hash = bench_hash_bytes(res.hash, secret_buf, secret_len);
    res.ok = 1;
    return res;
}

static BenchResult od_w4a_numbers_skip(SimdjsonOndemandState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    padded_string_view view(buf, len, len + FJ_BENCH_PADDING);
    ondemand::document doc;
    if (st->parser.iterate(view).get(doc) != SUCCESS) return res;

    ondemand::array features;
    if (doc["features"].get_array().get(features) != SUCCESS) return res;

    for (auto elem : features) {
        ondemand::object feat;
        if (elem.get_object().get(feat) != SUCCESS) return res;

        int64_t id = 0;
        int64_t code = 0;
        int found_mask = 0;

        for (auto field : feat) {
            ondemand::raw_json_string k;
            if (field.key().get(k) != SUCCESS) return res;
            if (k == "id") {
                if (field.value().get_int64().get(id) != SUCCESS) return res;
                found_mask |= 1;
            } else if (k == "properties") {
                ondemand::object props;
                if (field.value().get_object().get(props) != SUCCESS) return res;
                for (auto pf : props) {
                    ondemand::raw_json_string pk;
                    if (pf.key().get(pk) != SUCCESS) return res;
                    if (pk == "code") {
                        if (pf.value().get_int64().get(code) != SUCCESS) return res;
                        found_mask |= 2;
                        break;
                    }
                }
            }
            if (found_mask == 3) break;
        }
        if (found_mask != 3) return res;

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_i64(res.hash, code);
    }

    res.ok = 1;
    return res;
}

static BenchResult od_w4b_numbers_sum(SimdjsonOndemandState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    padded_string_view view(buf, len, len + FJ_BENCH_PADDING);
    ondemand::document doc;
    if (st->parser.iterate(view).get(doc) != SUCCESS) return res;

    ondemand::array features;
    if (doc["features"].get_array().get(features) != SUCCESS) return res;

    double sum = 0.0;
    uint64_t pairs = 0;
    for (auto elem : features) {
        ondemand::array rings;
        if (elem["geometry"]["coordinates"].get_array().get(rings) != SUCCESS) return res;
        for (auto ring_val : rings) {
            ondemand::array ring;
            if (ring_val.get_array().get(ring) != SUCCESS) return res;
            for (auto pt_val : ring) {
                ondemand::array pt;
                if (pt_val.get_array().get(pt) != SUCCESS) return res;
                auto it = pt.begin();
                double lon = 0.0, lat = 0.0;
                if ((*it).get_double().get(lon) != SUCCESS) return res;
                ++it;
                if ((*it).get_double().get(lat) != SUCCESS) return res;
                sum += lon + lat;
                pairs++;
            }
        }
    }

    res.count = pairs;
    res.hash = bench_hash_u64(res.hash, pairs);
    res.fsum = sum;
    res.ok = 1;
    return res;
}

static BenchResult od_w5_strings_decode(SimdjsonOndemandState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    padded_string_view view(buf, len, len + FJ_BENCH_PADDING);
    ondemand::document doc;
    if (st->parser.iterate(view).get(doc) != SUCCESS) return res;

    ondemand::array records;
    if (doc["records"].get_array().get(records) != SUCCESS) return res;

    for (auto elem : records) {
        ondemand::object rec;
        if (elem.get_object().get(rec) != SUCCESS) return res;

        std::string_view clean_sv, utf8_sv, esc_sv;
        int found_mask = 0;
        for (auto field : rec) {
            ondemand::raw_json_string k;
            if (field.key().get(k) != SUCCESS) return res;
            if (k == "clean") {
                if (field.value().get_string().get(clean_sv) != SUCCESS) return res;
                found_mask |= 1;
            } else if (k == "utf8") {
                if (field.value().get_string().get(utf8_sv) != SUCCESS) return res;
                found_mask |= 2;
            } else if (k == "escaped") {
                if (field.value().get_string().get(esc_sv) != SUCCESS) return res;
                found_mask |= 4;
            }
            if (found_mask == 7) break;
        }
        if (found_mask != 7) return res;

        res.hash = bench_hash_bytes(res.hash, clean_sv.data(), clean_sv.size());
        res.hash = bench_hash_bytes(res.hash, utf8_sv.data(), utf8_sv.size());
        res.hash = bench_hash_bytes(res.hash, esc_sv.data(), esc_sv.size());
        res.count += 3;
    }

    res.ok = 1;
    return res;
}

static BenchResult od_w6_jsonl_extract(SimdjsonOndemandState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    ondemand::document_stream stream;
    if (st->parser.iterate_many(reinterpret_cast<const uint8_t*>(buf), len).get(stream) != SUCCESS) return res;

    char msg_buf[512];
    for (auto doc_res : stream) {
        ondemand::object obj;
        if (doc_res.get_object().get(obj) != SUCCESS) return res;

        int64_t ts = 0;
        int64_t uid = 0;
        double latency = 0.0;
        size_t msg_len = 0;
        bool is_error = false;
        bool level_seen = false;
        int found_mask = 0;

        for (auto field : obj) {
            ondemand::raw_json_string k;
            if (field.key().get(k) != SUCCESS) return res;
            if (k == "level") {
                std::string_view lv;
                if (field.value().get_string().get(lv) != SUCCESS) return res;
                level_seen = true;
                is_error = (lv == "ERROR");
                if (!is_error) {
                    break; // Fast early exit for non-ERROR lines
                }
            } else if (k == "ts") {
                if (field.value().get_int64().get(ts) != SUCCESS) return res;
                found_mask |= 1;
            } else if (k == "user") {
                ondemand::object uobj;
                if (field.value().get_object().get(uobj) != SUCCESS) return res;
                for (auto uf : uobj) {
                    ondemand::raw_json_string uk;
                    if (uf.key().get(uk) != SUCCESS) return res;
                    if (uk == "id") {
                        if (uf.value().get_int64().get(uid) != SUCCESS) return res;
                        found_mask |= 2;
                        break;
                    }
                }
            } else if (k == "req") {
                ondemand::object robj;
                if (field.value().get_object().get(robj) != SUCCESS) return res;
                for (auto rf : robj) {
                    ondemand::raw_json_string rk;
                    if (rf.key().get(rk) != SUCCESS) return res;
                    if (rk == "latency_ms") {
                        if (rf.value().get_double().get(latency) != SUCCESS) return res;
                        found_mask |= 4;
                        break;
                    }
                }
            } else if (k == "msg") {
                std::string_view sv;
                if (field.value().get_string().get(sv) != SUCCESS) return res;
                msg_len = sv.size() < sizeof(msg_buf) ? sv.size() : sizeof(msg_buf);
                std::memcpy(msg_buf, sv.data(), msg_len);
                found_mask |= 8;
            }
            if (level_seen && is_error && found_mask == 15) {
                break;
            }
        }

        if (is_error) {
            if (found_mask != 15) return res;
            res.count++;
            res.hash = bench_hash_i64(res.hash, ts);
            res.hash = bench_hash_i64(res.hash, uid);
            res.hash = bench_hash_bytes(res.hash, msg_buf, msg_len);
            res.fsum += latency;
        }
    }

    res.ok = 1;
    return res;
}

static BenchResult od_run(void* state, BenchWorkload wl, char* buf, size_t len, const BenchContext* ctx) {
    auto* st = static_cast<SimdjsonOndemandState*>(state);
    switch (wl) {
        case WL_W1_FULL_PARSE:        return od_w1_full_parse(st, buf, len);
        case WL_W2_SELECTIVE_EXTRACT: return od_w2_selective_extract(st, buf, len);
        case WL_W3_PATH_LOOKUP:       return od_w3_path_lookup(st, buf, len, ctx);
        case WL_W4A_NUMBERS_SKIP:     return od_w4a_numbers_skip(st, buf, len);
        case WL_W4B_NUMBERS_SUM:      return od_w4b_numbers_sum(st, buf, len);
        case WL_W5_STRINGS_DECODE:    return od_w5_strings_decode(st, buf, len);
        case WL_W6_JSONL_EXTRACT:     return od_w6_jsonl_extract(st, buf, len);
        default: {
            BenchResult r = {0, 0, 0.0, 0};
            return r;
        }
    }
}

// ============================================================================
// Adapter 2: simdjson DOM (SIMD DOM)
// ============================================================================

struct SimdjsonDomState {
    dom::parser parser;
};

static void* dom_create(void) {
    return new SimdjsonDomState();
}

static void dom_destroy(void* state) {
    delete static_cast<SimdjsonDomState*>(state);
}

static void dom_walk_elem(dom::element elem, uint64_t& count) {
    count++;
    switch (elem.type()) {
        case dom::element_type::OBJECT: {
            dom::object obj;
            if (elem.get_object().get(obj) == SUCCESS) {
                for (auto field : obj) {
                    dom_walk_elem(field.value, count);
                }
            }
            break;
        }
        case dom::element_type::ARRAY: {
            dom::array arr;
            if (elem.get_array().get(arr) == SUCCESS) {
                for (auto child : arr) {
                    dom_walk_elem(child, count);
                }
            }
            break;
        }
        default:
            break;
    }
}

static BenchResult dom_w1_full_parse(SimdjsonDomState* st, const char* buf, size_t len) {
    BenchResult res = {0, 0, 0.0, 0};
    dom::element doc;
    if (st->parser.parse(buf, len, false).get(doc) != SUCCESS) return res;

    uint64_t count = 0;
    dom_walk_elem(doc, count);
    res.count = count;
    res.hash = bench_hash_u64(bench_hash_init(), count);
    res.ok = 1;
    return res;
}

static BenchResult dom_w2_selective_extract(SimdjsonDomState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    dom::element doc;
    if (st->parser.parse(buf, len, false).get(doc) != SUCCESS) return res;

    dom::array events;
    if (doc["events"].get_array().get(events) != SUCCESS) return res;

    for (auto ev : events) {
        int64_t id = 0;
        std::string_view tier;
        double latency = 0.0;
        if (ev["id"].get_int64().get(id) != SUCCESS) return res;
        if (ev["user"]["tier"].get_string().get(tier) != SUCCESS) return res;
        if (ev["metrics"]["latency_ms"].get_double().get(latency) != SUCCESS) return res;

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_bytes(res.hash, tier.data(), tier.size());
        res.fsum += latency;
    }

    res.ok = 1;
    return res;
}

static BenchResult dom_w3_path_lookup(SimdjsonDomState* st, const char* buf, size_t len,
                                      const BenchContext* ctx) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    dom::element doc;
    if (st->parser.parse(buf, len, false).get(doc) != SUCCESS) return res;

    dom::element target;
    std::string_view ptr(ctx->deep_target_pointer, ctx->deep_target_pointer_len);
    if (doc.at_pointer(ptr).get(target) != SUCCESS) return res;

    std::string_view secret;
    int64_t score = 0;
    if (target["secret_code"].get_string().get(secret) != SUCCESS) return res;
    if (target["score"].get_int64().get(score) != SUCCESS) return res;

    res.count = 1;
    res.hash = bench_hash_i64(res.hash, score);
    res.hash = bench_hash_bytes(res.hash, secret.data(), secret.size());
    res.ok = 1;
    return res;
}

static BenchResult dom_w4a_numbers_skip(SimdjsonDomState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    dom::element doc;
    if (st->parser.parse(buf, len, false).get(doc) != SUCCESS) return res;

    dom::array features;
    if (doc["features"].get_array().get(features) != SUCCESS) return res;

    for (auto feat : features) {
        int64_t id = 0, code = 0;
        if (feat["id"].get_int64().get(id) != SUCCESS) return res;
        if (feat["properties"]["code"].get_int64().get(code) != SUCCESS) return res;
        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_i64(res.hash, code);
    }

    res.ok = 1;
    return res;
}

static BenchResult dom_w4b_numbers_sum(SimdjsonDomState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    dom::element doc;
    if (st->parser.parse(buf, len, false).get(doc) != SUCCESS) return res;

    dom::array features;
    if (doc["features"].get_array().get(features) != SUCCESS) return res;

    double sum = 0.0;
    uint64_t pairs = 0;
    for (auto feat : features) {
        dom::array rings;
        if (feat["geometry"]["coordinates"].get_array().get(rings) != SUCCESS) return res;
        for (auto ring_el : rings) {
            dom::array ring;
            if (ring_el.get_array().get(ring) != SUCCESS) return res;
            for (auto pt_el : ring) {
                dom::array pt;
                if (pt_el.get_array().get(pt) != SUCCESS) return res;
                double lon = 0.0, lat = 0.0;
                if (pt.at(0).get_double().get(lon) != SUCCESS) return res;
                if (pt.at(1).get_double().get(lat) != SUCCESS) return res;
                sum += lon + lat;
                pairs++;
            }
        }
    }

    res.count = pairs;
    res.hash = bench_hash_u64(res.hash, pairs);
    res.fsum = sum;
    res.ok = 1;
    return res;
}

static BenchResult dom_w5_strings_decode(SimdjsonDomState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    dom::element doc;
    if (st->parser.parse(buf, len, false).get(doc) != SUCCESS) return res;

    dom::array records;
    if (doc["records"].get_array().get(records) != SUCCESS) return res;

    for (auto rec : records) {
        std::string_view clean_sv, utf8_sv, esc_sv;
        if (rec["clean"].get_string().get(clean_sv) != SUCCESS) return res;
        if (rec["utf8"].get_string().get(utf8_sv) != SUCCESS) return res;
        if (rec["escaped"].get_string().get(esc_sv) != SUCCESS) return res;

        res.hash = bench_hash_bytes(res.hash, clean_sv.data(), clean_sv.size());
        res.hash = bench_hash_bytes(res.hash, utf8_sv.data(), utf8_sv.size());
        res.hash = bench_hash_bytes(res.hash, esc_sv.data(), esc_sv.size());
        res.count += 3;
    }

    res.ok = 1;
    return res;
}

static BenchResult dom_w6_jsonl_extract(SimdjsonDomState* st, const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    dom::document_stream stream;
    if (st->parser.parse_many(reinterpret_cast<const uint8_t*>(buf), len).get(stream) != SUCCESS) return res;

    for (auto doc_res : stream) {
        dom::element doc;
        if (doc_res.get(doc) != SUCCESS) return res;

        std::string_view level;
        if (doc["level"].get_string().get(level) != SUCCESS) return res;
        if (level != "ERROR") continue;

        int64_t ts = 0, uid = 0;
        double latency = 0.0;
        std::string_view msg;
        if (doc["ts"].get_int64().get(ts) != SUCCESS) return res;
        if (doc["user"]["id"].get_int64().get(uid) != SUCCESS) return res;
        if (doc["req"]["latency_ms"].get_double().get(latency) != SUCCESS) return res;
        if (doc["msg"].get_string().get(msg) != SUCCESS) return res;

        res.count++;
        res.hash = bench_hash_i64(res.hash, ts);
        res.hash = bench_hash_i64(res.hash, uid);
        res.hash = bench_hash_bytes(res.hash, msg.data(), msg.size());
        res.fsum += latency;
    }

    res.ok = 1;
    return res;
}

static BenchResult dom_run(void* state, BenchWorkload wl, char* buf, size_t len, const BenchContext* ctx) {
    auto* st = static_cast<SimdjsonDomState*>(state);
    switch (wl) {
        case WL_W1_FULL_PARSE:        return dom_w1_full_parse(st, buf, len);
        case WL_W2_SELECTIVE_EXTRACT: return dom_w2_selective_extract(st, buf, len);
        case WL_W3_PATH_LOOKUP:       return dom_w3_path_lookup(st, buf, len, ctx);
        case WL_W4A_NUMBERS_SKIP:     return dom_w4a_numbers_skip(st, buf, len);
        case WL_W4B_NUMBERS_SUM:      return dom_w4b_numbers_sum(st, buf, len);
        case WL_W5_STRINGS_DECODE:    return dom_w5_strings_decode(st, buf, len);
        case WL_W6_JSONL_EXTRACT:     return dom_w6_jsonl_extract(st, buf, len);
        default: {
            BenchResult r = {0, 0, 0.0, 0};
            return r;
        }
    }
}

extern "C" {

static const BenchAdapter g_simdjson_ondemand = {
    "simdjson_ondemand",
    "C++17 (SIMD)",
    "On-Demand",
    0,
    od_create,
    od_destroy,
    od_run
};

static const BenchAdapter g_simdjson_dom = {
    "simdjson_dom",
    "C++17 (SIMD)",
    "DOM",
    0,
    dom_create,
    dom_destroy,
    dom_run
};

const BenchAdapter* bench_adapter_simdjson_ondemand(void) {
    return &g_simdjson_ondemand;
}

const BenchAdapter* bench_adapter_simdjson_dom(void) {
    return &g_simdjson_dom;
}

} // extern "C"

#endif // BENCH_HAS_SIMDJSON
