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

// ============================================================================
// 1-Pass Multi-Field Projection (Static Prefix Trie)
// ============================================================================

static void fj_proj_node_init(fj_proj_node* n) {
    memset(n, 0, sizeof(*n));
    n->first_child = -1;
    n->next_sibling = -1;
}

void fj_proj_init(fj_proj* proj) {
    memset(proj, 0, sizeof(*proj));
    fj_proj_node_init(&proj->nodes[0]);
    proj->node_count = 1;
    proj->field_count = 0;
    proj->all_mask = 0;
}

fj_status fj_proj_add_compiled(fj_proj* proj, const fj_path* path, uint32_t* out_field_idx) {
    if (!proj || !path) return FJ_ERR_SYNTAX;
    if (proj->node_count == 0) {
        fj_proj_init(proj);
    }
    if (proj->field_count >= FJ_PROJ_MAX_FIELDS) {
        return FJ_ERR_BUFFER_TOO_SMALL;
    }

    uint32_t field_idx = proj->field_count;
    uint64_t bit = 1ULL << field_idx;

    int16_t cur_idx = 0;
    uint32_t orig_node_count = proj->node_count;

    // First verify we have room and walk/insert segments
    for (uint32_t i = 0; i < path->count; i++) {
        const fj_path_seg* seg = &path->segs[i];
        fj_proj_node* cur = &proj->nodes[cur_idx];

        int16_t matched = -1;
        for (int16_t ch = cur->first_child; ch >= 0; ch = proj->nodes[ch].next_sibling) {
            const fj_proj_node* cn = &proj->nodes[ch];
            if (cn->kind != seg->kind) continue;
            if (seg->kind == FJ_SEG_KEY) {
                if (cn->key_len == seg->u.key.len &&
                    memcmp(cn->key_ptr, seg->u.key.ptr, cn->key_len) == 0) {
                    matched = ch;
                    break;
                }
            } else {
                if (cn->index == seg->u.index) {
                    matched = ch;
                    break;
                }
            }
        }

        if (matched < 0) {
            if (proj->node_count >= FJ_PROJ_MAX_NODES) {
                // Roll back newly allocated nodes if out of space
                // (Existing sibling pointers to >= orig_node_count are cleaned up)
                for (uint32_t k = 0; k < orig_node_count; k++) {
                    if (proj->nodes[k].first_child >= (int16_t)orig_node_count) {
                        int16_t c = proj->nodes[k].first_child;
                        while (c >= (int16_t)orig_node_count) c = proj->nodes[c].next_sibling;
                        proj->nodes[k].first_child = c;
                    }
                    if (proj->nodes[k].next_sibling >= (int16_t)orig_node_count) {
                        int16_t c = proj->nodes[k].next_sibling;
                        while (c >= (int16_t)orig_node_count) c = proj->nodes[c].next_sibling;
                        proj->nodes[k].next_sibling = c;
                    }
                }
                proj->node_count = orig_node_count;
                return FJ_ERR_BUFFER_TOO_SMALL;
            }
            int16_t new_idx = (int16_t)proj->node_count++;
            fj_proj_node* nn = &proj->nodes[new_idx];
            fj_proj_node_init(nn);
            nn->kind = seg->kind;
            if (seg->kind == FJ_SEG_KEY) {
                nn->key_ptr = seg->u.key.ptr;
                nn->key_len = seg->u.key.len;
            } else {
                nn->index = seg->u.index;
            }
            nn->next_sibling = cur->first_child;
            cur->first_child = new_idx;
            matched = new_idx;
        }
        cur_idx = matched;
    }

    // Commit bitmasks along the path
    cur_idx = 0;
    proj->nodes[0].subtree_mask |= bit;
    for (uint32_t i = 0; i < path->count; i++) {
        const fj_path_seg* seg = &path->segs[i];
        fj_proj_node* cur = &proj->nodes[cur_idx];
        if (seg->kind == FJ_SEG_KEY) {
            cur->child_kind_mask |= 1u;
        } else {
            if ((cur->child_kind_mask & 2u) == 0 || seg->u.index > cur->max_index) {
                cur->max_index = seg->u.index;
            }
            cur->child_kind_mask |= 2u;
        }

        for (int16_t ch = cur->first_child; ch >= 0; ch = proj->nodes[ch].next_sibling) {
            const fj_proj_node* cn = &proj->nodes[ch];
            if (cn->kind != seg->kind) continue;
            if (seg->kind == FJ_SEG_KEY) {
                if (cn->key_len == seg->u.key.len &&
                    memcmp(cn->key_ptr, seg->u.key.ptr, cn->key_len) == 0) {
                    cur_idx = ch;
                    break;
                }
            } else if (cn->index == seg->u.index) {
                cur_idx = ch;
                break;
            }
        }
        proj->nodes[cur_idx].subtree_mask |= bit;
    }

    proj->nodes[cur_idx].leaf_mask |= bit;
    proj->field_count++;
    proj->all_mask |= bit;
    if (out_field_idx) *out_field_idx = field_idx;
    return FJ_OK;
}

fj_status fj_proj_add(fj_proj* proj, const char* expr, uint32_t* out_field_idx) {
    if (!proj || !expr) return FJ_ERR_SYNTAX;
    fj_path path;
    fj_status st;
    if (expr[0] == '/') {
        st = fj_path_compile_pointer(expr, strlen(expr), &path);
    } else {
        st = fj_path_compile(expr, &path);
    }
    if (st != FJ_OK) return st;
    return fj_proj_add_compiled(proj, &path, out_field_idx);
}

fj_status fj_proj_compile(const char* const* exprs, uint32_t count, fj_proj* out_proj) {
    if (!out_proj || (count > 0 && !exprs)) return FJ_ERR_SYNTAX;
    fj_proj_init(out_proj);
    for (uint32_t i = 0; i < count; i++) {
        fj_status st = fj_proj_add(out_proj, exprs[i], NULL);
        if (st != FJ_OK) return st;
    }
    return FJ_OK;
}

static void fj_proj_record_leaf(uint64_t leaf_mask, fj_type type, fj_str raw,
                                fj_proj_field* out_fields, uint64_t* found_mask) {
    uint64_t m = leaf_mask;
    while (m != 0) {
#if defined(__GNUC__) || defined(__clang__)
        uint32_t idx = (uint32_t)__builtin_ctzll(m);
#else
        uint32_t idx = 0;
        while (((m >> idx) & 1ULL) == 0) idx++;
#endif
        out_fields[idx].type = type;
        out_fields[idx].raw = raw;
        out_fields[idx].found = true;
        m &= (m - 1ULL);
    }
    *found_mask |= leaf_mask;
}

static int16_t fj_proj_match_obj_child(const fj_proj* proj, const fj_proj_node* node, fj_str key) {
    bool has_esc = (key.flags & FJ_STR_HAS_ESCAPE) != 0;
    char scratch[256];
    const char* kp = key.ptr;
    uint32_t klen = key.len;

    if (has_esc) {
        fj_str decoded;
        if (fj_unescape_str_copy(key, scratch, sizeof(scratch), &decoded) != FJ_OK) {
            return -1;
        }
        kp = decoded.ptr;
        klen = decoded.len;
    }

    uint32_t parsed_idx = 0;
    bool idx_parsed = false;
    bool idx_valid = false;

    for (int16_t ch = node->first_child; ch >= 0; ch = proj->nodes[ch].next_sibling) {
        const fj_proj_node* cn = &proj->nodes[ch];
        if (cn->kind == FJ_SEG_KEY) {
            if (cn->key_len == klen && memcmp(cn->key_ptr, kp, klen) == 0) {
                return ch;
            }
        } else if (node->child_kind_mask & 2u) {
            // Support JSON Pointer numeric segments matching numeric object keys
            if (!idx_parsed) {
                idx_valid = fj_parse_u32_exact(kp, kp + klen, &parsed_idx);
                idx_parsed = true;
            }
            if (idx_valid && cn->index == parsed_idx) {
                return ch;
            }
        }
    }
    return -1;
}

static fj_status fj_proj_exec_node(fj_scanner* s, const fj_proj* proj, int16_t node_idx,
                                   fj_proj_field* out_fields, uint64_t* found_mask,
                                   bool allow_abandon) {
    const fj_proj_node* node = &proj->nodes[node_idx];

    fj_type t;
    fj_status st = fj_peek_type(s, &t);
    if (st != FJ_OK) return st;

    // Pure leaf node: capture directly without descending
    if (node->first_child < 0) {
        fj_str raw = {NULL, 0, FJ_STR_NONE};
        if (t == FJ_TYPE_STRING) {
            st = fj_get_raw_str(s, &raw);
        } else {
            st = fj_get_raw_value(s, &raw);
        }
        if (st != FJ_OK) return st;
        if (node->leaf_mask != 0) {
            fj_proj_record_leaf(node->leaf_mask, t, raw, out_fields, found_mask);
        }
        return FJ_OK;
    }

    // Interior node with object children
    if (t == FJ_TYPE_OBJECT && (node->child_kind_mask & (1u | 2u))) {
        fj_obj obj;
        st = fj_obj_begin(s, &obj);
        if (st != FJ_OK) return st;
        const char* val_start = s->cur - 1; // exact '{' position

        uint64_t children_mask = node->subtree_mask & ~node->leaf_mask;
        bool fast_mode = (s->mode == FJ_MODE_FAST);
        fj_str key;

        while ((st = fj_obj_next(s, &obj, &key)) == FJ_OK) {
            int16_t ch = fj_proj_match_obj_child(proj, node, key);
            if (ch < 0) continue; // next fj_obj_next auto-skips pending value

            st = fj_proj_exec_node(s, proj, ch, out_fields, found_mask, allow_abandon);
            if (st != FJ_OK) return st;

            if (fast_mode) {
                if (allow_abandon && *found_mask == proj->all_mask) {
                    return FJ_OK;
                }
                if (node->leaf_mask == 0 && ((*found_mask & children_mask) == children_mask)) {
                    return fj_obj_skip_rest(s, &obj);
                }
            }
        }
        if (st != FJ_END) return st;

        if (node->leaf_mask != 0) {
            fj_str raw = {val_start, (uint32_t)(s->cur - val_start), FJ_STR_NONE};
            fj_proj_record_leaf(node->leaf_mask, FJ_TYPE_OBJECT, raw, out_fields, found_mask);
        }
        return FJ_OK;
    }

    // Interior node with array children
    if (t == FJ_TYPE_ARRAY && (node->child_kind_mask & 2u)) {
        fj_arr arr;
        st = fj_arr_begin(s, &arr);
        if (st != FJ_OK) return st;
        const char* val_start = s->cur - 1; // exact '[' position

        uint64_t children_mask = node->subtree_mask & ~node->leaf_mask;
        bool fast_mode = (s->mode == FJ_MODE_FAST);
        uint32_t idx = 0;

        while ((st = fj_arr_next(s, &arr)) == FJ_OK) {
            if (idx > node->max_index) {
                if (fast_mode && allow_abandon && *found_mask == proj->all_mask) {
                    return FJ_OK;
                }
                st = fj_arr_skip_rest(s, &arr);
                if (st != FJ_OK) return st;
                goto arr_done;
            }

            int16_t matched = -1;
            for (int16_t ch = node->first_child; ch >= 0; ch = proj->nodes[ch].next_sibling) {
                const fj_proj_node* cn = &proj->nodes[ch];
                if (cn->kind == FJ_SEG_INDEX && cn->index == idx) {
                    matched = ch;
                    break;
                }
            }

            if (matched >= 0) {
                st = fj_proj_exec_node(s, proj, matched, out_fields, found_mask, allow_abandon);
                if (st != FJ_OK) return st;

                if (fast_mode) {
                    if (allow_abandon && *found_mask == proj->all_mask) {
                        return FJ_OK;
                    }
                    if (node->leaf_mask == 0 && ((*found_mask & children_mask) == children_mask)) {
                        return fj_arr_skip_rest(s, &arr);
                    }
                }
            }
            idx++;
        }
        if (st != FJ_END) return st;

    arr_done:
        if (node->leaf_mask != 0) {
            fj_str raw = {val_start, (uint32_t)(s->cur - val_start), FJ_STR_NONE};
            fj_proj_record_leaf(node->leaf_mask, FJ_TYPE_ARRAY, raw, out_fields, found_mask);
        }
        return FJ_OK;
    }

    // Type mismatch with child path expectations (e.g. null where object expected):
    // Capture leaf if this node itself is a target, otherwise skip cleanly.
    if (node->leaf_mask != 0) {
        fj_str raw = {NULL, 0, FJ_STR_NONE};
        st = (t == FJ_TYPE_STRING) ? fj_get_raw_str(s, &raw) : fj_get_raw_value(s, &raw);
        if (st != FJ_OK) return st;
        fj_proj_record_leaf(node->leaf_mask, t, raw, out_fields, found_mask);
        return FJ_OK;
    }

    return fj_skip_value(s);
}

fj_status fj_proj_exec(fj_scanner* s, const fj_proj* proj, fj_proj_field* out_fields) {
    if (!s || !proj || (proj->field_count > 0 && !out_fields)) return FJ_ERR_SYNTAX;
    for (uint32_t i = 0; i < proj->field_count; i++) {
        out_fields[i].type = FJ_TYPE_NULL;
        out_fields[i].raw.ptr = NULL;
        out_fields[i].raw.len = 0;
        out_fields[i].raw.flags = FJ_STR_NONE;
        out_fields[i].found = false;
    }
    if (proj->field_count == 0) {
        return fj_skip_value(s);
    }
    uint64_t found_mask = 0;
    return fj_proj_exec_node(s, proj, 0, out_fields, &found_mask, false);
}

fj_status fj_proj_exec_root(fj_scanner* s, const fj_proj* proj, fj_proj_field* out_fields) {
    if (!s || !proj || (proj->field_count > 0 && !out_fields)) return FJ_ERR_SYNTAX;
    for (uint32_t i = 0; i < proj->field_count; i++) {
        out_fields[i].type = FJ_TYPE_NULL;
        out_fields[i].raw.ptr = NULL;
        out_fields[i].raw.len = 0;
        out_fields[i].raw.flags = FJ_STR_NONE;
        out_fields[i].found = false;
    }
    if (proj->field_count == 0) {
        fj_status st = fj_skip_value(s);
        if (st != FJ_OK) return st;
        return (s->mode == FJ_MODE_STRICT) ? fj_finish_root(s) : FJ_OK;
    }
    uint64_t found_mask = 0;
    bool allow_abandon = (s->mode == FJ_MODE_FAST);
    fj_status st = fj_proj_exec_node(s, proj, 0, out_fields, &found_mask, allow_abandon);
    if (st != FJ_OK) return st;
    if (s->mode == FJ_MODE_STRICT) {
        return fj_finish_root(s);
    }
    return FJ_OK;
}
