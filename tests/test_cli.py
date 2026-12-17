#!/usr/bin/env python3
"""
End-to-end CLI regression tests for the `fj` binary (works with normal and ASan builds).
"""

import argparse
import os
import subprocess
import sys
import tempfile


def run_fj(fj_bin: str, args: list, stdin_data: bytes = None):
    return subprocess.run(
        [fj_bin] + args,
        input=stdin_data,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )


def assert_eq(a, b, msg=""):
    if a != b:
        raise AssertionError(f"Assertion failed {msg}: {a!r} != {b!r}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin", default="./fj")
    args = parser.parse_args()
    fj = args.bin

    with tempfile.TemporaryDirectory(prefix="fj_cli_test_") as td:
        j_path = os.path.join(td, "sample.json")
        with open(j_path, "wb") as f:
            f.write(
                b'{"meta":{"ver":2},"events":['
                b'{"id":1,"level":"INFO","user":{"id":"u1","tier":"free"},"msg":"ok"},'
                b'{"id":2,"level":"ERROR","user":{"id":"u2","tier":"pro"},"msg":"fail\\t\\"quoted\\"\\nline2"},'
                b'{"id":3,"level":"ERROR","user":null,"msg":"no user"}'
                b"]}\n"
            )

        jl_path = os.path.join(td, "sample.jsonl")
        with open(jl_path, "wb") as f:
            f.write(
                b'{"ts":100,"level":"INFO","user":{"id":"a"},"msg":"hello"}\n'
                b'\n'
                b'{"ts":200,"level":"ERROR","user":{"id":"b"},"msg":"boom,yes"}\r\n'
                b'{"ts":300,"level":"ERROR","user":{"id":"c"},"msg":"last"}'
            )

        bad_path = os.path.join(td, "bad.json")
        with open(bad_path, "wb") as f:
            f.write(b'{"a": [1, 2, ]}')

        # 0. version & help
        r = run_fj(fj, ["--version"])
        assert_eq(r.returncode, 0, r.stderr)
        assert b"fj 0.1.0" in r.stdout

        # 1. get (single JSON: --json vs --raw, dot path & JSON Pointer, missing key)
        r = run_fj(fj, ["get", j_path, "events[1].user.tier"])
        assert_eq(r.returncode, 0, r.stderr)
        assert_eq(r.stdout, b'"pro"\n')

        r = run_fj(fj, ["get", j_path, "/events/1/user/tier", "--raw"])
        assert_eq(r.returncode, 0, r.stderr)
        assert_eq(r.stdout, b"pro\n")

        r = run_fj(fj, ["get", j_path, "events[1].msg", "-r"])
        assert_eq(r.returncode, 0, r.stderr)
        assert_eq(r.stdout, b'fail\t"quoted"\nline2\n')

        r = run_fj(fj, ["get", j_path, "events[99].id"])
        assert_eq(r.returncode, 1)

        # 2. get (--jsonl + stdin pipe + --max-rows)
        r = run_fj(fj, ["get", "-", "user.id", "--jsonl", "--raw", "--max-rows", "2"],
                   stdin_data=open(jl_path, "rb").read())
        assert_eq(r.returncode, 0, r.stderr)
        assert_eq(r.stdout, b"a\nb\n")

        # 3. extract (--root array + --tsv + --header + missing nested field + TSV escape)
        r = run_fj(fj, [
            "extract", j_path, "--root", "events",
            "--fields", "id,user.id,msg", "--tsv", "--header",
        ])
        assert_eq(r.returncode, 0, r.stderr)
        assert_eq(
            r.stdout,
            b'id\tuser.id\tmsg\n'
            b'1\tu1\tok\n'
            b'2\tu2\tfail\\t"quoted"\\nline2\n'
            b'3\t\tno user\n',
        )

        # 4. extract (--jsonl + --where + --csv + --mode fast & strict)
        for mode in ("strict", "fast"):
            r = run_fj(fj, [
                "extract", jl_path, "--jsonl", "--mode", mode,
                "--where", "level=ERROR",
                "--fields", "ts,user.id,msg", "--csv",
            ])
            assert_eq(r.returncode, 0, r.stderr)
            assert_eq(
                r.stdout,
                b'200,b,"boom,yes"\n'
                b'300,c,last\n',
            )

        # 5. extract (--max-rows & stdin pipe)
        r = run_fj(fj, [
            "extract", "-", "--jsonl", "--where", "level=ERROR",
            "--fields", "ts,user.id", "--tsv", "--max-rows", "1",
        ], stdin_data=open(jl_path, "rb").read())
        assert_eq(r.returncode, 0, r.stderr)
        assert_eq(r.stdout, b"200\tb\n")

        # 6. validate (valid JSON, invalid JSON, valid JSONL, quiet mode)
        r = run_fj(fj, ["validate", "--strict", j_path])
        assert_eq(r.returncode, 0, r.stderr)
        assert b"VALID" in r.stdout

        r = run_fj(fj, ["validate", "--strict", "--quiet", j_path])
        assert_eq(r.returncode, 0, r.stderr)
        assert_eq(r.stdout, b"")

        r = run_fj(fj, ["validate", "--strict", bad_path])
        assert_eq(r.returncode, 1)
        assert b"INVALID" in r.stderr

        r = run_fj(fj, ["validate", "--strict", "--jsonl", jl_path])
        assert_eq(r.returncode, 0, r.stderr)
        assert b"3 records" in r.stdout

        # 7. stats (single JSON & JSONL)
        r = run_fj(fj, ["stats", j_path])
        assert_eq(r.returncode, 0, r.stderr)
        assert b"records:   1" in r.stdout

        r = run_fj(fj, ["stats", "--jsonl", jl_path])
        assert_eq(r.returncode, 0, r.stderr)
        assert b"records:   3" in r.stdout

        # 8. bench (walk & skip)
        r = run_fj(fj, ["bench", j_path, "--mode", "fast", "--op", "walk", "--iters", "3"])
        assert_eq(r.returncode, 0, r.stderr)
        assert b"median=" in r.stdout

        r = run_fj(fj, ["bench", jl_path, "--jsonl", "--mode", "strict", "--op", "skip", "--iters", "3"])
        assert_eq(r.returncode, 0, r.stderr)
        assert b"count=3" in r.stdout

    print(f"All CLI regression tests passed ({fj})!")


if __name__ == "__main__":
    main()
