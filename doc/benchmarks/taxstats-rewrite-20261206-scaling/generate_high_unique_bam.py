#!/usr/bin/env python3
"""Make a coordinate BAM with one distinct QNAME per alignment for stress tests."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import time

import pysam

HERE = Path(__file__).resolve().parent
DEFAULT_INPUT = (HERE.parent / "alnfilt_ani93-100_alltop_20261021" /
                 "Lib_LV7008960905_collapsed.ani93-100.alltop.coord.bam")


def sha256(path):
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            result.update(block)
    return result.hexdigest()


def coordinate_key(alignment):
    return alignment.reference_id, alignment.reference_start


def check_order(last, current, number):
    tid, pos = current
    if last is None:
        return current
    if tid < 0:
        if last[0] < 0:
            return current
        return current
    if last[0] < 0 or current < last:
        raise ValueError(f"coordinate order decreased at alignment {number}")
    return current


def require_coordinate(header):
    order = header.to_dict().get("HD", {}).get("SO")
    if order != "coordinate":
        raise ValueError(f"expected SO:coordinate, found {order!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, default=DEFAULT_INPUT)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--check-first", type=int, default=1000)
    args = parser.parse_args()
    if args.threads < 1 or args.check_first < 0:
        parser.error("--threads must be positive and --check-first nonnegative")
    source = args.input.resolve(strict=True)
    output_dir = args.output_dir.resolve()
    if source.parent == output_dir or source.parent in output_dir.parents:
        parser.error("output must be on separate scratch storage")
    output_dir.mkdir(parents=True, exist_ok=True)
    output = output_dir / "one_name_per_alignment.coord.bam"
    partial = output_dir / "one_name_per_alignment.partial.bam"
    manifest = output_dir / "one_name_per_alignment.manifest.json"
    if output.exists() or partial.exists() or manifest.exists():
        parser.error("output already exists")
    begin = time.monotonic()
    last = None
    count = 0
    try:
        with pysam.AlignmentFile(source, "rb", threads=args.threads) as src:
            require_coordinate(src.header)
            header_dict = src.header.to_dict()
            with pysam.AlignmentFile(partial, "wb", header=src.header,
                                     threads=args.threads) as dst:
                for alignment in src.fetch(until_eof=True):
                    count += 1
                    last = check_order(last, coordinate_key(alignment), count)
                    alignment.query_name = f"U{count:012d}"
                    dst.write(alignment)
                    if count % 1_000_000 == 0:
                        print(f"wrote {count:,} alignments", flush=True)
        generation_seconds = time.monotonic() - begin
        samtools = shutil.which("samtools")
        if not samtools:
            raise RuntimeError("samtools is required for quickcheck")
        subprocess.run([samtools, "quickcheck", "-v", str(partial)], check=True)
        verify_begin = time.monotonic()
        output_count = 0
        last = None
        fields_checked = 0
        with pysam.AlignmentFile(source, "rb", threads=args.threads) as src, \
             pysam.AlignmentFile(partial, "rb", threads=args.threads) as dst:
            require_coordinate(dst.header)
            if dst.header.to_dict() != header_dict:
                raise ValueError("header changed")
            originals = src.fetch(until_eof=True)
            for output_count, copied in enumerate(dst.fetch(until_eof=True), 1):
                if copied.query_name != f"U{output_count:012d}":
                    raise ValueError(f"unexpected QNAME at {output_count}")
                last = check_order(last, coordinate_key(copied), output_count)
                if output_count <= args.check_first:
                    original = next(originals, None)
                    if original is None:
                        raise ValueError("output exceeds source")
                    if (copied.to_string().split("\t", 1)[1] !=
                        original.to_string().split("\t", 1)[1]):
                        raise ValueError(f"non-QNAME fields changed at {output_count}")
                    fields_checked += 1
        if output_count != count:
            raise ValueError(f"record count changed: {count} vs {output_count}")
        verification_seconds = time.monotonic() - verify_begin
        os.replace(partial, output)
        info = {
            "source_bam": str(source), "source_bytes": source.stat().st_size,
            "source_sha256": sha256(source), "source_records": count,
            "source_header_sort_order": "coordinate",
            "output_bam": str(output), "output_bytes": output.stat().st_size,
            "output_sha256": sha256(output), "output_records_verified": output_count,
            "output_header_sort_order": "coordinate",
            "output_coordinate_monotonic": True,
            "qname_rule": "U + 12-digit 1-based alignment ordinal",
            "unique_qnames_verified": output_count,
            "sampled_non_qname_fields_checked": fields_checked,
            "samtools_quickcheck": "passed",
            "generation_seconds": generation_seconds,
            "verification_seconds": verification_seconds,
        }
        manifest.write_text(json.dumps(info, indent=2) + "\n")
        print(json.dumps({key: info[key] for key in (
            "source_records", "output_records_verified", "output_bytes",
            "output_sha256", "generation_seconds", "verification_seconds")},
            sort_keys=True), flush=True)
    except Exception:
        partial.unlink(missing_ok=True)
        output.unlink(missing_ok=True)
        raise


if __name__ == "__main__":
    main()
