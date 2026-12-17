#ifndef FASTJSON_BENCH_COMMON_H
#define FASTJSON_BENCH_COMMON_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FJ_BENCH_PADDING 64

typedef enum {
    WL_W1_FULL_PARSE = 0,
    WL_W2_SELECTIVE_EXTRACT,
    WL_W3_PATH_LOOKUP,
    WL_W4A_NUMBERS_SKIP,
    WL_W4B_NUMBERS_SUM,
    WL_W5_STRINGS_DECODE,
    WL_W6_JSONL_EXTRACT,
    WL_COUNT
} BenchWorkload;

typedef struct {
    uint64_t hash;
    uint64_t count;
    double   fsum;
    int      ok;
} BenchResult;

typedef struct {
    uint32_t    deep_target_index;
    const char* deep_target_pointer; // Preformatted "/buckets/<idx>/nested/target"
    size_t      deep_target_pointer_len;
} BenchContext;

typedef struct BenchAdapter {
    const char* name;
    const char* lang;
    const char* model;
    int         mutates_input; // 1 if adapter mutates input buffer in-place (harness restores clean copy outside timer)
    void*       (*create)(void);
    void        (*destroy)(void* state);
    BenchResult (*run)(void* state, BenchWorkload wl, char* buf, size_t len, const BenchContext* ctx);
} BenchAdapter;

// Deterministic FNV-1a 64-bit mixing helpers shared by all adapters
static inline uint64_t bench_hash_init(void) {
    return 14695981039346656037ULL;
}

static inline uint64_t bench_hash_bytes(uint64_t h, const void* data, size_t len) {
    const unsigned char* p = (const unsigned char*)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    // Mix length separator to prevent boundary collisions ("ab"+"c" vs "a"+"bc")
    h ^= (uint64_t)len;
    h *= 1099511628211ULL;
    return h;
}

static inline uint64_t bench_hash_u64(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
    return h;
}

static inline uint64_t bench_hash_i64(uint64_t h, int64_t v) {
    return bench_hash_u64(h, (uint64_t)v);
}

// Adapter registration entry points (conditionally compiled)
#ifdef BENCH_HAS_SIMDJSON
const BenchAdapter* bench_adapter_simdjson_ondemand(void);
const BenchAdapter* bench_adapter_simdjson_dom(void);
#endif

#ifdef BENCH_HAS_YYJSON
const BenchAdapter* bench_adapter_yyjson(void);
const BenchAdapter* bench_adapter_yyjson_insitu(void);
#endif

#ifdef BENCH_HAS_RAPIDJSON
const BenchAdapter* bench_adapter_rapidjson(void);
const BenchAdapter* bench_adapter_rapidjson_insitu(void);
#endif

#ifdef BENCH_HAS_CJSON
const BenchAdapter* bench_adapter_cjson(void);
#endif

#ifdef BENCH_HAS_NLOHMANN
const BenchAdapter* bench_adapter_nlohmann(void);
#endif

#ifdef BENCH_HAS_FASTJSON
const BenchAdapter* bench_adapter_fastjson_fast(void);
const BenchAdapter* bench_adapter_fastjson_strict(void);
#endif

#ifdef __cplusplus
}
#endif

#endif // FASTJSON_BENCH_COMMON_H
