#ifdef BENCH_HAS_RAPIDJSON

#if defined(__ARM_NEON) || defined(__aarch64__)
#define RAPIDJSON_NEON
#endif

#include "../bench_common.h"
#include <rapidjson/document.h>
#include <rapidjson/pointer.h>

#include <cstring>

using namespace rapidjson;

struct RapidjsonState {
    bool insitu;
    MemoryPoolAllocator<> line_alloc;
    explicit RapidjsonState(bool is_insitu) : insitu(is_insitu), line_alloc(64 * 1024) {}
};

static void* rj_create_std(void) {
    return new RapidjsonState(false);
}

static void* rj_create_insitu(void) {
    return new RapidjsonState(true);
}

static void rj_destroy(void* state) {
    delete static_cast<RapidjsonState*>(state);
}

static bool rj_parse_doc(Document& doc, char* buf, size_t len, bool insitu) {
    if (insitu) {
        doc.ParseInsitu(buf);
    } else {
        doc.Parse(buf, len);
    }
    return !doc.HasParseError();
}

static void rj_walk_val(const Value& val, uint64_t& count) {
    count++;
    if (val.IsObject()) {
        for (auto it = val.MemberBegin(); it != val.MemberEnd(); ++it) {
            rj_walk_val(it->value, count);
        }
    } else if (val.IsArray()) {
        for (auto it = val.Begin(); it != val.End(); ++it) {
            rj_walk_val(*it, count);
        }
    }
}

static BenchResult rj_w1_full_parse(RapidjsonState* st, char* buf, size_t len) {
    BenchResult res = {0, 0, 0.0, 0};
    Document doc;
    if (!rj_parse_doc(doc, buf, len, st->insitu)) return res;

    uint64_t count = 0;
    rj_walk_val(doc, count);
    res.count = count;
    res.hash = bench_hash_u64(bench_hash_init(), count);
    res.ok = 1;
    return res;
}

static BenchResult rj_w2_selective_extract(RapidjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    Document doc;
    if (!rj_parse_doc(doc, buf, len, st->insitu)) return res;
    if (!doc.IsObject()) return res;

    auto ev_it = doc.FindMember("events");
    if (ev_it == doc.MemberEnd() || !ev_it->value.IsArray()) return res;

    for (const auto& ev : ev_it->value.GetArray()) {
        auto id_it = ev.FindMember("id");
        auto user_it = ev.FindMember("user");
        auto metrics_it = ev.FindMember("metrics");
        if (id_it == ev.MemberEnd() || user_it == ev.MemberEnd() || metrics_it == ev.MemberEnd()) return res;
        auto tier_it = user_it->value.FindMember("tier");
        auto lat_it = metrics_it->value.FindMember("latency_ms");
        if (tier_it == user_it->value.MemberEnd() || lat_it == metrics_it->value.MemberEnd()) return res;

        int64_t id = id_it->value.GetInt64();
        const char* tier = tier_it->value.GetString();
        size_t tier_len = tier_it->value.GetStringLength();
        double latency = lat_it->value.GetDouble();

        res.count++;
        res.hash = bench_hash_i64(res.hash, id);
        res.hash = bench_hash_bytes(res.hash, tier, tier_len);
        res.fsum += latency;
    }

    res.ok = 1;
    return res;
}

static BenchResult rj_w3_path_lookup(RapidjsonState* st, char* buf, size_t len, const BenchContext* ctx) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    Document doc;
    if (!rj_parse_doc(doc, buf, len, st->insitu)) return res;

    Pointer ptr(ctx->deep_target_pointer, ctx->deep_target_pointer_len);
    const Value* target = ptr.Get(doc);
    if (!target || !target->IsObject()) return res;

    auto sec_it = target->FindMember("secret_code");
    auto score_it = target->FindMember("score");
    if (sec_it == target->MemberEnd() || score_it == target->MemberEnd()) return res;

    int64_t score = score_it->value.GetInt64();
    const char* secret = sec_it->value.GetString();
    size_t secret_len = sec_it->value.GetStringLength();

    res.count = 1;
    res.hash = bench_hash_i64(res.hash, score);
    res.hash = bench_hash_bytes(res.hash, secret, secret_len);
    res.ok = 1;
    return res;
}

static BenchResult rj_w4a_numbers_skip(RapidjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    Document doc;
    if (!rj_parse_doc(doc, buf, len, st->insitu)) return res;

    auto f_it = doc.FindMember("features");
    if (f_it == doc.MemberEnd() || !f_it->value.IsArray()) return res;

    for (const auto& feat : f_it->value.GetArray()) {
        auto id_it = feat.FindMember("id");
        auto props_it = feat.FindMember("properties");
        if (id_it == feat.MemberEnd() || props_it == feat.MemberEnd()) return res;
        auto code_it = props_it->value.FindMember("code");
        if (code_it == props_it->value.MemberEnd()) return res;

        res.count++;
        res.hash = bench_hash_i64(res.hash, id_it->value.GetInt64());
        res.hash = bench_hash_i64(res.hash, code_it->value.GetInt64());
    }

    res.ok = 1;
    return res;
}

static BenchResult rj_w4b_numbers_sum(RapidjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    Document doc;
    if (!rj_parse_doc(doc, buf, len, st->insitu)) return res;

    auto f_it = doc.FindMember("features");
    if (f_it == doc.MemberEnd() || !f_it->value.IsArray()) return res;

    double sum = 0.0;
    uint64_t pairs = 0;
    for (const auto& feat : f_it->value.GetArray()) {
        const auto& coords = feat["geometry"]["coordinates"];
        for (const auto& ring : coords.GetArray()) {
            for (const auto& pt : ring.GetArray()) {
                sum += pt[0].GetDouble() + pt[1].GetDouble();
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

static BenchResult rj_w5_strings_decode(RapidjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    Document doc;
    if (!rj_parse_doc(doc, buf, len, st->insitu)) return res;

    auto r_it = doc.FindMember("records");
    if (r_it == doc.MemberEnd() || !r_it->value.IsArray()) return res;

    for (const auto& rec : r_it->value.GetArray()) {
        auto c_it = rec.FindMember("clean");
        auto u_it = rec.FindMember("utf8");
        auto e_it = rec.FindMember("escaped");
        if (c_it == rec.MemberEnd() || u_it == rec.MemberEnd() || e_it == rec.MemberEnd()) return res;

        res.hash = bench_hash_bytes(res.hash, c_it->value.GetString(), c_it->value.GetStringLength());
        res.hash = bench_hash_bytes(res.hash, u_it->value.GetString(), u_it->value.GetStringLength());
        res.hash = bench_hash_bytes(res.hash, e_it->value.GetString(), e_it->value.GetStringLength());
        res.count += 3;
    }

    res.ok = 1;
    return res;
}

static BenchResult rj_w6_jsonl_extract(RapidjsonState* st, char* buf, size_t len) {
    BenchResult res = {bench_hash_init(), 0, 0.0, 0};
    char* pos = buf;
    char* end = buf + len;

    while (pos < end) {
        char* nl = static_cast<char*>(std::memchr(pos, '\n', static_cast<size_t>(end - pos)));
        char* line_end = nl ? nl : end;
        size_t line_len = static_cast<size_t>(line_end - pos);
        if (line_len > 0 && pos[line_len - 1] == '\r') {
            line_len--;
        }
        if (line_len > 0) {
            st->line_alloc.Clear();
            GenericDocument<UTF8<>, MemoryPoolAllocator<>> doc(&st->line_alloc);
            if (st->insitu) {
                char saved = pos[line_len];
                pos[line_len] = '\0';
                doc.ParseInsitu(pos);
                pos[line_len] = saved;
            } else {
                doc.Parse(pos, line_len);
            }
            if (doc.HasParseError() || !doc.IsObject()) return res;

            auto lv_it = doc.FindMember("level");
            if (lv_it == doc.MemberEnd() || !lv_it->value.IsString()) return res;
            if (lv_it->value.GetStringLength() == 5 &&
                std::memcmp(lv_it->value.GetString(), "ERROR", 5) == 0) {
                auto ts_it = doc.FindMember("ts");
                auto user_it = doc.FindMember("user");
                auto req_it = doc.FindMember("req");
                auto msg_it = doc.FindMember("msg");
                if (ts_it == doc.MemberEnd() || user_it == doc.MemberEnd() ||
                    req_it == doc.MemberEnd() || msg_it == doc.MemberEnd()) return res;
                auto uid_it = user_it->value.FindMember("id");
                auto lat_it = req_it->value.FindMember("latency_ms");
                if (uid_it == user_it->value.MemberEnd() || lat_it == req_it->value.MemberEnd()) return res;

                res.count++;
                res.hash = bench_hash_i64(res.hash, ts_it->value.GetInt64());
                res.hash = bench_hash_i64(res.hash, uid_it->value.GetInt64());
                res.hash = bench_hash_bytes(res.hash, msg_it->value.GetString(), msg_it->value.GetStringLength());
                res.fsum += lat_it->value.GetDouble();
            }
        }
        if (!nl) break;
        pos = nl + 1;
    }

    res.ok = 1;
    return res;
}

static BenchResult rj_run(void* state, BenchWorkload wl, char* buf, size_t len, const BenchContext* ctx) {
    auto* st = static_cast<RapidjsonState*>(state);
    switch (wl) {
        case WL_W1_FULL_PARSE:        return rj_w1_full_parse(st, buf, len);
        case WL_W2_SELECTIVE_EXTRACT: return rj_w2_selective_extract(st, buf, len);
        case WL_W3_PATH_LOOKUP:       return rj_w3_path_lookup(st, buf, len, ctx);
        case WL_W4A_NUMBERS_SKIP:     return rj_w4a_numbers_skip(st, buf, len);
        case WL_W4B_NUMBERS_SUM:      return rj_w4b_numbers_sum(st, buf, len);
        case WL_W5_STRINGS_DECODE:    return rj_w5_strings_decode(st, buf, len);
        case WL_W6_JSONL_EXTRACT:     return rj_w6_jsonl_extract(st, buf, len);
        default: {
            BenchResult r = {0, 0, 0.0, 0};
            return r;
        }
    }
}

extern "C" {

static const BenchAdapter g_rapidjson = {
    "rapidjson",
    "C++17 (NEON)",
    "DOM",
    0,
    rj_create_std,
    rj_destroy,
    rj_run
};

static const BenchAdapter g_rapidjson_insitu = {
    "rapidjson_insitu",
    "C++17 (NEON)",
    "DOM (in-situ)",
    1,
    rj_create_insitu,
    rj_destroy,
    rj_run
};

const BenchAdapter* bench_adapter_rapidjson(void) {
    return &g_rapidjson;
}

const BenchAdapter* bench_adapter_rapidjson_insitu(void) {
    return &g_rapidjson_insitu;
}

} // extern "C"

#endif // BENCH_HAS_RAPIDJSON
