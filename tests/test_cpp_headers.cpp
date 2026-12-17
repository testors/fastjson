#include "fastjson.h"
#include "fastjson_io.h"
#include "fastjson_path.h"

#include <cstdio>
#include <cstring>

int main() {
    const char* doc = "{\"a\":1,\"b\":[true,3.5,\"ok\"]}";
    fj_scanner s;
    fj_init(&s, doc, std::strlen(doc), FJ_MODE_STRICT);

    const char* exprs[] = {"a", "b[1]", "/b/2"};
    fj_proj proj;
    if (fj_proj_compile(exprs, 3, &proj) != FJ_OK) return 1;

    fj_proj_field fields[3];
    if (fj_proj_exec_root(&s, &proj, fields) != FJ_OK) return 1;
    if (!fields[0].found || !fields[1].found || !fields[2].found) return 1;
    if (!fj_str_eq_lit(fields[2].raw, "ok")) return 1;

    // Exercise OS-independent Layer 0 stream & padded buffer APIs from C++17
    fj_buf buf;
    if (fj_buf_alloc_padded(std::strlen(doc), &buf) != FJ_OK) return 1;
    std::memcpy(buf.data, doc, buf.len);
    fj_buf_set_len(&buf, std::strlen(doc));
    fj_buf_init_scanner(&s, &buf, FJ_MODE_FAST);
    if (fj_skip_value(&s) != FJ_OK) { fj_buf_free(&buf); return 1; }
    fj_buf_free(&buf);

    const char* jl = "{\"k\":1}\n{\"k\":2}\n";
    fj_jsonl_reader r;
    if (fj_jsonl_open_memory(jl, std::strlen(jl), 64, 1024, &r) != FJ_OK) return 1;
    fj_jsonl_line line;
    int count = 0;
    while (fj_jsonl_next(&r, &line) == FJ_OK) count++;
    fj_jsonl_close(&r);
    if (count != 2) return 1;

    std::printf("C++17 header interop test passed!\n");
    return 0;
}
