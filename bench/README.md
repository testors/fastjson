# fastjson Benchmark Suite

`fastjson` 구현 전후로 주요 고속 JSON 라이브러리와 동일 조건에서 공정하게 처리량(MB/s, GB/s)과 정확성을 비교하기 위한 벤치마크 셋입니다.

## 비교 대상 라이브러리

| Adapter | 언어 | 파싱 모델 | 역할 |
| --- | --- | --- | --- |
| `fastjson_fast` | C11 (NEON/SWAR) | Pull/Cursor (fast) | 신뢰 입력 고속 모드 (Zero-DOM, 64B PMULL 스킵, in-place) |
| `fastjson_strict` | C11 (NEON/SWAR) | Pull/Cursor (strict) | RFC 8259 + UTF-8 엄격 검증 모드 |
| `simdjson_ondemand` | C++17 (SIMD) | Zero-DOM On-Demand | 핵심 아키텍처 벤치마크 목표 (SIMD 상한선) |
| `simdjson_dom` | C++17 (SIMD) | SIMD DOM | SIMD DOM 대비 Zero-DOM 이점 확인 |
| `yyjson` | C99 | DOM | 현존 최고속 순수 C 라이브러리 기준선 |
| `yyjson_insitu` | C99 | DOM (in-situ) | 제자리(in-place) 문자열 디코딩 C 기준선 |
| `rapidjson` | C++17 (NEON) | DOM | 대표 고속 C++ DOM 기준선 |
| `rapidjson_insitu` | C++17 (NEON) | DOM (in-situ) | RapidJSON 제자리(in-situ) DOM 기준선 |
| `cjson` | C89 | DOM | 범용 경량 C DOM 대비 배수 확인 |
| `nlohmann_json` | C++17 | DOM (STL) | 대중적 C++ JSON 라이브러리 기준선 |
| `jq_cli` (`--with-jq`) | C (CLI) | CLI 필터 | W6(JSONL 추출) CLI 기준선 |

## 워크로드 구성 (7종)

모든 어댑터는 각 워크로드에서 **동일한 `count`, 64비트 FNV-1a `hash`, `fsum`(상대오차 `1e-9` 이내)** 을 생성해야 하며, 불일치 시 벤치마크가 즉시 실패합니다.

| 코드 | 워크로드 | 데이터셋 | 측정 핵심 |
| --- | --- | --- | --- |
| `w1` | Full Parse & Count | `api_events.json` | 문서 전체 파싱 + 모든 값 순회 처리량 |
| `w2` | Selective Extract (3 cols) | `api_events.json` | ~80% 비관심 노이즈를 건너뛰며 `id`, `user.tier`, `metrics.latency_ms`만 추출 (키 순서 변동 포함) |
| `w3` | Deep Path Lookup | `deep_nested.json` | 중첩 버킷 배열 중간 지점의 단일 경로 조회 + 조기 종료 (`skip_value` + Layer 2 `fj_path`) |
| `w4a` | Numbers Skip (Lazy) | `numbers_heavy.json` | GeoJSON 좌표 배열을 통째로 스킵하고 `id`, `properties.code`만 추출 (지연 숫자 파싱 효과) |
| `w4b` | Numbers Sum (`f64`) | `numbers_heavy.json` | 전체 좌표 `lon`/`lat` 실수 파싱 및 합산 (부동소수점 파서 처리량) |
| `w5` | Strings Decode & Escapes | `strings_heavy.json` | 무이스케이프 ASCII + UTF-8 + 이스케이프/서로게이트 페어(`\uD83D\uDE80`) 혼합 디코딩 |
| `w6` | JSONL 1-Pass Filter+Extract | `logs.jsonl` | 대용량 NDJSON에서 `level == "ERROR"` 행만 필터링해 4개 필드 추출 (키 순서 회전 포함) |

## 공정성 규칙 (Methodology)

1. **64B 끝 패딩 보장**: 모든 입력 파일은 `len + 64` 바이트 버퍼에 로드하고 tail 64바이트를 `0`으로 초기화합니다.
2. **In-situ 버퍼 복원**: `mutates_input = 1`인 어댑터(`yyjson_insitu`, `fastjson_*`)는 매 반복 전 **타이머 바깥에서** 원본 버퍼를 작업 버퍼로 복원합니다.
3. **파서 객체 재사용**: `simdjson` 파서와 `yyjson` JSONL 라인 풀은 어댑터 상태에서 재사용하여 각 라이브러리의 실제 최고 성능을 측정합니다.
4. **워밍업 + 적응형 반복**: 검증 1회 + 워밍업 후 최소 `min-iters`회 및 `target-sec` 이상 측정해 `min(Peak)`, `median`, `p95`를 산출합니다.
5. **컴파일 옵션 통일**: `-O3 -DNDEBUG -march=native`
6. **스레드 참고 (`w6`)**: Homebrew `simdjson`은 `SIMDJSON_THREADS_ENABLED=1`로 빌드되어 있어 `w6`(`iterate_many`/`parse_many`)에서 Stage 1을 백그라운드 스레드로 파이프라이닝할 수 있습니다. 단일 스레드 기준선(`yyjson`, `cjson`, 향후 `fastjson`)과 비교 시 이 점을 함께 해석합니다.

## 실행 방법

```bash
# 1. 비교 라이브러리 준비 (yyjson 다운로드; simdjson/cJSON은 pkg-config 자동 탐지)
make bench-deps

# 2. 결정적 벤치마크 데이터셋 생성 (seed=42, preset=quick|default|large)
make bench-data

# 3. 빌드 및 전체 벤치마크 실행 (JSON + Markdown 리포트 저장)
make bench

# 빠른 반복 테스트
make bench-quick

# 특정 워크로드/어댑터만 실행
./bench/fj_bench --workload w2,w6 --adapter simdjson_ondemand,yyjson_insitu

# 두 벤치마크 결과 JSON 비교 (fastjson 구현 후 리포트 diff)
python3 bench/run_bench.py --compare bench/results/baseline.json bench/results/latest.json
```
