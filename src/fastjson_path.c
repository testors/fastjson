#include "fastjson_path.h"

static bool fj_parse_u32_exact(const char* p, const char* end, uint32_t* out_idx) {
    if (p >= end) return false;
    if (*p == '0' && p + 1 < end) return false;
    uint64_t v = 0;
    while (p < end) {
        unsigned char d = (unsigned char)(*p - '0');
        if (d > 9) return false;
        v = v * 10u + d;
        if (v > UINT32_MAX) return false;
        p++;
    }
    *out_idx = (uint32_t)v;
    return true;
}

fj_status fj_path_compile(const char* expr, fj_path* out_path) {
    if (!expr || !out_path) return FJ_ERR_SYNTAX;
    out_path->count = 0;

    const char* p = expr;
    while (*p != '\0') {
        if (*p == '.') {
            p++;
            if (*p == '\0' || *p == '.' || *p == '[') return FJ_ERR_SYNTAX;
        }
        if (out_path->count >= FJ_MAX_PATH_DEPTH) {
            return FJ_ERR_MAX_DEPTH;
        }

        if (*p == '[') {
            p++;
            if (*p == '"') {
                // Quoted key inside brackets: ["a.b"]
                p++;
                const char* start = p;
                while (*p != '\0' && *p != '"') p++;
                if (*p != '"' || p[1] != ']') return FJ_ERR_SYNTAX;
                fj_path_seg* seg = &out_path->segs[out_path->count++];
                seg->kind = FJ_SEG_KEY;
                seg->u.key.ptr = start;
                seg->u.key.len = (uint32_t)(p - start);
                p += 2;
            } else {
                const char* start = p;
                while (*p != '\0' && *p != ']') p++;
                if (*p != ']') return FJ_ERR_SYNTAX;
                uint32_t idx = 0;
                if (!fj_parse_u32_exact(start, p, &idx)) return FJ_ERR_SYNTAX;
                fj_path_seg* seg = &out_path->segs[out_path->count++];
                seg->kind = FJ_SEG_INDEX;
                seg->u.index = idx;
                p++;
            }
        } else {
            const char* start = p;
            while (*p != '\0' && *p != '.' && *p != '[') p++;
            if (p == start) return FJ_ERR_SYNTAX;
            fj_path_seg* seg = &out_path->segs[out_path->count++];
            seg->kind = FJ_SEG_KEY;
            seg->u.key.ptr = start;
            seg->u.key.len = (uint32_t)(p - start);
        }
    }

    return FJ_OK;
}

fj_status fj_path_compile_pointer(const char* ptr, size_t len, fj_path* out_path) {
    if (!ptr || !out_path) return FJ_ERR_SYNTAX;
    out_path->count = 0;
    if (len == 0) return FJ_OK;
    if (ptr[0] != '/') return FJ_ERR_SYNTAX;

    const char* p = ptr + 1;
    const char* end = ptr + len;
    while (p <= end) {
        const char* slash = (const char*)memchr(p, '/', (size_t)(end - p));
        const char* seg_end = slash ? slash : end;
        if (out_path->count >= FJ_MAX_PATH_DEPTH) {
            return FJ_ERR_MAX_DEPTH;
        }
        fj_path_seg* seg = &out_path->segs[out_path->count++];
        uint32_t idx = 0;
        if (fj_parse_u32_exact(p, seg_end, &idx)) {
            seg->kind = FJ_SEG_INDEX;
            seg->u.index = idx;
        } else {
            seg->kind = FJ_SEG_KEY;
            seg->u.key.ptr = p;
            seg->u.key.len = (uint32_t)(seg_end - p);
        }
        if (!slash) break;
        p = slash + 1;
    }
    return FJ_OK;
}

static bool fj_key_matches(fj_str raw_key, const char* target, uint32_t target_len) {
    if (!(raw_key.flags & FJ_STR_HAS_ESCAPE)) {
        return raw_key.len == target_len && memcmp(raw_key.ptr, target, target_len) == 0;
    }
    char scratch[256];
    fj_str decoded;
    if (fj_unescape_str_copy(raw_key, scratch, sizeof(scratch), &decoded) != FJ_OK) {
        return false;
    }
    return decoded.len == target_len && memcmp(decoded.ptr, target, target_len) == 0;
}

fj_status fj_find_compiled(fj_scanner* s, const fj_path* path) {
    for (uint32_t i = 0; i < path->count; i++) {
        const fj_path_seg* seg = &path->segs[i];
        if (seg->kind == FJ_SEG_KEY) {
            fj_obj obj;
            fj_status st = fj_obj_begin(s, &obj);
            if (st != FJ_OK) return st;

            fj_str key;
            bool found = false;
            while ((st = fj_obj_next(s, &obj, &key)) == FJ_OK) {
                if (fj_key_matches(key, seg->u.key.ptr, seg->u.key.len)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return (st == FJ_END) ? FJ_ERR_NOT_FOUND : st;
            }
        } else {
            // Support JSON Pointer numeric segments targeting either arrays or numeric object keys
            fj_type t;
            fj_status st = fj_peek_type(s, &t);
            if (st != FJ_OK) return st;

            if (t == FJ_TYPE_ARRAY) {
                fj_arr arr;
                st = fj_arr_begin(s, &arr);
                if (st != FJ_OK) return st;

                uint32_t idx = 0;
                bool found = false;
                while ((st = fj_arr_next(s, &arr)) == FJ_OK) {
                    if (idx == seg->u.index) {
                        found = true;
                        break;
                    }
                    idx++;
                }
                if (!found) {
                    return (st == FJ_END) ? FJ_ERR_NOT_FOUND : st;
                }
            } else if (t == FJ_TYPE_OBJECT) {
                char num_key[16];
                uint32_t v = seg->u.index;
                char rev[16];
                uint32_t n = 0;
                do {
                    rev[n++] = (char)('0' + (v % 10u));
                    v /= 10u;
                } while (v > 0);
                for (uint32_t k = 0; k < n; k++) num_key[k] = rev[n - 1 - k];

                fj_obj obj;
                st = fj_obj_begin(s, &obj);
                if (st != FJ_OK) return st;

                fj_str key;
                bool found = false;
                while ((st = fj_obj_next(s, &obj, &key)) == FJ_OK) {
                    if (fj_key_matches(key, num_key, n)) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    return (st == FJ_END) ? FJ_ERR_NOT_FOUND : st;
                }
            } else {
                return FJ_ERR_TYPE_MISMATCH;
            }
        }
    }
    return FJ_OK;
}

fj_status fj_find_path(fj_scanner* s, const char* expr) {
    fj_path path;
    fj_status st = fj_path_compile(expr, &path);
    if (st != FJ_OK) return st;
    return fj_find_compiled(s, &path);
}
