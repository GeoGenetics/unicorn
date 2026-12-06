#!/usr/bin/env python3
"""Matched taxstats scaling runs on coordinate BAMs, with exact output checks.

All run outputs are kept under a unique scratch directory for review.
Pass each input as --bam label=/absolute/path; the original BAM is never edited.
"""

import argparse
import csv
import gzip
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import tempfile
import threading
import time


ROOT = Path(__file__).resolve().parent.parent
ORIGINAL = ROOT / (
    "alnfilt_ani93-100_alltop_20261021/"
    "Lib_LV7008960905_collapsed.ani93-100.alltop.coord.bam"
)
BASELINE = Path("/Users/npl206/miniconda3/envs/unicorn_dev/bin/unicorn")
REWRITE = ROOT / "unicorn/unicorn"
MAP = ROOT / "taxstats_results_20261022/combined/bam_accessions.acc2taxid"
NAMES = ROOT / "taxdump/names.dmp"
NODES = ROOT / "taxdump/nodes.dmp"
RANKS = ("family", "genus", "species")
EXPECTED = {
    f"stats.{rank}{suffix}.tsv.gz"
    for rank in RANKS for suffix in ("", ".readlengths")
}
PHASES = re.compile(
    r"multi-rank scan ([0-9.]+) s; rank finalization ([0-9.]+) s"
)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def decoded_digest(path):
    digest = hashlib.sha256()
    lines = 0
    with gzip.open(path, "rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
            lines += block.count(b"\n")
    return digest.hexdigest(), max(0, lines - 1)


def input_arg(item):
    label, separator, raw_path = item.partition("=")
    if not separator or not re.fullmatch(r"[A-Za-z0-9_-]+", label):
        raise argparse.ArgumentTypeError("use --bam label=/absolute/path")
    path = Path(raw_path)
    if not path.is_absolute():
        raise argparse.ArgumentTypeError("BAM path must be absolute")
    return label, path


def signature(path):
    stat = path.stat()
    return {"bytes": stat.st_size, "mtime_ns": stat.st_mtime_ns}


def visible_scratch_bytes(path):
    total = 0
    try:
        for entry in path.rglob("*"):
            try:
                if entry.is_file():
                    total += entry.stat().st_size
            except FileNotFoundError:
                pass
    except FileNotFoundError:
        pass
    return total


def run_one(binary, bam, directory, args, expected_hash):
    directory.mkdir(parents=True, exist_ok=False)
    scratch = directory / "scratch"
    scratch.mkdir()
    command = [
        str(binary), "taxstats", "-b", str(bam),
        "-t", str(args.threads), "--tmpdir", str(scratch),
        "--memory-limit", args.memory_limit,
        "--outstat", str(directory / "stats.tsv.gz"),
        "--minreads", str(args.minreads),
        "--names", str(args.names), "--nodes", str(args.nodes),
        "--acc2tax", str(args.acc2tax), "-k", str(args.ksize),
        "--ranks", ",".join(RANKS), "--verbose",
    ]
    peak_visible_scratch = [0]
    stop_monitor = threading.Event()

    def monitor_scratch():
        while not stop_monitor.wait(2):
            peak_visible_scratch[0] = max(
                peak_visible_scratch[0], visible_scratch_bytes(scratch)
            )

    error_log = directory / "stderr.log"
    before = signature(bam)
    start = time.monotonic()
    with error_log.open("w") as errors:
        process = subprocess.Popen(command, stdout=subprocess.DEVNULL,
                                   stderr=errors)
        monitor = threading.Thread(target=monitor_scratch, daemon=True)
        monitor.start()
        timed_out = threading.Event()

        def terminate():
            timed_out.set()
            try:
                process.kill()
            except ProcessLookupError:
                pass

        timer = threading.Timer(args.timeout, terminate)
        timer.start()
        try:
            _, status, usage = os.wait4(process.pid, 0)
            end = time.monotonic()
        finally:
            timer.cancel()
            stop_monitor.set()
            monitor.join(timeout=3)
    process.returncode = os.waitstatus_to_exitcode(status)
    peak_visible_scratch[0] = max(
        peak_visible_scratch[0], visible_scratch_bytes(scratch)
    )
    if before != signature(bam):
        raise RuntimeError(f"input BAM changed during run: {bam}")
    if sha256(binary) != expected_hash:
        raise RuntimeError(f"executable changed during run: {binary}")
    log = error_log.read_text()
    phases = PHASES.search(log)
    result = {
        "command": command,
        "bam_signature": before,
        "binary_sha256": expected_hash,
        "returncode": process.returncode,
        "timed_out": timed_out.is_set(),
        "wall_seconds": end - start,
        "user_cpu_seconds": usage.ru_utime,
        "system_cpu_seconds": usage.ru_stime,
        "peak_rss_bytes": (usage.ru_maxrss if platform.system() == "Darwin"
                           else usage.ru_maxrss * 1024),
        "input_block_operations": usage.ru_inblock,
        "output_block_operations": usage.ru_oublock,
        "peak_visible_scratch_bytes": peak_visible_scratch[0],
        "final_visible_scratch_bytes": visible_scratch_bytes(scratch),
        "scan_seconds": float(phases.group(1)) if phases else None,
        "finalization_seconds": float(phases.group(2)) if phases else None,
    }
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    if process.returncode or timed_out.is_set() or not phases:
        raise RuntimeError(f"taxstats failed or phase timings missing: {directory}")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bam", action="append", type=input_arg,
                        help="label=/absolute/path; may be supplied more than once")
    parser.add_argument("--baseline", type=Path, default=BASELINE)
    parser.add_argument("--rewrite", type=Path, default=REWRITE)
    parser.add_argument("--acc2tax", type=Path, default=MAP)
    parser.add_argument("--names", type=Path, default=NAMES)
    parser.add_argument("--nodes", type=Path, default=NODES)
    parser.add_argument("--pairs", type=int, default=1)
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--memory-limit", default="50G")
    parser.add_argument("--minreads", type=int, default=3)
    parser.add_argument("-k", "--ksize", type=int, default=17)
    parser.add_argument("--first-order", choices=("baseline-first", "rewrite-first"),
                        default="baseline-first",
                        help="run order for pair 1; later pairs alternate")
    parser.add_argument("--timeout", type=int, default=3600,
                        help="seconds per Unicorn process")
    parser.add_argument("--scratch-base", type=Path,
                        default=Path("/private/tmp"),
                        help="directory for temporary runs; default /private/tmp")
    parser.add_argument("--output-root", type=Path,
                        help="new directory under --scratch-base; default is unique")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()
    if args.pairs < 1 or args.threads < 1 or args.timeout < 1:
        parser.error("--pairs, --threads and --timeout must be positive")
    scratch_base = args.scratch_base.resolve()
    if not scratch_base.is_dir():
        parser.error(f"missing scratch base: {scratch_base}")
    inputs = args.bam or [("x1", ORIGINAL)]
    if len({label for label, _ in inputs}) != len(inputs):
        parser.error("BAM labels must be unique")
    for path in (args.baseline, args.rewrite, args.acc2tax, args.names,
                 args.nodes, *(bam for _, bam in inputs)):
        if not path.is_file():
            parser.error(f"missing input: {path}")
    for label, bam in inputs:
        quickcheck = subprocess.run(["samtools", "quickcheck", "-v", str(bam)],
                                    capture_output=True, text=True)
        if quickcheck.returncode:
            parser.error(f"samtools quickcheck failed for {label}: {quickcheck.stderr}")
    binaries = {"baseline": args.baseline, "rewrite": args.rewrite}
    hashes = {label: sha256(path) for label, path in binaries.items()}
    if hashes["baseline"] == hashes["rewrite"]:
        parser.error("baseline and rewrite executables are identical")
    setup = {
        "inputs": {label: {"path": str(bam), **signature(bam)}
                   for label, bam in inputs},
        "binaries": {label: {"path": str(path), "sha256": hashes[label]}
                     for label, path in binaries.items()},
        "pairs": args.pairs,
        "threads": args.threads,
        "memory_limit": args.memory_limit,
        "minreads": args.minreads,
        "ksize": args.ksize,
        "first_order": args.first_order,
        "taxonomy": {"acc2tax": str(args.acc2tax), "names": str(args.names),
                     "nodes": str(args.nodes)},
        "note": ("output block operations are not byte counts; visible scratch "
                 "underestimates unlinked temporary files"),
    }
    if args.dry_run:
        print(json.dumps(setup, indent=2))
        return
    if args.output_root:
        work = args.output_root.resolve()
        if not work.is_relative_to(scratch_base) or work.exists():
            parser.error("--output-root must be a new directory under --scratch-base")
        work.mkdir(parents=True)
    else:
        work = Path(tempfile.mkdtemp(prefix="unicorn_taxstats_scaling_",
                                     dir=scratch_base))
    setup["work_directory"] = str(work)
    (work / "setup.json").write_text(json.dumps(setup, indent=2) + "\n")
    print(f"Run artifacts: {work}", flush=True)
    comparisons = []
    manifest = []
    for input_label, bam in inputs:
        for pair in range(1, args.pairs + 1):
            baseline_first = (args.first_order == "baseline-first") == bool(pair % 2)
            order = (("baseline", "rewrite") if baseline_first
                     else ("rewrite", "baseline"))
            runs = {}
            for label in order:
                directory = work / f"{input_label}-{label}-pair{pair}"
                runs[label] = run_one(binaries[label], bam, directory,
                                      args, hashes[label])
                print(f"{input_label} pair {pair} {label}: "
                      f"{runs[label]['wall_seconds']:.2f} s", flush=True)
            directories = {label: work / f"{input_label}-{label}-pair{pair}"
                           for label in binaries}
            files = {label: {p.name for p in directory.glob("*.tsv.gz")}
                     for label, directory in directories.items()}
            if any(names != EXPECTED for names in files.values()):
                raise RuntimeError(f"unexpected output files: {files}")
            matches = True
            for filename in sorted(EXPECTED):
                old_digest, old_rows = decoded_digest(directories["baseline"] / filename)
                new_digest, new_rows = decoded_digest(directories["rewrite"] / filename)
                equal = old_digest == new_digest and old_rows == new_rows
                matches &= equal
                manifest.append({
                    "input": input_label, "pair": pair, "file": filename,
                    "baseline_sha256": old_digest, "rewrite_sha256": new_digest,
                    "baseline_rows": old_rows, "rewrite_rows": new_rows,
                    "equal": equal,
                })
            old, new = runs["baseline"], runs["rewrite"]
            comparisons.append({
                "input": input_label, "pair": pair,
                "baseline_wall_seconds": old["wall_seconds"],
                "rewrite_wall_seconds": new["wall_seconds"],
                "baseline_cpu_seconds": old["user_cpu_seconds"] + old["system_cpu_seconds"],
                "rewrite_cpu_seconds": new["user_cpu_seconds"] + new["system_cpu_seconds"],
                "baseline_peak_rss_bytes": old["peak_rss_bytes"],
                "rewrite_peak_rss_bytes": new["peak_rss_bytes"],
                "baseline_scan_seconds": old["scan_seconds"],
                "rewrite_scan_seconds": new["scan_seconds"],
                "baseline_finalization_seconds": old["finalization_seconds"],
                "rewrite_finalization_seconds": new["finalization_seconds"],
                "baseline_output_block_operations": old["output_block_operations"],
                "rewrite_output_block_operations": new["output_block_operations"],
                "baseline_peak_visible_scratch_bytes": old["peak_visible_scratch_bytes"],
                "rewrite_peak_visible_scratch_bytes": new["peak_visible_scratch_bytes"],
                "decoded_output_equal": matches,
            })
            (work / "pairs.json").write_text(json.dumps(comparisons, indent=2) + "\n")
            with (work / "decoded_manifest.tsv").open("w", newline="") as stream:
                writer = csv.DictWriter(stream, fieldnames=manifest[0].keys(),
                                        delimiter="\t")
                writer.writeheader()
                writer.writerows(manifest)
            print(f"{input_label} pair {pair}: six decoded outputs "
                  f"{'MATCH' if matches else 'DIFFER'}", flush=True)
            if not matches:
                raise RuntimeError(f"decoded outputs differ; inspect {work}")
    for input_label, _ in inputs:
        values = [row for row in comparisons if row["input"] == input_label]
        old = statistics.median(x["baseline_wall_seconds"] for x in values)
        new = statistics.median(x["rewrite_wall_seconds"] for x in values)
        print(f"{input_label}: median wall {old:.2f} -> {new:.2f} s "
              f"({100 * (new / old - 1):+.1f}%)", flush=True)
    print("Outputs retained for review; inputs unchanged.", flush=True)


if __name__ == "__main__":
    main()
