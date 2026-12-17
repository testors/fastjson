# fastjson

Extreme read-only, **Zero-DOM**, zero-dependency C11 JSON / JSONL scanner library (`libfastjson.a`) and CLI tool (`fj`).

Built around single-pass pointer scanning, zero-copy string slices, 1-pass in-place unescaping, lazy number parsing, locale-independent Eisel-Lemire `f64` conversion, 64-byte SIMD/PMULL subtree skipping, and compile-time specialized `fast` vs `strict` modes.

## Highlights

- **Zero-DOM / Zero-Allocation Hot Path**: Layer 1 Pull/Cursor core ([include/fastjson.h](include/fastjson.h)) performs **0 `malloc` calls** and has **zero external runtime dependencies** (`strtod`, `libm`, `locale` free — only `memchr`/`memcmp`/`memcpy`/`memmove`).
- **2-Track Parsing (`FJ_MODE_FAST` / `FJ_MODE_STRICT`)**:
  - `FJ_MODE_STRICT`: Full RFC 8259 + UTF-8 + UTF-16 surrogate pair conformance (**318/318** on `nst/JSONTestSuite`: 95/95 `y_*`, 188/188 `n_*`, 0 UB/crashes on `i_*`; **1,000,000-case** differential fuzzing vs `yyjson` with 0 mismatches under ASan/UBSan).
  - `FJ_MODE_FAST`: Trusted-input fast path with 64B NEON+PMULL branchless container skipping (**28+ GB/s** on deep skips).
- **Layer 0 Streaming I/O** ([include/fastjson_io.h](include/fastjson_io.h)): 64B zero-padded buffers (`fj_buf_alloc_padded` / `fj_buf_read_stream`), OS-independent pull-stream JSONL reader (`fj_jsonl_open_stream` via `fj_read_fn` for custom archive/pack/HTTP backends + `fj_jsonl_open_memory`), plus optional POSIX file/`mmap` helpers (excludable via `-DFJ_NO_POSIX_IO` or on Windows).
- **Layer 2 Zero-Overhead Path & 1-Pass Projection** ([include/fastjson_path.h](include/fastjson_path.h)): Stack-allocated compiled paths (`a.b[0].c` and RFC 6901 `/a/b/0/c`) and static prefix-trie 1-pass multi-field extractor (`fj_proj`).
- **Layer 3 CLI (`fj`)** ([cli/fj_main.c](cli/fj_main.c)): `get`, `extract` (TSV/CSV + `--where` + `--jsonl`), `validate`, `stats`, and `bench`.
- **Portable C11 + C++17 + MSVC Ready**: Pure portable C11 public headers (tested with `-DFJ_NO_SIMD -DFJ_NO_POSIX_IO` and `c++ -std=c++17 -Wall -Wextra -Werror`).

---

## Benchmark Summary (Apple Silicon `arm64`, `-O3 -march=native`)

10-adapter comparison benchmark (70/70 checksums verified, median decimal MB/s; full methodology in [bench/README.md](bench/README.md)):

| Workload | `fastjson_fast` | `fastjson_strict` | `simdjson_ondemand` | `yyjson_insitu` | `yyjson` | `rapidjson_insitu` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **w1** Full Parse (`api_events.json`, 9.0 MiB) | **2,401** | 2,306 | 1,858 | 2,329 | 2,232 | 884 |
| **w2** Selective Extract 3 cols (9.0 MiB) | **4,417** | 2,211 | 3,593 | 2,782 | 2,650 | 944 |
| **w3** Deep Path Lookup (`deep_nested.json`, 4.1 MiB) | **28,486** | **4,119** | 3,620 | 2,562 | 2,604 | 719 |
| **w4a** Numbers Skip Lazy (`numbers_heavy.json`, 3.4 MiB) | **13,555** | 1,984 | 3,453 | 2,139 | 2,071 | 1,161 |
| **w4b** Numbers Sum `f64` (3.4 MiB) | **2,012** | **1,979** | 1,571 | 1,822 | 1,784 | 1,100 |
| **w5** Strings Decode & Escapes (6.8 MiB) | **1,088** | 1,039 | 1,071 | 1,017 | 1,001 | 859 |
| **w6** JSONL 1-Pass (`logs.jsonl`, 28.4 MiB) | **4,978** *(1T)* | 1,973 *(1T)* | **5,115** *(2T)* | 2,733 *(1T)* | 2,563 *(1T)* | 687 *(1T)* |

End-to-end CLI on `logs.jsonl` (28.4 MiB, 80,000 lines, 12,024 ERROR matches):
- `./fj extract logs.jsonl --jsonl --mode fast --where level=ERROR --fields ts,user.id,req.latency_ms,msg --tsv`: **19.7 ms (1,513 MB/s)** — **14.6x faster than `jq`** (287.6 ms / 103.6 MB/s).

---

## Build, Verify & Install

```bash
# Build static library (build/libfastjson.a) and CLI binary (./fj)
make all

# Run full verification gate:
#   ASan/UBSan unit tests + portable -DFJ_NO_SIMD + C++17 headers
#   + JSONTestSuite (318 cases) + CLI tests + yyjson differential fuzzer
make check

# Install fj, libfastjson.a, headers, and pkg-config file (fastjson.pc)
make install PREFIX=/usr/local

# Run full 10-adapter comparison benchmarks
make bench-deps
make bench
```

---

## C11 API Quick Start

### 1. Layer 1 — Zero-DOM Pull / Cursor Scanner

```c
#include "fastjson.h"
#include <stdio.h>

void parse_event(const char* buf, size_t len) {
    fj_scanner s;
    fj_init(&s, buf, len, FJ_MODE_STRICT);

    fj_obj obj;
    if (fj_obj_begin(&s, &obj) != FJ_OK) return;

    fj_str key;
    while (fj_obj_next(&s, &obj, &key) == FJ_OK) {
        if (fj_str_eq_lit(key, "id")) {
            int64_t id = 0;
            fj_get_i64(&s, &id);
            printf("id=%lld\n", (long long)id);
        } else if (fj_str_eq_lit(key, "name")) {
            char scratch[256];
            fj_str name;
            // Zero-copy when no escapes; decodes into scratch only if escaped
            if (fj_get_str_copy(&s, scratch, sizeof(scratch), &name) == FJ_OK) {
                printf("name=%.*s\n", (int)name.len, name.ptr);
            }
        }
        // Unread values are automatically skipped on the next fj_obj_next()
    }
}
```

### 2. Layer 2 — 1-Pass Multi-Field Projection (`fj_proj`) + Layer 0 JSONL Streaming

```c
#include "fastjson_io.h"
#include "fastjson_path.h"
#include <stdio.h>

void scan_jsonl(const char* path) {
    const char* paths[] = {"ts", "level", "user.id", "/req/latency_ms"};
    fj_proj proj;
    fj_proj_compile(paths, 4, &proj); // Compiled once on stack (0 malloc)

    fj_jsonl_reader r;
    if (fj_jsonl_open_file(path, 0, 0, &r) != FJ_OK) return;

    fj_jsonl_line line;
    fj_proj_field out[4];
    while (fj_jsonl_next(&r, &line) == FJ_OK) {
        fj_scanner s;
        fj_jsonl_init_scanner(&s, &line, FJ_MODE_FAST);
        if (fj_proj_exec_root(&s, &proj, out) == FJ_OK &&
            out[1].found && fj_str_eq_lit(out[1].raw, "ERROR")) {
            printf("%.*s\t%.*s\t%.*s\n",
                   (int)out[0].raw.len, out[0].raw.ptr,
                   (int)out[2].raw.len, out[2].raw.ptr,
                   (int)out[3].raw.len, out[3].raw.ptr);
        }
    }
    fj_jsonl_close(&r);
}
```

---

## CLI Quick Start

```bash
# Single path lookup (dot/bracket or RFC 6901 JSON Pointer)
./fj get data.json 'user.profile.name' --raw
./fj get logs.jsonl --jsonl '/req/latency_ms' --max-rows 10

# 1-pass multi-field TSV/CSV extraction with filter (O(1) memory on JSONL)
./fj extract logs.jsonl --jsonl --mode fast \
  --where level=ERROR \
  --fields ts,user.id,req.latency_ms,msg --tsv

# Extract rows from a nested array inside a single JSON document
./fj extract api_events.json --root events \
  --fields id,user.tier,metrics.latency_ms --csv --header

# High-speed RFC 8259 + UTF-8 validation
./fj validate --strict payload.json
./fj validate --strict --jsonl huge.jsonl

# Zero-DOM structure summary & built-in throughput benchmark
./fj stats api_events.json
./fj bench api_events.json --mode fast --op walk
```

## Documentation & License

- Architecture & design specification: [docs/design.md](docs/design.md)
- Benchmark suite details: [bench/README.md](bench/README.md)
- License: [MIT](LICENSE)
