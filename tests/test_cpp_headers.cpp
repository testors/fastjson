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

    std::printf("C++17 header interop test passed!\n");
    return 0;
}
