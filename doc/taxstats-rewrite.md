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

## Remaining work before production use

The main BAM scan remains serial. The measured wall-time reduction on this
file is modest; it does not establish a large-file speedup. The global QNAME
table and each per-taxon ID set retain the underlying hash table's limit of
about 1.61 billion distinct entries. `--memory-limit` remains a soft spill
trigger; random access to a spilled table may be slow. This stage therefore
does not establish performance or memory bounds for a 1 TB BAM.
The upstream klib hash-table resize code also has an allocation-failure path
that needs an upstream fix before claiming robust operation near memory limits.

The next architectural test should partition exact read identities into
bounded groups on scratch storage and process those groups independently.
Its read and k-mer contributions must preserve first-observation order within
each taxon. A representative large validation BAM should then be benchmarked
against `dev2` for full decoded output equality, wall time, CPU, peak RSS and
scratch writes before considering a merge.
