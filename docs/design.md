# fastjson Design Document

`fastjson` is a C11 JSON scanner library and CLI tool built specifically for **high-speed, read-only** workloads.  
It takes the core design principles proven in `xlsx2tsv` (Zero-DOM, one-way pointer scanning, in-place decoding, zero-copy slices, fast skipping of irrelevant regions) and refines them for JSON and large JSONL (NDJSON) files.

---

## 1. Goals and Non-Goals

### 1.1 Goals
1. **Zero-DOM / zero-allocation hot path**: No DOM trees, node objects, or hash tables; the hot path makes `0` `malloc` calls.
2. **On-demand Pull/Cursor core**: Read only the values the caller consumes, at minimal cost, and skip uninteresting object/array subtrees at very high speed (`fj_skip_value`).
3. **Zero-copy first + in-place unescaping**: Strings without escapes (`\`) are returned as `(ptr, len)` slices of the original buffer; only strings with escapes are decoded, in place (or into a scratch buffer).
4. **Lazy number parsing**: Numbers are captured as raw slices and converted to `i64`/`u64`/`f64` only when requested.
5. **Zero-overhead path query layer**: Provide `a.b[0].c` path queries and 1-pass multi-field extraction without adding a single byte or branch to the core.
6. **Two-track modes (`fast` / `strict`)**: A maximum-speed path for trusted internal data (`fast`) and a fully RFC 8259 + UTF-8 conformant path (`strict`) coexist through compile-time specialization.
7. **Minimal dependencies**: Only the C11 standard library (POSIX `mmap` is an optional file loader), so it builds and embeds anywhere.

### 1.2 Non-Goals
- Building, modifying, or serializing a DOM (JSON write/edit)
- Random-access optimization for repeatedly looking up arbitrary keys of the same object (a fast DOM parser such as `yyjson` is a better fit)
- Non-standard extensions such as JSON5, comments (`//`, `/* */`), or trailing commas

---

## 2. Architecture Layers

The boundary between the core and the convenience layers is strictly separated so that **features you don't use cost exactly zero**.

```mermaid
flowchart TD
    L3["Layer 3: CLI Tool (fj)<br/>get / extract / validate / bench"]
    L2["Layer 2: Path & Projection Layer<br/>fj_path (single path) / fj_proj (1-pass multi-field)"]
    L1["Layer 1: Core Pull/Cursor Scanner<br/>fj_scanner / obj & arr iteration / skip_value / scalar decode"]
    L0["Layer 0: Input & Buffer Layer<br/>Padded Buffer / mmap Loader / JSONL Line Streamer"]

    L3 --> L2
    L3 --> L1
    L2 --> L1
    L1 --> L0
```

| Layer | Files (planned) | Responsibility | Dependency on Core |
| --- | --- | --- | --- |
| Layer 0 | `include/fastjson_io.h`, `src/fastjson_io.c` | Padded buffer management, `mmap`/file loading, JSONL line streaming | Lowest level |
| Layer 1 | `include/fastjson.h`, `src/fastjson.c` | Pure Pull/Cursor scanner, two-track (`fast`/`strict`) tokenizer, scalar decoding | Independent of Layer 0 (accepts only a buffer pointer) |
| Layer 2 | `include/fastjson_path.h`, `src/fastjson_path.c` | Precompiled paths (`fj_path`), scoped navigation, 1-pass multi-path projection (`fj_proj`) | Calls only the Layer 1 public API |
| Layer 3 | `cli/fj_main.c` | `get`, `extract` (TSV/CSV), `validate`, `stats`, `bench` CLI | Combines Layers 0–2 |

---

## 3. Input and Memory Model

### 3.1 Padded Buffer Contract (`FJ_PADDING = 64`)
One bottleneck of a fast scanner is the `pos < end` bounds check performed on every byte.

- **Padded input (fast path)**: The scanner accepts a buffer that guarantees **at least 64 bytes of `0x00` padding** after the input data `[0, len)`.
  - Over-reading past the end of the buffer is safe for 64-bit SWAR loads and future NEON (16B) / AVX2 (32B) / AVX-512 (64B) vector loads.
  - `0x00` is not a valid JSON character (it is forbidden even inside strings), so it works as a natural sentinel.
- **Unpadded external buffers**: So that callers can use buffers they already own (with no tail padding), the scanner either switches to a safe path for the last 64 bytes before the end, or the loader helper (`fj_buf_alloc_padded`) is used.

### 3.2 `mutable` vs `const` Buffers (Reconciling In-Place and `mmap`)
After UTF-8 decoding, a JSON string escape (`\n`, `\"`, `\uXXXX`, UTF-16 surrogate pairs) is **never longer than its source**.

| Input Buffer Kind | Strings Without Escapes | Strings With Escapes |
| --- | --- | --- |
| `mutable` (`malloc` / `MAP_PRIVATE`) | **Zero-copy** (`orig_ptr, len`) | **In-place unescape** (overwrites the source buffer, 0 `malloc`) |
| `const` (`mmap(PROT_READ)` / string literal) | **Zero-copy** (`orig_ptr, len`) | Decoded into a caller-provided **scratch buffer** (reused, 0 `malloc`) |

- Because the string scan records whether a `\` was seen in a flag (`FJ_STR_HAS_ESCAPE`), escape-free strings, which make up the vast majority, pass through fully zero-copy in both modes.

### 3.3 Large JSONL (NDJSON) Line Streaming Model
A single JSON document is processed as a whole buffer (or `mmap`), but JSONL files of several GB to tens of GB are streamed line by line instead of being loaded into memory at once.

- **Fixed refill buffer**: A default `256 KiB`–`1 MiB` buffer (+ `64B` trailing padding) is filled with `read()`.
- **Line splitting**: Record boundaries are found quickly with `memchr(cur, '\n', avail)`, handling `\r\n` and a missing final newline.
- **Zero-allocation record scanning**: Each line slice `[line_start, line_end)` is bound directly to a Layer 1 `fj_scanner`. The `\n` after the line is temporarily overwritten with a `0x00` sentinel, or combined with the padding region, to avoid copying.
- **Very long single lines**: If a single JSONL line exceeds the default buffer, the buffer doubles up to the configured `max_line_bytes` limit (e.g. 64 MiB by default); beyond that, `FJ_ERR_LINE_TOO_LONG` is returned.

---

## 4. Two-Track Parsing Modes (`fast` vs `strict`)

This adapts the `game-db-fast` / `generic` split from `xlsx2tsv` to JSON.

### 4.1 Behavior by Mode

| Aspect | `FJ_MODE_FAST` (trusted input) | `FJ_MODE_STRICT` (RFC 8259 + UTF-8) |
| --- | --- | --- |
| Target workloads | Internal logs, serialization pipelines, pre-validated data | External APIs, user uploads, untrusted input |
| Literals (`true`/`false`/`null`) | Identify by first character, then jump a fixed offset (`+4`/`+5`) | Exact literal byte comparison |
| Inside strings | Look only for `"` and `\` | Reject control characters (`0x00..0x1F`), allow only valid escapes, fully validate UTF-8 and surrogate pairs |
| Numbers | Skip to a delimiter (` `, `,`, `]`, `}`) and parse on request | Fully validate RFC 8259 grammar (no leading `0`, decimal point/exponent rules) |
| `skip_value` | Minimal state machine (`depth` + string boundaries) for maximum speed | Also validates the grammar inside skipped subtrees |
| Nesting depth (`max_depth`) | Basic upper-bound check (prevents overflow) | Strictly enforced `max_depth` (default 512, configurable) |
| Trailing garbage | Returns as soon as the root value ends | Error if anything other than whitespace follows the root value |

### 4.2 Branch-Free Two-Track Implementation
Checking `if (s->mode == FJ_MODE_STRICT)` on every token inside the hot loop hurts branch prediction and code size.

- The core scanning implementation lives in an internal template header (`src/fastjson_core_impl.h`) that is **included twice under compile-time macros (`FJ_STRICT=0`, `FJ_STRICT=1`) to generate a dedicated pair of functions**.
  - E.g. `fj_skip_value_fast` / `fj_skip_value_strict`, `fj_scan_string_fast` / `fj_scan_string_strict`
- A per-mode function table or a single top-level dispatch at the public API entry point or at scanner initialization lets the `fast` binary code drop the validation logic entirely (dead-code elimination).

---

## 5. Layer 1: Core Pull/Cursor API Design

### 5.1 Core Types
```c
typedef enum {
    FJ_MODE_FAST   = 0,
    FJ_MODE_STRICT = 1,
} fj_mode;

typedef enum {
    FJ_TYPE_NULL   = 0,
    FJ_TYPE_BOOL   = 1,
    FJ_TYPE_NUMBER = 2,
    FJ_TYPE_STRING = 3,
    FJ_TYPE_ARRAY  = 4,
    FJ_TYPE_OBJECT = 5,
} fj_type;

typedef enum {
    FJ_OK = 0,
    FJ_END,                 // Object/array iteration finished normally
    FJ_ERR_SYNTAX,
    FJ_ERR_UNEXPECTED_EOF,
    FJ_ERR_TYPE_MISMATCH,
    FJ_ERR_INVALID_ESCAPE,
    FJ_ERR_INVALID_UTF8,
    FJ_ERR_INVALID_NUMBER,
    FJ_ERR_NUMBER_OVERFLOW,
    FJ_ERR_MAX_DEPTH,
    FJ_ERR_BUFFER_TOO_SMALL,
    FJ_ERR_TRAILING_DATA,
} fj_status;

enum {
    FJ_STR_NONE       = 0,
    FJ_STR_HAS_ESCAPE = 1u << 0,
    FJ_STR_DECODED    = 1u << 1,
};

typedef struct {
    const char* ptr;
    uint32_t    len;
    uint32_t    flags;
} fj_str;

typedef struct {
    const char* buf;        // Start of input
    const char* cur;        // Current scan position
    const char* end;        // End of valid data (flags indicate whether FJ_PADDING follows)
    uint32_t    depth;
    uint32_t    max_depth;
    uint8_t     mode;       // FJ_MODE_FAST | FJ_MODE_STRICT
    uint8_t     flags;      // MUTABLE | PADDED | VALUE_PENDING
    uint16_t    reserved;
    fj_status   err;
    size_t      err_offset;
} fj_scanner;
```

### 5.2 Cursor Consumption Contract (Value-Pending Rule)
The most common bug with pull scanners is reading an object key and then calling `fj_obj_next()` again without consuming its value.

- `fj_obj_next(&s, &key)` consumes the key and the `:`, **leaves the cursor at the start of the value**, and sets the `VALUE_PENDING` bit.
- Reading the value (`fj_get_*`, `fj_obj_begin`, `fj_arr_begin`, `fj_skip_value`) clears `VALUE_PENDING`.
- If the caller sees an uninteresting key and calls `fj_obj_next()` again without calling anything, **`fj_skip_value()` runs automatically** and the scanner safely advances to the next key. (An explicit `fj_skip_value()` call is supported at the same cost.)

### 5.3 Basic Usage (Pull/Cursor)
```c
fj_scanner s;
fj_init_padded(&s, buf, len, FJ_MODE_FAST | FJ_FLAG_MUTABLE);

if (fj_obj_begin(&s) == FJ_OK) {
    fj_str key;
    while (fj_obj_next(&s, &key) == FJ_OK) {
        if (fj_str_eq_lit(key, "id")) {
            int64_t id = 0;
            fj_get_i64(&s, &id);
        } else if (fj_str_eq_lit(key, "name")) {
            fj_str name;
            fj_get_str_inplace(&s, &name); // Zero-copy when there are no escapes
        } else {
            fj_skip_value(&s); // Optional: the next fj_obj_next skips automatically
        }
    }
}
```

### 5.4 Scalar Read API Summary
- Type peek: `fj_peek_type(&s, &type)` (does not move the cursor; skips whitespace only)
- Raw slices (no copy):
  - `fj_get_raw_str(&s, &raw)` — returns the raw slice inside the quotes + `FJ_STR_HAS_ESCAPE`
  - `fj_get_raw_num(&s, &raw)` — returns the raw number slice (no conversion)
  - `fj_get_raw_value(&s, &raw)` — returns the raw JSON slice of the whole current value (including nested objects/arrays)
- Decoded reads:
  - `fj_get_str_inplace(&s, &out)` — mutable buffers only; decodes in place only when `HAS_ESCAPE`
  - `fj_get_str_copy(&s, scratch, cap, &out)` — works with const buffers; without `HAS_ESCAPE`, `out.ptr` points into the source (zero-copy), and only with it is the string decoded into `scratch`
  - `fj_get_i64(&s, &v)` / `fj_get_u64(&s, &v)` / `fj_get_f64(&s, &v)` / `fj_get_bool(&s, &v)` / `fj_get_null(&s)`
- Skip: `fj_skip_value(&s)`

---

## 6. Layer 2: A Thin Path Query Layer Without Sacrificing Performance

> **Key question**: "Can we offer an `a.b[0].c` path query helper without giving up the minimal surface and peak performance of the Pull/Cursor core API?"  
> **Answer**: **Yes.** It is solved in three steps: an outer layer that never touches the core, precompilation, and 1-pass projection.

### 6.1 Principle 1 — Exactly `0` Core Overhead
- Layer 1 (the `fj_scanner` struct and every scan loop) knows nothing about path strings or query state.
- Layer 2 (`fastjson_path.h`) is implemented purely by combining Layer 1's `fj_obj_begin`, `fj_obj_next`, `fj_arr_begin`, `fj_arr_next`, and `fj_skip_value`.
- Code that uses only Pull/Cursor therefore pays **0** additional cost in binary size, cache footprint, and branches.

### 6.2 Principle 2 — Precompiled Fixed-Struct Paths (`fj_path`)
The first reason path queries get slow is the cost of parsing a string like `"user.profile.items[0].id"` for every record.

```c
#define FJ_MAX_PATH_DEPTH 32

typedef enum {
    FJ_SEG_KEY   = 0,
    FJ_SEG_INDEX = 1,
} fj_seg_kind;

typedef struct {
    fj_seg_kind kind;
    union {
        struct {
            const char* ptr;
            uint32_t    len;
        } key;
        uint32_t index;
    };
} fj_path_seg;

typedef struct {
    fj_path_seg segs[FJ_MAX_PATH_DEPTH];
    uint32_t    count;
} fj_path;
```

- **Compile once, execute many**: When scanning 10 million JSONL lines, `fj_path_compile("user.profile.items[0].id", &path)` is called **exactly once at startup**. There is no dynamic allocation (`malloc`) at all; the path lives on the stack.
- **One-off convenience call**: `fj_find_path(&s, "a.b[0].c")` also compiles a stack `fj_path` internally before running it, so it makes 0 `malloc` calls.
- **Hot matching rules**:
  1. If the current segment is `FJ_SEG_KEY`, enter the object and loop over `fj_obj_next(&s, &k)`.
  2. If `!(k.flags & FJ_STR_HAS_ESCAPE)` (most JSON keys), compare immediately **without unescaping**: `k.len == seg.key.len && memcmp(k.ptr, seg.key.ptr, k.len) == 0`. (Only keys containing escapes fall back to comparison via a 64B–256B stack buffer.)
  3. On mismatch, call `fj_skip_value(&s)` right away.
  4. If the segment is `FJ_SEG_INDEX`, advance quickly with `fj_skip_value(&s)` while `idx < seg.index`.
  5. On reaching the last segment, **return `FJ_OK` with the `fj_scanner` stopped at the start of the value**, so the caller can continue directly with `fj_get_i64`, `fj_get_str_inplace`, or a nested `fj_obj_next`.

### 6.3 Principle 3 — Avoid Rescanning (N-Pass) for Multi-Field Lookups
Where a naive path helper really gets slow is **scanning from the root five times to pull five paths out of the same document**. Two techniques eliminate this at the source.

1. **Scoped navigation**
   - Enter the common parent once via a path, then extract everything inside in one pass with the core Pull loop.
   ```c
   if (fj_find_compiled(&s, &path_user_profile) == FJ_OK && fj_obj_begin(&s) == FJ_OK) {
       fj_str k;
       while (fj_obj_next(&s, &k) == FJ_OK) {
           // Extract id, name, email, etc. together in a single pass
       }
   }
   ```
2. **1-pass multi-path projection (`fj_proj`, a Layer 2 extension)**
   - When several paths must be extracted, as in the CLI `fj extract --fields user.id,meta.ts,items[0].price`, the path list is precompiled into a **static prefix trie** (a fixed-array node pool).
   - The scanner walks the document **exactly once (1-pass)**, descending only into branches that match the trie and skipping every key/index not in the trie with `fj_skip_value`.
   - Each target leaf writes into a result slot array `fj_str out_raw[N]` (or scalar values), and once every field is filled the scanner **exits early** without looking at the rest of the document. (A particularly strong advantage in `FJ_MODE_FAST`.)

### 6.4 Path Syntax (Minimal, Unambiguous Rules)
- Dotted keys: `a.b.c`
- Array indices: `items[0].name`, `[0][1]`
- Keys containing special characters (dots or brackets): `["a.b"][0]["k[1]"]`
- Wildcards (`[*]`) are excluded from the first-version core paths; when needed, combine an array iterator with relative paths

---

## 7. Low-Level Performance Optimizations

### 7.1 256-Byte Character Class Table
Instead of branch chains (`c == ' ' || c == '\t' || ...`), a single lookup into a 256-byte LUT that stays resident in L1 cache is used.
- Bitmask classes: `WS` (4 whitespace characters), `STR_STOP` (`"`, `\`, `0x00..0x1F`), `NUM_END` (whitespace, `,`, `]`, `}`, `0x00`), `STRUCT` (`{`, `}`, `[`, `]`, `:`, `,`)

### 7.2 SWAR (Phase 1) → Optional SIMD (Phase 2)
To maximize performance while keeping code complexity under control, only three hotspot functions are isolated as acceleration targets.

| Hot Function | Phase 1 (100% portable C11) | Phase 2 (optional per-architecture acceleration) |
| --- | --- | --- |
| `fj_skip_ws` | Fast 1-byte exit (usually not whitespace) + 8B SWAR for long whitespace runs | NEON / AVX2 |
| `fj_scan_string` | 64-bit SWAR detecting `"` / `\` / `< 0x20` at once (Mycroft zero-byte technique) | NEON (`vceqq_u8` + `vcgtq_u8`) / AVX2 (`_mm256_cmpeq_epi8`) |
| `fj_skip_value` | Reuse `fj_scan_string` for string regions; SWAR search for `{ } [ ] "` elsewhere | NEON / AVX2 bitmask scan |

> **Design principle**: Only the three internal kernels are split out into `src/fj_simd_*.h`; the higher-level state machine stays a single, architecture-independent source.

### 7.3 Fast String Unescaping
- `fj_get_str_inplace` / `fj_get_str_copy` move no bytes until the first `\`.
  - `inplace` mode: advance the pointer to the first `\`, then start overwriting from `dst = src = first_backslash`.
  - `copy` mode: if `HAS_ESCAPE` is false, return the source pointer without copying at all; if true, copy the part before the first `\` with a single `memcpy`.
- `\uXXXX` is decoded immediately with a 4-digit hex LUT; when a high surrogate `0xD800..0xDBFF` is found, it is combined with the following `\uDC00..0xDFFF` and encoded as 4-byte UTF-8.

### 7.4 Fast Number Parsing
- **Integers (`i64` / `u64`)**: A dedicated loop without `strtoll`'s locale checks and call overhead. Up to 18 digits accumulate quickly with no overflow branches; only the 19–20 digit boundary is checked precisely.
- **Floating point (`f64`)**:
  - Phase 1: A `double`-exact fast path (powers-of-ten table) for short, common values (≤ 15 significant digits, exponent in `[-22, 22]`), with a `strtod` fallback otherwise (mind the C locale).
  - Phase 2: Adopt the **Eisel-Lemire algorithm** for fully locale-independent, exact, fast parsing across the whole range.

---

## 8. CLI Tool (`fj`) Design

A lightweight CLI, `fj`, doubles as a library validator, a practical tool, and a benchmark.

### 8.1 Main Subcommands
```bash
# 1. Extract a single path value (single JSON or each JSONL line)
fj get data.json 'user.profile.name'
fj get logs.jsonl --jsonl 'error.code'

# 2. 1-pass multi-field table extraction (JSONL or root JSON array → TSV/CSV)
fj extract logs.jsonl --jsonl --fields ts,level,user.id,latency_ms --tsv
fj extract items.json --fields id,name,price --csv --max-rows 10000

# 3. Fast syntax validation
fj validate --strict payload.json
fj validate --strict --jsonl huge.jsonl

# 4. Structure/size summary (Zero-DOM scan)
fj stats huge.jsonl --jsonl

# 5. Built-in throughput benchmark (measures GB/s)
fj bench sample.json --mode fast
```

### 8.2 Common Option Contract
- `--mode fast|strict` (default: `strict` for `validate`; `strict` for `get`/`extract` unless `fast` is given explicitly — the CLI defaults to `strict` for safety, with `--mode fast` for large internal pipelines)
- `--jsonl`: Treat input as an NDJSON/JSONL stream
- `--raw` / `--json`: Control whether string quotes are stripped
- `--max-rows n`, `--max-output-bytes n`: Resource guards
- `--quiet`: Hide progress/summary logs; print only fatal errors to `stderr`

---

## 9. Repository Layout and Milestones

### 9.1 Directory Layout
```text
fastjson/
├── Makefile
├── README.md
├── docs/
│   └── design.md
├── include/
│   ├── fastjson.h          # Layer 1: Core Pull/Cursor API
│   ├── fastjson_io.h       # Layer 0: Padded Buffer / mmap / JSONL Streamer
│   └── fastjson_path.h     # Layer 2: Compiled Path & 1-Pass Projection API
├── src/
│   ├── fastjson.c
│   ├── fastjson_core_impl.h # fast/strict compile-time specialization template
│   ├── fastjson_io.c
│   ├── fastjson_path.c
│   └── fastjson_num.c      # Fast integer/float parsers
├── cli/
│   └── fj_main.c           # Layer 3: fj CLI
├── tests/
│   ├── test_core.c
│   ├── test_path.c
│   ├── test_jsonl.c
│   └── run_json_test_suite.py
└── bench/
    └── bench_scan.c
```

### 9.2 Milestones

| Phase | Goal | Definition of Done |
| --- | --- | --- |
| **Phase 1: Core MVP** | Layer 1 (`FJ_MODE_FAST` + `FJ_MODE_STRICT`), padded buffers, in-place/copy string decoding, integer/float parsers | Unit tests + 100% `strict` pass on JSONTestSuite (`y_*`, `n_*`), clean under ASan/UBSan |
| **Phase 2: Path & JSONL & CLI** | `fj_path` precompiled queries, `fj_proj` 1-pass multi-field extractor, JSONL streaming reader, `fj` CLI (`get`/`extract`/`validate`) | Constant (O(1)) memory verified while streaming hundreds of MB of JSONL, CLI regression tests pass |
| **Phase 3: Extreme Optimization** | SWAR tuning + separate NEON/AVX2 kernels, Eisel-Lemire float parser, comparison benchmarks | GB/s report for `fast` skip/extract, positioning against `jq`/`yyjson` verified |

---

## 10. Verification and Benchmark Plan

### 10.1 Correctness and Safety
- **RFC 8259 conformance**: Automatically verify the `y_` (must accept), `n_` (must reject), and `i_` (implementation-defined) cases of [JSONTestSuite](https://github.com/nst/JSONTestSuite) under `FJ_MODE_STRICT`
- **Boundary/malicious input tests**:
  - 10,000-deep nested `[` / `{` → `FJ_ERR_MAX_DEPTH`
  - Truncated UTF-8 / lone surrogate `\uD800` → `FJ_ERR_INVALID_UTF8` / `FJ_ERR_INVALID_ESCAPE`
  - Edge cases around the 64-byte padding boundary (lengths 0, 1, 15, 16, 31, 32, 63, 64, 65)
  - Byte-for-byte equivalence between `mutable` in-place results and `const` copy results
- **Sanitizers & fuzzing**: `-fsanitize=address,undefined` builds out of the box + a `libFuzzer` harness

### 10.2 Performance Benchmarks
1. **Pure skip throughput (GB/s)**: Speed of `fj_skip_value` over the entire root of large JSON files (`twitter.json`, `citm_catalog.json`, `canada.json`, and similar) (`fast` vs `strict`)
2. **Selective extraction throughput (GB/s)**: Extract 3–5 nested fields from ~1 GB of JSONL with `fj_proj` (1-pass) and output TSV
3. **Pull vs. path overhead**: For the same schema, measure the cycle/throughput difference between a pure Layer 1 Pull loop and Layer 2 `fj_path`/`fj_proj` (target: `fj_proj` within 5–10% of Pull)
4. **Memory/allocation profile**: Confirm `0` `malloc` calls on the hot path and a fixed RSS while streaming JSONL, independent of file size
