#!/usr/bin/env python3
"""Run alternating pairs of the offline ITCH order-book benchmark."""

import argparse
import csv
import hashlib
import subprocess
from pathlib import Path
from statistics import median
from tempfile import mkdtemp


EXPECTED_STATE = (
    "5000000",           # measured input messages
    "3902927",           # measured book updates
    "1629240",           # final live orders
    "115",               # crossed updates in measured window
    "367cce8e9d2fd650",  # final-state fingerprint
)

STATE_FIELDS = (
    "messages",
    "book_updates",
    "live_orders",
    "crossed_updates",
    "fingerprint",
)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def read_cost(path):
    with path.open(newline="") as f:
        rows = list(csv.DictReader(f))

    if [row["repeat"] for row in rows] != ["1", "2", "3", "4", "5"]:
        raise ValueError(f"{path}: expected exactly five repetitions")

    costs = []
    for row in rows:
        if tuple(row[field] for field in STATE_FIELDS) != EXPECTED_STATE:
            raise ValueError(
                f"{path}: book-state mismatch in rep {row['repeat']}"
            )
        elapsed = int(row["elapsed_ns"])
        messages = int(row["messages"])
        if elapsed <= 0 or messages <= 0:
            raise ValueError(f"{path}: invalid elapsed time or message count")
        costs.append(elapsed / messages)
    return median(costs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--a", default="build/layout/default")
    parser.add_argument("--b", help="Second executable; omit for A/A")
    parser.add_argument("--data", default="itch/test1.itch")
    parser.add_argument("--cpu", type=int, default=4)
    args = parser.parse_args()

    first = Path(args.a).resolve(strict=True)
    second = Path(args.b).resolve(strict=True) if args.b else first
    data = Path(args.data).resolve(strict=True)

    label_a, label_b = ("A", "B") if args.b else ("A1", "A2")
    binaries = {label_a: first, label_b: second}
    hashes = {label: sha256(path) for label, path in binaries.items()}
    flags = [
        str(data),
        "--start", "5000000",
        "--count", "5000000",
        "--repeat", "5",
        "--cpu", str(args.cpu),
    ]

    base = Path("results/offline/pairs")
    base.mkdir(parents=True, exist_ok=True)
    out = Path(mkdtemp(prefix="ab." if args.b else "aa.", dir=base))
    (out / "meta.txt").write_text(
        f"arguments: {flags!r}\n"
        + "".join(
            f"{label}: {path}\nsha256: {hashes[label]}\n"
            for label, path in binaries.items()
        ),
        encoding="utf-8",
    )
    print(f"Saving results to {out}", flush=True)

    deltas = []
    with (out / "pairs.csv").open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow([
            "round",
            "first",
            f"{label_a}_ns_per_msg",
            f"{label_b}_ns_per_msg",
            "time_reduction_pct",
        ])

        for n in range(1, 7):
            order = (label_a, label_b) if n % 2 else (label_b, label_a)
            costs = {}
            for label in order:
                output_path = out / f"{label}_{n}.csv"
                print(f"Round {n}: {label}", flush=True)
                with output_path.open("w") as stdout, output_path.with_suffix(
                    ".log"
                ).open("w") as stderr:
                    subprocess.run(
                        [str(binaries[label]), *flags],
                        stdout=stdout,
                        stderr=stderr,
                        check=True,
                        timeout=180,
                    )
                costs[label] = read_cost(output_path)

            cost_a, cost_b = costs[label_a], costs[label_b]
            delta = 100 * (cost_a - cost_b) / cost_a
            deltas.append(delta)
            writer.writerow([
                n,
                order[0],
                f"{cost_a:.3f}",
                f"{cost_b:.3f}",
                f"{delta:.4f}",
            ])
            f.flush()
            print(
                f"  {label_a}={cost_a:.3f}  {label_b}={cost_b:.3f} "
                f"ns/msg  delta={delta:+.2f}%"
            )

    for label, path in binaries.items():
        if sha256(path) != hashes[label]:
            raise ValueError(f"{path}: executable changed during the experiment")

    summary = (
        f"Median paired time reduction: {median(deltas):+.2f}%\n"
        f"Paired range: {min(deltas):+.2f}% to {max(deltas):+.2f}%\n"
        f"Median absolute paired difference: {median(map(abs, deltas)):.2f}%\n"
        f"{label_b} faster in {sum(delta > 0 for delta in deltas)}/6 rounds\n"
    )
    (out / "summary.txt").write_text(summary, encoding="utf-8")
    print("\n" + summary, end="")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        raise SystemExit(f"Benchmark failed: {exc}")
