#ifndef FASTJSON_IO_H
#define FASTJSON_IO_H

#include "fastjson.h"

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// Layer 0: Padded Buffer / POSIX mmap Loader / Streaming JSONL Line Reader
// ============================================================================

#define FJ_JSONL_DEFAULT_BUF_SIZE (256u * 1024u)
#define FJ_JSONL_DEFAULT_MAX_LINE (64u * 1024u * 1024u)

// Heap-owned buffer with >= FJ_PADDING trailing NUL bytes (mutable, zero-copy friendly)
typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} fj_buf;

// Read entire file (or stdin when path == NULL or "-") into a 64B zero-padded buffer.
fj_status fj_buf_read_file(const char* path, fj_buf* out);

// Read an open POSIX file descriptor until EOF into a 64B zero-padded buffer.
fj_status fj_buf_read_fd(int fd, fj_buf* out);

// Release buffer memory and reset fields to zero.
void fj_buf_free(fj_buf* b);

static inline void fj_buf_init_scanner(fj_scanner* s, fj_buf* b, fj_mode mode) {
    fj_init_padded(s, b->data, b->len, mode, FJ_FLAG_MUTABLE);
}

// POSIX mmap file mapping (read-only or MAP_PRIVATE copy-on-write)
typedef struct {
    char*  data;
    size_t len;
    size_t map_len;
    bool   padded;   // true when >= FJ_PADDING zero-filled tail bytes exist in final OS page
    bool   writable; // true when opened with MAP_PRIVATE PROT_READ|PROT_WRITE
} fj_mmap;

// Map a regular file. Fails with FJ_ERR_IO on non-regular files (pipes/FIFOs/etc.).
fj_status fj_mmap_open(const char* path, bool writable_cow, fj_mmap* out);
void fj_mmap_close(fj_mmap* m);

static inline void fj_mmap_init_scanner(fj_scanner* s, const fj_mmap* m, fj_mode mode) {
    if (m->padded) {
        fj_init_padded(s, m->data, m->len, mode, m->writable ? FJ_FLAG_MUTABLE : FJ_FLAG_NONE);
    } else {
        fj_init(s, m->data, m->len, mode);
        if (m->writable) s->flags |= FJ_FLAG_MUTABLE;
    }
}

// Streaming JSONL (NDJSON) reader: O(1) memory for arbitrarily large files or stdin pipes.
typedef struct {
    int      fd;
    bool     owns_fd;
    bool     eof;
    bool     skip_empty;     // default true: skip blank / whitespace-only lines
    char*    buf;            // allocated cap + FJ_PADDING bytes
    size_t   cap;
    size_t   pos;
    size_t   filled;
    size_t   max_line_bytes;
    uint64_t line_no;
    uint64_t bytes_read;
} fj_jsonl_reader;

typedef struct {
    char*    data;           // mutable slice, NUL-terminated at data[len], >= FJ_PADDING readable tail
    size_t   len;
    uint64_t line_no;        // 1-based physical line number
} fj_jsonl_line;

// Open a JSONL file (or stdin when path == NULL or "-").
// Pass 0 for buf_size / max_line_bytes to use defaults (256 KiB / 64 MiB).
fj_status fj_jsonl_open_file(const char* path, size_t buf_size, size_t max_line_bytes,
                             fj_jsonl_reader* out);

// Wrap an already-open POSIX file descriptor.
fj_status fj_jsonl_open_fd(int fd, bool owns_fd, size_t buf_size, size_t max_line_bytes,
                           fj_jsonl_reader* out);

// Yield the next JSONL line in-place (zero per-line allocation).
// Returns FJ_OK per line, FJ_END at EOF, or FJ_ERR_LINE_TOO_LONG / FJ_ERR_IO / FJ_ERR_OOM.
fj_status fj_jsonl_next(fj_jsonl_reader* r, fj_jsonl_line* out_line);

void fj_jsonl_close(fj_jsonl_reader* r);

static inline void fj_jsonl_init_scanner(fj_scanner* s, const fj_jsonl_line* line, fj_mode mode) {
    fj_init_padded(s, line->data, line->len, mode, FJ_FLAG_MUTABLE);
}

#ifdef __cplusplus
}
#endif

#endif // FASTJSON_IO_H
