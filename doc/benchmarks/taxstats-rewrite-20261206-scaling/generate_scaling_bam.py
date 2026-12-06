#!/usr/bin/env python3
"""Expand a coordinate BAM with exact, independent QNAME copies for scaling tests.

Each source alignment is written ``factor`` times at the same coordinate.
Every copy of an original QNAME receives the same fixed-width suffix, so
multi-mapping and first-observation behavior are retained within each copy.
Outputs are disposable and must be placed on scratch storage.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

import pysam


HERE = Path(__file__).resolve().parent
DEFAULT_INPUT = (HERE.parent / "alnfilt_ani93-100_alltop_20261021" /
                 "Lib_LV7008960905_collapsed.ani93-100.alltop.coord.bam")


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


class CoordinateCheck:
    def __init__(self):
        self.last_tid = -1
        self.last_pos = -1
        self.unplaced_seen = False
        self.count = 0

    def add(self, alignment):
        tid = alignment.reference_id
        pos = alignment.reference_start
        if tid < 0:
            self.unplaced_seen = True
        elif (self.unplaced_seen or tid < self.last_tid or
              (tid == self.last_tid and pos < self.last_pos)):
            raise ValueError(f"coordinate order decreased at record {self.count + 1}: "
                             f"({tid}, {pos}) after ({self.last_tid}, {self.last_pos})")
        else:
            self.last_tid, self.last_pos = tid, pos
        self.count += 1


def require_coordinate_header(header):
    sort_order = header.to_dict().get("HD", {}).get("SO")
    if sort_order != "coordinate":
        raise ValueError(f"expected @HD SO:coordinate, found {sort_order!r}")
    return sort_order


def verify_output(source, output, factor, suffixes, source_count,
                  check_first, threads):
    start = time.monotonic()
    checker = CoordinateCheck()
    checked_fields = 0
    with pysam.AlignmentFile(source, "rb", threads=threads) as src, \
         pysam.AlignmentFile(output, "rb", threads=threads) as dst:
        require_coordinate_header(dst.header)
        if src.header.to_dict() != dst.header.to_dict():
            raise ValueError("reference/header metadata changed")
        source_records = src.fetch(until_eof=True)
        original = None
        for number, copied in enumerate(dst.fetch(until_eof=True)):
            checker.add(copied)
            copy_index = number % factor
            if copy_index == 0 and number // factor < check_first:
                original = next(source_records, None)
                if original is None:
                    raise ValueError("output has more source groups than input")
            if number // factor < check_first:
                expected_name = original.query_name + suffixes[copy_index]
                if copied.query_name != expected_name:
                    raise ValueError(f"QNAME mismatch at output record {number + 1}")
                if (copied.to_string().split("\t", 1)[1] !=
                    original.to_string().split("\t", 1)[1]):
                    raise ValueError(f"non-QNAME fields changed at output record {number + 1}")
                checked_fields += 1
        if checker.count != source_count * factor:
            raise ValueError(f"expected {source_count * factor} output records; "
                             f"found {checker.count}")
    return checker.count, checked_fields, time.monotonic() - start


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, default=DEFAULT_INPUT)
    parser.add_argument("--factor", type=int, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--max-records", type=int,
                        help="source records to use for a small smoke fixture")
    parser.add_argument("--check-first", type=int, default=100,
                        help="source groups to compare field-by-field")
    args = parser.parse_args()
    if args.factor < 2 or args.factor > 1000:
        parser.error("--factor must be between 2 and 1000")
    if args.threads < 1 or args.check_first < 0:
        parser.error("--threads must be positive and --check-first nonnegative")
    if args.max_records is not None and args.max_records < 1:
        parser.error("--max-records must be positive")
    source = args.input.resolve(strict=True)
    output_dir = args.output_dir.resolve()
    if output_dir == source.parent or source.parent in output_dir.parents:
        parser.error("place generated BAMs in a separate scratch directory")
    output_dir.mkdir(parents=True, exist_ok=True)
    label = f"synthetic_unique_x{args.factor}"
    if args.max_records is not None:
        label += f"_first{args.max_records}"
    output = output_dir / f"{label}.coord.bam"
    partial = output_dir / f"{label}.partial.bam"
    manifest = output_dir / f"{label}.manifest.json"
    if output.exists() or partial.exists() or manifest.exists():
        parser.error(f"output already exists: {label}")
    width = max(3, len(str(args.factor - 1)))
    suffixes = [f"~U{index:0{width}d}" for index in range(args.factor)]
    source_checker = CoordinateCheck()
    start = time.monotonic()
    try:
        with pysam.AlignmentFile(source, "rb", threads=args.threads) as src:
            source_sort = require_coordinate_header(src.header)
            with pysam.AlignmentFile(partial, "wb", header=src.header,
                                     threads=args.threads) as dst:
                for alignment in src.fetch(until_eof=True):
                    if (args.max_records is not None and
                        source_checker.count >= args.max_records):
                        break
                    source_checker.add(alignment)
                    name = alignment.query_name
                    if name is None or not name.isascii():
                        raise ValueError(f"unsupported QNAME at source record "
                                         f"{source_checker.count}")
                    if len(name) + len(suffixes[0]) > 254:
                        raise ValueError(f"QNAME exceeds BAM limit after suffix "
                                         f"at source record {source_checker.count}")
                    for suffix in suffixes:
                        alignment.query_name = name + suffix
                        dst.write(alignment)
                    if source_checker.count % 1_000_000 == 0:
                        print(f"expanded {source_checker.count:,} source records "
                              f"in {time.monotonic() - start:.1f} s", flush=True)
        generation_seconds = time.monotonic() - start
        samtools = shutil.which("samtools")
        if samtools is None:
            raise RuntimeError("samtools is required for quickcheck")
        subprocess.run([samtools, "quickcheck", "-v", str(partial)], check=True)
        output_count, field_checks, verification_seconds = verify_output(
            source, partial, args.factor, suffixes, source_checker.count,
            min(args.check_first, source_checker.count), args.threads)
        os.replace(partial, output)
        data = {
            "source_bam": str(source),
            "source_bytes": source.stat().st_size,
            "source_sha256": sha256(source),
            "source_records": source_checker.count,
            "source_header_sort_order": source_sort,
            "source_coordinate_monotonic": True,
            "factor": args.factor,
            "qname_suffixes": suffixes,
            "output_bam": str(output),
            "output_bytes": output.stat().st_size,
            "output_sha256": sha256(output),
            "output_records_verified": output_count,
            "output_header_sort_order": "coordinate",
            "output_coordinate_monotonic": True,
            "fields_checked": field_checks,
            "samtools_quickcheck": "passed",
            "generation_seconds": generation_seconds,
            "verification_seconds": verification_seconds,
            "note": "QNAME copies preserve all other alignment fields and input order.",
        }
        temporary_manifest = manifest.with_suffix(".json.partial")
        temporary_manifest.write_text(json.dumps(data, indent=2) + "\n")
        os.replace(temporary_manifest, manifest)
        print(json.dumps({key: data[key] for key in (
            "source_records", "factor", "output_records_verified",
            "output_bytes", "output_sha256", "generation_seconds",
            "verification_seconds")}, sort_keys=True), flush=True)
    except Exception:
        partial.unlink(missing_ok=True)
        output.unlink(missing_ok=True)
        raise


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        print(f"generate_scaling_bam: {error}", file=sys.stderr)
        raise SystemExit(1)
