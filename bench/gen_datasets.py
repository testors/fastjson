#!/usr/bin/env python3
"""
Deterministic benchmark dataset generator for fastjson.

Generates 5 datasets designed to stress distinct JSON parsing dimensions:
  1. api_events.json    - Realistic nested API response (selective extraction & full parse)
  2. deep_nested.json   - Large buckets with deep irrelevant subtrees (path lookup & skip_value)
  3. numbers_heavy.json - GeoJSON-style coordinate arrays (lazy vs eager float parsing)
  4. strings_heavy.json - Mix of clean ASCII, UTF-8, and escaped/surrogate strings
  5. logs.jsonl         - Large NDJSON stream with varied key orders (1-pass JSONL filtering)
"""

import argparse
import json
import math
import os
import random
import time


PRESETS = {
    "quick": {
        "api_events": 2500,
        "deep_buckets": 60,
        "deep_blob_items": 80,
        "num_features": 200,
        "num_points_per_feature": 120,
        "string_records": 4000,
        "jsonl_lines": 20000,
    },
    "default": {
        "api_events": 12000,
        "deep_buckets": 200,
        "deep_blob_items": 160,
        "num_features": 500,
        "num_points_per_feature": 300,
        "string_records": 20000,
        "jsonl_lines": 80000,
    },
    "large": {
        "api_events": 40000,
        "deep_buckets": 400,
        "deep_blob_items": 240,
        "num_features": 1500,
        "num_points_per_feature": 400,
        "string_records": 60000,
        "jsonl_lines": 250000,
    },
}


def fmt_mb(path: str) -> str:
    return f"{os.path.getsize(path) / (1024 * 1024):.2f} MiB"


def generate_api_events(out_dir: str, count: int, rng: random.Random) -> str:
    path = os.path.join(out_dir, "api_events.json")
    tiers = ["free", "starter", "pro", "enterprise"]
    event_types = ["page_view", "click", "purchase", "search", "api_call", "logout"]
    regions = ["ap-northeast-2", "us-east-1", "eu-west-1", "ap-southeast-1"]
    names = [
        "alice_kim",
        "bob_park",
        "charlie_lee",
        "김철수",
        "이영희",
        'quote"user',
        "line\nbreak",
        "path\\user",
    ]
    noise_blob = "x" * 128

    with open(path, "w", encoding="utf-8") as f:
        f.write('{"meta":{"env":"prod","version":42,"region":"ap-northeast-2"},"events":[')
        for i in range(count):
            if i > 0:
                f.write(",")
            tier = tiers[rng.randrange(len(tiers))]
            etype = event_types[rng.randrange(len(event_types))]
            region = regions[rng.randrange(len(regions))]
            uname = names[rng.randrange(len(names))]
            latency = round(rng.uniform(0.5, 950.0), 3)
            cpu = round(rng.uniform(0.01, 0.99), 4)
            uid = 100000 + rng.randrange(900000)
            ev = {
                "id": 1000000 + i,
                "ts": 1734400000000 + i * 17,
                "type": etype,
                "active": (i % 3 != 0),
                "note": None if (i % 5 == 0) else f"evt-{i}",
                "payload": {
                    "headers": {
                        "x-request-id": f"req-{i:08d}-{uid}",
                        "x-region": region,
                        "user-agent": "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)",
                        "accept": "application/json, text/plain, */*",
                    },
                    "tags": [f"tag_{i % 19}", f"grp_{i % 7}", region, etype],
                    "blob": f"{noise_blob}_{i}",
                    "trace": [
                        {"span": 1, "op": "ingress", "ms": round(latency * 0.2, 3)},
                        {"span": 2, "op": "auth", "ms": round(latency * 0.3, 3)},
                        {"span": 3, "op": "db", "ms": round(latency * 0.5, 3)},
                    ],
                },
                "user": {
                    "id": uid,
                    "tier": tier,
                    "name": uname,
                    "roles": ["reader", "editor"] if i % 2 == 0 else ["reader"],
                    "prefs": {"dark": True, "lang": "ko", "tz": 9},
                },
                "metrics": {
                    "latency_ms": latency,
                    "cpu": cpu,
                    "bytes_in": 256 + (i % 4096),
                    "bytes_out": 512 + (i % 8192),
                },
            }
            # Vary key order slightly across records to prevent positional cheating
            if i % 3 == 1:
                ev = {
                    "metrics": ev["metrics"],
                    "user": ev["user"],
                    "payload": ev["payload"],
                    "id": ev["id"],
                    "ts": ev["ts"],
                    "type": ev["type"],
                    "active": ev["active"],
                    "note": ev["note"],
                }
            f.write(json.dumps(ev, ensure_ascii=False, separators=(",", ":")))
        f.write("]}")
    return path


def generate_deep_nested(out_dir: str, num_buckets: int, blob_items: int, rng: random.Random) -> str:
    path = os.path.join(out_dir, "deep_nested.json")
    target_idx = num_buckets // 2

    with open(path, "w", encoding="utf-8") as f:
        f.write(
            f'{{"meta":{{"env":"prod","target_index":{target_idx},"bucket_count":{num_buckets}}},"buckets":['
        )
        for b in range(num_buckets):
            if b > 0:
                f.write(",")
            items = [
                {
                    "k": j,
                    "v": f"val_{b}_{j}_abcdef0123456789",
                    "w": round(rng.uniform(-100.0, 100.0), 3),
                    "flags": [True, False, j % 2 == 0, None],
                    "sub": {"a": j * 3, "b": {"c": {"d": f"leaf_{j}"}}},
                }
                for j in range(blob_items)
            ]
            bucket = {
                "bucket_id": b,
                "padding_before": items,
                "nested": {
                    "level2": {
                        "ignored_map": {f"f{x}": x * 11 for x in range(32)},
                        "ignored_arr": [x * 0.5 for x in range(48)],
                    },
                    "target": {
                        "secret_code": f"SECRET-{b:04d}-ALPHA-{b * 37 % 997:03d}",
                        "score": 10000 + b * 73,
                        "verified": True,
                    },
                },
                "padding_after": {"summary": f"bucket_{b}", "checksum": b * 2654435761 & 0xFFFFFFFF},
            }
            f.write(json.dumps(bucket, ensure_ascii=False, separators=(",", ":")))
        f.write("]}")
    return path


def generate_numbers_heavy(
    out_dir: str, num_features: int, points_per_feature: int, rng: random.Random
) -> str:
    path = os.path.join(out_dir, "numbers_heavy.json")

    with open(path, "w", encoding="utf-8") as f:
        f.write('{"type":"FeatureCollection","bbox":[-180.0,-90.0,180.0,90.0],"features":[')
        for i in range(num_features):
            if i > 0:
                f.write(",")
            base_lon = rng.uniform(-170.0, 170.0)
            base_lat = rng.uniform(-80.0, 80.0)
            ring = []
            for p in range(points_per_feature):
                angle = (2.0 * math.pi * p) / points_per_feature
                lon = round(base_lon + math.cos(angle) * 0.85 + rng.uniform(-0.02, 0.02), 6)
                lat = round(base_lat + math.sin(angle) * 0.65 + rng.uniform(-0.02, 0.02), 6)
                ring.append([lon, lat])
            feat = {
                "type": "Feature",
                "id": 50000 + i,
                "geometry": {
                    "type": "Polygon",
                    "coordinates": [ring],
                },
                "properties": {
                    "code": 1000 + (i * 13) % 9000,
                    "area_km2": round(rng.uniform(1.0, 50000.0), 3),
                    "name": f"zone_{i:05d}",
                },
            }
            f.write(json.dumps(feat, ensure_ascii=False, separators=(",", ":")))
        f.write("]}")
    return path


def generate_strings_heavy(out_dir: str, num_records: int, rng: random.Random) -> str:
    path = os.path.join(out_dir, "strings_heavy.json")
    clean_words = [
        "alpha", "bravo", "charlie", "delta", "echo", "foxtrot",
        "service", "gateway", "worker", "scheduler", "telemetry", "storage",
    ]
    utf8_samples = [
        "서울특별시 강남구 테헤란로 데이터 처리 파이프라인 테스트",
        "고성능 제로카피 JSON 스캐너 벤치마크 문자열 샘플",
        "日本語テキストのパース性能検証データセット",
        "Mixed ASCII and 한글 + 🚀🔥⚡ UTF-8 symbols without escapes",
    ]

    with open(path, "w", encoding="utf-8") as f:
        f.write('{"records":[')
        for i in range(num_records):
            if i > 0:
                f.write(",")
            w0 = clean_words[rng.randrange(len(clean_words))]
            w1 = clean_words[rng.randrange(len(clean_words))]
            w2 = clean_words[rng.randrange(len(clean_words))]
            clean_str = (
                f"{w0}/{w1}/{w2}/req_{i:07d}/"
                "abcdefghijklmnopqrstuvwxyz_0123456789_ABCDEFGHIJKLMNOPQRSTUVWXYZ_"
                "fast_zero_copy_ascii_payload_segment_without_any_backslashes"
            )
            utf8_str = f"{utf8_samples[i % len(utf8_samples)]} #{i}"
            # Build JSON-escaped string directly so it explicitly contains \uXXXX and surrogate pairs
            esc_json = (
                f'"row_{i}: \\"quoted\\"\\\\path\\nline2\\tcol2 '
                f'unicode=\\u0041\\uD55C\\uAE00 rocket=\\uD83D\\uDE80"'
            )
            f.write('{"clean":')
            f.write(json.dumps(clean_str, ensure_ascii=False))
            f.write(',"utf8":')
            f.write(json.dumps(utf8_str, ensure_ascii=False))
            f.write(',"escaped":')
            f.write(esc_json)
            f.write("}")
        f.write("]}")
    return path


def generate_logs_jsonl(out_dir: str, num_lines: int, rng: random.Random) -> str:
    path = os.path.join(out_dir, "logs.jsonl")
    services = ["auth", "billing", "matchmaking", "inventory", "chat", "gateway"]
    methods = ["GET", "POST", "PUT", "DELETE"]
    paths = ["/v1/login", "/v1/orders", "/v2/items", "/v1/match", "/v1/profile"]
    regions = ["kr", "us", "eu", "jp"]
    err_msgs = [
        "upstream timeout after 3000ms",
        'invalid token: "expired_jwt"',
        "db connection pool exhausted\nretry=3",
        "permission denied for user\\admin",
    ]
    ok_msgs = [
        "request completed successfully",
        "cache hit on edge node",
        "session refreshed",
    ]

    with open(path, "w", encoding="utf-8") as f:
        for i in range(num_lines):
            r = rng.randrange(100)
            if r < 15:
                level = "ERROR"
                status = 500 if (i % 2 == 0) else 503
                msg = err_msgs[i % len(err_msgs)]
                latency = round(rng.uniform(50.0, 3500.0), 3)
            elif r < 35:
                level = "WARN"
                status = 429
                msg = "rate limit approaching threshold"
                latency = round(rng.uniform(10.0, 200.0), 3)
            else:
                level = "INFO"
                status = 200
                msg = ok_msgs[i % len(ok_msgs)]
                latency = round(rng.uniform(0.5, 45.0), 3)

            uid = 10000 + rng.randrange(990000)
            ts = 1734400000000 + i * 5
            svc = services[i % len(services)]
            reg = regions[i % len(regions)]
            rec = {
                "ts": ts,
                "level": level,
                "service": svc,
                "host": f"{svc}-{reg}-{(i % 16) + 1:02d}",
                "user": {"id": uid, "region": reg, "plan": "pro" if i % 4 == 0 else "free"},
                "req": {
                    "method": methods[i % len(methods)],
                    "path": paths[i % len(paths)],
                    "status": status,
                    "latency_ms": latency,
                    "bytes": 128 + (i % 4096),
                },
                "msg": f"{msg} [id={i}]",
                "extra": {
                    "trace_id": f"tr_{i:010x}_{uid:06x}",
                    "span_id": f"sp_{i:08x}",
                    "retry": i % 3,
                    "tags": [svc, reg, level],
                },
            }
            # Rotate key order across lines
            if i % 4 == 1:
                rec = {
                    "extra": rec["extra"],
                    "req": rec["req"],
                    "msg": rec["msg"],
                    "user": rec["user"],
                    "level": rec["level"],
                    "ts": rec["ts"],
                    "service": rec["service"],
                    "host": rec["host"],
                }
            elif i % 4 == 2:
                rec = {
                    "service": rec["service"],
                    "host": rec["host"],
                    "user": rec["user"],
                    "ts": rec["ts"],
                    "extra": rec["extra"],
                    "level": rec["level"],
                    "req": rec["req"],
                    "msg": rec["msg"],
                }
            f.write(json.dumps(rec, ensure_ascii=False, separators=(",", ":")))
            f.write("\n")
    return path


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate deterministic fastjson benchmark datasets.")
    parser.add_argument("--out-dir", default="bench/data", help="Output directory")
    parser.add_argument("--preset", choices=sorted(PRESETS.keys()), default="default", help="Dataset size preset")
    parser.add_argument("--seed", type=int, default=42, help="PRNG seed")
    args = parser.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)
    cfg = PRESETS[args.preset]
    rng = random.Random(args.seed)

    t0 = time.perf_counter()
    print(f"Generating benchmark datasets (preset={args.preset}, seed={args.seed}) -> {args.out_dir}")

    p1 = generate_api_events(args.out_dir, cfg["api_events"], rng)
    print(f"  [1/5] {os.path.basename(p1):20s} {fmt_mb(p1)}")

    p2 = generate_deep_nested(args.out_dir, cfg["deep_buckets"], cfg["deep_blob_items"], rng)
    print(f"  [2/5] {os.path.basename(p2):20s} {fmt_mb(p2)}")

    p3 = generate_numbers_heavy(args.out_dir, cfg["num_features"], cfg["num_points_per_feature"], rng)
    print(f"  [3/5] {os.path.basename(p3):20s} {fmt_mb(p3)}")

    p4 = generate_strings_heavy(args.out_dir, cfg["string_records"], rng)
    print(f"  [4/5] {os.path.basename(p4):20s} {fmt_mb(p4)}")

    p5 = generate_logs_jsonl(args.out_dir, cfg["jsonl_lines"], rng)
    print(f"  [5/5] {os.path.basename(p5):20s} {fmt_mb(p5)}")

    # Write dataset metadata so the harness knows dynamic parameters (like target_index)
    meta = {
        "preset": args.preset,
        "seed": args.seed,
        "deep_target_index": cfg["deep_buckets"] // 2,
        "files": {
            "api_events": os.path.basename(p1),
            "deep_nested": os.path.basename(p2),
            "numbers_heavy": os.path.basename(p3),
            "strings_heavy": os.path.basename(p4),
            "logs_jsonl": os.path.basename(p5),
        },
    }
    meta_path = os.path.join(args.out_dir, "dataset_meta.json")
    with open(meta_path, "w", encoding="utf-8") as mf:
        json.dump(meta, mf, indent=2)
        mf.write("\n")

    print(f"Done in {time.perf_counter() - t0:.2f}s")


if __name__ == "__main__":
    main()
