"""Exact multi-rank taxstats must agree with three independent BAM passes."""

import csv
import gzip
import math
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_outputs import UNICORN


RANKS = ("family", "genus", "species")
INTEGER_COLUMNS = {
    "ts_num_accessions", "ts_total_length", "ts_num_alns", "ts_nreads",
    "ts_mode_readl", "ts_readl_min", "ts_readl_max", "ts_num_covbases",
    "ts_spatial_nalns", "ts_spatial_invalid", "ts_ref_spatial_nvalid",
}


def run(*args):
    result = subprocess.run([str(arg) for arg in args], capture_output=True,
                            text=True, timeout=120)
    if result.returncode:
        raise AssertionError(f"Command {args} returned {result.returncode}:\n{result.stderr}")
    return result


def tax_table(path):
    with gzip.open(path, "rt", newline="") as fp:
        columns = [item.split(":", 1)[-1].lstrip("#") for item in next(fp).rstrip("\n").split("\t")]
        rows = list(csv.DictReader(fp, fieldnames=columns, delimiter="\t"))
    return columns, {row["taxid"]: row for row in rows}


def length_table(path):
    with gzip.open(path, "rt", newline="") as fp:
        return {(row["taxid"], row["length"]): int(row["count"])
                for row in csv.DictReader(fp, delimiter="\t")}


class ExactMultiRank(unittest.TestCase):
    def test_reads_shorter_than_k_do_not_add_kmers_in_any_route(self):
        with tempfile.TemporaryDirectory(prefix="unicorn-taxstats-short-kmer-") as td:
            p = Path(td)
            nodes = p / "nodes.dmp"
            names = p / "names.dmp"
            acc = p / "accessions.tsv"
            nodes.write_text("1\t|\t1\t|\tno rank\t|\n2\t|\t1\t|\tgenus\t|\n")
            names.write_text("1\t|\troot\t|\t\t|\tscientific name\t|\n"
                             "2\t|\tgenus2\t|\t\t|\tscientific name\t|\n")
            acc.write_text("accession\taccession.version\ttaxid\tgi\n"
                           "ref2\tref2\t2\t0\n")
            records = (("short1", 1, "A"),
                       ("short16", 11, "ACGT" * 4),
                       ("long17", 31, "ACGT" * 4 + "A"))
            common = [UNICORN, "taxstats", "--names", names,
                      "--nodes", nodes, "--acc2tax", acc,
                      "--rank", "genus", "-k", "17"]
            rows = {}
            for label, hd in (("coord", "@HD\tVN:1.6\tSO:coordinate\n"),
                              ("xr", "@HD\tVN:1.6\tSO:unsorted\tSS:unsorted:XR:\n"),
                              ("unsorted", "@HD\tVN:1.6\tSO:unsorted\n")):
                for include_short in (False, True):
                    sam = p / f"{label}-{'all' if include_short else 'long'}.sam"
                    with sam.open("w") as fp:
                        fp.write(hd + "@SQ\tSN:ref2\tLN:1000\n")
                        for name, pos, seq in records:
                            if not include_short and name != "long17":
                                continue
                            fp.write(f"{name}\t0\tref2\t{pos}\t60\t{len(seq)}M\t*\t0\t0\t"
                                     f"{seq}\t{'I' * len(seq)}\tNM:i:0\tXR:i:2\n")
                    output = run(*common, "-b", sam).stdout
                    header, data = output.strip().split("\n")
                    columns = [item.split(":", 1)[-1].lstrip("#") for item in header.split("\t")]
                    rows[label, include_short] = dict(zip(columns, data.split("\t")))
                    self.assertEqual(rows[label, include_short]["taxid"], "2")
            for label in ("coord", "xr", "unsorted"):
                with self.subTest(route=label):
                    self.assertEqual(float(rows[label, False]["ts_duplicity"]), 1.0)
                    self.assertEqual(rows[label, True]["ts_duplicity"],
                                     rows[label, False]["ts_duplicity"])
                    self.assertEqual(int(rows[label, True]["ts_nreads"]), 3)
                    self.assertEqual(int(rows[label, True]["ts_num_alns"]), 3)
                    self.assertEqual(int(rows[label, True]["ts_readl_min"]), 1)
                    self.assertEqual(int(rows[label, True]["ts_readl_max"]), 17)
                    self.assertEqual(rows[label, True], rows["coord", True])

    def test_large_exact_read_union_matches_with_spill(self):
        with tempfile.TemporaryDirectory(prefix="unicorn-multirank-large-union-") as td:
            p = Path(td)
            nodes = p / "nodes.dmp"
            names = p / "names.dmp"
            acc = p / "accessions.tsv"
            taxonomy = (
                (1, 1, "no rank"), (10, 1, "family"),
                (20, 10, "genus"), (21, 10, "genus"),
                (30, 20, "species"), (31, 21, "species"),
                (32, 21, "species"),
            )
            nodes.write_text("".join(f"{taxid}\t|\t{parent}\t|\t{rank}\t|\n"
                                     for taxid, parent, rank in taxonomy))
            names.write_text("".join(f"{taxid}\t|\ttaxon{taxid}\t|\t\t|\tscientific name\t|\n"
                                     for taxid, _, _ in taxonomy))
            acc.write_text("accession\taccession.version\ttaxid\tgi\n" +
                           "".join(f"ref{taxid}\tref{taxid}\t{taxid}\t0\n"
                                   for taxid in (30, 31, 32)))
            sam = p / "coordinate.sam"

            def read_name(i):
                return f"read{i:08d}_" + "ACGT" * 12

            seq = "ACGT" * 8
            with sam.open("w") as fp:
                fp.write("@HD\tVN:1.6\tSO:coordinate\n")
                for taxid in (30, 31, 32):
                    fp.write(f"@SQ\tSN:ref{taxid}\tLN:2000\n")
                # 20,000 distinct full names exceed the 1 MiB scratch
                # threshold even before their hash tables and rank sets.
                for i in range(16000):
                    fp.write(f"{read_name(i)}\t0\tref30\t{i // 16 + 1}\t60\t32M\t*\t0\t0\t"
                             f"{seq}\t{'I' * 32}\tNM:i:0\n")
                for i in range(8000):
                    read_id = i if i < 4000 else i + 12000
                    fp.write(f"{read_name(read_id)}\t0\tref31\t{i // 8 + 1}\t60\t32M\t*\t0\t0\t"
                             f"{seq}\t{'I' * 32}\tNM:i:0\n")
                for i, read_id in enumerate((5, 6, 20000, 20001)):
                    fp.write(f"{read_name(read_id)}\t0\tref32\t{i + 1}\t60\t32M\t*\t0\t0\t"
                             f"{seq}\t{'I' * 32}\tNM:i:0\n")
            base = [UNICORN, "taxstats", "-b", sam, "--names", names,
                    "--nodes", nodes, "--acc2tax", acc, "--ranks",
                    ",".join(RANKS), "--minreads", "5", "--threads", "2"]
            runs = {}
            for label, limit in (("ram", "4G"), ("spill", "1M")):
                stem = p / f"{label}.tsv"
                scratch = p / f"scratch-{label}"
                scratch.mkdir()
                runs[label] = run(*base, "--memory-limit", limit,
                                  "--tmpdir", scratch,
                                  "--outstat", stem)
            self.assertRegex(runs["spill"].stderr, r"\[unicorn::memory\]")
            for rank in RANKS:
                with self.subTest(rank=rank):
                    for suffix in (".tsv.gz", ".readlengths.tsv.gz"):
                        ram = p / f"ram.{rank}{suffix}"
                        spill = p / f"spill.{rank}{suffix}"
                        with gzip.open(ram, "rb") as ram_fp, \
                             gzip.open(spill, "rb") as spill_fp:
                            self.assertEqual(ram_fp.read(), spill_fp.read())
            self.assertRegex(runs["ram"].stderr,
                             r"\tspecies: \d+/\d+ alignments, 20000/20002 reads passed")

    def test_first_read_observation_is_separate_for_each_taxon_and_rank(self):
        with tempfile.TemporaryDirectory(prefix="unicorn-multirank-readids-") as td:
            p = Path(td)
            taxonomy = (
                (1, 1, "no rank"), (10, 1, "family"),
                (20, 10, "genus"), (21, 10, "genus"),
                (30, 20, "species"), (31, 20, "species"),
                (32, 21, "species"), (33, 21, "species"),
            )
            names = p / "names.dmp"
            nodes = p / "nodes.dmp"
            acc = p / "accessions.tsv"
            nodes.write_text("".join(f"{taxid}\t|\t{parent}\t|\t{rank}\t|\n"
                                     for taxid, parent, rank in taxonomy))
            names.write_text("".join(f"{taxid}\t|\ttaxon{taxid}\t|\t\t|\tscientific name\t|\n"
                                     for taxid, _, _ in taxonomy))
            acc.write_text("accession\taccession.version\ttaxid\tgi\n" +
                           "".join(f"ref{taxid}\tref{taxid}\t{taxid}\t0\n"
                                   for taxid in (30, 31, 32, 33)))
            collision_a = "read79b3d9f3f6a4854a"
            collision_b = "reade1b024b95172fb60"
            # A missing accession precedes the mapped copies of 'shared'.
            # Repeated QNAMEs may have different aligned sequence lengths,
            # so each taxon's length histogram uses its first observation.
            records = (
                ("shared", "missing", 1, 52),
                ("shared", "ref30", 1, 40),
                (collision_a, "ref30", 51, 41),
                ("only30", "ref30", 101, 42),
                ("cross_genus", "ref30", 151, 43),
                ("shared", "ref31", 1, 44),
                ("only31", "ref31", 51, 45),
                ("cross_genus", "ref32", 1, 46),
                (collision_b, "ref32", 51, 47),
                ("shared", "ref32", 101, 48),
                ("shared", "ref33", 1, 50),
                ("only33", "ref33", 51, 51),
            )
            sam = p / "coordinate.sam"
            with sam.open("w") as fp:
                fp.write("@HD\tVN:1.6\tSO:coordinate\n")
                for ref in ("missing", "ref30", "ref31", "ref32", "ref33"):
                    fp.write(f"@SQ\tSN:{ref}\tLN:1000\n")
                for name, ref, pos, length in records:
                    seq = ("ACGT" * ((length + 3) // 4))[:length]
                    fp.write(f"{name}\t0\t{ref}\t{pos}\t60\t{length}M\t*\t0\t0\t"
                             f"{seq}\t{'I' * length}\tNM:i:0\n")
            stem = p / "combined.tsv"
            result = run(UNICORN, "taxstats", "-b", sam,
                         "--names", names, "--nodes", nodes, "--acc2tax", acc,
                         "--ranks", ",".join(RANKS), "--minreads", "3",
                         "--outstat", stem)
            for rank, passed, expected_rows, expected_lengths in (
                ("family", 7, {"10": 7},
                 {40, 41, 42, 43, 45, 47, 51}),
                ("genus", 7, {"20": 5, "21": 4}, None),
                ("species", 5, {"30": 4, "32": 3}, None),
            ):
                with self.subTest(rank=rank):
                    self.assertRegex(
                        result.stderr,
                        rf"\t{rank}: \d+/\d+ alignments, {passed}/7 reads passed")
                    columns, rows = tax_table(p / f"combined.{rank}.tsv.gz")
                    self.assertIn("ts_nreads", columns)
                    self.assertEqual({taxid: int(row["ts_nreads"])
                                      for taxid, row in rows.items()}, expected_rows)
                    lengths = length_table(p / f"combined.{rank}.readlengths.tsv.gz")
                    if expected_lengths is not None:
                        self.assertEqual(lengths,
                                         {("10", str(length)): 1 for length in expected_lengths})
                    if rank == "genus":
                        self.assertEqual(lengths,
                                         {("20", str(length)): 1 for length in (40, 41, 42, 43, 45)} |
                                         {("21", str(length)): 1 for length in (46, 47, 48, 51)})
                    if rank == "species":
                        self.assertEqual(lengths,
                                         {("30", str(length)): 1 for length in (40, 41, 42, 43)} |
                                         {("32", str(length)): 1 for length in (46, 47, 48)})

    def test_xr_single_rank_exact_union_with_rejected_overlap(self):
        with tempfile.TemporaryDirectory(prefix="unicorn-xr-union-") as td:
            p = Path(td)
            names = p / "names.dmp"
            nodes = p / "nodes.dmp"
            acc = p / "accessions.tsv"
            nodes.write_text("1\t|\t1\t|\tno rank\t|\n" +
                             "".join(f"{taxid}\t|\t1\t|\tgenus\t|\n"
                                     for taxid in (2, 3, 4)))
            names.write_text("".join(f"{taxid}\t|\tgenus{taxid}\t|\t\t|\tscientific name\t|\n"
                                     for taxid in (1, 2, 3, 4)))
            acc.write_text("accession\taccession.version\ttaxid\tgi\n" +
                           "".join(f"ref{taxid}\tref{taxid}\t{taxid}\t0\n"
                                   for taxid in (2, 3, 4)))
            # The two distinct collision names must remain distinct, while
            # 'shared' passes because one of its taxa passes the threshold.
            collision_a = "read79b3d9f3f6a4854a"
            collision_b = "reade1b024b95172fb60"
            records = (("shared", 2, 1), (collision_a, 2, 101),
                       ("shared", 3, 1), (collision_b, 4, 1))
            body = "".join(f"{name}\t0\tref{taxid}\t{pos}\t60\t50M\t*\t0\t0\t"
                           f"{'ACGT' * 12}AC\t{'I' * 50}\tNM:i:0\tXR:i:{taxid}\n"
                           for name, taxid, pos in records)
            sq = "".join(f"@SQ\tSN:ref{taxid}\tLN:1000\n" for taxid in (2, 3, 4))
            outputs = []
            for label, hd in (("xr", "@HD\tVN:1.6\tSO:unsorted\tSS:unsorted:XR:\n"),
                              ("coord", "@HD\tVN:1.6\tSO:coordinate\n")):
                sam = p / f"{label}.sam"
                sam.write_text(hd + sq + body)
                stem = p / f"{label}.tsv"
                result = run(UNICORN, "taxstats", "-b", sam,
                             "--names", names, "--nodes", nodes,
                             "--acc2tax", acc, "--rank", "genus",
                             "--minreads", "2", "--outstat", stem)
                self.assertIn("3 reads, 2 passed filters", result.stderr)
                outputs.append(stem.with_suffix(".tsv.gz"))
            with gzip.open(outputs[0], "rb") as xr, gzip.open(outputs[1], "rb") as coord:
                self.assertEqual(xr.read(), coord.read())
            length_paths = [path.with_name(path.name.replace(".tsv.gz", ".readlengths.tsv.gz"))
                            for path in outputs]
            with gzip.open(length_paths[0], "rb") as xr, gzip.open(length_paths[1], "rb") as coord:
                self.assertEqual(xr.read(), coord.read())
            columns, rows = tax_table(outputs[0])
            self.assertEqual(set(rows), {"2"})
            self.assertEqual(int(rows["2"]["ts_nreads"]), 2)

    def test_rejects_invalid_rank_lists_and_option_conflicts(self):
        with tempfile.TemporaryDirectory(prefix="unicorn-multirank-opts-") as td:
            p = Path(td)
            base = [UNICORN, "taxstats", "--acc2tax", p / "map.tsv",
                    "-b", p / "missing.bam"]
            cases = (
                ("no output", ["--ranks", "family,genus"]),
                ("explicit rank", ["--ranks", "family,genus", "--rank", "species",
                                   "--outstat", p / "out.tsv"]),
                ("length path", ["--ranks", "family,genus", "--read-lengths",
                                  p / "lengths.tsv.gz", "--outstat", p / "out.tsv"]),
                ("duplicate", ["--ranks", "family,genus,genus",
                               "--outstat", p / "out.tsv"]),
                ("empty item", ["--ranks", "family,,genus",
                                "--outstat", p / "out.tsv"]),
                ("too many", ["--ranks", "family,genus,species,order",
                              "--outstat", p / "out.tsv"]),
                ("assigned", ["--ranks", "assigned", "--outstat", p / "out.tsv"]),
                ("allow without ranks", ["--allow-unsorted-ranks",
                                           "--outstat", p / "out.tsv"]),
            )
            for label, args in cases:
                with self.subTest(case=label):
                    result = subprocess.run([str(arg) for arg in (*base, *args)],
                                            capture_output=True, text=True, timeout=10)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("--ranks", result.stderr)

    def test_matches_three_direct_runs(self):
        with tempfile.TemporaryDirectory(prefix="unicorn-multirank-") as td:
            p = Path(td)
            names = p / "names.dmp"
            nodes = p / "nodes.dmp"
            acc = p / "accessions.tsv"
            taxonomy = (
                (1, 1, "no rank", "root"),
                (10, 1, "family", "family A"),
                (11, 1, "family", "family B"),
                (12, 1, "family", "family C"),
                (20, 10, "genus", "genus A"),
                (21, 11, "genus", "genus B"),
                (22, 11, "genus", "genus C"),
                (30, 20, "species", "species A"),
                (31, 20, "species", "species B"),
                (32, 21, "species", "species C"),
            )
            nodes.write_text("".join(f"{taxid}\t|\t{parent}\t|\t{rank}\t|\n"
                                     for taxid, parent, rank, _ in taxonomy))
            names.write_text("".join(f"{taxid}\t|\t{name}\t|\t\t|\tscientific name\t|\n"
                                     for taxid, _, _, name in taxonomy))
            refs = {"refA": (400, 30, 20), "refB": (500, 31, 20),
                    "refC": (800, 32, 21), "refD": (1000, 22, 22),
                    "refE": (1100, 12, 12)}
            acc.write_text("accession\taccession.version\ttaxid\tgi\n" +
                           "".join(f"{ref}\t{ref}\t{taxid}\t0\n"
                                   for ref, (_, taxid, _) in refs.items()))

            # Two names collide under the old 32-bit read-name hash. Reads
            # shared across species and genera test rank-specific deduplication.
            collision_a = "read79b3d9f3f6a4854a"
            collision_b = "reade1b024b95172fb60"
            alignments = (
                ("shared_species", "refA", 1, 50, 0, 0),
                ("shared_species", "refB", 11, 50, 2, 256),
                ("shared_families", "refA", 80, 40, 1, 0),
                ("shared_families", "refC", 15, 40, 3, 256),
                (collision_a, "refA", 160, 36, 0, 0),
                (collision_b, "refB", 95, 31, 1, 0),
                ("unique_c", "refC", 100, 45, 1, 0),
                ("shared_genus", "refC", 200, 38, 1, 0),
                ("shared_genus", "refD", 140, 38, 0, 256),
                ("unique_d", "refD", 27, 48, 0, 0),
                ("family_only", "refE", 99, 42, 2, 0),
            )
            sam = p / "input.sam"
            with sam.open("w") as fp:
                fp.write("@HD\tVN:1.6\tSO:unsorted\n")
                for ref, (length, _, _) in refs.items():
                    fp.write(f"@SQ\tSN:{ref}\tLN:{length}\n")
                for name, ref, pos, length, nm, flag in alignments:
                    seq = ("ACGT" * ((length + 3) // 4))[:length]
                    fp.write(f"{name}\t{flag}\t{ref}\t{pos}\t60\t{length}M\t*\t0\t0\t"
                             f"{seq}\t{'I' * length}\tNM:i:{nm}\tXR:i:{refs[ref][2]}\n")
            coordinate = p / "coordinate.bam"
            xr_sorted = p / "xr-genus.bam"
            run("samtools", "sort", "-o", coordinate, sam)
            run("samtools", "sort", "-t", "XR", "-o", xr_sorted, sam)
            xr_header = run("samtools", "view", "-H", xr_sorted).stdout
            # samtools releases can label tag-sorted output as either
            # SO:unknown or SO:unsorted. Exercise both declared orders.
            self.assertRegex(xr_header, r"(?m)^@HD\t[^\n]*\tSO:(unknown|unsorted)(\t|$)")
            xr_variants = {}
            for sort_order in ("unknown", "unsorted"):
                header_file = p / f"xr-{sort_order}-header.sam"
                header_file.write_text(re.sub(r"(?m)(?<=\t)SO:[^\t\n]+",
                                              f"SO:{sort_order}", xr_header, count=1))
                variant = p / f"xr-{sort_order}.bam"
                with variant.open("wb") as fp:
                    subprocess.run(["samtools", "reheader", "-P", str(header_file),
                                    str(xr_sorted)], stdout=fp, stderr=subprocess.PIPE,
                                   check=True, timeout=120)
                self.assertIn(f"SO:{sort_order}",
                              run("samtools", "view", "-H", variant).stdout)
                xr_variants[sort_order] = variant
            base = [UNICORN, "taxstats", "--acc2tax", acc,
                    "--names", names, "--nodes", nodes]

            for label, source in xr_variants.items():
                with self.subTest(rejected_header=label):
                    rejected_stem = p / f"rejected-{label}.tsv"
                    rejected = subprocess.run(
                        [str(arg) for arg in (*base, "-b", source, "--ranks",
                                              ",".join(RANKS), "--outstat", rejected_stem)],
                        capture_output=True, text=True, timeout=120)
                    self.assertNotEqual(rejected.returncode, 0)
                    self.assertIn("--ranks requires a coordinate-sorted BAM", rejected.stderr)
                    self.assertIn("samtools sort", rejected.stderr)
                    self.assertIn("--allow-unsorted-ranks", rejected.stderr)
                    self.assertNotIn("Computing statistics", rejected.stderr)
                    for rank in RANKS:
                        self.assertFalse((p / f"rejected-{label}.{rank}.tsv.gz").exists())

            mislabeled = p / "mislabeled-coordinate.sam"
            mislabeled.write_text(sam.read_text().replace("SO:unsorted", "SO:coordinate", 1))
            bad = subprocess.run(
                [str(arg) for arg in (*base, "-b", mislabeled, "--ranks",
                                      ",".join(RANKS), "--outstat", p / "bad.tsv")],
                capture_output=True, text=True, timeout=120)
            self.assertNotEqual(bad.returncode, 0)
            self.assertIn("reference IDs decrease", bad.stderr)

            cases = (("coord", coordinate, 1, ("--verbose",)),
                     ("xr", xr_sorted, 1, ("--allow-unsorted-ranks",)),
                     ("xr_unknown", xr_variants["unknown"], 1, ("--allow-unsorted-ranks",)),
                     ("xr_unsorted", xr_variants["unsorted"], 1, ("--allow-unsorted-ranks",)),
                     ("threshold", coordinate, 3, ()),
                     ("threshold_spill", coordinate, 3, ("--memory-limit", "1M")),
                     ("spill", coordinate, 1, ("--memory-limit", "1M")))
            for label, source, minreads, extra in cases:
                with self.subTest(source=label):
                    stem = p / f"combined-{label}.tsv"
                    result = run(*base, "-b", source, "--ranks", ",".join(RANKS),
                                 "--minreads", minreads, *extra, "--outstat", stem)
                    if label.startswith("xr"):
                        self.assertIn("WARNING: --allow-unsorted-ranks", result.stderr)
                    if label == "coord":
                        self.assertIn("scan complete:", result.stderr)
                        self.assertIn("rank finalization using", result.stderr)
                    if label in ("spill", "threshold_spill"):
                        self.assertIn("(1 worker)", result.stderr)
                    if label.startswith("threshold"):
                        # Shared reads remain passed if any taxon passes.
                        # Two distinct colliding names straddle the species filter.
                        # A reference assigned above the requested rank
                        # remains under its original taxid in the run total.
                        for rank, passed, total in (("family", 7, 8),
                                                    ("genus", 6, 8),
                                                    ("species", 5, 8)):
                            self.assertRegex(
                                result.stderr,
                                rf"\t{rank}: \d+/\d+ alignments, {passed}/{total} reads passed")
                    for rank in RANKS:
                        # Direct runs use coordinate order because the XR tags
                        # in the second fixture encode genus, not this rank.
                        direct_stem = p / f"direct-{label}-{rank}.tsv"
                        run(*base, "-b", coordinate, "--rank", rank,
                            "--minreads", minreads, "--outstat", direct_stem)
                        multi_path = p / f"combined-{label}.{rank}.tsv.gz"
                        direct_path = p / f"direct-{label}-{rank}.tsv.gz"
                        with multi_path.open("rb") as fp:
                            self.assertEqual(fp.read(4), b"\x1f\x8b\x08\x04")
                        if label == "coord":
                            with gzip.open(multi_path, "rb") as multi_fp, \
                                 gzip.open(direct_path, "rb") as direct_fp:
                                self.assertEqual(multi_fp.read(), direct_fp.read())
                        columns, multi = tax_table(multi_path)
                        direct_columns, single = tax_table(direct_path)
                        self.assertEqual(columns, direct_columns)
                        self.assertEqual(set(multi), set(single))
                        for taxid in single:
                            for column in columns:
                                observed, expected = multi[taxid][column], single[taxid][column]
                                if column in ("taxid", "name") or column in INTEGER_COLUMNS:
                                    self.assertEqual(observed, expected, (label, rank, taxid, column))
                                else:
                                    x, y = float(observed), float(expected)
                                    self.assertTrue((math.isnan(x) and math.isnan(y)) or
                                                    math.isclose(x, y, rel_tol=2e-5, abs_tol=2e-5),
                                                    (label, rank, taxid, column, x, y))
                        multi_lengths = p / f"combined-{label}.{rank}.readlengths.tsv.gz"
                        direct_lengths = p / f"direct-{label}-{rank}.readlengths.tsv.gz"
                        if label == "coord":
                            with gzip.open(multi_lengths, "rb") as multi_fp, \
                                 gzip.open(direct_lengths, "rb") as direct_fp:
                                self.assertEqual(multi_fp.read(), direct_fp.read())
                        self.assertEqual(length_table(multi_lengths), length_table(direct_lengths))
                        if label == "coord" and rank == "genus":
                            self.assertEqual(int(multi["20"]["ts_nreads"]), 4)
                        if label == "coord" and rank == "family":
                            self.assertEqual(int(multi["11"]["ts_nreads"]), 4)
                        if label == "coord" and rank == "species":
                            self.assertIn("22", multi)  # assigned at genus
                            self.assertIn("12", multi)  # assigned at family
                        if label == "threshold" and rank == "genus":
                            self.assertIn("20", multi)  # species 31 has only two reads
                            self.assertNotIn("22", multi)

            # Finalization uses three workers with the default four threads,
            # but runs serially with one thread or under memory pressure.
            # Compare the complete decoded tables, including reference
            # summaries and read-length companions, in both BAM sort orders.
            for label, source in (("coord", coordinate), ("xr", xr_sorted)):
                with self.subTest(finalization_threads=label):
                    serial = p / f"serial-{label}.tsv"
                    extra = ("--allow-unsorted-ranks",) if label == "xr" else ()
                    run(*base, "-b", source, "--ranks", ",".join(RANKS),
                        "--threads", 1, *extra, "--outstat", serial)
                    for rank in RANKS:
                        for suffix in (".tsv.gz", ".readlengths.tsv.gz"):
                            parallel_path = p / f"combined-{label}.{rank}{suffix}"
                            serial_path = p / f"serial-{label}.{rank}{suffix}"
                            with gzip.open(parallel_path, "rb") as parallel_fp, \
                                 gzip.open(serial_path, "rb") as serial_fp:
                                self.assertEqual(parallel_fp.read(), serial_fp.read())
            for rank in RANKS:
                for suffix in (".tsv.gz", ".readlengths.tsv.gz"):
                    normal = p / f"combined-coord.{rank}{suffix}"
                    pressure = p / f"combined-spill.{rank}{suffix}"
                    with gzip.open(normal, "rb") as normal_fp, \
                         gzip.open(pressure, "rb") as pressure_fp:
                        self.assertEqual(normal_fp.read(), pressure_fp.read())
                    normal = p / f"combined-threshold.{rank}{suffix}"
                    pressure = p / f"combined-threshold_spill.{rank}{suffix}"
                    with gzip.open(normal, "rb") as normal_fp, \
                         gzip.open(pressure, "rb") as pressure_fp:
                        self.assertEqual(normal_fp.read(), pressure_fp.read())

            # A file list appends each BAM's table and read lengths to one
            # output stream per rank; delayed opening must preserve this.
            filelist = p / "inputs.list"
            filelist.write_text(f"{coordinate}\n{coordinate}\n")
            run(*base, "--filelist", filelist, "--ranks", ",".join(RANKS),
                "--outstat", p / "from-list.tsv")
            for rank in RANKS:
                direct_main = p / f"combined-coord.{rank}.tsv.gz"
                listed_main = p / f"from-list.{rank}.tsv.gz"
                with gzip.open(direct_main, "rb") as fp:
                    expected = fp.read()
                with gzip.open(listed_main, "rb") as fp:
                    self.assertEqual(fp.read(), expected + expected)
                direct_lengths = p / f"combined-coord.{rank}.readlengths.tsv.gz"
                listed_lengths = p / f"from-list.{rank}.readlengths.tsv.gz"
                with gzip.open(direct_lengths, "rb") as fp:
                    expected = fp.read()
                header, rows = expected.split(b"\n", 1)
                with gzip.open(listed_lengths, "rb") as fp:
                    self.assertEqual(fp.read(), header + b"\n" + rows + rows)


if __name__ == "__main__":
    unittest.main()
