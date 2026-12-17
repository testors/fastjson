#if !defined(_WIN32) && !defined(FJ_NO_POSIX_IO)
#define _POSIX_C_SOURCE 200809L
#define FJ_HAS_POSIX_IO 1
#else
#define FJ_HAS_POSIX_IO 0
#endif

#include "fastjson_io.h"

#include <stdlib.h>
#include <string.h>

#if FJ_HAS_POSIX_IO
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

enum {
    FJ_JSONL_SRC_STREAM = 0,
    FJ_JSONL_SRC_MEMORY = 1,
    FJ_JSONL_SRC_FD     = 2
};

static bool fj_line_is_blank(const char* p, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c != ' ' && c != '\t' && c != '\r') return false;
    }
    return true;
}

// ============================================================================
// OS-Independent Padded Buffer (fj_buf)
// ============================================================================

fj_status fj_buf_alloc_padded(size_t len, fj_buf* out) {
    if (!out) return FJ_ERR_IO;
    memset(out, 0, sizeof(*out));
    if (len > SIZE_MAX - FJ_PADDING) return FJ_ERR_OOM;

    char* data = (char*)malloc(len + FJ_PADDING);
    if (!data) return FJ_ERR_OOM;
    memset(data + len, 0, FJ_PADDING);

    out->data = data;
    out->len = len;
    out->cap = len;
    return FJ_OK;
}

fj_status fj_buf_read_stream(fj_read_fn read_fn, void* ctx, size_t size_hint, fj_buf* out) {
    if (!out) return FJ_ERR_IO;
    memset(out, 0, sizeof(*out));
    if (!read_fn) return FJ_ERR_IO;

    size_t cap = (size_hint > 0) ? size_hint : (64u * 1024u);
    if (cap > SIZE_MAX - FJ_PADDING) return FJ_ERR_OOM;

    char* data = (char*)malloc(cap + FJ_PADDING);
    if (!data) return FJ_ERR_OOM;

    size_t len = 0;
    for (;;) {
        if (len == cap) {
            size_t new_cap = (cap < 64u * 1024u) ? (64u * 1024u) : cap * 2u;
            if (new_cap < cap || new_cap > SIZE_MAX - FJ_PADDING) {
                free(data);
                return FJ_ERR_OOM;
            }
            char* next = (char*)realloc(data, new_cap + FJ_PADDING);
            if (!next) {
                free(data);
                return FJ_ERR_OOM;
            }
            data = next;
            cap = new_cap;
        }

        size_t want = cap - len;
        ptrdiff_t n = read_fn(ctx, data + len, want);
        if (n < 0 || (size_t)n > want) {
            free(data);
            return FJ_ERR_IO;
        }
        if (n == 0) break;
        len += (size_t)n;
    }

    memset(data + len, 0, FJ_PADDING);
    out->data = data;
    out->len = len;
    out->cap = cap;
    return FJ_OK;
}

void fj_buf_free(fj_buf* b) {
    if (!b) return;
    free(b->data);
    memset(b, 0, sizeof(*b));
}

// ============================================================================
// OS-Independent Streaming JSONL (NDJSON) Reader (fj_jsonl_reader)
// ============================================================================

static fj_status fj_jsonl_init_common(size_t buf_size, size_t max_line_bytes, fj_jsonl_reader* out) {
    memset(out, 0, sizeof(*out));
    out->fd = -1;

    if (buf_size == 0) buf_size = FJ_JSONL_DEFAULT_BUF_SIZE;
    if (max_line_bytes == 0) max_line_bytes = FJ_JSONL_DEFAULT_MAX_LINE;
    if (buf_size > max_line_bytes) buf_size = max_line_bytes;
    if (buf_size < 64u) buf_size = 64u;
    if (max_line_bytes < buf_size) max_line_bytes = buf_size;
    if (buf_size > SIZE_MAX - FJ_PADDING) return FJ_ERR_OOM;

    char* buf = (char*)malloc(buf_size + FJ_PADDING);
    if (!buf) return FJ_ERR_OOM;
    memset(buf, 0, FJ_PADDING);
    memset(buf + buf_size, 0, FJ_PADDING);

    out->skip_empty = true;
    out->buf = buf;
    out->cap = buf_size;
    out->max_line_bytes = max_line_bytes;
    return FJ_OK;
}

fj_status fj_jsonl_open_stream(fj_read_fn read_fn, fj_close_fn close_fn, void* ctx,
                               size_t buf_size, size_t max_line_bytes,
                               fj_jsonl_reader* out) {
    if (!out || !read_fn) return FJ_ERR_IO;
    fj_status st = fj_jsonl_init_common(buf_size, max_line_bytes, out);
    if (st != FJ_OK) return st;

    out->src_kind = FJ_JSONL_SRC_STREAM;
    out->read_fn = read_fn;
    out->close_fn = close_fn;
    out->read_ctx = ctx;
    return FJ_OK;
}

fj_status fj_jsonl_open_memory(const char* data, size_t len,
                               size_t buf_size, size_t max_line_bytes,
                               fj_jsonl_reader* out) {
    if (!out || (len > 0 && !data)) return FJ_ERR_IO;
    fj_status st = fj_jsonl_init_common(buf_size, max_line_bytes, out);
    if (st != FJ_OK) return st;

    out->src_kind = FJ_JSONL_SRC_MEMORY;
    out->mem_ptr = data;
    out->mem_rem = len;
    return FJ_OK;
}

#if FJ_HAS_POSIX_IO
static ptrdiff_t fj_posix_read_retry(int fd, void* dst, size_t n) {
    for (;;) {
        ssize_t r = read(fd, dst, n);
        if (r < 0 && errno == EINTR) continue;
        return (ptrdiff_t)r;
    }
}
#endif

static ptrdiff_t fj_jsonl_refill_read(fj_jsonl_reader* r, void* dst, size_t want) {
    if (r->src_kind == FJ_JSONL_SRC_STREAM) {
        return r->read_fn(r->read_ctx, dst, want);
    }
    if (r->src_kind == FJ_JSONL_SRC_MEMORY) {
        size_t take = (r->mem_rem < want) ? r->mem_rem : want;
        if (take > 0) {
            memcpy(dst, r->mem_ptr, take);
            r->mem_ptr += take;
            r->mem_rem -= take;
        }
        return (ptrdiff_t)take;
    }
#if FJ_HAS_POSIX_IO
    if (r->src_kind == FJ_JSONL_SRC_FD) {
        return fj_posix_read_retry(r->fd, dst, want);
    }
#endif
    return -1;
}

fj_status fj_jsonl_next(fj_jsonl_reader* r, fj_jsonl_line* out_line) {
    if (!r || !r->buf || !out_line) return FJ_ERR_IO;

    for (;;) {
        size_t avail = r->filled - r->pos;
        if (avail > 0) {
            char* start = r->buf + r->pos;
            char* nl = (char*)memchr(start, '\n', avail);
            if (nl) {
                size_t line_len = (size_t)(nl - start);
                r->pos = (size_t)(nl - r->buf) + 1u;
                r->line_no++;
                if (line_len > 0 && start[line_len - 1] == '\r') {
                    line_len--;
                }
                start[line_len] = '\0';
                if (r->skip_empty && (line_len == 0 || fj_line_is_blank(start, line_len))) {
                    continue;
                }
                out_line->data = start;
                out_line->len = line_len;
                out_line->line_no = r->line_no;
                return FJ_OK;
            }
        }

        if (r->eof) {
            if (avail == 0) {
                return FJ_END;
            }
            char* start = r->buf + r->pos;
            size_t line_len = avail;
            r->pos = r->filled;
            r->line_no++;
            if (line_len > 0 && start[line_len - 1] == '\r') {
                line_len--;
            }
            start[line_len] = '\0';
            if (r->skip_empty && (line_len == 0 || fj_line_is_blank(start, line_len))) {
                return FJ_END;
            }
            out_line->data = start;
            out_line->len = line_len;
            out_line->line_no = r->line_no;
            return FJ_OK;
        }

        // Compact remaining partial line to start of buffer
        if (r->pos > 0) {
            if (avail > 0) {
                memmove(r->buf, r->buf + r->pos, avail);
            }
            r->filled = avail;
            r->pos = 0;
        }

        // Grow buffer if a single line fills current capacity
        if (r->filled == r->cap) {
            if (r->cap >= r->max_line_bytes) {
                return FJ_ERR_LINE_TOO_LONG;
            }
            size_t new_cap = (r->cap <= r->max_line_bytes / 2u) ? (r->cap * 2u) : r->max_line_bytes;
            if (new_cap > SIZE_MAX - FJ_PADDING) {
                return FJ_ERR_OOM;
            }
            char* next = (char*)realloc(r->buf, new_cap + FJ_PADDING);
            if (!next) {
                return FJ_ERR_OOM;
            }
            memset(next + new_cap, 0, FJ_PADDING);
            r->buf = next;
            r->cap = new_cap;
        }

        size_t want = r->cap - r->filled;
        ptrdiff_t n = fj_jsonl_refill_read(r, r->buf + r->filled, want);
        if (n < 0 || (size_t)n > want) {
            return FJ_ERR_IO;
        }
        if (n == 0) {
            r->eof = true;
            memset(r->buf + r->filled, 0, FJ_PADDING);
        } else {
            r->filled += (size_t)n;
            r->bytes_read += (uint64_t)n;
            memset(r->buf + r->filled, 0, FJ_PADDING);
        }
    }
}

void fj_jsonl_close(fj_jsonl_reader* r) {
    if (!r) return;
    if (r->src_kind == FJ_JSONL_SRC_STREAM && r->close_fn) {
        r->close_fn(r->read_ctx);
    }
#if FJ_HAS_POSIX_IO
    if (r->src_kind == FJ_JSONL_SRC_FD && r->owns_fd && r->fd >= 0) {
        close(r->fd);
    }
#endif
    free(r->buf);
    memset(r, 0, sizeof(*r));
    r->fd = -1;
}

// ============================================================================
// Optional POSIX Convenience Helpers
// ============================================================================

#if FJ_HAS_POSIX_IO

static ptrdiff_t fj_fd_stream_read(void* ctx, void* dst, size_t cap) {
    int fd = *(const int*)ctx;
    return fj_posix_read_retry(fd, dst, cap);
}

fj_status fj_buf_read_fd(int fd, fj_buf* out) {
    if (!out) return FJ_ERR_IO;
    memset(out, 0, sizeof(*out));
    if (fd < 0) return FJ_ERR_IO;

    size_t hint = 0;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) {
        size_t sz = (size_t)st.st_size;
        hint = (sz > 0) ? sz : 64u;
    }
    return fj_buf_read_stream(fj_fd_stream_read, &fd, hint, out);
}

fj_status fj_buf_read_file(const char* path, fj_buf* out) {
    if (!out) return FJ_ERR_IO;
    memset(out, 0, sizeof(*out));
    if (!path || (path[0] == '-' && path[1] == '\0')) {
        return fj_buf_read_fd(STDIN_FILENO, out);
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) return FJ_ERR_IO;

    fj_status st = fj_buf_read_fd(fd, out);
    close(fd);
    return st;
}

static const char FJ_EMPTY_PADDED[FJ_PADDING] = {0};

fj_status fj_mmap_open(const char* path, bool writable_cow, fj_mmap* out) {
    if (!out) return FJ_ERR_IO;
    memset(out, 0, sizeof(*out));
    if (!path) return FJ_ERR_IO;

    int fd = open(path, O_RDONLY);
    if (fd < 0) return FJ_ERR_IO;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return FJ_ERR_IO;
    }

    size_t len = (size_t)st.st_size;
    if (len == 0) {
        close(fd);
        out->data = (char*)(uintptr_t)FJ_EMPTY_PADDED;
        out->len = 0;
        out->map_len = 0;
        out->padded = true;
        out->writable = false;
        return FJ_OK;
    }

    int prot = writable_cow ? (PROT_READ | PROT_WRITE) : PROT_READ;
    void* ptr = mmap(NULL, len, prot, MAP_PRIVATE, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) {
        return FJ_ERR_IO;
    }

    long ps = sysconf(_SC_PAGESIZE);
    size_t page_size = (ps > 0) ? (size_t)ps : 4096u;
    size_t rem = len % page_size;
    // Partial final page in MAP_PRIVATE file mapping is guaranteed zero-filled by POSIX.
    bool has_tail_padding = (rem != 0) && ((page_size - rem) >= FJ_PADDING);

    out->data = (char*)ptr;
    out->len = len;
    out->map_len = len;
    out->padded = has_tail_padding;
    out->writable = writable_cow;
    return FJ_OK;
}

void fj_mmap_close(fj_mmap* m) {
    if (!m) return;
    if (m->data && m->map_len > 0) {
        munmap(m->data, m->map_len);
    }
    memset(m, 0, sizeof(*m));
}

fj_status fj_jsonl_open_fd(int fd, bool owns_fd, size_t buf_size, size_t max_line_bytes,
                           fj_jsonl_reader* out) {
    if (!out || fd < 0) return FJ_ERR_IO;
    fj_status st = fj_jsonl_init_common(buf_size, max_line_bytes, out);
    if (st != FJ_OK) return st;

    out->src_kind = FJ_JSONL_SRC_FD;
    out->fd = fd;
    out->owns_fd = owns_fd;
    return FJ_OK;
}

fj_status fj_jsonl_open_file(const char* path, size_t buf_size, size_t max_line_bytes,
                             fj_jsonl_reader* out) {
    if (!out) return FJ_ERR_IO;
    memset(out, 0, sizeof(*out));
    if (!path || (path[0] == '-' && path[1] == '\0')) {
        return fj_jsonl_open_fd(STDIN_FILENO, false, buf_size, max_line_bytes, out);
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) return FJ_ERR_IO;

    fj_status st = fj_jsonl_open_fd(fd, true, buf_size, max_line_bytes, out);
    if (st != FJ_OK) {
        close(fd);
    }
    return st;
}

#endif // FJ_HAS_POSIX_IO
