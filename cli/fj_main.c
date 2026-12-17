#define _POSIX_C_SOURCE 200809L

#include "fastjson.h"
#include "fastjson_io.h"
#include "fastjson_path.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double fj_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void fj_print_usage(FILE* out) {
    fprintf(out,
        "fj - fastjson zero-DOM JSON / JSONL CLI\n"
        "\n"
        "Usage:\n"
        "  fj get      [options] <file|-> <path>\n"
        "  fj extract  [options] <file|-> --fields p1,p2,...\n"
        "  fj validate [options] <file|->\n"
        "  fj stats    [options] <file|->\n"
        "  fj bench    [options] <file>\n"
        "\n"
        "Common options:\n"
        "  --mode fast|strict      Parser mode (default: strict)\n"
        "  --jsonl                 Stream input as newline-delimited JSON (NDJSON)\n"
        "  --max-line-bytes N      Max JSONL line size in bytes (default: 64 MiB)\n"
        "  -q, --quiet             Suppress summary messages (errors still go to stderr)\n"
        "  -V, --version           Print version information\n"
        "\n"
        "Subcommand options:\n"
        "  get:\n"
        "    -r, --raw             Print unescaped string without quotes (default: JSON)\n"
        "    --json                Print raw JSON representation (default)\n"
        "    --max-rows N          Stop after N matched JSONL rows\n"
        "  extract:\n"
        "    --fields p1,p2,...    Comma-separated paths (dot/bracket or /json/pointer)\n"
        "    --root <path>         Navigate to array/object at <path> before extracting\n"
        "    --where <path>=<val>  Filter rows where <path> equals <val>\n"
        "    --tsv                 Tab-separated output (default)\n"
        "    --csv                 RFC 4180 CSV output\n"
        "    --header              Print header row with field names\n"
        "    --max-rows N          Stop after emitting N rows\n"
        "    --max-output-bytes N  Stop after writing N bytes\n"
        "  bench:\n"
        "    --op skip|walk        Benchmark operation (default: walk)\n"
        "    --iters N             Number of benchmark iterations (default: 10)\n"
    );
}

static bool fj_parse_u64_arg(const char* s, uint64_t* out) {
    if (!s || *s == '\0') return false;
    char* end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (!end || *end != '\0') return false;
    *out = (uint64_t)v;
    return true;
}

// ============================================================================
// Buffered Output + Scratch Helpers
// ============================================================================

typedef struct {
    char*  data;
    size_t cap;
} fj_scratch;

static char* fj_scratch_ensure(fj_scratch* sc, size_t need) {
    if (need <= sc->cap) return sc->data;
    size_t new_cap = sc->cap ? sc->cap : 4096u;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2u) return NULL;
        new_cap *= 2u;
    }
    char* next = (char*)realloc(sc->data, new_cap);
    if (!next) return NULL;
    sc->data = next;
    sc->cap = new_cap;
    return next;
}

static void fj_scratch_free(fj_scratch* sc) {
    free(sc->data);
    sc->data = NULL;
    sc->cap = 0;
}

// Decode a projected string field (zero-copy when no escapes, else decode into scratch)
static fj_status fj_decode_field_str(const fj_proj_field* f, fj_scratch* sc, fj_str* out) {
    if (!(f->raw.flags & FJ_STR_HAS_ESCAPE)) {
        *out = f->raw;
        return FJ_OK;
    }
    char* dst = fj_scratch_ensure(sc, (size_t)f->raw.len + 1u);
    if (!dst) return FJ_ERR_OOM;
    return fj_unescape_str_copy(f->raw, dst, sc->cap, out);
}

static size_t fj_write_tsv_cell(FILE* out, const fj_proj_field* f, fj_scratch* sc, fj_status* out_st) {
    *out_st = FJ_OK;
    if (!f->found || f->type == FJ_TYPE_NULL) {
        return 0;
    }
    if (f->type == FJ_TYPE_STRING) {
        fj_str s;
        fj_status st = fj_decode_field_str(f, sc, &s);
        if (st != FJ_OK) {
            *out_st = st;
            return 0;
        }
        // Fast scan: if no \t, \n, \r, write directly in one fwrite
        size_t written = 0;
        const char* p = s.ptr;
        const char* end = s.ptr + s.len;
        const char* chunk = p;
        while (p < end) {
            unsigned char c = (unsigned char)*p;
            if (c == '\t' || c == '\n' || c == '\r') {
                if (p > chunk) {
                    written += fwrite(chunk, 1, (size_t)(p - chunk), out);
                }
                const char* rep = (c == '\t') ? "\\t" : (c == '\n' ? "\\n" : "\\r");
                written += fwrite(rep, 1, 2, out);
                p++;
                chunk = p;
            } else {
                p++;
            }
        }
        if (end > chunk) {
            written += fwrite(chunk, 1, (size_t)(end - chunk), out);
        }
        return written;
    }
    if (f->raw.len > 0) {
        return fwrite(f->raw.ptr, 1, f->raw.len, out);
    }
    return 0;
}

static size_t fj_write_csv_cell(FILE* out, const fj_proj_field* f, fj_scratch* sc, fj_status* out_st) {
    *out_st = FJ_OK;
    if (!f->found || f->type == FJ_TYPE_NULL) {
        return 0;
    }
    fj_str s = f->raw;
    if (f->type == FJ_TYPE_STRING) {
        fj_status st = fj_decode_field_str(f, sc, &s);
        if (st != FJ_OK) {
            *out_st = st;
            return 0;
        }
    }
    bool needs_quote = false;
    for (uint32_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c == ',' || c == '"' || c == '\n' || c == '\r') {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote) {
        return s.len ? fwrite(s.ptr, 1, s.len, out) : 0;
    }
    size_t written = 0;
    fputc('"', out);
    written++;
    const char* p = s.ptr;
    const char* end = s.ptr + s.len;
    const char* chunk = p;
    while (p < end) {
        if (*p == '"') {
            if (p > chunk) written += fwrite(chunk, 1, (size_t)(p - chunk), out);
            written += fwrite("\"\"", 1, 2, out);
            p++;
            chunk = p;
        } else {
            p++;
        }
    }
    if (end > chunk) written += fwrite(chunk, 1, (size_t)(end - chunk), out);
    fputc('"', out);
    written++;
    return written;
}

static bool fj_field_equals_str(const fj_proj_field* f, const char* target, size_t target_len,
                                fj_scratch* sc) {
    if (!f->found) return false;
    if (f->type == FJ_TYPE_STRING) {
        fj_str s;
        if (fj_decode_field_str(f, sc, &s) != FJ_OK) return false;
        return (size_t)s.len == target_len && memcmp(s.ptr, target, target_len) == 0;
    }
    return (size_t)f->raw.len == target_len && memcmp(f->raw.ptr, target, target_len) == 0;
}

// Open single input either via mmap (for regular files) or fj_buf (for stdin/pipes)
typedef struct {
    bool    use_mmap;
    fj_mmap mm;
    fj_buf  buf;
    const char* data;
    size_t  len;
} fj_single_input;

static fj_status fj_single_input_open(const char* path, bool writable_cow, fj_single_input* out) {
    memset(out, 0, sizeof(*out));
    if (path && !(path[0] == '-' && path[1] == '\0')) {
        if (fj_mmap_open(path, writable_cow, &out->mm) == FJ_OK) {
            out->use_mmap = true;
            out->data = out->mm.data;
            out->len = out->mm.len;
            return FJ_OK;
        }
    }
    fj_status st = fj_buf_read_file(path, &out->buf);
    if (st != FJ_OK) return st;
    out->use_mmap = false;
    out->data = out->buf.data;
    out->len = out->buf.len;
    return FJ_OK;
}

static void fj_single_input_init_scanner(fj_scanner* s, fj_single_input* in, fj_mode mode) {
    if (in->use_mmap) {
        fj_mmap_init_scanner(s, &in->mm, mode);
    } else {
        fj_buf_init_scanner(s, &in->buf, mode);
    }
}

static void fj_single_input_close(fj_single_input* in) {
    if (in->use_mmap) {
        fj_mmap_close(&in->mm);
    } else {
        fj_buf_free(&in->buf);
    }
    memset(in, 0, sizeof(*in));
}

// ============================================================================
// Subcommand: get
// ============================================================================

static int fj_emit_get_value(fj_scanner* s, bool raw_output, fj_scratch* sc) {
    fj_type t;
    fj_status st = fj_peek_type(s, &t);
    if (st != FJ_OK) return -1;

    if (raw_output && t == FJ_TYPE_STRING) {
        fj_str raw_s;
        st = fj_get_raw_str(s, &raw_s);
        if (st != FJ_OK) return -1;
        if (!(raw_s.flags & FJ_STR_HAS_ESCAPE)) {
            if (raw_s.len > 0) fwrite(raw_s.ptr, 1, raw_s.len, stdout);
        } else {
            char* dst = fj_scratch_ensure(sc, (size_t)raw_s.len + 1u);
            if (!dst) return -1;
            fj_str dec;
            st = fj_unescape_str_copy(raw_s, dst, sc->cap, &dec);
            if (st != FJ_OK) return -1;
            if (dec.len > 0) fwrite(dec.ptr, 1, dec.len, stdout);
        }
        fputc('\n', stdout);
        return 0;
    }

    fj_str raw;
    st = fj_get_raw_value(s, &raw);
    if (st != FJ_OK) return -1;
    if (raw.len > 0) fwrite(raw.ptr, 1, raw.len, stdout);
    fputc('\n', stdout);
    return 0;
}

static int cmd_get(int argc, char** argv) {
    fj_mode mode = FJ_MODE_STRICT;
    bool jsonl = false;
    bool raw_out = false;
    uint64_t max_rows = 0;
    size_t max_line_bytes = FJ_JSONL_DEFAULT_MAX_LINE;
    const char* file_path = NULL;
    const char* query_expr = NULL;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--jsonl") == 0) {
            jsonl = true;
        } else if (strcmp(a, "-r") == 0 || strcmp(a, "--raw") == 0) {
            raw_out = true;
        } else if (strcmp(a, "--json") == 0) {
            raw_out = false;
        } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char* m = argv[++i];
            if (strcmp(m, "fast") == 0) mode = FJ_MODE_FAST;
            else if (strcmp(m, "strict") == 0) mode = FJ_MODE_STRICT;
            else { fprintf(stderr, "fj get: unknown mode '%s'\n", m); return 2; }
        } else if (strcmp(a, "--max-rows") == 0 && i + 1 < argc) {
            if (!fj_parse_u64_arg(argv[++i], &max_rows)) {
                fprintf(stderr, "fj get: invalid --max-rows\n");
                return 2;
            }
        } else if (strcmp(a, "--max-line-bytes") == 0 && i + 1 < argc) {
            uint64_t v = 0;
            if (!fj_parse_u64_arg(argv[++i], &v) || v == 0) {
                fprintf(stderr, "fj get: invalid --max-line-bytes\n");
                return 2;
            }
            max_line_bytes = (size_t)v;
        } else if (strcmp(a, "-q") == 0 || strcmp(a, "--quiet") == 0) {
            // accepted common flag
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "fj get: unknown option '%s'\n", a);
            return 2;
        } else if (!file_path) {
            file_path = a;
        } else if (!query_expr) {
            query_expr = a;
        } else {
            fprintf(stderr, "fj get: unexpected argument '%s'\n", a);
            return 2;
        }
    }

    if (!file_path || !query_expr) {
        fprintf(stderr, "Usage: fj get [options] <file|-> <path>\n");
        return 2;
    }

    fj_path path;
    fj_status pst = (query_expr[0] == '/')
        ? fj_path_compile_pointer(query_expr, strlen(query_expr), &path)
        : fj_path_compile(query_expr, &path);
    if (pst != FJ_OK) {
        fprintf(stderr, "fj get: invalid path '%s': %s\n", query_expr, fj_status_str(pst));
        return 2;
    }

    fj_scratch sc = {NULL, 0};

    if (!jsonl) {
        fj_single_input in;
        fj_status st = fj_single_input_open(file_path, false, &in);
        if (st != FJ_OK) {
            fprintf(stderr, "fj get: cannot read '%s': %s\n", file_path, fj_status_str(st));
            return 2;
        }
        fj_scanner s;
        fj_single_input_init_scanner(&s, &in, mode);

        st = fj_find_compiled(&s, &path);
        int rc = 0;
        if (st == FJ_ERR_NOT_FOUND || st == FJ_ERR_TYPE_MISMATCH) {
            rc = 1;
        } else if (st != FJ_OK) {
            fprintf(stderr, "fj get: parse error at offset %zu: %s\n", s.err_offset, fj_status_str(st));
            rc = 2;
        } else {
            if (fj_emit_get_value(&s, raw_out, &sc) != 0) {
                fprintf(stderr, "fj get: parse error at offset %zu: %s\n", s.err_offset, fj_status_str(s.err));
                rc = 2;
            }
        }

        fj_scratch_free(&sc);
        fj_single_input_close(&in);
        return rc;
    }

    // JSONL streaming mode
    fj_jsonl_reader r;
    fj_status st = fj_jsonl_open_file(file_path, 0, max_line_bytes, &r);
    if (st != FJ_OK) {
        fprintf(stderr, "fj get: cannot open '%s': %s\n", file_path, fj_status_str(st));
        return 2;
    }

    fj_jsonl_line line;
    uint64_t emitted = 0;
    int rc = 0;
    while ((st = fj_jsonl_next(&r, &line)) == FJ_OK) {
        fj_scanner s;
        fj_jsonl_init_scanner(&s, &line, mode);
        fj_status fst = fj_find_compiled(&s, &path);
        if (fst == FJ_OK) {
            if (fj_emit_get_value(&s, raw_out, &sc) != 0) {
                fprintf(stderr, "fj get: line %llu offset %zu: %s\n",
                        (unsigned long long)line.line_no, s.err_offset, fj_status_str(s.err));
                rc = 2;
                break;
            }
            emitted++;
            if (max_rows > 0 && emitted >= max_rows) break;
        } else if (fst != FJ_ERR_NOT_FOUND && fst != FJ_ERR_TYPE_MISMATCH) {
            fprintf(stderr, "fj get: line %llu offset %zu: %s\n",
                    (unsigned long long)line.line_no, s.err_offset, fj_status_str(fst));
            rc = 2;
            break;
        }
    }

    if (rc == 0 && st != FJ_OK && st != FJ_END) {
        fprintf(stderr, "fj get: stream error at line %llu: %s\n",
                (unsigned long long)r.line_no, fj_status_str(st));
        rc = 2;
    }

    fj_scratch_free(&sc);
    fj_jsonl_close(&r);
    return rc;
}

// ============================================================================
// Subcommand: extract (1-pass multi-field TSV/CSV)
// ============================================================================

static int fj_emit_proj_row(const fj_proj_field* fields, uint32_t out_count, bool csv,
                            fj_scratch* sc, uint64_t* total_bytes) {
    char sep = csv ? ',' : '\t';
    size_t row_bytes = 0;
    for (uint32_t i = 0; i < out_count; i++) {
        if (i > 0) {
            fputc(sep, stdout);
            row_bytes++;
        }
        fj_status st = FJ_OK;
        row_bytes += csv
            ? fj_write_csv_cell(stdout, &fields[i], sc, &st)
            : fj_write_tsv_cell(stdout, &fields[i], sc, &st);
        if (st != FJ_OK) return -1;
    }
    fputc('\n', stdout);
    row_bytes++;
    *total_bytes += row_bytes;
    return 0;
}

static int cmd_extract(int argc, char** argv) {
    fj_mode mode = FJ_MODE_STRICT;
    bool jsonl = false;
    bool csv = false;
    bool print_header = false;
    uint64_t max_rows = 0;
    uint64_t max_out_bytes = 0;
    size_t max_line_bytes = FJ_JSONL_DEFAULT_MAX_LINE;
    const char* file_path = NULL;
    const char* fields_arg = NULL;
    const char* root_expr = NULL;
    const char* where_arg = NULL;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--jsonl") == 0) {
            jsonl = true;
        } else if (strcmp(a, "--tsv") == 0) {
            csv = false;
        } else if (strcmp(a, "--csv") == 0) {
            csv = true;
        } else if (strcmp(a, "--header") == 0) {
            print_header = true;
        } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char* m = argv[++i];
            if (strcmp(m, "fast") == 0) mode = FJ_MODE_FAST;
            else if (strcmp(m, "strict") == 0) mode = FJ_MODE_STRICT;
            else { fprintf(stderr, "fj extract: unknown mode '%s'\n", m); return 2; }
        } else if (strcmp(a, "--fields") == 0 && i + 1 < argc) {
            fields_arg = argv[++i];
        } else if (strcmp(a, "--root") == 0 && i + 1 < argc) {
            root_expr = argv[++i];
        } else if (strcmp(a, "--where") == 0 && i + 1 < argc) {
            where_arg = argv[++i];
        } else if (strcmp(a, "--max-rows") == 0 && i + 1 < argc) {
            if (!fj_parse_u64_arg(argv[++i], &max_rows)) {
                fprintf(stderr, "fj extract: invalid --max-rows\n");
                return 2;
            }
        } else if (strcmp(a, "--max-output-bytes") == 0 && i + 1 < argc) {
            if (!fj_parse_u64_arg(argv[++i], &max_out_bytes)) {
                fprintf(stderr, "fj extract: invalid --max-output-bytes\n");
                return 2;
            }
        } else if (strcmp(a, "--max-line-bytes") == 0 && i + 1 < argc) {
            uint64_t v = 0;
            if (!fj_parse_u64_arg(argv[++i], &v) || v == 0) {
                fprintf(stderr, "fj extract: invalid --max-line-bytes\n");
                return 2;
            }
            max_line_bytes = (size_t)v;
        } else if (strcmp(a, "-q") == 0 || strcmp(a, "--quiet") == 0) {
            // accepted common flag
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "fj extract: unknown option '%s'\n", a);
            return 2;
        } else if (!file_path) {
            file_path = a;
        } else {
            fprintf(stderr, "fj extract: unexpected argument '%s'\n", a);
            return 2;
        }
    }

    if (!file_path || !fields_arg || *fields_arg == '\0') {
        fprintf(stderr, "Usage: fj extract [options] <file|-> --fields p1,p2,...\n");
        return 2;
    }

    // Split --fields into mutable copy (so fj_proj slices stay valid)
    char* fields_copy = strdup(fields_arg);
    if (!fields_copy) return 2;

    const char* field_names[FJ_PROJ_MAX_FIELDS];
    uint32_t out_count = 0;
    char* p = fields_copy;
    while (*p != '\0') {
        if (out_count >= FJ_PROJ_MAX_FIELDS - 1) {
            fprintf(stderr, "fj extract: too many fields (max %d)\n", FJ_PROJ_MAX_FIELDS - 1);
            free(fields_copy);
            return 2;
        }
        field_names[out_count++] = p;
        char* comma = strchr(p, ',');
        if (!comma) break;
        *comma = '\0';
        p = comma + 1;
    }

    fj_proj proj;
    fj_status pst = fj_proj_compile(field_names, out_count, &proj);
    if (pst != FJ_OK) {
        fprintf(stderr, "fj extract: invalid field path: %s\n", fj_status_str(pst));
        free(fields_copy);
        return 2;
    }

    // Optional --where path=val compiled into the same 1-pass projection trie
    bool has_where = false;
    uint32_t where_idx = 0;
    char* where_copy = NULL;
    const char* where_val = NULL;
    size_t where_val_len = 0;
    if (where_arg) {
        where_copy = strdup(where_arg);
        if (!where_copy) { free(fields_copy); return 2; }
        char* eq = strchr(where_copy, '=');
        if (!eq || eq == where_copy) {
            fprintf(stderr, "fj extract: --where requires <path>=<value>\n");
            free(where_copy);
            free(fields_copy);
            return 2;
        }
        *eq = '\0';
        where_val = eq + 1;
        where_val_len = strlen(where_val);
        pst = fj_proj_add(&proj, where_copy, &where_idx);
        if (pst != FJ_OK) {
            fprintf(stderr, "fj extract: invalid --where path '%s': %s\n",
                    where_copy, fj_status_str(pst));
            free(where_copy);
            free(fields_copy);
            return 2;
        }
        has_where = true;
    }

    fj_path root_path;
    if (root_expr) {
        pst = (root_expr[0] == '/')
            ? fj_path_compile_pointer(root_expr, strlen(root_expr), &root_path)
            : fj_path_compile(root_expr, &root_path);
        if (pst != FJ_OK) {
            fprintf(stderr, "fj extract: invalid --root path '%s': %s\n",
                    root_expr, fj_status_str(pst));
            free(where_copy);
            free(fields_copy);
            return 2;
        }
    }

    uint64_t total_bytes = 0;
    uint64_t emitted = 0;
    fj_scratch sc = {NULL, 0};
    fj_proj_field fields[FJ_PROJ_MAX_FIELDS];

    if (print_header) {
        char sep = csv ? ',' : '\t';
        for (uint32_t i = 0; i < out_count; i++) {
            if (i > 0) { fputc(sep, stdout); total_bytes++; }
            size_t n = strlen(field_names[i]);
            total_bytes += fwrite(field_names[i], 1, n, stdout);
        }
        fputc('\n', stdout);
        total_bytes++;
    }

    int rc = 0;

    if (jsonl) {
        fj_jsonl_reader r;
        fj_status st = fj_jsonl_open_file(file_path, 0, max_line_bytes, &r);
        if (st != FJ_OK) {
            fprintf(stderr, "fj extract: cannot open '%s': %s\n", file_path, fj_status_str(st));
            rc = 2;
        } else {
            fj_jsonl_line line;
            while ((st = fj_jsonl_next(&r, &line)) == FJ_OK) {
                fj_scanner s;
                fj_jsonl_init_scanner(&s, &line, mode);
                fj_status est = fj_proj_exec_root(&s, &proj, fields);
                if (est != FJ_OK) {
                    fprintf(stderr, "fj extract: line %llu offset %zu: %s\n",
                            (unsigned long long)line.line_no, s.err_offset, fj_status_str(est));
                    rc = 2;
                    break;
                }
                if (has_where && !fj_field_equals_str(&fields[where_idx], where_val, where_val_len, &sc)) {
                    continue;
                }
                if (fj_emit_proj_row(fields, out_count, csv, &sc, &total_bytes) != 0) {
                    rc = 2;
                    break;
                }
                emitted++;
                if ((max_rows > 0 && emitted >= max_rows) ||
                    (max_out_bytes > 0 && total_bytes >= max_out_bytes)) {
                    break;
                }
            }
            if (rc == 0 && st != FJ_OK && st != FJ_END) {
                fprintf(stderr, "fj extract: stream error at line %llu: %s\n",
                        (unsigned long long)r.line_no, fj_status_str(st));
                rc = 2;
            }
            fj_jsonl_close(&r);
        }
    } else {
        fj_single_input in;
        fj_status st = fj_single_input_open(file_path, false, &in);
        if (st != FJ_OK) {
            fprintf(stderr, "fj extract: cannot read '%s': %s\n", file_path, fj_status_str(st));
            rc = 2;
        } else {
            fj_scanner s;
            fj_single_input_init_scanner(&s, &in, mode);

            if (root_expr) {
                st = fj_find_compiled(&s, &root_path);
                if (st != FJ_OK) {
                    fprintf(stderr, "fj extract: --root '%s': %s\n", root_expr, fj_status_str(st));
                    rc = (st == FJ_ERR_NOT_FOUND) ? 1 : 2;
                }
            }

            if (rc == 0) {
                fj_type t;
                st = fj_peek_type(&s, &t);
                if (st != FJ_OK) {
                    fprintf(stderr, "fj extract: parse error at offset %zu: %s\n",
                            s.err_offset, fj_status_str(st));
                    rc = 2;
                } else if (t == FJ_TYPE_ARRAY) {
                    fj_arr arr;
                    st = fj_arr_begin(&s, &arr);
                    while (st == FJ_OK && (st = fj_arr_next(&s, &arr)) == FJ_OK) {
                        fj_status est = fj_proj_exec(&s, &proj, fields);
                        if (est != FJ_OK) {
                            fprintf(stderr, "fj extract: parse error at offset %zu: %s\n",
                                    s.err_offset, fj_status_str(est));
                            rc = 2;
                            break;
                        }
                        if (has_where && !fj_field_equals_str(&fields[where_idx], where_val, where_val_len, &sc)) {
                            continue;
                        }
                        if (fj_emit_proj_row(fields, out_count, csv, &sc, &total_bytes) != 0) {
                            rc = 2;
                            break;
                        }
                        emitted++;
                        if ((max_rows > 0 && emitted >= max_rows) ||
                            (max_out_bytes > 0 && total_bytes >= max_out_bytes)) {
                            break;
                        }
                    }
                    if (rc == 0 && st != FJ_OK && st != FJ_END) {
                        fprintf(stderr, "fj extract: parse error at offset %zu: %s\n",
                                s.err_offset, fj_status_str(st));
                        rc = 2;
                    }
                    if (rc == 0 && mode == FJ_MODE_STRICT && !root_expr &&
                        max_rows == 0 && max_out_bytes == 0) {
                        st = fj_finish_root(&s);
                        if (st != FJ_OK) {
                            fprintf(stderr, "fj extract: offset %zu: %s\n",
                                    s.err_offset, fj_status_str(st));
                            rc = 2;
                        }
                    }
                } else {
                    fj_status est = root_expr
                        ? fj_proj_exec(&s, &proj, fields)
                        : fj_proj_exec_root(&s, &proj, fields);
                    if (est != FJ_OK) {
                        fprintf(stderr, "fj extract: parse error at offset %zu: %s\n",
                                s.err_offset, fj_status_str(est));
                        rc = 2;
                    } else if (!has_where || fj_field_equals_str(&fields[where_idx], where_val, where_val_len, &sc)) {
                        if (fj_emit_proj_row(fields, out_count, csv, &sc, &total_bytes) != 0) {
                            rc = 2;
                        }
                    }
                }
            }
            fj_single_input_close(&in);
        }
    }

    fj_scratch_free(&sc);
    free(where_copy);
    free(fields_copy);
    return rc;
}

// ============================================================================
// Subcommand: validate
// ============================================================================

static int cmd_validate(int argc, char** argv) {
    fj_mode mode = FJ_MODE_STRICT;
    bool jsonl = false;
    bool quiet = false;
    size_t max_line_bytes = FJ_JSONL_DEFAULT_MAX_LINE;
    const char* file_path = NULL;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--jsonl") == 0) {
            jsonl = true;
        } else if (strcmp(a, "--strict") == 0) {
            mode = FJ_MODE_STRICT;
        } else if (strcmp(a, "--fast") == 0) {
            mode = FJ_MODE_FAST;
        } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char* m = argv[++i];
            if (strcmp(m, "fast") == 0) mode = FJ_MODE_FAST;
            else if (strcmp(m, "strict") == 0) mode = FJ_MODE_STRICT;
            else { fprintf(stderr, "fj validate: unknown mode '%s'\n", m); return 2; }
        } else if (strcmp(a, "--max-line-bytes") == 0 && i + 1 < argc) {
            uint64_t v = 0;
            if (!fj_parse_u64_arg(argv[++i], &v) || v == 0) {
                fprintf(stderr, "fj validate: invalid --max-line-bytes\n");
                return 2;
            }
            max_line_bytes = (size_t)v;
        } else if (strcmp(a, "-q") == 0 || strcmp(a, "--quiet") == 0) {
            quiet = true;
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "fj validate: unknown option '%s'\n", a);
            return 2;
        } else if (!file_path) {
            file_path = a;
        } else {
            fprintf(stderr, "fj validate: unexpected argument '%s'\n", a);
            return 2;
        }
    }

    if (!file_path) {
        fprintf(stderr, "Usage: fj validate [options] <file|->\n");
        return 2;
    }

    double t0 = fj_now_ms();

    if (!jsonl) {
        fj_single_input in;
        fj_status st = fj_single_input_open(file_path, false, &in);
        if (st != FJ_OK) {
            fprintf(stderr, "fj validate: cannot read '%s': %s\n", file_path, fj_status_str(st));
            return 2;
        }
        fj_scanner s;
        fj_single_input_init_scanner(&s, &in, mode);
        st = fj_skip_value(&s);
        if (st == FJ_OK) st = fj_finish_root(&s);
        double ms = fj_now_ms() - t0;

        if (st != FJ_OK) {
            fprintf(stderr, "INVALID %s (offset %zu): %s\n",
                    file_path, s.err_offset, fj_status_str(st));
            fj_single_input_close(&in);
            return 1;
        }
        if (!quiet) {
            double mbs = (ms > 0.0) ? ((double)in.len / 1e6) / (ms / 1000.0) : 0.0;
            printf("VALID %s (%zu bytes, %.3f ms, %.1f MB/s, mode=%s)\n",
                   file_path, in.len, ms, mbs, mode == FJ_MODE_STRICT ? "strict" : "fast");
        }
        fj_single_input_close(&in);
        return 0;
    }

    fj_jsonl_reader r;
    fj_status st = fj_jsonl_open_file(file_path, 0, max_line_bytes, &r);
    if (st != FJ_OK) {
        fprintf(stderr, "fj validate: cannot open '%s': %s\n", file_path, fj_status_str(st));
        return 2;
    }

    fj_jsonl_line line;
    uint64_t records = 0;
    while ((st = fj_jsonl_next(&r, &line)) == FJ_OK) {
        fj_scanner s;
        fj_jsonl_init_scanner(&s, &line, mode);
        fj_status vst = fj_skip_value(&s);
        if (vst == FJ_OK) vst = fj_finish_root(&s);
        if (vst != FJ_OK) {
            fprintf(stderr, "INVALID %s line %llu (col %zu): %s\n",
                    file_path, (unsigned long long)line.line_no,
                    s.err_offset + 1u, fj_status_str(vst));
            fj_jsonl_close(&r);
            return 1;
        }
        records++;
    }

    if (st != FJ_END) {
        fprintf(stderr, "fj validate: stream error at line %llu: %s\n",
                (unsigned long long)r.line_no, fj_status_str(st));
        fj_jsonl_close(&r);
        return 2;
    }

    double ms = fj_now_ms() - t0;
    if (!quiet) {
        double mbs = (ms > 0.0) ? ((double)r.bytes_read / 1e6) / (ms / 1000.0) : 0.0;
        printf("VALID %s (%llu records, %llu bytes, %.3f ms, %.1f MB/s, mode=%s)\n",
               file_path, (unsigned long long)records, (unsigned long long)r.bytes_read,
               ms, mbs, mode == FJ_MODE_STRICT ? "strict" : "fast");
    }
    fj_jsonl_close(&r);
    return 0;
}

// ============================================================================
// Subcommand: stats & bench
// ============================================================================

typedef struct {
    uint64_t records;
    uint64_t values;
    uint64_t objects;
    uint64_t arrays;
    uint64_t strings;
    uint64_t numbers;
    uint64_t bools;
    uint64_t nulls;
    uint32_t max_depth;
} fj_scan_stats;

static fj_status fj_walk_stats(fj_scanner* s, fj_scan_stats* st_out) {
    struct {
        uint8_t is_obj;
        union {
            fj_obj obj;
            fj_arr arr;
        } u;
    } stack[FJ_DEFAULT_MAX_DEPTH + 16];
    int sp = 0;

    for (;;) {
        fj_val v;
        fj_status st = fj_read_val(s, &v);
        if (st != FJ_OK) return st;

        st_out->values++;
        switch (v.type) {
            case FJ_TYPE_OBJECT:
                st_out->objects++;
                if (sp >= (int)(FJ_DEFAULT_MAX_DEPTH + 16)) return FJ_ERR_MAX_DEPTH;
                stack[sp].is_obj = 1;
                st = fj_obj_begin(s, &stack[sp].u.obj);
                if (st != FJ_OK) return st;
                sp++;
                if ((uint32_t)sp > st_out->max_depth) st_out->max_depth = (uint32_t)sp;
                break;
            case FJ_TYPE_ARRAY:
                st_out->arrays++;
                if (sp >= (int)(FJ_DEFAULT_MAX_DEPTH + 16)) return FJ_ERR_MAX_DEPTH;
                stack[sp].is_obj = 0;
                st = fj_arr_begin(s, &stack[sp].u.arr);
                if (st != FJ_OK) return st;
                sp++;
                if ((uint32_t)sp > st_out->max_depth) st_out->max_depth = (uint32_t)sp;
                break;
            case FJ_TYPE_STRING: st_out->strings++; break;
            case FJ_TYPE_NUMBER: st_out->numbers++; break;
            case FJ_TYPE_BOOL:   st_out->bools++;   break;
            case FJ_TYPE_NULL:   st_out->nulls++;   break;
        }

        while (sp > 0) {
            if (stack[sp - 1].is_obj) {
                fj_str k;
                st = fj_obj_next(s, &stack[sp - 1].u.obj, &k);
                if (st == FJ_OK) break;
                if (st != FJ_END) return st;
                sp--;
            } else {
                st = fj_arr_next(s, &stack[sp - 1].u.arr);
                if (st == FJ_OK) break;
                if (st != FJ_END) return st;
                sp--;
            }
        }
        if (sp == 0) break;
    }

    if (s->mode == FJ_MODE_STRICT) {
        return fj_finish_root(s);
    }
    return FJ_OK;
}

static int cmd_stats(int argc, char** argv) {
    fj_mode mode = FJ_MODE_STRICT;
    bool jsonl = false;
    size_t max_line_bytes = FJ_JSONL_DEFAULT_MAX_LINE;
    const char* file_path = NULL;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--jsonl") == 0) {
            jsonl = true;
        } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char* m = argv[++i];
            if (strcmp(m, "fast") == 0) mode = FJ_MODE_FAST;
            else if (strcmp(m, "strict") == 0) mode = FJ_MODE_STRICT;
            else { fprintf(stderr, "fj stats: unknown mode '%s'\n", m); return 2; }
        } else if (strcmp(a, "--max-line-bytes") == 0 && i + 1 < argc) {
            uint64_t v = 0;
            if (!fj_parse_u64_arg(argv[++i], &v) || v == 0) return 2;
            max_line_bytes = (size_t)v;
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "fj stats: unknown option '%s'\n", a);
            return 2;
        } else if (!file_path) {
            file_path = a;
        } else {
            fprintf(stderr, "fj stats: unexpected argument '%s'\n", a);
            return 2;
        }
    }

    if (!file_path) {
        fprintf(stderr, "Usage: fj stats [options] <file|->\n");
        return 2;
    }

    fj_scan_stats st_acc;
    memset(&st_acc, 0, sizeof(st_acc));
    uint64_t total_bytes = 0;
    double t0 = fj_now_ms();

    if (!jsonl) {
        fj_single_input in;
        fj_status st = fj_single_input_open(file_path, false, &in);
        if (st != FJ_OK) {
            fprintf(stderr, "fj stats: cannot read '%s': %s\n", file_path, fj_status_str(st));
            return 2;
        }
        total_bytes = in.len;
        fj_scanner s;
        fj_single_input_init_scanner(&s, &in, mode);
        st = fj_walk_stats(&s, &st_acc);
        fj_single_input_close(&in);
        if (st != FJ_OK) {
            fprintf(stderr, "fj stats: parse error at offset %zu: %s\n", s.err_offset, fj_status_str(st));
            return 1;
        }
        st_acc.records = 1;
    } else {
        fj_jsonl_reader r;
        fj_status st = fj_jsonl_open_file(file_path, 0, max_line_bytes, &r);
        if (st != FJ_OK) {
            fprintf(stderr, "fj stats: cannot open '%s': %s\n", file_path, fj_status_str(st));
            return 2;
        }
        fj_jsonl_line line;
        while ((st = fj_jsonl_next(&r, &line)) == FJ_OK) {
            fj_scanner s;
            fj_jsonl_init_scanner(&s, &line, mode);
            fj_status wst = fj_walk_stats(&s, &st_acc);
            if (wst != FJ_OK) {
                fprintf(stderr, "fj stats: line %llu offset %zu: %s\n",
                        (unsigned long long)line.line_no, s.err_offset, fj_status_str(wst));
                fj_jsonl_close(&r);
                return 1;
            }
            st_acc.records++;
        }
        total_bytes = r.bytes_read;
        fj_jsonl_close(&r);
        if (st != FJ_END) {
            fprintf(stderr, "fj stats: stream error: %s\n", fj_status_str(st));
            return 2;
        }
    }

    double ms = fj_now_ms() - t0;
    double mbs = (ms > 0.0) ? ((double)total_bytes / 1e6) / (ms / 1000.0) : 0.0;
    printf("file:      %s\n", file_path);
    printf("mode:      %s%s\n", mode == FJ_MODE_STRICT ? "strict" : "fast", jsonl ? " (jsonl)" : "");
    printf("bytes:     %llu\n", (unsigned long long)total_bytes);
    printf("records:   %llu\n", (unsigned long long)st_acc.records);
    printf("values:    %llu (obj=%llu, arr=%llu, str=%llu, num=%llu, bool=%llu, null=%llu)\n",
           (unsigned long long)st_acc.values,
           (unsigned long long)st_acc.objects, (unsigned long long)st_acc.arrays,
           (unsigned long long)st_acc.strings, (unsigned long long)st_acc.numbers,
           (unsigned long long)st_acc.bools, (unsigned long long)st_acc.nulls);
    printf("max_depth: %u\n", st_acc.max_depth);
    printf("elapsed:   %.3f ms (%.1f MB/s)\n", ms, mbs);
    return 0;
}

static int cmp_double_asc(const void* a, const void* b) {
    double da = *(const double*)a;
    double db = *(const double*)b;
    return (da > db) - (da < db);
}

static int cmd_bench(int argc, char** argv) {
    fj_mode mode = FJ_MODE_FAST;
    bool jsonl = false;
    bool do_skip = false;
    uint64_t iters = 10;
    const char* file_path = NULL;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--jsonl") == 0) {
            jsonl = true;
        } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char* m = argv[++i];
            if (strcmp(m, "fast") == 0) mode = FJ_MODE_FAST;
            else if (strcmp(m, "strict") == 0) mode = FJ_MODE_STRICT;
            else { fprintf(stderr, "fj bench: unknown mode '%s'\n", m); return 2; }
        } else if (strcmp(a, "--op") == 0 && i + 1 < argc) {
            const char* op = argv[++i];
            if (strcmp(op, "skip") == 0) do_skip = true;
            else if (strcmp(op, "walk") == 0) do_skip = false;
            else { fprintf(stderr, "fj bench: unknown --op '%s'\n", op); return 2; }
        } else if (strcmp(a, "--iters") == 0 && i + 1 < argc) {
            if (!fj_parse_u64_arg(argv[++i], &iters) || iters == 0 || iters > 10000) {
                fprintf(stderr, "fj bench: invalid --iters\n");
                return 2;
            }
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "fj bench: unknown option '%s'\n", a);
            return 2;
        } else if (!file_path) {
            file_path = a;
        } else {
            fprintf(stderr, "fj bench: unexpected argument '%s'\n", a);
            return 2;
        }
    }

    if (!file_path) {
        fprintf(stderr, "Usage: fj bench [options] <file>\n");
        return 2;
    }

    fj_buf buf;
    fj_status st = fj_buf_read_file(file_path, &buf);
    if (st != FJ_OK) {
        fprintf(stderr, "fj bench: cannot read '%s': %s\n", file_path, fj_status_str(st));
        return 2;
    }

    double* times = (double*)malloc((size_t)iters * sizeof(double));
    if (!times) {
        fj_buf_free(&buf);
        return 2;
    }

    uint64_t last_values = 0;
    for (uint64_t it = 0; it < iters; it++) {
        fj_scan_stats st_acc;
        memset(&st_acc, 0, sizeof(st_acc));
        double t0 = fj_now_ms();

        if (!jsonl) {
            fj_scanner s;
            fj_init_padded(&s, buf.data, buf.len, mode, FJ_FLAG_NONE);
            st = do_skip ? fj_skip_value(&s) : fj_walk_stats(&s, &st_acc);
            if (st == FJ_OK && do_skip && mode == FJ_MODE_STRICT) st = fj_finish_root(&s);
        } else {
            const char* p = buf.data;
            const char* end = buf.data + buf.len;
            st = FJ_OK;
            while (p < end) {
                const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
                const char* lend = nl ? nl : end;
                size_t llen = (size_t)(lend - p);
                if (llen > 0 && p[llen - 1] == '\r') llen--;
                if (llen > 0) {
                    fj_scanner s;
                    fj_init_padded(&s, p, llen, mode, FJ_FLAG_NONE);
                    st = do_skip ? fj_skip_value(&s) : fj_walk_stats(&s, &st_acc);
                    if (st == FJ_OK && do_skip && mode == FJ_MODE_STRICT) st = fj_finish_root(&s);
                    if (st != FJ_OK) break;
                    st_acc.records++;
                }
                p = nl ? (nl + 1) : end;
            }
        }

        double dt = fj_now_ms() - t0;
        if (st != FJ_OK) {
            fprintf(stderr, "fj bench: parse error: %s\n", fj_status_str(st));
            free(times);
            fj_buf_free(&buf);
            return 1;
        }
        times[it] = dt;
        last_values = do_skip ? st_acc.records : st_acc.values;
    }

    qsort(times, (size_t)iters, sizeof(double), cmp_double_asc);
    double min_ms = times[0];
    double med_ms = times[iters / 2];
    double peak_mbs = (min_ms > 0.0) ? ((double)buf.len / 1e6) / (min_ms / 1000.0) : 0.0;
    double med_mbs  = (med_ms > 0.0) ? ((double)buf.len / 1e6) / (med_ms / 1000.0) : 0.0;

    printf("file=%s bytes=%zu mode=%s op=%s%s iters=%llu count=%llu\n",
           file_path, buf.len,
           mode == FJ_MODE_STRICT ? "strict" : "fast",
           do_skip ? "skip" : "walk",
           jsonl ? "+jsonl" : "",
           (unsigned long long)iters,
           (unsigned long long)last_values);
    printf("median=%.3f ms (%.1f MB/s)  peak=%.3f ms (%.1f MB/s)\n",
           med_ms, med_mbs, min_ms, peak_mbs);

    free(times);
    fj_buf_free(&buf);
    return 0;
}

// ============================================================================
// Main entry
// ============================================================================

int main(int argc, char** argv) {
    static char stdout_buf[256 * 1024];
    setvbuf(stdout, stdout_buf, _IOFBF, sizeof(stdout_buf));

    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        fj_print_usage(stdout);
        return (argc < 2) ? 2 : 0;
    }
    if (strcmp(argv[1], "-V") == 0 || strcmp(argv[1], "--version") == 0) {
        printf("fj %s (fastjson C11)\n", FJ_VERSION);
        return 0;
    }

    const char* sub = argv[1];
    if (strcmp(sub, "get") == 0)      return cmd_get(argc - 2, argv + 2);
    if (strcmp(sub, "extract") == 0)  return cmd_extract(argc - 2, argv + 2);
    if (strcmp(sub, "validate") == 0) return cmd_validate(argc - 2, argv + 2);
    if (strcmp(sub, "stats") == 0)    return cmd_stats(argc - 2, argv + 2);
    if (strcmp(sub, "bench") == 0)    return cmd_bench(argc - 2, argv + 2);

    fprintf(stderr, "fj: unknown subcommand '%s'\n", sub);
    fj_print_usage(stderr);
    return 2;
}
