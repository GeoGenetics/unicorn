# Experimental taxstats rewrite

`dev2_rewrite` isolates changes to the taxstats data model from the production
`dev2` branch. This is the first tested stage, not a complete large-file
replacement. The command-line interface and output columns are unchanged.

## Design in this stage

- The coordinate and multi-rank route interns each complete QNAME once and
  assigns a sequential 64-bit ID. Full-string equality resolves hash
  collisions. Each taxon keeps exact numeric IDs instead of another copy of
  each name. The first alignment of an ID within a taxon still determines
  read length and k-mer observations for that taxon.
- After the scan, a two-bit-per-ID array counts distinct run-wide reads and
  marks reads present in any taxon passing `--minreads` and `--minmani`.
  The QNAME dictionary is released before rank finalization.
- Duplicity requires only the number of distinct k-mers divided by the total
  number of k-mer observations. The coordinate route now uses a k-mer set and
  an integer total instead of storing a count with every k-mer.
- The current reference's taxon objects are cached during its alignment run.
  Caches reset at each reference boundary.
- Reads shorter than `-k` contribute no k-mers; they still contribute to
  read counts and read-length statistics. All taxstats routes now return zero
  duplicity when there are no k-mer observations.

Refstats is not rewritten in this stage. Its coordinate path already uses
multiple cores efficiently on the test BAM; the QNAME interner would add a
serial global structure to a per-reference computation. Any refstats changes
will be measured separately.

## Matched Mac test

Five alternating pairs compared the installed `dev2` build at `8b57a23`
with this experimental implementation. Input was the usual 213.47 MB
coordinate-sorted filtered BAM (8,189,896 alignments). Both builds used the
same BAM-specific accession map (1,806,017 entries), NCBI taxonomy,
`--ranks family,genus,species`, `-k 17`, `--minreads 3`, four threads and a
16 GiB soft memory limit. Times include taxonomy loading, BAM header loading,
computation and compressed table output. The Mac cache was warm; these are
paired observations on one machine, not independent samples.

| Measure | Current dev2 median (range) | Rewrite median (range) | Change |
|---|---:|---:|---:|
| Wall time | 30.941 s (30.505–31.263) | 28.595 s (27.958–29.484) | 7.6% lower |
| CPU time, user + system | 35.039 s (34.604–35.381) | 32.369 s (31.711–33.359) | 7.6% lower |
| Peak RSS | 3.325 GiB (3.211–3.376) | 2.630 GiB (2.616–2.698) | 20.9% lower |
| Alignment scan | 21.626 s (21.243–21.752) | 19.610 s (19.167–19.920) | 9.3% lower |
| Rank finalization | 1.172 s (1.160–1.182) | 0.932 s (0.931–0.943) | 20.5% lower |

![Paired taxstats performance](taxstats-rewrite-performance.png)

*Figure 1.* Whole-command wall time (A), user-plus-system CPU time (B), and
peak resident memory (C) for five paired Mac runs. Bars are medians;
whiskers span the observed minimum and maximum. Both builds processed the
same coordinate BAM and produced the same decoded tables. Source values are
in [paired results](benchmarks/taxstats-rewrite-20261206-pairs.json).

All 30 decoded statistics and read-length table comparisons matched exactly
across the five pairs; the [digest manifest](benchmarks/taxstats-rewrite-20261206-decoded.tsv)
records each comparison. One additional run after the short-read fix also
matched all six decoded tables. The final build against the unmodified klib
submodule passed 46 repository tests, including exact QNAME collisions,
read names shared across taxa and ranks, first-observation read lengths,
low-memory spilling, and reads shorter than `-k`.

## Mac scaling and forced spill

Three matched pairs at each input size compared the same builds with four
threads, family/genus/species, `--minreads 3`, `-k 17`, and a 50 GiB soft
threshold. The 2× and 4× coordinate BAMs copy every alignment of the usual
8,189,896-alignment input with a distinct read name for each copy. They
preserve the source's reference and taxon pattern. All 54 decoded output
comparisons matched.

| Alignments | dev2 wall (s) | Rewrite wall (s) | Paired wall change | dev2 CPU (s) | Rewrite CPU (s) | dev2 RSS (GiB) | Rewrite RSS (GiB) |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 8,189,896 | 30.14 | 27.85 | −7.7% | 34.20 | 31.60 | 3.35 | 2.68 |
| 16,379,792 | 37.54 | 33.49 | −10.8% | 42.56 | 38.07 | 3.63 | 2.89 |
| 32,759,584 | 51.68 | 43.45 | −15.9% | 58.46 | 49.40 | 4.08 | 3.13 |

![Mac taxstats scaling](taxstats-rewrite-scaling.png)

*Figure 2.* Median whole-command wall time (A), CPU time (B), and peak RSS
(C) across three matched pairs. Whiskers show the observed minimum and
maximum. The synthetic inputs add distinct QNAMEs while repeating the same
reference and alignment pattern; these results do not extrapolate to a
terabyte BAM. [Exact measurements and run evidence](benchmarks/taxstats-rewrite-20261206-scaling/)
are retained.

At 4×, median scan time fell from 41.62 to 34.35 seconds; median rank
finalization fell from 1.84 to 1.03 seconds. Thus the scan, not finalization,
dominates this Mac case.

At a 2 GiB soft threshold, both builds logged memory-pressure spill on every
run. Three matched pairs at 1× and 4× produced 36 identical decoded outputs.
Median wall time was 39.84 versus 30.49 seconds at 1× (23.3% lower), and
63.98 versus 46.51 seconds at 4× (27.5% lower). Peak RSS was 3.02 versus
2.68 GiB at 1×, and 3.58 versus 2.78 GiB at 4×. The threshold is not a hard
RSS cap. Private unlinked scratch consumption was not measurable by the
directory-size monitor. [Exact CPU and memory measurements](benchmarks/taxstats-rewrite-20261206-scaling/mac_2g_summary.tsv)
are retained.

![Mac taxstats forced spill](taxstats-rewrite-spill.png)

*Figure 3.* Median wall time (A), CPU time (B), and peak RSS (C) under a
2 GiB soft threshold. Whiskers span the minimum and maximum of three matched
pairs per size.

A complementary stress case assigned a distinct QNAME to each of 8,189,896
alignments. Three matched pairs again produced identical decoded outputs
(18 of 18 comparisons). Median wall time was 44.50 versus 38.43 seconds
(14.7% lower), CPU time 51.53 versus 42.20 seconds (18.8% lower), and peak
RSS 4.82 versus 3.49 GiB (27.0% lower). This artificial pattern stresses
the exact read-name index; it is not representative of the highly
multimapped validation BAM. [Method, full table, and evidence](benchmarks/taxstats-rewrite-20261206-scaling/mac_high_unique/README.md)
are retained.

![High-unique-QNAME taxstats performance](taxstats-rewrite-high-unique.png)

*Figure 4.* Median wall time (A), CPU time (B), and peak RSS (C) across three
matched pairs on the distinct-QNAME stress BAM. Whiskers span the observed
minimum and maximum.

## Server validation subset

A template-sampled coordinate subset of KapK12136 contained 9,794,132
alignments but only 94,761 distinct read names, and retained an
80,818,746-entry reference dictionary. Samtools quickcheck, full alignment
count, and subset SHA-256 passed; Samtools warned that the inherited
uncompressed BAM header exceeds its portability limit. Matched Linux builds
from `dev2` and `dev2_rewrite` passed 43 and 46 tests, respectively.

Two opposite-order ten-thread comparisons at a 128 GiB soft threshold had
identical decoded outputs (12 of 12 files). No run spilled. Peak RSS was
24.58–24.59 GiB for dev2 and 23.99–24.00 GiB for the rewrite. The setup
cost was large and unstable: header loading ranged from 85.58 to 161.21
seconds, and scan time also drifted on the shared node. Thus these runs
support exact output and about 0.6 GiB less peak RSS, but **do not establish
a reliable server speedup**. The [full per-run wall, CPU, phase, and memory
table](benchmarks/taxstats-rewrite-20261206-scaling/server_kapk12136/README.md)
and checksummed evidence are retained.

## Remaining work before production use

The main BAM scan remains serial. The measured wall-time reduction on this
file is modest; synthetic scaling does not establish genuine large-file behavior. The global QNAME
table and each per-taxon ID set retain the underlying hash table's limit of
about 1.61 billion distinct entries. `--memory-limit` remains a soft spill
trigger; random access to a spilled table may be slow. This stage therefore
does not establish performance or memory bounds for a 1 TB BAM.
The upstream klib hash-table resize code also has an allocation-failure path
that needs an upstream fix before claiming robust operation near memory limits.

The next architectural test should partition exact read identities into
bounded groups on scratch storage and process those groups independently.
It must preserve first-observation order within each taxon. ANI arrays,
per-reference coverage events and spatial positions, and per-taxon k-mer
sets also need bounded algorithms before claiming terabyte-scale support.
The validation subset above establishes exact output on one real BAM pattern;
its shared-node timing is inconclusive, and 1 TB behavior remains untested.
Benchmark the external engine on a representative large BAM for decoded
output equality, wall time, CPU, peak RSS, and scratch writes before
considering a merge.
The [next-stage design](taxstats-rewrite-next-stage.md) records the exact
external-sharding and bounded-state requirements and validation gates.
