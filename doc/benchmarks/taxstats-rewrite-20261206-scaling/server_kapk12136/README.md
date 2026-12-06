# KapK12136 server subset: taxstats rewrite validation

Two matched 10-thread comparisons ran on dandy-06, 6 December 2026. A
template-sampled, coordinate-sorted validation BAM contained 9,794,132
alignments but only 94,761 distinct read names (about 103 alignments per
read). It retains the source's 80,818,746-entry reference dictionary. Samtools
reported that the uncompressed header exceeds the BAM portability limit; the
subset passed `quickcheck` and a full alignment count. The exact extraction
command, SHA-256, and provenance are in [subset_manifest.json](subset_manifest.json).

The compared binaries were built from `dev2` at `8b57a23` and `dev2_rewrite`
at `240cfc8` with identical GCC 13.3, htslib, Genesis, and klib inputs. Both
test suites passed (43 and 46 tests). See [build_manifest.json](build_manifest.json).
Each taxstats run used `--ranks family,genus,species`, `-k 17`, `--minreads 3`,
10 threads, and a 128 GiB soft memory threshold. No run spilled to disk.

| Pair/order | Build | Wall (s) | CPU (s) | Peak RSS (GiB) | Taxonomy load (s) | Header load (s) | Scan (s) | Finalize (s) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Cold, dev2 first | dev2 | 212.99 | 192.44 | 24.58 | 79.59 | 85.58 | 31.98 | 2.41 |
| Cold, dev2 first | Rewrite | 177.46 | 213.20 | 24.00 | 16.48 | 107.95 | 33.08 | 2.33 |
| Warm, rewrite first | Rewrite | 201.97 | 238.91 | 23.99 | 16.31 | 128.26 | 35.57 | 2.33 |
| Warm, rewrite first | dev2 | 248.66 | 293.12 | 24.59 | 19.35 | 161.21 | 47.53 | 2.51 |

All six decoded family/genus/species statistics and read-length outputs matched
exactly in each pair (12/12 file comparisons), and the decoded files were
identical across orders. The rewrite used about 0.6 GiB less peak RSS in both
pairs. Taxonomy and header load times varied sharply across runs, especially
the 80.8-million-reference header (86–161 s). Scan times also varied on the
shared node. These two pairs establish output equivalence on this sample, but
do not give a stable speed ranking. The low distinct-read count also makes it
a weak stress test of a large QNAME union. Larger-file memory behavior and
64-thread performance remain unverified.

[Cold-order evidence](cold_baseline_first/) and
[reverse-order evidence](warm_rewrite_first/) include setup, binary hashes,
resource monitors, per-run timings and logs, and decoded-output digests. The
[archive checksum list](archive_sha256.tsv) verifies the copied files. Raw
output tables and the sampled BAM were not copied to the Mac.
