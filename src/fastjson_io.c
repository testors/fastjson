#define _POSIX_C_SOURCE 200809L

#include "fastjson_io.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static ssize_t fj_read_retry(int fd, void* dst, size_t n) {
    for (;;) {
        ssize_t r = read(fd, dst, n);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}

static bool fj_line_is_blank(const char* p, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c != ' ' && c != '\t' && c != '\r') return false;
    }
    return true;
}

// ============================================================================
// Padded Buffer (fj_buf)
// ============================================================================

fj_status fj_buf_read_fd(int fd, fj_buf* out) {
    memset(out, 0, sizeof(*out));
    if (fd < 0) return FJ_ERR_IO;

    size_t cap = 64u * 1024u;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) {
        size_t sz = (size_t)st.st_size;
        cap = (sz > 0) ? sz : 64u;
    }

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

        ssize_t n = fj_read_retry(fd, data + len, cap - len);
        if (n < 0) {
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

fj_status fj_buf_read_file(const char* path, fj_buf* out) {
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

void fj_buf_free(fj_buf* b) {
    if (!b) return;
    free(b->data);
    memset(b, 0, sizeof(*b));
}

// ============================================================================
// POSIX mmap File Loader (fj_mmap)
// ============================================================================

static const char FJ_EMPTY_PADDED[FJ_PADDING] = {0};

fj_status fj_mmap_open(const char* path, bool writable_cow, fj_mmap* out) {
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

// ============================================================================
// Streaming JSONL (NDJSON) Reader (fj_jsonl_reader)
// ============================================================================

fj_status fj_jsonl_open_fd(int fd, bool owns_fd, size_t buf_size, size_t max_line_bytes,
                           fj_jsonl_reader* out) {
    memset(out, 0, sizeof(*out));
    if (fd < 0) return FJ_ERR_IO;

    if (buf_size == 0) buf_size = FJ_JSONL_DEFAULT_BUF_SIZE;
    if (max_line_bytes == 0) max_line_bytes = FJ_JSONL_DEFAULT_MAX_LINE;
    if (buf_size > max_line_bytes) buf_size = max_line_bytes;
    if (buf_size < 64u) buf_size = 64u;
    if (max_line_bytes < buf_size) max_line_bytes = buf_size;

    char* buf = (char*)malloc(buf_size + FJ_PADDING);
    if (!buf) return FJ_ERR_OOM;
    memset(buf, 0, FJ_PADDING);
    memset(buf + buf_size, 0, FJ_PADDING);

    out->fd = fd;
    out->owns_fd = owns_fd;
    out->eof = false;
    out->skip_empty = true;
    out->buf = buf;
    out->cap = buf_size;
    out->pos = 0;
    out->filled = 0;
    out->max_line_bytes = max_line_bytes;
    out->line_no = 0;
    out->bytes_read = 0;
    return FJ_OK;
}

fj_status fj_jsonl_open_file(const char* path, size_t buf_size, size_t max_line_bytes,
                             fj_jsonl_reader* out) {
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

        ssize_t n = fj_read_retry(r->fd, r->buf + r->filled, r->cap - r->filled);
        if (n < 0) {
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
    if (r->owns_fd && r->fd >= 0) {
        close(r->fd);
    }
    free(r->buf);
    memset(r, 0, sizeof(*r));
    r->fd = -1;
}
