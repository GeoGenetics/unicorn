# Taxstats read IDs and large-BAM validation

Taxstats assigns a 64-bit ID to each distinct, complete query name during a
coordinate-sorted scan. Full-string equality resolves hash collisions. Taxon
read sets store these IDs, so a multiply mapped read does not require another
copy of its name in every taxon or rank. Exact distinct-read counts and the
first alignment's read-length and k-mer observations within each taxon are
preserved. The command-line interface is unchanged. Reads shorter than `-k`
contribute no k-mers, and duplicity is zero when no k-mers are observed.

The scan still aggregates alignments mainly on one CPU core. `--memory-limit`
is a soft trigger for spilling managed structures to `--tmpdir`, not a hard
limit on total process memory. Multi-rank jobs require coordinate-sorted input
by default to release reference coverage state as each reference ends.

## Validation

Five alternating Mac pairs compared the prior `dev2` build (`8b57a23`) with
the read-ID rewrite on the same 213.47 MB coordinate BAM containing 8,189,896
alignments. Both used family, genus, and species ranks, four threads,
`--minreads 3`, `-k 17`, and a 16 GiB soft memory limit. All 30 decoded
statistics and read-length tables matched exactly.

| Measure | Prior `dev2` median | Read-ID rewrite median | Change |
| --- | ---: | ---: | ---: |
| Wall time | 30.941 s | 28.595 s | 7.6% lower |
| CPU time | 35.039 s | 32.369 s | 7.6% lower |
| Peak RSS | 3.325 GiB | 2.630 GiB | 20.9% lower |

The previously failing KapK12135 family-rank case used a 148.3 GB
coordinate-sorted BAM with 4,318,086,126 alignments and 42,538,345 distinct
query names. The rewrite completed it on Dandy-03 in 11,508 seconds
(3 h 12 min), peaking at 67.34 GiB RSS and 455 sampled memory mappings.
It produced 2,996 taxon rows and 102,504 read-length rows. No resource guard
triggered. Rank finalization took 113 seconds; the scan dominated runtime.

That full run used 16 threads, a 300 GiB soft memory threshold, and an input
copy on local NVMe. Its RSS stayed below the threshold, so it did not test
full-file disk spilling. The earlier Unicorn 2.5.0 run was stopped by an
external guard after about 37.6 hours, but it used different settings and
network scratch; this is not a controlled speed comparison. Files above 1 TB
and a full three-rank KapK run remain untested. The unusually large BAM header
also merits care with other readers.
