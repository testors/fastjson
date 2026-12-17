# fastjson

Extreme read-only, Zero-DOM, zero-dependency C11 JSON / JSONL scanner library and CLI (`fj`).

Inspired by zero-DOM streaming scanner designs: single-pass pointer scanning, zero-copy string slices, in-place unescaping, lazy number parsing, 64-byte SIMD/PMULL subtree skipping, and compile-time specialized `fast` vs `strict` modes.

## Features

- **Zero-DOM / Zero-Allocation Hot Path**: Pull/Cursor core ([include/fastjson.h](include/fastjson.h)) performs 0 `malloc` calls during scanning and has **zero `strtod`/locale dependencies** (Clinger + 128-bit Eisel-Lemire + exact multi-precision decimal `f64` parser).
- **2-Track Mode (`FJ_MODE_FAST` / `FJ_MODE_STRICT`)**:
  - `FJ_MODE_STRICT`: Full RFC 8259 + UTF-8 + surrogate pair conformance (100% pass on `nst/JSONTestSuite`: 95/95 `y_*`, 188/188 `n_*`, 0 crashes/UB on `i_*`; 1,000,000-case differential fuzzing vs `yyjson` with 0 mismatches under ASan/UBSan).
  - `FJ_MODE_FAST`: Trusted-input fast path with 64B NEON+PMULL branchless container skipping (up to 28+ GB/s).
- **Layer 0 Streaming I/O** ([include/fastjson_io.h](include/fastjson_io.h)): 64B padded buffers (`fj_buf`), POSIX `mmap` loader (`fj_mmap`), and O(1)-memory streaming JSONL reader (`fj_jsonl_reader`).
- **Layer 2 Zero-Overhead Path & 1-Pass Projection** ([include/fastjson_path.h](include/fastjson_path.h)): Stack-allocated compiled paths (`a.b[0].c` and RFC 6901 `/a/b/0/c`) and static prefix-trie 1-pass multi-field extractor (`fj_proj`).
- **CLI Tool (`fj`)** ([cli/fj_main.c](cli/fj_main.c)): `get`, `extract` (TSV/CSV + `--where` + `--jsonl`), `validate`, `stats`, and `bench`.

## Build & Test

```bash
# Build static library (build/libfastjson.a) and CLI binary (./fj)
make all

# Run Layer 0 / Layer 1 / Layer 2 unit tests with ASan + UBSan (-Werror)
make test-san

# Run nst/JSONTestSuite RFC 8259 conformance suite (318 cases, ASan + UBSan)
make test-conformance

# Run CLI regression tests and yyjson differential fuzzer (ASan + UBSan)
make test-cli
make test-fuzz FUZZ_ITERS=100000

# Build and run 10-adapter comparison benchmark suite
make bench-deps
make bench
```

## CLI Quick Start

```bash
# Extract a single path from JSON or JSONL
./fj get data.json 'user.profile.name' --raw
./fj get logs.jsonl --jsonl 'req.latency_ms' --max-rows 10

# 1-pass multi-field TSV/CSV extraction with filter (O(1) memory on JSONL)
./fj extract logs.jsonl --jsonl --mode fast \
  --where level=ERROR \
  --fields ts,user.id,req.latency_ms,msg --tsv

# Extract rows from a nested array inside a single JSON document
./fj extract api_events.json --root events --fields id,user.tier,latency_ms --csv --header

# High-speed RFC 8259 + UTF-8 validation
./fj validate --strict payload.json
./fj validate --strict --jsonl huge.jsonl

# Zero-DOM structure summary & throughput benchmark
./fj stats api_events.json
./fj bench api_events.json --mode fast --op walk
```

## Architecture & Benchmarks

- Full design document: [docs/design.md](docs/design.md)
- Benchmark suite documentation: [bench/README.md](bench/README.md)
