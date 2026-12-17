#if !defined(_WIN32) && !defined(FJ_NO_POSIX_IO)
#define _POSIX_C_SOURCE 200809L
#define FJ_TEST_POSIX 1
#else
#define FJ_TEST_POSIX 0
#endif

#include "fastjson.h"
#include "fastjson_io.h"
#include "fastjson_path.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if FJ_TEST_POSIX
#include <unistd.h>
#endif

#define ASSERT_TRUE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define ASSERT_EQ_U64(a, b) do { \
    uint64_t _a = (uint64_t)(a), _b = (uint64_t)(b); \
    if (_a != _b) { \
        fprintf(stderr, "FAIL at %s:%d: %llu != %llu (%s vs %s)\n", \
                __FILE__, __LINE__, (unsigned long long)_a, (unsigned long long)_b, #a, #b); \
        exit(1); \
    } \
} while (0)

#if FJ_TEST_POSIX
static void write_tmp_file(char* tmpl, const char* content, size_t len) {
    int fd = mkstemp(tmpl);
    ASSERT_TRUE(fd >= 0);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, content + off, len - off);
        ASSERT_TRUE(n > 0);
        off += (size_t)n;
    }
    close(fd);
}

static void test_buf_and_mmap(void) {
    // 1. Regular small file (non-page-aligned -> padded=true)
    char p1[] = "/tmp/fj_test_small_XXXXXX";
    const char* json1 = "{\"a\":42,\"b\":\"hello\\nworld\"}";
    write_tmp_file(p1, json1, strlen(json1));

    fj_buf buf;
    ASSERT_TRUE(fj_buf_read_file(p1, &buf) == FJ_OK);
    ASSERT_EQ_U64(buf.len, strlen(json1));
    for (size_t i = 0; i < FJ_PADDING; i++) {
        ASSERT_TRUE(buf.data[buf.len + i] == '\0');
    }
    fj_scanner s;
    fj_buf_init_scanner(&s, &buf, FJ_MODE_STRICT);
    ASSERT_TRUE(fj_find_path(&s, "b") == FJ_OK);
    fj_str bv;
    ASSERT_TRUE(fj_get_str_inplace(&s, &bv) == FJ_OK);
    ASSERT_TRUE(fj_str_eq_lit(bv, "hello\nworld"));
    fj_buf_free(&buf);

    // mmap read-only + CoW writable
    fj_mmap mm;
    ASSERT_TRUE(fj_mmap_open(p1, false, &mm) == FJ_OK);
    ASSERT_EQ_U64(mm.len, strlen(json1));
    ASSERT_TRUE(mm.padded);
    ASSERT_TRUE(!mm.writable);
    fj_mmap_init_scanner(&s, &mm, FJ_MODE_STRICT);
    ASSERT_TRUE(fj_find_path(&s, "a") == FJ_OK);
    int64_t av = 0;
    ASSERT_TRUE(fj_get_i64(&s, &av) == FJ_OK);
    ASSERT_TRUE(av == 42);
    fj_mmap_close(&mm);

    ASSERT_TRUE(fj_mmap_open(p1, true, &mm) == FJ_OK);
    ASSERT_TRUE(mm.writable);
    fj_mmap_init_scanner(&s, &mm, FJ_MODE_STRICT);
    ASSERT_TRUE(fj_find_path(&s, "b") == FJ_OK);
    ASSERT_TRUE(fj_get_str_inplace(&s, &bv) == FJ_OK);
    ASSERT_TRUE(fj_str_eq_lit(bv, "hello\nworld"));
    fj_mmap_close(&mm);
    unlink(p1);

    // 2. Page-aligned file (exact OS page size -> mmap padded=false, still parses safely!)
    long ps = sysconf(_SC_PAGESIZE);
    size_t page_sz = (ps > 0) ? (size_t)ps : 4096u;
    char* page_json = (char*)malloc(page_sz);
    ASSERT_TRUE(page_json != NULL);
    memset(page_json, ' ', page_sz);
    const char* prefix = "{\"k\":123456}";
    memcpy(page_json, prefix, strlen(prefix));

    char p2[] = "/tmp/fj_test_page_XXXXXX";
    write_tmp_file(p2, page_json, page_sz);
    free(page_json);

    ASSERT_TRUE(fj_mmap_open(p2, false, &mm) == FJ_OK);
    ASSERT_EQ_U64(mm.len, page_sz);
    ASSERT_TRUE(!mm.padded);
    fj_mmap_init_scanner(&s, &mm, FJ_MODE_STRICT);
    ASSERT_TRUE(fj_skip_value(&s) == FJ_OK);
    ASSERT_TRUE(fj_finish_root(&s) == FJ_OK);
    fj_mmap_close(&mm);
    unlink(p2);

    // 3. Empty file (0 bytes)
    char p3[] = "/tmp/fj_test_empty_XXXXXX";
    write_tmp_file(p3, "", 0);
    ASSERT_TRUE(fj_mmap_open(p3, false, &mm) == FJ_OK);
    ASSERT_EQ_U64(mm.len, 0);
    ASSERT_TRUE(mm.padded);
    fj_mmap_init_scanner(&s, &mm, FJ_MODE_STRICT);
    ASSERT_TRUE(fj_skip_value(&s) == FJ_ERR_UNEXPECTED_EOF);
    fj_mmap_close(&mm);
    unlink(p3);
}

static void test_jsonl_streaming(void) {
    // Mix of LF, CRLF, blank lines, whitespace-only lines, long line forcing buffer growth,
    // and final line without trailing newline.
    char long_val[600];
    memset(long_val, 'x', sizeof(long_val) - 1);
    long_val[sizeof(long_val) - 1] = '\0';

    char content[2048];
    int n = snprintf(content, sizeof(content),
        "{\"id\":1,\"msg\":\"first\"}\n"
        "\n"
        "   \t \r\n"
        "{\"id\":2,\"msg\":\"second\"}\r\n"
        "{\"id\":3,\"msg\":\"%s\"}\n"
        "{\"id\":4,\"msg\":\"last_no_nl\"}",
        long_val);
    ASSERT_TRUE(n > 0 && (size_t)n < sizeof(content));

    char path[] = "/tmp/fj_test_jsonl_XXXXXX";
    write_tmp_file(path, content, (size_t)n);

    // Intentionally tiny initial buf_size=64 to exercise compaction + growth!
    fj_jsonl_reader r;
    ASSERT_TRUE(fj_jsonl_open_file(path, 64, 4096, &r) == FJ_OK);

    fj_jsonl_line line;
    int64_t expected_ids[4] = {1, 2, 3, 4};
    uint64_t expected_ln[4] = {1, 4, 5, 6};
    int seen = 0;

    fj_status st;
    while ((st = fj_jsonl_next(&r, &line)) == FJ_OK) {
        ASSERT_TRUE(seen < 4);
        ASSERT_EQ_U64(line.line_no, expected_ln[seen]);
        ASSERT_TRUE(line.data[line.len] == '\0');

        fj_scanner s;
        fj_jsonl_init_scanner(&s, &line, FJ_MODE_STRICT);
        ASSERT_TRUE(fj_find_path(&s, "id") == FJ_OK);
        int64_t id = 0;
        ASSERT_TRUE(fj_get_i64(&s, &id) == FJ_OK);
        ASSERT_TRUE(id == expected_ids[seen]);

        // Also validate full line strictly
        fj_jsonl_init_scanner(&s, &line, FJ_MODE_STRICT);
        ASSERT_TRUE(fj_skip_value(&s) == FJ_OK);
        ASSERT_TRUE(fj_finish_root(&s) == FJ_OK);
        seen++;
    }
    ASSERT_TRUE(st == FJ_END);
    ASSERT_TRUE(seen == 4);
    ASSERT_EQ_U64(r.bytes_read, (uint64_t)n);
    fj_jsonl_close(&r);

    // Test max_line_bytes guard -> FJ_ERR_LINE_TOO_LONG
    ASSERT_TRUE(fj_jsonl_open_file(path, 64, 128, &r) == FJ_OK);
    ASSERT_TRUE(fj_jsonl_next(&r, &line) == FJ_OK); // id=1
    ASSERT_TRUE(fj_jsonl_next(&r, &line) == FJ_OK); // id=2
    ASSERT_TRUE(fj_jsonl_next(&r, &line) == FJ_ERR_LINE_TOO_LONG); // id=3 (~620B > 128B)
    fj_jsonl_close(&r);

    // Test pipe fd streaming (non-seekable)
    int fds[2];
    ASSERT_TRUE(pipe(fds) == 0);
    const char* pipe_data = "{\"k\":10}\n{\"k\":20}\n";
    ASSERT_TRUE(write(fds[1], pipe_data, strlen(pipe_data)) == (ssize_t)strlen(pipe_data));
    close(fds[1]);

    ASSERT_TRUE(fj_jsonl_open_fd(fds[0], true, 64, 1024, &r) == FJ_OK);
    int64_t sum = 0;
    while ((st = fj_jsonl_next(&r, &line)) == FJ_OK) {
        fj_scanner s;
        fj_jsonl_init_scanner(&s, &line, FJ_MODE_FAST);
        ASSERT_TRUE(fj_find_path(&s, "k") == FJ_OK);
        int64_t v = 0;
        ASSERT_TRUE(fj_get_i64(&s, &v) == FJ_OK);
        sum += v;
    }
    ASSERT_TRUE(st == FJ_END);
    ASSERT_TRUE(sum == 30);
    fj_jsonl_close(&r);
    unlink(path);
}
#endif // FJ_TEST_POSIX

typedef struct {
    const char* data;
    size_t      len;
    size_t      offset;
    size_t      max_chunk;
    size_t      read_calls;
    bool        inject_error;
    bool        inject_oversize;
    bool        closed;
} FakePackRangeStream;

static ptrdiff_t fake_pack_read_cb(void* ctx, void* dst, size_t cap) {
    FakePackRangeStream* st = (FakePackRangeStream*)ctx;
    st->read_calls++;
    if (st->inject_error) return -1;
    if (st->inject_oversize) return (ptrdiff_t)(cap + 1u);
    if (st->offset >= st->len) return 0;

    size_t rem = st->len - st->offset;
    size_t n = rem < cap ? rem : cap;
    if (st->max_chunk > 0 && n > st->max_chunk) n = st->max_chunk;
    memcpy(dst, st->data + st->offset, n);
    st->offset += n;
    return (ptrdiff_t)n;
}

static void fake_pack_close_cb(void* ctx) {
    FakePackRangeStream* st = (FakePackRangeStream*)ctx;
    st->closed = true;
}

static void test_os_independent_streams(void) {
    // 1. fj_buf_alloc_padded + direct load + fj_buf_set_len (simulates pack::Reader::read)
    const char* payload = "{\"asset\":\"hero\",\"hp\":1250,\"tag\":\"a\\nb\"}";
    size_t plen = strlen(payload);
    fj_buf buf;
    ASSERT_TRUE(fj_buf_alloc_padded(plen + 16u, &buf) == FJ_OK);
    memcpy(buf.data, payload, plen);
    fj_buf_set_len(&buf, plen);
    ASSERT_EQ_U64(buf.len, plen);
    for (size_t i = 0; i < FJ_PADDING; i++) {
        ASSERT_TRUE(buf.data[buf.len + i] == '\0');
    }
    fj_scanner s;
    fj_buf_init_scanner(&s, &buf, FJ_MODE_STRICT);
    ASSERT_TRUE(fj_find_path(&s, "tag") == FJ_OK);
    fj_str tag;
    ASSERT_TRUE(fj_get_str_inplace(&s, &tag) == FJ_OK);
    ASSERT_TRUE(fj_str_eq_lit(tag, "a\nb"));
    fj_buf_free(&buf);

    // 2. fj_buf_read_stream over chunked pull stream + error handling
    FakePackRangeStream bs = {payload, plen, 0, 7, 0, false, false, false};
    ASSERT_TRUE(fj_buf_read_stream(fake_pack_read_cb, &bs, 0, &buf) == FJ_OK);
    ASSERT_EQ_U64(buf.len, plen);
    ASSERT_TRUE(memcmp(buf.data, payload, plen) == 0);
    ASSERT_TRUE(bs.read_calls > 3);
    fj_buf_free(&buf);

    FakePackRangeStream bad_err = {payload, plen, 0, 7, 0, true, false, false};
    ASSERT_TRUE(fj_buf_read_stream(fake_pack_read_cb, &bad_err, 0, &buf) == FJ_ERR_IO);
    FakePackRangeStream bad_ov = {payload, plen, 0, 7, 0, false, true, false};
    ASSERT_TRUE(fj_buf_read_stream(fake_pack_read_cb, &bad_ov, 0, &buf) == FJ_ERR_IO);

    // 3. fj_jsonl_open_stream: chunked read_range + early exit stops reading remaining chunks + close_fn
    char big_jsonl[4096];
    size_t jlen = 0;
    for (int i = 0; i < 60; i++) {
        int n = snprintf(big_jsonl + jlen, sizeof(big_jsonl) - jlen,
                         "{\"id\":%d,\"payload\":\"item_%04d_padding_data\"}\n", i, i);
        ASSERT_TRUE(n > 0 && jlen + (size_t)n < sizeof(big_jsonl));
        jlen += (size_t)n;
    }

    FakePackRangeStream ps = {big_jsonl, jlen, 0, 128, 0, false, false, false};
    fj_jsonl_reader r;
    ASSERT_TRUE(fj_jsonl_open_stream(fake_pack_read_cb, fake_pack_close_cb, &ps, 128, 4096, &r) == FJ_OK);

    // Verify self-pointer-free relocatability (e.g. C++ std::move)
    fj_jsonl_reader moved = r;
    memset(&r, 0, sizeof(r));

    fj_jsonl_line line;
    for (int i = 0; i < 3; i++) {
        ASSERT_TRUE(fj_jsonl_next(&moved, &line) == FJ_OK);
        fj_jsonl_init_scanner(&s, &line, FJ_MODE_STRICT);
        ASSERT_TRUE(fj_find_path(&s, "id") == FJ_OK);
        int64_t id = -1;
        ASSERT_TRUE(fj_get_i64(&s, &id) == FJ_OK && id == i);
    }
    // Early exit: should NOT have read the entire 60-line stream!
    ASSERT_TRUE(ps.offset < jlen);
    ASSERT_TRUE(!ps.closed);
    fj_jsonl_close(&moved);
    ASSERT_TRUE(ps.closed);

    // 4. fj_jsonl_open_memory (CRLF, blank lines, no trailing newline, growth, relocatability)
    const char* mem_jsonl = "{\"k\":1}\r\n\n  \t \r\n{\"k\":2}\n{\"k\":3}";
    ASSERT_TRUE(fj_jsonl_open_memory(mem_jsonl, strlen(mem_jsonl), 64, 1024, &r) == FJ_OK);
    moved = r;
    int64_t sum = 0;
    fj_status st;
    while ((st = fj_jsonl_next(&moved, &line)) == FJ_OK) {
        fj_jsonl_init_scanner(&s, &line, FJ_MODE_FAST);
        ASSERT_TRUE(fj_find_path(&s, "k") == FJ_OK);
        int64_t v = 0;
        ASSERT_TRUE(fj_get_i64(&s, &v) == FJ_OK);
        sum += v;
    }
    ASSERT_TRUE(st == FJ_END && sum == 6);
    fj_jsonl_close(&moved);
}

static void test_proj_one_pass(fj_mode mode) {
    const char* doc =
        "{"
        "  \"ts\": 1700000001,"
        "  \"level\": \"ERROR\","
        "  \"user\": {\"id\": \"u_42\", \"tier\": \"pro\", \"meta\": {\"region\": \"kr\"}},"
        "  \"items\": [{\"sku\": \"A\", \"price\": 10.5}, {\"sku\": \"B\", \"price\": 22.0}, {\"sku\": \"C\", \"price\": 99.9}],"
        "  \"msg\": \"boom\\tline\\n2\","
        "  \"extra\": {\"deep\": [1,2,3,4,5]}"
        "}";
    size_t len = strlen(doc);
    char* pbuf = (char*)calloc(len + FJ_PADDING, 1);
    ASSERT_TRUE(pbuf != NULL);
    memcpy(pbuf, doc, len);

    const char* exprs[] = {
        "ts",
        "user.id",
        "/user/meta/region",
        "items[1].price",
        "msg",
        "missing.field",
        "user.id",       // duplicate alias
        "user"           // prefix overlap (container + child!)
    };

    fj_proj proj;
    ASSERT_TRUE(fj_proj_compile(exprs, 8, &proj) == FJ_OK);
    ASSERT_EQ_U64(proj.field_count, 8);

    fj_proj_field out[8];
    fj_scanner s;
    fj_init_padded(&s, pbuf, len, mode, FJ_FLAG_MUTABLE);
    ASSERT_TRUE(fj_proj_exec_root(&s, &proj, out) == FJ_OK);

    ASSERT_TRUE(out[0].found && out[0].type == FJ_TYPE_NUMBER && fj_str_eq_lit(out[0].raw, "1700000001"));
    ASSERT_TRUE(out[1].found && out[1].type == FJ_TYPE_STRING && fj_str_eq_lit(out[1].raw, "u_42"));
    ASSERT_TRUE(out[2].found && out[2].type == FJ_TYPE_STRING && fj_str_eq_lit(out[2].raw, "kr"));
    ASSERT_TRUE(out[3].found && out[3].type == FJ_TYPE_NUMBER && fj_str_eq_lit(out[3].raw, "22.0"));
    ASSERT_TRUE(out[4].found && out[4].type == FJ_TYPE_STRING && (out[4].raw.flags & FJ_STR_HAS_ESCAPE));
    char dec_buf[64];
    fj_str dec;
    ASSERT_TRUE(fj_unescape_str_copy(out[4].raw, dec_buf, sizeof(dec_buf), &dec) == FJ_OK);
    ASSERT_TRUE(fj_str_eq_lit(dec, "boom\tline\n2"));
    ASSERT_TRUE(!out[5].found);
    ASSERT_TRUE(out[6].found && fj_str_eq_lit(out[6].raw, "u_42"));
    ASSERT_TRUE(out[7].found && out[7].type == FJ_TYPE_OBJECT && out[7].raw.ptr[0] == '{' &&
                out[7].raw.ptr[out[7].raw.len - 1] == '}');

    // Test fj_proj_exec inside a root array loop (must leave cursor cleanly after each element!)
    const char* arr_doc =
        "[{\"a\":1,\"b\":\"x\",\"skip\":{\"z\":[1,2,3]}},"
        " {\"a\":2,\"b\":\"y\",\"skip\":null},"
        " {\"b\":\"z\",\"a\":3}]";
    size_t alen = strlen(arr_doc);
    char* abuf = (char*)calloc(alen + FJ_PADDING, 1);
    ASSERT_TRUE(abuf != NULL);
    memcpy(abuf, arr_doc, alen);

    const char* aexprs[] = {"a", "b"};
    fj_proj aproj;
    ASSERT_TRUE(fj_proj_compile(aexprs, 2, &aproj) == FJ_OK);

    fj_init_padded(&s, abuf, alen, mode, FJ_FLAG_MUTABLE);
    fj_arr arr;
    ASSERT_TRUE(fj_arr_begin(&s, &arr) == FJ_OK);
    int rows = 0;
    const char* exp_a[3] = {"1", "2", "3"};
    const char* exp_b[3] = {"x", "y", "z"};
    fj_status st;
    while ((st = fj_arr_next(&s, &arr)) == FJ_OK) {
        fj_proj_field f[2];
        ASSERT_TRUE(fj_proj_exec(&s, &aproj, f) == FJ_OK);
        ASSERT_TRUE(rows < 3);
        ASSERT_TRUE(f[0].found && fj_str_eq(f[0].raw, exp_a[rows], strlen(exp_a[rows])));
        ASSERT_TRUE(f[1].found && fj_str_eq(f[1].raw, exp_b[rows], strlen(exp_b[rows])));
        rows++;
    }
    ASSERT_TRUE(st == FJ_END && rows == 3);
    if (mode == FJ_MODE_STRICT) {
        ASSERT_TRUE(fj_finish_root(&s) == FJ_OK);
    }

    // Type mismatch along path (user is null, asking for user.id -> found=false, no error!)
    const char* null_doc = "{\"user\":null,\"ts\":99}";
    char* nbuf = (char*)calloc(strlen(null_doc) + FJ_PADDING, 1);
    ASSERT_TRUE(nbuf != NULL);
    memcpy(nbuf, null_doc, strlen(null_doc));
    const char* nexprs[] = {"user.id", "ts"};
    fj_proj nproj;
    ASSERT_TRUE(fj_proj_compile(nexprs, 2, &nproj) == FJ_OK);
    fj_proj_field nf[2];
    fj_init_padded(&s, nbuf, strlen(null_doc), mode, FJ_FLAG_MUTABLE);
    ASSERT_TRUE(fj_proj_exec_root(&s, &nproj, nf) == FJ_OK);
    ASSERT_TRUE(!nf[0].found);
    ASSERT_TRUE(nf[1].found && fj_str_eq_lit(nf[1].raw, "99"));

    // Strict mode must still reject trailing syntax garbage even when all fields are found!
    if (mode == FJ_MODE_STRICT) {
        const char* bad_doc = "{\"ts\":1} GARBAGE";
        fj_init(&s, bad_doc, strlen(bad_doc), FJ_MODE_STRICT);
        const char* bexprs[] = {"ts"};
        fj_proj bproj;
        ASSERT_TRUE(fj_proj_compile(bexprs, 1, &bproj) == FJ_OK);
        fj_proj_field bf[1];
        ASSERT_TRUE(fj_proj_exec_root(&s, &bproj, bf) == FJ_ERR_TRAILING_DATA);
    }

    free(nbuf);
    free(abuf);
    free(pbuf);
}

int main(void) {
#if FJ_TEST_POSIX
    test_buf_and_mmap();
    test_jsonl_streaming();
#endif
    test_os_independent_streams();
    test_proj_one_pass(FJ_MODE_FAST);
    test_proj_one_pass(FJ_MODE_STRICT);
    printf("All Phase 2 (Layer 0 IO + Layer 2 fj_proj) unit tests passed!\n");
    return 0;
}
