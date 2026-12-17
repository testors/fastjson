#ifdef BENCH_HAS_NLOHMANN

#include "../bench_common.h"
#include <nlohmann/json.hpp>

#include <cstring>
#include <string>

using nlohmann::json;

static void* nl_create(void) {
    return reinterpret_cast<void*>(1);
}

static void nl_destroy(void* state) {
    (void)state;
}

static void nl_walk_val(const json& val, uint64_t& count) {
    count++;
    if (val.is_object()) {
        for (auto it = val.begin(); it != val.end(); ++it) {
            nl_walk_val(it.value(), count);
        }
    } else if (val.is_array()) {
        for (const auto& child : val) {
            nl_walk_val(child, count);
        }
    }
}

static BenchResult nl_w1_full_parse(const char* buf, size_t len) {
    BenchResult res = {0, 0, 0.0, 0};
    json doc = json::parse(buf, buf + len, nullptr, false);
    if (doc.is_discarded()) return res;

    uint64_t count = 0;
    nl_walk_val(doc, count);
    res.count = count;
    res.hash = bench_hash_u64(bench_hash_init(), count);
    res.ok = 1;
    return res;
}

static BenchResult nl_w2_selective_extract(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    json doc = json::parse(buf, buf + len, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) return res;

    const auto& events = doc["events"];
    if (!events.is_array()) return res;

    for (const auto& ev : events) {
        int64_t id = ev["id"].get<int64_t>();
        const std::string& tier = ev["user"]["tier"].get_ref<const std::string&>();
        double latency = ev["metrics"]["latency_ms"].get<double>();

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_bytes(res.hash, tier.data(), tier.size());
        res.fsum += latency;
    }

    res.ok = 1;
    return res;
}

static BenchResult nl_w3_path_lookup(const char* buf, size_t len, const BenchContext* ctx) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    json doc = json::parse(buf, buf + len, nullptr, false);
    if (doc.is_discarded()) return res;

    json::json_pointer ptr(std::string(ctx->deep_target_pointer, ctx->deep_target_pointer_len));
    if (!doc.contains(ptr)) return res;
    const auto& target = doc[ptr];

    int64_t score = target["score"].get<int64_t>();
    const std::string& secret = target["secret_code"].get_ref<const std::string&>();

    res.count = 1;
    res.hash = bench_hash_i64(res.hash, score);
    res.hash = bench_hash_bytes(res.hash, secret.data(), secret.size());
    res.ok = 1;
    return res;
}

static BenchResult nl_w4a_numbers_skip(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    json doc = json::parse(buf, buf + len, nullptr, false);
    if (doc.is_discarded()) return res;

    for (const auto& feat : doc["features"]) {
        res.count++;
        res.hash = bench_hash_i64(res.hash, feat["id"].get<int64_t>());
        res.hash = bench_hash_i64(res.hash, feat["properties"]["code"].get<int64_t>());
    }

    res.ok = 1;
    return res;
}

static BenchResult nl_w4b_numbers_sum(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    json doc = json::parse(buf, buf + len, nullptr, false);
    if (doc.is_discarded()) return res;

    double sum = 0.0;
    uint64_t pairs = 0;
    for (const auto& feat : doc["features"]) {
        for (const auto& ring : feat["geometry"]["coordinates"]) {
            for (const auto& pt : ring) {
                sum += pt[0].get<double>() + pt[1].get<double>();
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

static BenchResult nl_w5_strings_decode(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    json doc = json::parse(buf, buf + len, nullptr, false);
    if (doc.is_discarded()) return res;

    for (const auto& rec : doc["records"]) {
        const std::string& c = rec["clean"].get_ref<const std::string&>();
        const std::string& u = rec["utf8"].get_ref<const std::string&>();
        const std::string& e = rec["escaped"].get_ref<const std::string&>();

        res.hash = bench_hash_bytes(res.hash, c.data(), c.size());
        res.hash = bench_hash_bytes(res.hash, u.data(), u.size());
        res.hash = bench_hash_bytes(res.hash, e.data(), e.size());
        res.count += 3;
    }

    res.ok = 1;
    return res;
}

static BenchResult nl_w6_jsonl_extract(const char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    const char* pos = buf;
    const char* end = buf + len;

    while (pos < end) {
        const char* nl = static_cast<const char*>(std::memchr(pos, '\n', static_cast<size_t>(end - pos)));
        const char* line_end = nl ? nl : end;
        size_t line_len = static_cast<size_t>(line_end - pos);
        if (line_len > 0 && pos[line_len - 1] == '\r') {
            line_len--;
        }
        if (line_len > 0) {
            json doc = json::parse(pos, pos + line_len, nullptr, false);
            if (doc.is_discarded() || !doc.is_object()) return res;

            const std::string& lv = doc["level"].get_ref<const std::string&>();
            if (lv == "ERROR") {
                int64_t ts = doc["ts"].get<int64_t>();
                int64_t uid = doc["user"]["id"].get<int64_t>();
                double latency = doc["req"]["latency_ms"].get<double>();
                const std::string& msg = doc["msg"].get_ref<const std::string&>();

                res.count++;
                res.hash = bench_hash_i64(res.hash, ts);
                res.hash = bench_hash_i64(res.hash, uid);
                res.hash = bench_hash_bytes(res.hash, msg.data(), msg.size());
                res.fsum += latency;
            }
        }
        if (!nl) break;
        pos = nl + 1;
    }

    res.ok = 1;
    return res;
}

static BenchResult nl_run(void* state, BenchWorkload wl, char* buf, size_t len, const BenchContext* ctx) {
    (void)state;
    switch (wl) {
        case WL_W1_FULL_PARSE:        return nl_w1_full_parse(buf, len);
        case WL_W2_SELECTIVE_EXTRACT: return nl_w2_selective_extract(buf, len);
        case WL_W3_PATH_LOOKUP:       return nl_w3_path_lookup(buf, len, ctx);
        case WL_W4A_NUMBERS_SKIP:     return nl_w4a_numbers_skip(buf, len);
        case WL_W4B_NUMBERS_SUM:      return nl_w4b_numbers_sum(buf, len);
        case WL_W5_STRINGS_DECODE:    return nl_w5_strings_decode(buf, len);
        case WL_W6_JSONL_EXTRACT:     return nl_w6_jsonl_extract(buf, len);
        default: {
            BenchResult r = {0, 0, 0.0, 0};
            return r;
        }
    }
}

extern "C" {

static const BenchAdapter g_nlohmann = {
    "nlohmann_json",
    "C++17",
    "DOM (STL)",
    0,
    nl_create,
    nl_destroy,
    nl_run
};

const BenchAdapter* bench_adapter_nlohmann(void) {
    return &g_nlohmann;
}

} // extern "C"

#endif // BENCH_HAS_NLOHMANN
