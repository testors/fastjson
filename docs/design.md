# fastjson 설계 문서

`fastjson`은 **고속 읽기 전용(Read-Only)** 워크로드에 극단적으로 특화된 C11 JSON 스캐너 라이브러리 및 CLI 도구입니다.  
`xlsx2tsv`에서 검증된 핵심 설계 철학(Zero-DOM, 단방향 포인터 스캔, 제자리(in-place) 디코딩, Zero-copy 슬라이스, 비관심 영역 고속 스킵)을 JSON과 대용량 JSONL(NDJSON)에 맞게 정제해 적용합니다.

---

## 1. 설계 목표와 비목표

### 1.1 핵심 목표 (Goals)
1. **Zero-DOM / Zero-Allocation 핫패스**: DOM 트리, 노드 객체, 해시테이블을 만들지 않고 핫패스에서 `malloc` 호출을 `0`으로 유지합니다.
2. **On-Demand Pull/Cursor 코어**: 호출자가 소비하는 값만 최소 비용으로 읽고, 관심 없는 객체·배열 서브트리는 초고속 스킵(`fj_skip_value`)합니다.
3. **Zero-Copy 우선 + In-Place 언이스케이프**: 이스케이프(`\`)가 없는 문자열은 원본 버퍼의 `(ptr, len)` 슬라이스를 그대로 반환하고, 이스케이프가 있는 경우에만 제자리(또는 스크래치 버퍼)에서 디코딩합니다.
4. **지연 숫자 파싱 (Lazy Number Parsing)**: 숫자는 원문 슬라이스만 잡아두고 실제 `i64`/`u64`/`f64` 변환을 요청할 때만 파싱합니다.
5. **제로 오버헤드 경로 쿼리 계층**: 코어에 비용을 1바이트·1분기도 추가하지 않으면서 `a.b[0].c` 경로 쿼리와 다중 필드 1-pass 추출을 제공합니다.
6. **2트랙 모드 (`fast` / `strict`)**: 신뢰된 내부 데이터용 최대 속도 경로(`fast`)와 RFC 8259·UTF-8 완전 준수 경로(`strict`)를 컴파일 타임 특화로 공존시킵니다.
7. **최소 의존성**: 순수 C11 표준 라이브러리만 사용(POSIX `mmap`은 선택적 파일 로더)하여 어디서나 바로 빌드·내장할 수 있습니다.

### 1.2 비목표 (Non-Goals)
- DOM 생성·수정·직렬화(JSON Write/Edit)
- 동일 객체의 임의 키를 여러 번 반복 조회하는 랜덤 액세스 최적화 (이 용도는 `yyjson` 같은 고속 DOM 파서가 더 적합)
- JSON5, 주석(`//`, `/* */`), 후행 쉼표(trailing comma) 같은 비표준 확장

---

## 2. 아키텍처 계층 구조

코어와 편의 계층 사이의 경계를 엄격히 분리해 **사용하지 않는 기능의 비용을 정확히 0**으로 만듭니다.

```mermaid
flowchart TD
    L3["Layer 3: CLI Tool (fj)<br/>get / extract / validate / bench"]
    L2["Layer 2: Path & Projection Layer<br/>fj_path (단일 경로) / fj_proj (1-pass 다중 필드)"]
    L1["Layer 1: Core Pull/Cursor Scanner<br/>fj_scanner / obj & arr iteration / skip_value / scalar decode"]
    L0["Layer 0: Input & Buffer Layer<br/>Padded Buffer / mmap Loader / JSONL Line Streamer"]

    L3 --> L2
    L3 --> L1
    L2 --> L1
    L1 --> L0
```

| 계층 | 파일(예정) | 책임 | 코어 의존 방향 |
| --- | --- | --- | --- |
| Layer 0 | `include/fastjson_io.h`, `src/fastjson_io.c` | 패딩 버퍼 관리, `mmap`/파일 로드, JSONL 라인 스트리밍 | 최하위 |
| Layer 1 | `include/fastjson.h`, `src/fastjson.c` | 순수 Pull/Cursor 스캐너, 2트랙(`fast`/`strict`) 토크나이저, 스칼라 디코딩 | Layer 0에 비의존(버퍼 포인터만 수용) |
| Layer 2 | `include/fastjson_path.h`, `src/fastjson_path.c` | 사전 컴파일 경로(`fj_path`), 스코프 탐색, 1-pass 다중 경로 프로젝션(`fj_proj`) | Layer 1 공개 API만 호출 |
| Layer 3 | `cli/fj_main.c` | `get`, `extract`(TSV/CSV), `validate`, `stats`, `bench` CLI | Layer 0~2 조합 |

---

## 3. 입력 및 메모리 모델

### 3.1 패딩 버퍼 규약 (`FJ_PADDING = 64`)
고속 스캐너의 병목 중 하나는 매 바이트마다 수행하는 `pos < end` 경계 검사입니다.

- **패딩 보장 입력 (Fast Path)**: 입력 데이터 `[0, len)` 뒤에 **64바이트 이상의 `0x00` 패딩**이 보장된 버퍼를 받습니다.
  - 64비트 SWAR 로드 및 향후 NEON(16B)/AVX2(32B)/AVX-512(64B) 벡터 로드 시 버퍼 끝 오버리드(over-read)가 안전합니다.
  - `0x00`은 유효한 JSON 문자(문자열 내에서도 금지)가 아니므로 자연스러운 센티넬(sentinel)로 작동합니다.
- **비패딩 외부 버퍼 지원**: 호출자가 이미 보유한 임의 버퍼(끝 패딩 없음)도 사용할 수 있도록, 끝 경계 직전 64바이트 구간만 안전 경로로 전환하거나 로더 헬퍼(`fj_buf_alloc_padded`)를 제공합니다.

### 3.2 `mutable` vs `const` 버퍼 (In-Place와 `mmap`의 양립)
JSON 문자열 이스케이프(`\n`, `\"`, `\uXXXX`, UTF-16 서로게이트 페어)는 UTF-8 디코딩 후 길이가 **항상 원본 이하**입니다.

| 입력 버퍼 성격 | 이스케이프 없는 문자열 | 이스케이프 있는 문자열 |
| --- | --- | --- |
| `mutable` (`malloc` / `MAP_PRIVATE`) | **Zero-copy** (`orig_ptr, len`) | **In-place 언이스케이프** (원본 버퍼 덮어쓰기, `malloc` 0) |
| `const` (`mmap(PROT_READ)` / 문자열 리터럴) | **Zero-copy** (`orig_ptr, len`) | 호출자 제공 **스크래치 버퍼**에 디코딩 (재사용, `malloc` 0) |

- 문자열 스캔 시 `\` 포함 여부를 플래그(`FJ_STR_HAS_ESCAPE`)로 기록해 두므로, 전체 문자열의 대다수를 차지하는 무이스케이프 문자열은 두 모드 모두 완전 Zero-copy로 통과합니다.

### 3.3 대용량 JSONL (NDJSON) 라인 스트리밍 모델
단일 JSON은 전체 버퍼(또는 `mmap`)로 처리하되, 수 GB~수십 GB짜리 JSONL 파일은 파일을 통째로 메모리에 올리지 않고 라인 단위로 스트리밍합니다.

- **고정 리필 버퍼**: 기본 `256 KiB`~`1 MiB`(+ 뒤쪽 `64B` 패딩) 버퍼에 `read()`로 채웁니다.
- **라인 분리**: `memchr(cur, '\n', avail)`로 레코드 경계를 고속 탐색하고, `\r\n` 및 마지막 줄 개행 누락을 처리합니다.
- **Zero-allocation 레코드 스캔**: 각 라인 슬라이스 `[line_start, line_end)`를 그대로 Layer 1 `fj_scanner`에 바인딩합니다. 라인 뒤 `\n` 위치는 임시로 `0x00` 센티넬로 덮거나 패딩 구간과 연계해 복사를 피합니다.
- **초대형 단일 라인 대응**: 단일 JSONL 라인이 기본 버퍼를 넘으면 설정된 `max_line_bytes`(예: 기본 64 MiB) 한도까지 버퍼를 2배 확장하고, 초과 시 `FJ_ERR_LINE_TOO_LONG`을 반환합니다.

---

## 4. 2트랙 파싱 모드 (`fast` vs `strict`)

`xlsx2tsv`의 `game-db-fast` / `generic` 이원화 개념을 JSON에 맞게 도입합니다.

### 4.1 모드별 동작 비교

| 항목 | `FJ_MODE_FAST` (신뢰 입력) | `FJ_MODE_STRICT` (RFC 8259 + UTF-8) |
| --- | --- | --- |
| 대상 워크로드 | 내부 로그, 직렬화 파이프라인, 사전 검증된 데이터 | 외부 API, 사용자 업로드, 비신뢰 입력 |
| 리터럴 (`true`/`false`/`null`) | 첫 문자 판별 후 고정 오프셋 점프(`+4`/`+5`) | 정확한 리터럴 바이트 비교 |
| 문자열 내부 검사 | `"`와 `\`만 탐색 | 제어문자(`0x00..0x1F`) 금지, 유효한 이스케이프만 허용, UTF-8 및 서로게이트 페어 전수 검증 |
| 숫자 검사 | 구분자(` `, `,`, `]`, `}`)까지 스킵 후 요청 시 파싱 | RFC 8259 문법(선행 `0` 금지, 소수점/지수 규칙) 전수 검증 |
| `skip_value` | 최소 상태 머신(`depth` + 문자열 경계)으로 초고속 통과 | 스킵되는 서브트리 내부 문법도 검증 |
| 중첩 깊이 (`max_depth`) | 기본 상한 체크(오버플로우 방지) | 엄격한 `max_depth` 강제 (기본 512, 설정 가능) |
| 후행 데이터 (Trailing garbage) | 루트 값 종료 즉시 반환 | 루트 값 뒤 공백 외 문자 존재 시 오류 |

### 4.2 분기 오버헤드 없는 2트랙 구현 전략
핫 루프 안에서 `if (s->mode == FJ_MODE_STRICT)`를 매 토큰마다 검사하면 분기 예측과 코드 크기에 손해가 발생합니다.

- 핵심 스캔 구현을 내부 템플릿 헤더(`src/fastjson_core_impl.h`)에 두고, 컴파일 타임 매크로(`FJ_STRICT=0`, `FJ_STRICT=1`)로 **두 번 include하여 전용 함수 쌍을 생성**합니다.
  - 예: `fj_skip_value_fast` / `fj_skip_value_strict`, `fj_scan_string_fast` / `fj_scan_string_strict`
- 공개 API 진입점이나 스캐너 초기화 시점에 모드별 함수 테이블 또는 상위 디스패치 1회만 수행하여 `fast` 바이너리 코드에서 검증 로직을 완전히 제거(dead-code elimination)합니다.

---

## 5. Layer 1: Core Pull/Cursor API 설계

### 5.1 핵심 타입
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
    FJ_END,                 // 객체/배열 순회 정상 종료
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
    const char* buf;        // 입력 시작
    const char* cur;        // 현재 스캔 위치
    const char* end;        // 유효 데이터 끝 (뒤에 FJ_PADDING 보장 여부 flags로 표시)
    uint32_t    depth;
    uint32_t    max_depth;
    uint8_t     mode;       // FJ_MODE_FAST | FJ_MODE_STRICT
    uint8_t     flags;      // MUTABLE | PADDED | VALUE_PENDING
    uint16_t    reserved;
    fj_status   err;
    size_t      err_offset;
} fj_scanner;
```

### 5.2 커서 소비 규약 (Value-Pending 규칙)
Pull 스캐너에서 가장 흔한 버그는 객체의 키를 읽은 뒤 값을 소비하지 않고 바로 다음 `fj_obj_next()`를 부르는 실수입니다.

- `fj_obj_next(&s, &key)`는 키와 `:`를 소비하고 **값 시작 지점에 커서를 둔 뒤** `VALUE_PENDING` 비트를 켭니다.
- 사용자가 값을 읽거나(`fj_get_*`, `fj_obj_begin`, `fj_arr_begin`, `fj_skip_value`) 하면 `VALUE_PENDING`이 해제됩니다.
- 만약 사용자가 관심 없는 키를 보고 아무 것도 호출하지 않은 채 곧바로 다음 `fj_obj_next()`를 부르면, **자동으로 `fj_skip_value()`를 실행**해 다음 키로 안전하게 전진합니다. (명시적 `fj_skip_value()` 호출도 동일 비용으로 지원)

### 5.3 기본 사용 예시 (Pull/Cursor)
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
            fj_get_str_inplace(&s, &name); // 이스케이프 없으면 0-copy
        } else {
            fj_skip_value(&s); // 생략해도 다음 fj_obj_next가 자동 스킵
        }
    }
}
```

### 5.4 스칼라 읽기 API 요약
- 타입 선행 확인: `fj_peek_type(&s, &type)` (커서 이동 없음, 공백만 스킵)
- 원문 슬라이스(무복사):
  - `fj_get_raw_str(&s, &raw)` — 따옴표 안의 원본 슬라이스 + `FJ_STR_HAS_ESCAPE` 반환
  - `fj_get_raw_num(&s, &raw)` — 숫자 원문 슬라이스 반환 (변환 없음)
  - `fj_get_raw_value(&s, &raw)` — 현재 값 전체(중첩 객체/배열 포함)의 원본 JSON 슬라이스 반환
- 디코딩 읽기:
  - `fj_get_str_inplace(&s, &out)` — mutable 버퍼 전용, `HAS_ESCAPE`일 때만 in-place 디코딩
  - `fj_get_str_copy(&s, scratch, cap, &out)` — const 버퍼 호환, `HAS_ESCAPE`가 없으면 `out.ptr`은 원본을 가리키고(Zero-copy), 있을 때만 `scratch`에 디코딩
  - `fj_get_i64(&s, &v)` / `fj_get_u64(&s, &v)` / `fj_get_f64(&s, &v)` / `fj_get_bool(&s, &v)` / `fj_get_null(&s)`
- 스킵: `fj_skip_value(&s)`

---

## 6. Layer 2: 퍼포먼스 희생 없는 얇은 경로 쿼리 설계

> **핵심 질문**: "Pull/Cursor 코어 API의 최소 표면과 최고 성능을 희생하지 않고 `a.b[0].c` 경로 쿼리 헬퍼를 제공할 수 있는가?"  
> **결론**: **가능합니다.** 코어를 일체 건드리지 않는 외부 레이어 구조 + 사전 컴파일 + 1-pass 프로젝션의 3단계로 해결합니다.

### 6.1 원칙 1 — 코어 오버헤드 정확히 `0`
- Layer 1(`fj_scanner` 구조체, 모든 스캔 루프)은 경로 문자열이나 쿼리 상태를 전혀 모릅니다.
- Layer 2(`fastjson_path.h`)는 오직 Layer 1의 `fj_obj_begin`, `fj_obj_next`, `fj_arr_begin`, `fj_arr_next`, `fj_skip_value`만 조합해서 구현합니다.
- 따라서 Pull/Cursor만 사용하는 코드는 바이너리 크기·캐시 풋프린트·분기 측면에서 추가 비용이 **0**입니다.

### 6.2 원칙 2 — 사전 컴파일된 고정 구조체 경로 (`fj_path`)
경로 쿼리가 느려지는 첫 번째 이유는 매 레코드마다 `"user.profile.items[0].id"` 문자열을 파싱하는 비용입니다.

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

- **Compile once, execute many**: JSONL 1,000만 줄을 스캔할 때 `fj_path_compile("user.profile.items[0].id", &path)`를 **시작 시 딱 1번**만 호출합니다. 동적 할당(`malloc`)이 전혀 없고 스택에 그대로 올라갑니다.
- **1회성 편의 호출**: `fj_find_path(&s, "a.b[0].c")` 역시 내부적으로 스택 `fj_path`를 컴파일 후 실행하므로 `malloc` 0입니다.
- **핫 매칭 규칙**:
  1. 현재 세그먼트가 `FJ_SEG_KEY`이면 객체 진입 후 `fj_obj_next(&s, &k)` 반복.
  2. `!(k.flags & FJ_STR_HAS_ESCAPE)`(대부분의 JSON 키)이면 **언이스케이프 없이** `k.len == seg.key.len && memcmp(k.ptr, seg.key.ptr, k.len) == 0` 즉시 비교. (이스케이프 포함 키만 64B~256B 스택 버퍼로 폴백 비교)
  3. 불일치 시 곧바로 `fj_skip_value(&s)`.
  4. `FJ_SEG_INDEX`이면 `idx < seg.index` 동안 `fj_skip_value(&s)`로 고속 전진.
  5. 마지막 세그먼트에 도달하면 **값 시작 위치에 `fj_scanner`를 멈춘 채 `FJ_OK`를 반환** → 호출자가 `fj_get_i64`, `fj_get_str_inplace`, 또는 하위 `fj_obj_next`를 바로 이어서 호출!

### 6.3 원칙 3 — 다중 필드 조회 시 재스캔(N-pass) 방지
순진한 경로 헬퍼가 진짜로 느려지는 지점은 **같은 문서에서 경로 5개를 뽑으려고 루트부터 5번 스캔할 때**입니다. 이를 두 가지 방법으로 원천 차단합니다.

1. **스코프 기반 상대 탐색 (Scoped Navigation)**
   - 공통 부모까지만 경로로 한 번 진입한 뒤, 내부는 코어 Pull 루프로 1-pass 추출합니다.
   ```c
   if (fj_find_compiled(&s, &path_user_profile) == FJ_OK && fj_obj_begin(&s) == FJ_OK) {
       fj_str k;
       while (fj_obj_next(&s, &k) == FJ_OK) {
           // id, name, email 등을 단일 패스로 동시 추출
       }
   }
   ```
2. **1-Pass 다중 경로 프로젝션 (`fj_proj`, Layer 2 확장)**
   - CLI `fj extract --fields user.id,meta.ts,items[0].price`처럼 여러 경로를 추출해야 할 때, 경로 목록을 **정적 Prefix Trie**(고정 배열 노드 풀)로 사전 컴파일합니다.
   - 스캐너가 문서를 **딱 한 번(1-pass)** 훑으면서 트라이에 매칭되는 브랜치만 내려가고, 트라이에 없는 키/인덱스는 전부 `fj_skip_value`로 건너뜁니다.
   - 각 타깃 리프에 도달하면 결과 슬롯 배열 `fj_str out_raw[N]`(또는 스칼라 값)에 기록하고, 모든 필드가 채워지면 문서 나머지를 보지 않고 **즉시 조기 종료(early exit)**합니다. (`FJ_MODE_FAST`에서 특히 막강한 성능 이점)

### 6.4 경로 문법 (최소·명확 규약)
- 점 표기 키: `a.b.c`
- 배열 인덱스: `items[0].name`, `[0][1]`
- 특수 문자 포함 키(점·대괄호 포함): `["a.b"][0]["k[1]"]`
- 와일드카드(`[*]`)는 1차 코어 경로에서는 제외하고, 필요 시 배열 이터레이터 + 상대 경로 조합으로 처리

---

## 7. 저수준 성능 최적화 전략

### 7.1 256바이트 문자 분류 테이블
분기 체인(`c == ' ' || c == '\t' || ...`) 대신 L1 캐시에 상주하는 256바이트 LUT 1회 조회로 처리합니다.
- 비트마스크 구성: `WS` (공백 4종), `STR_STOP` (`"`, `\`, `0x00..0x1F`), `NUM_END` (공백, `,`, `]`, `}`, `0x00`), `STRUCT` (`{`, `}`, `[`, `]`, `:`, `,`)

### 7.2 SWAR (Phase 1) → 선택적 SIMD (Phase 2)
코드 복잡도를 통제하면서 성능을 극대화하기 위해 핫스팟 3개 함수만 가속 대상으로 격리합니다.

| 핫 함수 | Phase 1 (이식성 100% C11) | Phase 2 (아키텍처별 선택 가속) |
| --- | --- | --- |
| `fj_skip_ws` | 1바이트 빠른 탈출(공백 아닌 경우가 많음) + 긴 공백 8B SWAR | NEON / AVX2 |
| `fj_scan_string` | 64비트 SWAR로 `"` / `\` / `< 0x20` 동시 탐지 (Mycroft/zero-byte 기법) | NEON(`vceqq_u8` + `vcgtq_u8`) / AVX2(`_mm256_cmpeq_epi8`) |
| `fj_skip_value` | 문자열 구간은 `fj_scan_string` 재사용, 비문자열 구간은 SWAR로 `{ } [ ] "` 탐색 | NEON / AVX2 비트마스크 스캔 |

> **설계 원칙**: 3개 내부 커널만 `src/fj_simd_*.h`로 분리하고, 상위 상태 머신 코드는 아키텍처와 무관하게 단일 소스를 유지합니다.

### 7.3 고속 문자열 언이스케이프
- `fj_get_str_inplace` / `fj_get_str_copy`에서 `\`가 처음 나타나는 위치까지는 바이트 이동을 하지 않습니다.
  - `inplace` 모드: 첫 `\` 위치까지 포인터만 전진해 `dst = src = first_backslash`에서 덮어쓰기 시작.
  - `copy` 모드: `HAS_ESCAPE`가 false면 아예 복사 없이 원본 포인터 반환; true면 첫 `\` 이전 구간은 `memcpy` 1회로 복사.
- `\uXXXX`는 4자리 16진수 LUT로 즉시 디코딩하고, `0xD800..0xDBFF` 하이 서로게이트 발견 시 직후 `\uDC00..0xDFFF`와 합쳐 4바이트 UTF-8로 인코딩합니다.

### 7.4 고속 숫자 파싱
- **정수 (`i64` / `u64`)**: `strtoll`의 로케일 체크와 함수 호출 비용을 제거한 전용 루프. 18자리 이하는 오버플로우 분기 없이 고속 누적하고, 19~20자리 경계만 정확히 체크합니다.
- **부동소수점 (`f64`)**:
  - Phase 1: 짧은 일반 실수(유효숫자 ≤ 15자리, 지수 `[-22, 22]`)에 대해 `double` 정확도 보장 고속 경로(10의 거듭제곱 테이블) 적용 + 그 외 `strtod` 폴백(C 로케일 주의).
  - Phase 2: 로케일 완전 독립 + 전 구간 정확·고속 파싱을 위해 **Eisel-Lemire 알고리즘** 도입.

---

## 8. CLI 도구 (`fj`) 설계

라이브러리 검증·실전 활용·벤치마크를 겸하는 경량 CLI `fj`를 제공합니다.

### 8.1 주요 서브커맨드
```bash
# 1. 단일 경로 값 추출 (단일 JSON 또는 JSONL 각 줄)
fj get data.json 'user.profile.name'
fj get logs.jsonl --jsonl 'error.code'

# 2. 1-pass 다중 필드 테이블 추출 (JSONL 또는 루트 JSON 배열 → TSV/CSV)
fj extract logs.jsonl --jsonl --fields ts,level,user.id,latency_ms --tsv
fj extract items.json --fields id,name,price --csv --max-rows 10000

# 3. 고속 문법 검증
fj validate --strict payload.json
fj validate --strict --jsonl huge.jsonl

# 4. 구조/규모 요약 (Zero-DOM 스캔)
fj stats huge.jsonl --jsonl

# 5. 내장 처리량 벤치마크 (GB/s 측정)
fj bench sample.json --mode fast
```

### 8.2 공통 옵션 계약
- `--mode fast|strict` (기본값: `validate`는 `strict`, `get`/`extract`는 `strict` 또는 명시적 `fast` — 안전을 위해 CLI 기본 `strict`, 대용량 내부 파이프라인용 `--mode fast` 제공)
- `--jsonl`: 입력을 NDJSON/JSONL 스트림으로 처리
- `--raw` / `--json`: 문자열 따옴표 제거 여부 제어
- `--max-rows n`, `--max-output-bytes n`: 리소스 가드
- `--quiet`: 진행/요약 로그 숨김, fatal error만 `stderr` 출력

---

## 9. 저장소 구조 및 마일스톤

### 9.1 디렉터리 레이아웃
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
│   ├── fastjson_core_impl.h # fast/strict 컴파일 타임 특화 템플릿
│   ├── fastjson_io.c
│   ├── fastjson_path.c
│   └── fastjson_num.c      # 고속 정수/실수 파서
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

### 9.2 단계별 마일스톤

| 단계 | 목표 | 완료 기준 (Definition of Done) |
| --- | --- | --- |
| **Phase 1: Core MVP** | Layer 1 (`FJ_MODE_FAST` + `FJ_MODE_STRICT`), 패딩 버퍼, 문자열 in-place/copy 디코딩, 정수/실수 파서 | 단위 테스트 + JSONTestSuite(`y_*`, `n_*`) `strict` 100% 통과, ASan/UBSan 무결함 |
| **Phase 2: Path & JSONL & CLI** | `fj_path` 사전 컴파일 쿼리, `fj_proj` 1-pass 다중 추출기, JSONL 스트리밍 리더, `fj` CLI (`get`/`extract`/`validate`) | 수백 MB JSONL 스트리밍 메모리 상수(O(1)) 검증, CLI 회귀 테스트 통과 |
| **Phase 3: Extreme Optimization** | SWAR 튜닝 + NEON/AVX2 커널 분리, Eisel-Lemire 실수 파서, 비교 벤치마크 | `fast` 스킵/추출 GB/s 측정 리포트 확보, `jq`/`yyjson` 대비 포지셔닝 검증 |

---

## 10. 검증 및 벤치마크 계획

### 10.1 정확성 및 안전성
- **RFC 8259 적합성**: [JSONTestSuite](https://github.com/nst/JSONTestSuite)의 `y_`(반드시 수락), `n_`(반드시 거부), `i_`(구현 정의) 케이스를 `FJ_MODE_STRICT`로 자동 검증
- **경계/악의적 입력 테스트**:
  - 깊이 10,000 중첩 `[` / `{` → `FJ_ERR_MAX_DEPTH`
  - 절단된 UTF-8 / 고립된 서로게이트 `\uD800` → `FJ_ERR_INVALID_UTF8` / `FJ_ERR_INVALID_ESCAPE`
  - 64바이트 패딩 경계(길이 0, 1, 15, 16, 31, 32, 63, 64, 65) 엣지 케이스
  - `mutable` in-place 결과와 `const` copy 결과의 바이트 단위 동치성 검증
- **Sanitizer & Fuzzing**: `-fsanitize=address,undefined` 빌드 기본 제공 + `libFuzzer` 하네스

### 10.2 성능 벤치마크 항목
1. **Pure Skip Throughput (GB/s)**: 대형 JSON(`twitter.json`, `citm_catalog.json`, `canada.json`류)에서 루트 전체 `fj_skip_value` 속도 (`fast` vs `strict`)
2. **Selective Extraction Throughput (GB/s)**: 1GB급 JSONL에서 3~5개 중첩 필드를 `fj_proj`(1-pass)로 추출해 TSV 출력
3. **Pull vs Path 오버헤드 비교**: 동일 스키마 추출 시 순수 Layer 1 Pull 루프 vs Layer 2 `fj_path`/`fj_proj`의 사이클/처리량 차이 측정 (목표: `fj_proj` 기준 Pull 대비 5~10% 이내)
4. **메모리/할당 프로파일**: 핫패스 `malloc` 호출 횟수 `0`, JSONL 스트리밍 시 파일 크기와 무관한 고정 RSS 확인
