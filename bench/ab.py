# Copyright © 2026 Germán Méndez Bravo (Kronuz)
# SPDX-License-Identifier: MIT
"""A/B of Cache's read path between two checkouts of this repository.

    python3 -I bench/ab.py BASE_DIR [HEAD_DIR] [--rounds N]

Builds this checkout's bench/bench.cc twice, once against each checkout's generation_cache.hh, so
only the header differs between the arms. Each round runs three arms in a rotated order: A (base),
A' (base again, the A/A) and B (head), each `generation_cache_bench cache` (the Cache rows only).

The rule, fixed before data: for each cell, the A/A band is the largest |A'/A - 1| over the rounds;
B's delta is the median over the rounds of B/A - 1; B is within the band when |delta| <= band.
"""

from __future__ import annotations

import argparse
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROW = re.compile(r"n=(\d+)\s+Cache\s+1 thread\s+([\d.]+) ns\s+4 threads\s+([\d.]+) ns/op")
SMALL = re.compile(r"^\s+Cache\s+construct\+destroy\s+([\d.]+) ns\s+get hit\s+([\d.]+) ns\s+get miss\s+([\d.]+) ns")


def build(source: Path, header_dir: Path, out: Path) -> None:
    cmd = [
        "c++",
        "-std=c++17",
        "-O3",
        "-DNDEBUG",
        f"-I{header_dir}",
        str(source / "bench" / "bench.cc"),
        "-o",
        str(out),
        "-pthread",
    ]
    subprocess.run(cmd, check=True)
    kind = subprocess.run(["file", str(out)], check=True, capture_output=True, text=True).stdout.strip()
    print(f"built {out.name} against {header_dir}: {kind}")


def cells(output: str) -> dict[str, float]:
    found: dict[str, float] = {}
    for line in output.splitlines():
        if m := ROW.search(line):
            found[f"{m[1]} keys, 1 thread"] = float(m[2])
            found[f"{m[1]} keys, 4 threads"] = float(m[3])
        elif m := SMALL.search(line):
            found["empty cache: construct+destroy"] = float(m[1])
            found["64 int keys: get hit"] = float(m[2])
            found["64 int keys: get miss"] = float(m[3])
    if len(found) != 9:
        sys.exit(f"expected 9 Cache cells, parsed {len(found)}:\n{output}")
    return found


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("base", type=Path)
    parser.add_argument("head", type=Path, nargs="?", default=Path.cwd())
    parser.add_argument("--rounds", type=int, default=5)
    args = parser.parse_args()
    out = Path.cwd() / "build-ab"
    out.mkdir(exist_ok=True)
    for d in (args.base, args.head):
        rev = subprocess.run(["git", "-C", str(d), "rev-parse", "HEAD"], check=False, capture_output=True, text=True)
        print(f"{d}: {rev.stdout.strip() or 'not a git checkout'}")
    t0 = time.monotonic()
    build(args.head, args.base, out / "bench-a")
    build(args.head, args.head, out / "bench-b")
    print(f"build {time.monotonic() - t0:.1f} s")

    binaries = {"A": out / "bench-a", "A'": out / "bench-a", "B": out / "bench-b"}
    orders = [["A", "B", "A'"], ["B", "A'", "A"], ["A'", "A", "B"]]
    runs: dict[str, list[dict[str, float]]] = {arm: [] for arm in binaries}
    for r in range(args.rounds):
        for arm in orders[r % len(orders)]:
            t = time.monotonic()
            res = subprocess.run([str(binaries[arm]), "cache"], check=True, capture_output=True, text=True)
            runs[arm].append(cells(res.stdout))
            print(f"round {r + 1} {arm:2}: {time.monotonic() - t:.1f} s")

    print()
    print("| cell | A median | A' median | B median | A/A band | B vs A (median) | verdict |")
    print("|---|---:|---:|---:|---:|---:|---|")
    for cell in runs["A"][0]:
        a = [x[cell] for x in runs["A"]]
        a2 = [x[cell] for x in runs["A'"]]
        b = [x[cell] for x in runs["B"]]
        band = max(abs(y / x - 1) for x, y in zip(a, a2))
        delta = statistics.median(y / x - 1 for x, y in zip(a, b))
        verdict = "within" if abs(delta) <= band else ("slower" if delta > 0 else "faster")
        print(
            f"| {cell} | {statistics.median(a):.2f} | {statistics.median(a2):.2f} | {statistics.median(b):.2f}"
            f" | {band * 100:.1f}% | {delta * 100:+.1f}% | {verdict} |"
        )
    print()
    for arm, rows in runs.items():
        for r, row in enumerate(rows):
            print(f"raw {arm:2} round {r + 1}: " + ", ".join(f"{k} {v}" for k, v in row.items()))
    print(f"total {time.monotonic() - t0:.1f} s")


if __name__ == "__main__":
    main()
