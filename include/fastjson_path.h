#ifndef FASTJSON_PATH_H
#define FASTJSON_PATH_H

#include "fastjson.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FJ_MAX_PATH_DEPTH 32

typedef enum {
    FJ_SEG_KEY   = 0,
    FJ_SEG_INDEX = 1
} fj_seg_kind;

typedef struct {
    fj_seg_kind kind;
    union {
        struct {
            const char* ptr;
            uint32_t    len;
        } key;
        uint32_t index;
    } u;
} fj_path_seg;

typedef struct {
    fj_path_seg segs[FJ_MAX_PATH_DEPTH];
    uint32_t    count;
} fj_path;

// Compile dot/bracket path expression into a reusable stack struct (no malloc).
// Syntax examples: "a.b.c", "buckets[100].nested.target", "[\"a.b\"][0].x"
// Note: out_path holds non-owning slices into expr, so expr must outlive out_path.
fj_status fj_path_compile(const char* expr, fj_path* out_path);

// Compile an RFC 6901 JSON Pointer (e.g. "/buckets/100/nested/target") into fj_path.
// Numeric segments without leading zeros are compiled as key-or-index (resolved dynamically
// based on whether the JSON value is an object or array? No: pointer segments are stored
// with FJ_SEG_KEY/FJ_SEG_INDEX automatically based on digits, or resolved cleanly by
// fj_find_compiled). Note: pointer segments are pure digits -> array index if container is array.
fj_status fj_path_compile_pointer(const char* ptr, size_t len, fj_path* out_path);

// Navigate scanner from its current value position to the compiled path target.
// On FJ_OK, scanner cursor is positioned at the target value (ready for fj_get_* / fj_obj_begin / etc.).
// On missing key / out-of-range index, returns FJ_ERR_NOT_FOUND.
fj_status fj_find_compiled(fj_scanner* s, const fj_path* path);

// One-shot convenience wrapper (compiles on stack, zero malloc).
fj_status fj_find_path(fj_scanner* s, const char* expr);

#ifdef __cplusplus
}
#endif

#endif // FASTJSON_PATH_H
