# fastjson Benchmark Suite

A benchmark suite for comparing `fastjson` against leading high-performance JSON libraries on throughput (MB/s, GB/s) and correctness, fairly and under identical conditions.

## Libraries Compared

| Adapter | Language | Parsing Model | Role |
| --- | --- | --- | --- |
| `fastjson_fast` | C11 (NEON/SWAR) | Pull/Cursor (fast) | Trusted-input fast mode (Zero-DOM, 64B PMULL skipping, in-place) |
| `fastjson_strict` | C11 (NEON/SWAR) | Pull/Cursor (strict) | Strict RFC 8259 + UTF-8 validation mode |
| `simdjson_ondemand` | C++17 (SIMD) | Zero-DOM On-Demand | Primary architectural target (SIMD upper bound) |
| `simdjson_dom` | C++17 (SIMD) | SIMD DOM | Measures the Zero-DOM advantage over a SIMD DOM |
| `yyjson` | C99 | DOM | Baseline: fastest existing pure-C library |
| `yyjson_insitu` | C99 | DOM (in-situ) | C baseline with in-place string decoding |
| `rapidjson` | C++17 (NEON) | DOM | Baseline: representative fast C++ DOM |
| `rapidjson_insitu` | C++17 (NEON) | DOM (in-situ) | Baseline: RapidJSON in-situ DOM |
| `cjson` | C89 | DOM | Speedup over a general-purpose lightweight C DOM |
| `nlohmann_json` | C++17 | DOM (STL) | Baseline: popular C++ JSON library |
| `jq_cli` (`--with-jq`) | C (CLI) | CLI filter | CLI baseline for W6 (JSONL extraction) |

## Workloads (7)

For every workload, all adapters must produce **the same `count`, 64-bit FNV-1a `hash`, and `fsum` (within a relative error of `1e-9`)**; any mismatch fails the benchmark immediately.

| Code | Workload | Dataset | What It Measures |
| --- | --- | --- | --- |
| `w1` | Full Parse & Count | `api_events.json` | Throughput of parsing the whole document and visiting every value |
| `w2` | Selective Extract (3 cols) | `api_events.json` | Extracts only `id`, `user.tier`, and `metrics.latency_ms` while skipping ~80% irrelevant noise (key order varies) |
| `w3` | Deep Path Lookup | `deep_nested.json` | A single path lookup into the middle of nested bucket arrays, with early exit (`skip_value` + Layer 2 `fj_path`) |
| `w4a` | Numbers Skip (Lazy) | `numbers_heavy.json` | Skips GeoJSON coordinate arrays wholesale and extracts only `id` and `properties.code` (benefit of lazy number parsing) |
| `w4b` | Numbers Sum (`f64`) | `numbers_heavy.json` | Parses and sums every `lon`/`lat` coordinate as a float (floating-point parser throughput) |
| `w5` | Strings Decode & Escapes | `strings_heavy.json` | Mixed decoding of escape-free ASCII, UTF-8, and escapes/surrogate pairs (`\uD83D\uDE80`) |
| `w6` | JSONL 1-Pass Filter+Extract | `logs.jsonl` | Filters only `level == "ERROR"` rows from a large NDJSON file and extracts 4 fields (key order rotates) |

## Fairness Rules (Methodology)

1. **Guaranteed 64B tail padding**: Every input file is loaded into a `len + 64`-byte buffer whose trailing 64 bytes are zeroed.
2. **In-situ buffer restore**: For adapters with `mutates_input = 1` (`yyjson_insitu`, `rapidjson_insitu`, `fastjson_*`), the original buffer is copied back into the working buffer **outside the timer** before every iteration.
3. **Parser object reuse**: The `simdjson` parser and the `yyjson` JSONL line pool are kept in adapter state and reused, so each library is measured at its real best.
4. **Warm-up + adaptive iterations**: One verification run plus warm-up, then measurement for at least `min-iters` iterations and at least `target-sec` seconds, reporting `min` (peak), `median`, and `p95`.
5. **Uniform compiler flags**: `-O3 -DNDEBUG -march=native`
6. **Threading note (`w6`)**: Homebrew `simdjson` is built with `SIMDJSON_THREADS_ENABLED=1`, so in `w6` (`iterate_many`/`parse_many`) it can pipeline Stage 1 on a background thread. Keep this in mind when comparing it with single-threaded baselines (`yyjson`, `cjson`, `fastjson`).

## Running

```bash
# 1. Prepare comparison libraries (downloads yyjson; simdjson/cJSON are auto-detected via pkg-config)
make bench-deps

# 2. Generate deterministic benchmark datasets (seed=42, preset=quick|default|large)
make bench-data

# 3. Build and run the full benchmark (saves JSON + Markdown reports)
make bench

# Quick iteration run
make bench-quick

# Run only specific workloads/adapters
./bench/fj_bench --workload w2,w6 --adapter simdjson_ondemand,yyjson_insitu

# Compare two benchmark result JSON files (report diff)
python3 bench/run_bench.py --compare bench/results/baseline.json bench/results/latest.json
```
