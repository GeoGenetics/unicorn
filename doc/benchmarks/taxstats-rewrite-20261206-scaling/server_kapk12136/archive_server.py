#!/usr/bin/env python3
"""Archive small, verified KapK12136 benchmark evidence on Dandy.

Run only after both benchmark wrappers report exit 0. Raw BAMs and TSV outputs
are intentionally excluded from the archive.
"""

import csv
import hashlib
import json
import shutil
from pathlib import Path

PROJECT = Path("/projects/caeg/people/npl206/validation_dev2_20261121")
BUILD = PROJECT / "rewrite_builds_20261206"
SAMPLE = PROJECT / "rewrite_benchmark_20261206/KapK12136"
ARCHIVE = SAMPLE / "benchmark_evidence"
RUNS = (
    ("cold_baseline_first", Path("/tmp/unicorn_rewrite_kapk12136_20261206"),
     "benchmark_", "run_pair.sh", "benchmark_scaling.py"),
    ("warm_rewrite_first", Path("/tmp/unicorn_rewrite_kapk12136_reverse_20261206"),
     "benchmark_reverse_", "run_pair_reverse.sh", "benchmark_scaling_reverse.py"),
)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def checked_copy(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, destination)
    if source.stat().st_size != destination.stat().st_size or sha256(source) != sha256(destination):
        raise RuntimeError(f"copy mismatch: {source}")


def main():
    if ARCHIVE.exists():
        raise RuntimeError(f"archive already exists: {ARCHIVE}")
    build = json.loads((BUILD / "build_manifest.json").read_text())
    subset = json.loads((SAMPLE / "manifest.json").read_text())
    # Validate all sources before creating the destination.
    prepared = []
    for label, root, prefix, wrapper, driver in RUNS:
        status = (BUILD / f"{prefix}status.txt").read_text().strip()
        if not status.startswith("finished exit=0"):
            raise RuntimeError(f"incomplete run {label}: {status}")
        pairs = json.loads((root / "pairs.json").read_text())
        with (root / "decoded_manifest.tsv").open(newline="") as stream:
            rows = list(csv.DictReader(stream, delimiter="\t"))
        if len(pairs) != 1 or not pairs[0]["decoded_output_equal"]:
            raise RuntimeError(f"unverified pair: {label}")
        if len(rows) != 6 or any(
            row["equal"].lower() != "true"
            or row["baseline_sha256"] != row["rewrite_sha256"]
            or row["baseline_rows"] != row["rewrite_rows"]
            for row in rows
        ):
            raise RuntimeError(f"decoded output mismatch: {label}")
        setup = json.loads((root / "setup.json").read_text())
        for version, variant in (("baseline", "dev2"), ("rewrite", "rewrite")):
            if setup["binaries"][version]["sha256"] != build["variants"][variant]["binary_sha256"]:
                raise RuntimeError(f"binary hash mismatch: {label}, {version}")
        if setup["inputs"]["kapk12136"]["bytes"] != subset["subset"]["size_bytes"]:
            raise RuntimeError(f"subset size mismatch: {label}")
        prepared.append((label, root, prefix, wrapper, driver, status, pairs[0], rows))

    ARCHIVE.mkdir()
    checked_copy(BUILD / "build_manifest.json", ARCHIVE / "build_manifest.json")
    checked_copy(SAMPLE / "manifest.json", ARCHIVE / "subset_manifest.json")
    across_orders = {}
    run_summaries = []
    for label, root, prefix, wrapper, driver, status, pair, rows in prepared:
        target = ARCHIVE / label
        for name in ("setup.json", "pairs.json", "decoded_manifest.tsv"):
            checked_copy(root / name, target / name)
        for version in ("baseline", "rewrite"):
            for name in ("result.json", "stderr.log"):
                checked_copy(root / f"kapk12136-{version}-pair1" / name,
                             target / version / name)
        for source, name in (
            (BUILD / f"{prefix}run.log", "driver.log"),
            (BUILD / f"{prefix}monitor.tsv", "resource_monitor.tsv"),
            (BUILD / f"{prefix}preflight.json", "preflight.json"),
            (BUILD / f"{prefix}preflight.err", "preflight.err"),
            (BUILD / f"{prefix}status.txt", "status.txt"),
            (BUILD / wrapper, "run_wrapper.sh"),
            (BUILD / driver, "benchmark_driver.py"),
        ):
            checked_copy(source, target / name)
        for row in rows:
            across_orders.setdefault(row["file"], []).append(
                (row["baseline_sha256"], row["baseline_rows"])
            )
        run_summaries.append({"label": label, "status": status,
                              "pair": pair, "decoded_files": len(rows)})
    cross_equal = all(len(set(values)) == 1 for values in across_orders.values())
    (ARCHIVE / "archive_manifest.json").write_text(json.dumps({
        "runs": run_summaries,
        "all_12_pairwise_outputs_equal": True,
        "same_decoded_outputs_across_orders": cross_equal,
        "subset_sha256": subset["subset_sha256"],
    }, indent=2) + "\n")
    with (ARCHIVE / "archive_sha256.tsv").open("w") as stream:
        stream.write("relative_path\tsha256\tsize_bytes\n")
        for path in sorted(p for p in ARCHIVE.rglob("*") if p.is_file()
                           and p.name != "archive_sha256.tsv"):
            stream.write(f"{path.relative_to(ARCHIVE)}\t{sha256(path)}\t{path.stat().st_size}\n")
    with (ARCHIVE / "archive_sha256.tsv").open() as stream:
        next(stream)
        for line in stream:
            relative, digest, size = line.rstrip("\n").split("\t")
            path = ARCHIVE / relative
            if sha256(path) != digest or path.stat().st_size != int(size):
                raise RuntimeError(f"archive verification failed: {relative}")
    print(f"archived {ARCHIVE}")
    print(f"12/12 decoded pairs match; cross-order identical: {cross_equal}")
    print(f"files: {sum(p.is_file() for p in ARCHIVE.rglob('*'))}")


if __name__ == "__main__":
    main()
