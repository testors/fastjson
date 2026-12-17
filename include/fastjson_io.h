#ifndef FASTJSON_IO_H
#define FASTJSON_IO_H

#include "fastjson.h"

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// Layer 0: OS-Independent Stream I/O, Padded Buffer, JSONL Reader (+ POSIX)
//
// Define FJ_NO_POSIX_IO (automatically implied on _WIN32) to exclude POSIX
// file/fd/mmap helpers while keeping all stream/memory/padded-buffer APIs
// 100% portable C11 with zero OS headers.
// ============================================================================

#define FJ_JSONL_DEFAULT_BUF_SIZE (256u * 1024u)
#define FJ_JSONL_DEFAULT_MAX_LINE (64u * 1024u * 1024u)

// Sequential pull-stream callbacks (OS-independent):
//   read_fn(ctx, dst, cap): read up to `cap` bytes into `dst`.
//     Return >0: bytes read (must be <= cap)
//     Return  0: clean EOF
//     Return <0: I/O error
//   close_fn(ctx): optional cleanup callback invoked by fj_jsonl_close() (may be NULL).
typedef ptrdiff_t (*fj_read_fn)(void* ctx, void* dst, size_t cap);
typedef void (*fj_close_fn)(void* ctx);

// Heap-owned buffer with >= FJ_PADDING trailing NUL bytes (mutable, zero-copy friendly)
typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} fj_buf;

// Allocate a mutable buffer of `len` bytes + FJ_PADDING zeroed tail bytes.
// Ideal for reading directly from custom storage (e.g. pack/resource readers) without extra copies.
fj_status fj_buf_alloc_padded(size_t len, fj_buf* out);

// Update effective length after writing into b->data (must satisfy actual_len <= b->cap)
// and ensure [actual_len, actual_len + FJ_PADDING) is zeroed.
static inline void fj_buf_set_len(fj_buf* b, size_t actual_len) {
    if (b && b->data && actual_len <= b->cap) {
        b->len = actual_len;
        memset(b->data + actual_len, 0, FJ_PADDING);
    }
}

// Read any sequential pull stream until EOF into a 64B zero-padded buffer.
// Pass size_hint = 0 if total length is unknown.
fj_status fj_buf_read_stream(fj_read_fn read_fn, void* ctx, size_t size_hint, fj_buf* out);

// Release buffer memory and reset fields to zero.
void fj_buf_free(fj_buf* b);

static inline void fj_buf_init_scanner(fj_scanner* s, fj_buf* b, fj_mode mode) {
    fj_init_padded(s, b->data, b->len, mode, FJ_FLAG_MUTABLE);
}

// Streaming JSONL (NDJSON) reader: O(1) memory, self-pointer-free (trivially relocatable).
typedef struct {
    fj_read_fn  read_fn;
    fj_close_fn close_fn;
    void*       read_ctx;
    uint8_t     src_kind;        // 0=external stream, 1=memory, 2=posix fd
    bool        eof;
    bool        skip_empty;      // default true: skip blank / whitespace-only lines
    bool        owns_fd;         // used when src_kind == 2
    int         fd;              // used when src_kind == 2
    const char* mem_ptr;         // used when src_kind == 1
    size_t      mem_rem;         // used when src_kind == 1
    char*       buf;             // allocated cap + FJ_PADDING bytes
    size_t      cap;
    size_t      pos;
    size_t      filled;
    size_t      max_line_bytes;
    uint64_t    line_no;
    uint64_t    bytes_read;
} fj_jsonl_reader;

typedef struct {
    char*    data;               // mutable slice, NUL-terminated at data[len], >= FJ_PADDING readable tail
    size_t   len;
    uint64_t line_no;            // 1-based physical line number
} fj_jsonl_line;

// Open a JSONL stream backed by an arbitrary OS-independent pull callback
// (e.g. chunked archive/pack read_range, Win32 ReadFile, HTTP stream).
// Pass 0 for buf_size / max_line_bytes to use defaults (256 KiB / 64 MiB).
// Note: for chunked archives, setting buf_size to a multiple of the archive chunk size
// avoids decoding the same chunk across refill boundaries.
fj_status fj_jsonl_open_stream(fj_read_fn read_fn, fj_close_fn close_fn, void* ctx,
                               size_t buf_size, size_t max_line_bytes,
                               fj_jsonl_reader* out);

// Open a JSONL stream backed by a borrowed memory slice (must outlive reader).
fj_status fj_jsonl_open_memory(const char* data, size_t len,
                               size_t buf_size, size_t max_line_bytes,
                               fj_jsonl_reader* out);

// Yield the next JSONL line in-place (zero per-line allocation).
// Returns FJ_OK per line, FJ_END at EOF, or FJ_ERR_LINE_TOO_LONG / FJ_ERR_IO / FJ_ERR_OOM.
fj_status fj_jsonl_next(fj_jsonl_reader* r, fj_jsonl_line* out_line);

void fj_jsonl_close(fj_jsonl_reader* r);

static inline void fj_jsonl_init_scanner(fj_scanner* s, const fj_jsonl_line* line, fj_mode mode) {
    fj_init_padded(s, line->data, line->len, mode, FJ_FLAG_MUTABLE);
}

// ============================================================================
// Optional POSIX Convenience Helpers (files, file descriptors, mmap)
// ============================================================================

#if !defined(_WIN32) && !defined(FJ_NO_POSIX_IO)

// Read entire file (or stdin when path == NULL or "-") into a 64B zero-padded buffer.
fj_status fj_buf_read_file(const char* path, fj_buf* out);

// Read an open POSIX file descriptor until EOF into a 64B zero-padded buffer.
fj_status fj_buf_read_fd(int fd, fj_buf* out);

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

// Open a JSONL file (or stdin when path == NULL or "-").
fj_status fj_jsonl_open_file(const char* path, size_t buf_size, size_t max_line_bytes,
                             fj_jsonl_reader* out);

// Wrap an already-open POSIX file descriptor.
fj_status fj_jsonl_open_fd(int fd, bool owns_fd, size_t buf_size, size_t max_line_bytes,
                           fj_jsonl_reader* out);

#endif // !defined(_WIN32) && !defined(FJ_NO_POSIX_IO)

#ifdef __cplusplus
}
#endif

#endif // FASTJSON_IO_H
