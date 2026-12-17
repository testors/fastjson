#!/usr/bin/env python3
"""
Fetch (if needed) and run nst/JSONTestSuite against fastjson's FJ_MODE_STRICT
and FJ_MODE_FAST paths (both padded and exact-sized unpadded buffers).
"""

import argparse
import glob
import os
import subprocess
import sys


def main() -> None:
    parser = argparse.ArgumentParser(description="Run JSONTestSuite conformance checks.")
    parser.add_argument("--bin", default="build/test_conformance_san", help="Path to compiled conformance binary")
    parser.add_argument("--suite-dir", default="tests/third_party/JSONTestSuite", help="Path to JSONTestSuite checkout")
    args = parser.parse_args()

    parsing_dir = os.path.join(args.suite_dir, "test_parsing")
    if not os.path.isdir(parsing_dir):
        os.makedirs(os.path.dirname(args.suite_dir) or ".", exist_ok=True)
        print(f"Cloning nst/JSONTestSuite into {args.suite_dir} ...")
        subprocess.run(
            ["git", "clone", "--depth", "1", "https://github.com/nst/JSONTestSuite.git", args.suite_dir],
            check=True,
        )

    files = sorted(glob.glob(os.path.join(parsing_dir, "*.json")))
    if not files:
        print(f"ERROR: no test files found in {parsing_dir}", file=sys.stderr)
        sys.exit(2)

    print(f"Running {len(files)} JSONTestSuite parsing cases via {args.bin} ...")
    proc = subprocess.run([args.bin] + files)
    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
