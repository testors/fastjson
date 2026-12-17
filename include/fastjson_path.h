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

// ============================================================================
// Layer 2 Extension: 1-Pass Multi-Field Projection (Static Prefix Trie)
// ============================================================================

#define FJ_PROJ_MAX_FIELDS 64
#define FJ_PROJ_MAX_NODES  256

typedef struct {
    fj_seg_kind kind;
    uint8_t     child_kind_mask; // bit 0: has key children, bit 1: has index children
    int16_t     first_child;     // index into fj_proj.nodes (-1 if none)
    int16_t     next_sibling;    // index into fj_proj.nodes (-1 if none)
    uint32_t    key_len;         // valid when kind == FJ_SEG_KEY
    const char* key_ptr;         // non-owning slice into original expr
    uint32_t    index;           // valid when kind == FJ_SEG_INDEX
    uint32_t    max_index;       // max index among FJ_SEG_INDEX children
    uint64_t    leaf_mask;       // fields terminating exactly at this node
    uint64_t    subtree_mask;    // all fields reachable in this node's subtree
} fj_proj_node;

typedef struct {
    fj_proj_node nodes[FJ_PROJ_MAX_NODES];
    uint32_t     node_count;
    uint32_t     field_count;
    uint64_t     all_mask;
} fj_proj;

typedef struct {
    fj_type type;   // JSON type (valid when found == true)
    fj_str  raw;    // For strings: unquoted raw slice (+ FJ_STR_HAS_ESCAPE);
                    // For numbers/bool/null/object/array: raw JSON token/container slice.
    bool    found;
} fj_proj_field;

// Initialize an empty projection trie (zero malloc).
void fj_proj_init(fj_proj* proj);

// Add a compiled path to the projection trie; optionally returns its 0-based field index.
fj_status fj_proj_add_compiled(fj_proj* proj, const fj_path* path, uint32_t* out_field_idx);

// Add a dot/bracket path (e.g. "user.id", "items[0].price") or JSON Pointer ("/user/id").
// Note: expr strings must outlive proj.
fj_status fj_proj_add(fj_proj* proj, const char* expr, uint32_t* out_field_idx);

// Convenience: compile an array of path expressions in one call.
fj_status fj_proj_compile(const char* const* exprs, uint32_t count, fj_proj* out_proj);

// Execute 1-pass projection on the current JSON value.
// Always leaves s->cur cleanly positioned right after the value (safe inside loops/arrays).
// out_fields must have at least proj->field_count elements.
fj_status fj_proj_exec(fj_scanner* s, const fj_proj* proj, fj_proj_field* out_fields);

// Execute 1-pass projection on a root document / JSONL line.
// In FJ_MODE_FAST: exits immediately once all target fields are found (no trailing skip).
// In FJ_MODE_STRICT: validates the entire document and checks trailing data (fj_finish_root).
fj_status fj_proj_exec_root(fj_scanner* s, const fj_proj* proj, fj_proj_field* out_fields);

#ifdef __cplusplus
}
#endif

#endif // FASTJSON_PATH_H
