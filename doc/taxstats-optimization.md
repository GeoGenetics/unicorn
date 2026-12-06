# Taxstats optimization — 22 October 2026

Three alternating previous/optimized runs on the same Mac, four requested threads. The baseline is the locally corrected taxstats version immediately before this optimization, not upstream dev2. Measurements include taxonomy loading, BAM header loading, computation and TSV output. They exclude the earlier accession-map preparation and BAM filtering/sorting. No cache eviction was performed; these are repeated warm-cache measurements, not independent machine replicates. CPU time is user + system process time from os.wait4; memory is process peak resident set size, in decimal GB.

Input: ANI 93–100 ALLTOP coordinate-sorted Lib_LV7008960905_collapsed BAM; 8,189,896 alignments and 1,806,272 reference dictionary entries. Settings: genus, k=17, minreads=10. Mapping: the previously validated BAM-specific subset of 1,806,017 accessions, including the seven genus-consensus mappings. Full 311.6-million-row Phylo Norway map ingestion is not included.

| Measure | Previous mean (range) | Optimized mean (range) | Reduction |
|---|---:|---:|---:|
| Runtime (s) | 25.474 (25.281–25.757) | 13.783 (13.516–13.927) | 45.9% |
| CPU time (s) | 27.143 (26.926–27.406) | 15.423 (15.160–15.557) | 43.2% |
| Peak RSS (GB) | 2.575 (2.512–2.620) | 1.732 (1.728–1.736) | 32.7% |

## Figure caption

Figure 1. End-to-end taxstats runtime (A), CPU consumption (B) and peak resident memory (C) before and after optimization. Points show each of three runs; thin grey lines connect alternating benchmark pairs, and black horizontal marks show arithmetic means. Axes begin at zero. Source values are in measurements.csv; scripts and JSON logs accompany the figure.

## Changes

- Replaced a 288-byte per-reference refstats value with a 32-byte taxstats coverage value (hash-table and event-array overhead are additional).
- Removed spatial histogram, entropy, Gini and truncated-depth calculations whose results taxstats does not emit. The existing coverage event sweep and aggregation order are preserved.
- Cached taxonomy lookup for consecutive alignments on the same reference; this uses constant memory and also works on unsorted input.
- Updated taxon values in place instead of copying 1,288 bytes into and out of the hash map per alignment.
- Reused the validated rolling canonical k-mer encoder and added a four-sequence exact DUST cache. Original k-mer boundaries and invalid/short-sequence behavior are preserved.
- Freed rejected taxa’s coverage arrays and k-mer maps, and cleared finalized vectors so cleanup handles both completed and incomplete state.

## Result validation

All six final full-BAM TSVs are byte-identical, including row order, all 28 columns and all 4,232 rows. SHA-256: 34d8a0963387fe32edca6782f34422b008e4b446d7b954aefc8e1f5ae4b13d47. Counts remain 8,150,528 output alignments and 242,235 distinct output QNAMEs; 547 alignments lack usable taxonomy. The existing 20 non-genus fallback rows remain unchanged.

An independent coverage regression uses overlapping/gapped alignments across short and long references, two taxa, unsorted/coordinate/XR input and one/four threads. It checks covered bases, mean coverage, mean depth on covered bases and its standard deviation against a basewise oracle. All 27 release tests and all 27 AddressSanitizer/UndefinedBehaviorSanitizer tests passed (leak detection disabled). All 45 small-file differential comparisons were byte-identical across unsorted/coordinate/XR inputs, k=1/17/32, read lengths 1–300, ambiguous bases and filters. The installed binary matches the benchmarked SHA-256 and passed the coverage smoke test. Details are recorded in validation-status.json and the associated logs.

## Scale and remaining work

This is a measured improvement, not a demonstration on a 1 TB BAM. The ordinary taxstats path still retains alignment ANI values and coverage events until finalization, plus exact read and k-mer sets. Memory therefore still grows with input complexity and alignment count. XR-sorted input can buffer an entire taxon. The next substantial scalability step is bounded reference/taxon partitioning with exact spill/merge algorithms; merely adding worker threads would multiply live state and can increase memory.

Taxonomy loading alone takes approximately 5.4 seconds here and is serial; main alignment aggregation remains serial with threaded BAM decompression. The changes preserve arithmetic order rather than introducing parallel reductions that could perturb rounded results. Existing 32-bit read-length bins/median-length parameters and hash-table capacity limits also need attention before claiming unrestricted scale.

An existing CLI inconsistency was observed: --minmani accepts 0–1 while taxstats compares it to mean ANI on a 0–100 scale. This optimization preserves that behavior; it should be corrected separately with an explicit interface decision. Legacy 255-base k-mer-window behavior is also preserved.

## Exact multi-rank update — 23 November 2026

`--ranks family,genus,species` now loads taxonomy and scans the BAM once,
while maintaining separate exact read-name sets and statistics for each rank.
On coordinate-sorted input it finalizes each reference as its TID ends and
shares that reference's coverage and spatial calculation across the ranks.
The single-rank coordinate path also uses this streamed engine. Taxstats no
longer calculates TAD80, which it does not report.

Three alternating warm-cache measurements on the same Mac used the
213,470,007-byte filtered coordinate BAM (8,189,896 alignments, 1,806,272
header references), the validated BAM-specific accession map, `-k 17`,
`--minreads 10` and four requested threads. Median wall time for three
separate ranks was 76.927 s versus 36.922 s for one multi-rank run; CPU time
was 82.084 versus 38.758 s. Peak RSS was 2.945 GB for the largest separate
process versus 3.789 GB for the combined process. All 18 decompressed output
pairs (three ranks, statistics and read-length companions, three repetitions)
were byte-identical. A new regression checks coordinate and XR-sorted input,
rank-specific read filtering, spill behavior and mislabeled coordinate order.
These observations do not establish performance or a hard RAM bound on a
terabyte-scale BAM; `--memory-limit` remains a soft spill trigger.

## Large BAM CPU scaling and median selection — 24 November 2026

We tested a completed validation sample, KapK12139, on Dandy-07. Its original
queryname BAM is 68,648,217,842 bytes. `alnfilt --mode ALLTOP --minani 93
--maxani 100` retained 542,356,556 of 4,191,264,109 alignments; the
coordinate-sorted filtered BAM is 20.86 GB. The reference header has
31,153,551 entries. All taxstats runs used the same accession map and NCBI
taxonomy, `--ranks family,genus,species -k 17 --minreads 10
--memory-limit 128G`, and low process priority. Input filtering and sorting
are excluded from the times below.

| Build and CPU affinity | Wall time | CPU time | Peak RSS |
|---|---:|---:|---:|
| Previous one-pass build, 4 CPUs | 78.16 min | 80.53 min | 52.38 GB |
| Previous one-pass build, 64 CPUs | 90.05 min | 92.20 min | 52.34 GB |
| Parallel rank finalization, 4 CPUs | 79.47 min | 108.28 min | 51.02 GB |
| Parallel rank finalization + ANI median selection, 4 CPUs | 70.23 min | 100.80 min | 51.08 GB |

The old build used about one active core with either 4 or 64 CPU affinity;
64 CPUs were 15.2% slower in this one-run comparison. Its alignment scan
and rank-finalization loop were serial. The updated build can finalize
separate ranks concurrently, capped by the requested threads and rank count,
but its BAM scan remains serial. On this large sample, rank concurrency alone
did not improve whole-run wall time; the slowest rank dominated. CPU affinity
does not reserve cores, and Dandy-07 was shared, so cross-day comparisons
cannot give a precise code speedup.

![CPU affinity pilot](taxstats_cpu_scaling.png)

*Figure 1.* One run per setting with the previous one-pass build on the same
filtered sample. Panels show wall time (A), mean active CPU cores (B), and
peak resident memory (C). No uncertainty intervals are shown because there
was no replication; host load was not controlled.

The median-selection build replaces a full sort of each taxon's ANI
observations with in-place median selection. A depth limit falls back to
the previous sort for adverse partitions; nonfinite values and negative zero
also use the previous path. On the **same byte-identical coordinate BAM**,
the rank-parallel build with full ANI sorting spent 25.26 minutes scanning
and 53.21 minutes
finalizing; the selection build spent 31.35 and 37.80 minutes. Its finalization
was 29.0% shorter, whole-run wall time 11.6% shorter, CPU time 6.9% lower,
and peak RSS effectively unchanged. The selection run's scan was slower
under different shared-host conditions; host load was not measured. Three
paired runs on a 204 MB Mac BAM showed only a 1.0% median whole-run gain.

![ANI median selection comparison](taxstats_median_selection.png)

*Figure 2.* Two four-CPU runs of the same coordinate BAM and taxonomy,
partitioned into measured scan, rank-finalization, and other time. The only
code difference is ANI median selection. The host was shared and each build
ran once, so the bars show observed times without uncertainty intervals.

All six decoded BGZF outputs—main and read-length tables for family, genus
and species—had identical SHA-256 hashes and line counts across the four
large runs and the previously published separate-rank outputs. The full
41-test suite passed for both experimental builds on Dandy-07. The older
three-separate-rank validation timing used another executable and host, so
it is context rather than a controlled speed baseline.

Four CPUs per three-rank job is a reasonable starting allocation. Running
independent samples concurrently can use a larger server more effectively,
but this sample peaked around 51 GB RSS per job, and shared storage may
limit concurrency. `--memory-limit` triggers eligible allocations to use
scratch; it is not a hard resident-memory cap. These tests do not certify
performance or memory use for a 1 TB BAM. Further work should profile the
remaining long rank and exact read-name unions before adding more workers.

The timed server binaries predate the current local safeguard that checks RSS
immediately before choosing the rank-worker count.

## Non-coordinate multi-rank input — 2 December 2026

A reported `--ranks family,genus,species` job spent days in read-name union
after scanning a 14.7 GB BAM. A read-only check of the named input found
`@HD SO:unknown`, despite `XRsorted` in its filename. The prior multi-rank
implementation streamed and released reference coverage only for BAMs whose
header declared `SO:coordinate`. With unknown or XR order it retained
coverage and spatial observations separately for every rank until the scan
ended. Its finalizer then merged each taxon's exact read names into both
all-read and passing-read unions. These are hash sets with full-string
equality, not linear name lists; disk-backed random probes can nevertheless
be very slow. When the soft memory threshold was reached, rank finalization
selected one worker, which is consistent with the reported single active
core. The process measurements and stack samples were supplied by the user;
we independently checked the source path and BAM header.

Multi-rank taxstats now requires a coordinate-sorted header by default and
rejects other orders before scanning alignments. `--allow-unsorted-ranks`
retains the previous behavior for deliberate small-file use and prints a
resource warning. `--verbose` reports periodic scan and read-name merge
progress, as well as rank starts/completions. This guard prevents the slow
path being selected accidentally; it does not make non-coordinate processing
bounded-memory. Coordinate-sorted one-pass multi-rank output and separate
single-rank output have byte-identical decoded statistics and read-length
tables in the regression fixture and prior real-BAM comparisons.

## Explicit memory limit and one-pass name union — 2 December 2026

An explicit `--memory-limit` previously did not prevent individual buffers
of at least 64 MiB from being mapped to scratch while RSS was well below the
requested limit. Managed arrays and read-name arenas now use RAM until
measured or projected RSS pressure; the default behavior without a limit
is unchanged. This reduces unnecessary scratch writes but does not impose
a hard memory ceiling.

Run-wide exact read totals previously merged each taxon's names into separate
all-read and passing-read sets. A single exact map now records whether each
name appeared in any passing taxon. The same read can still appear in several
taxon rows, and its run-wide passed count remains one if any of those taxa
passes filtering. Per-taxon statistics and the single-rank XR route retain
their existing logic.

On a deterministic 5,569,964-alignment coordinate subset of
`LV7008891585`, one Dandy-07 run per build with four threads and
`--memory-limit 196608M` took 4:17.24 (allocator-only) and 2:55.35
(allocator plus one-pass union). Rank finalization fell from 207.99 to
124.63 seconds; the three-rank scan took 38.92 and 39.88 seconds.
All six decoded BGZF statistics and read-length outputs matched exactly.
Peak RSS was about 9.8 GiB for both. The host was shared and each build
ran once, so these observed times are a pilot, not a general speedup claim.
The full 14.7 GB BAM has not completed with the new build; neither this
sample nor the earlier larger validation sample certifies 1 TB operation.

## Cached hashes for the run-wide read union — 2 December 2026

The exact run-wide name map now caches each name's 32-bit hash. A probe
compares full names only when the hashes match, and it still compares full
names for hash collisions. This changes neither the per-taxon read sets nor
the filtering rule.

On the same 5,569,964-alignment coordinate subset, one further Dandy-07 run
with the cached-hash build took 1:22.41 total wall time, compared with
2:55.35 for the one-union build. Rank finalization fell from 124.625 to
25.393 seconds; user plus system CPU fell from 194.00 to 95.86 seconds.
Peak RSS remained about 9.8 GiB. All six decoded statistics and read-length
outputs matched byte-for-byte, as did the printed run-wide counts. The
shared-host, one-run comparison is an observed pilot, not a general speedup
estimate.

Both builds also scanned a 27,855,731-alignment coordinate subset. Their
family unions remained slow on a single taxon read set containing 3.3 million
names, so those two bounded runs were stopped before completion. The
cached-hash build improved the small pilot but does not yet resolve the
large-family bottleneck or establish completion on the full BAM. Further
work needs an exact bounded-memory merge and then limits on per-taxon state;
`--memory-limit` remains a soft RSS threshold.

## Independent hash for the run-wide union — 2 December 2026

The per-taxon read sets are visited in their hash-bucket order. The earlier
run-wide map used the same hash and bucket mapping. Early names from a large
taxon set therefore entered a narrow range of destination buckets, creating
long linear-probing clusters even when the names' hashes were broadly
distributed. Caching hashes reduced string comparisons but did not remove
this insertion-order effect. The run-wide map now applies an additional
32-bit mixing step to its hash. It still compares complete read names when
hashes match, so collisions cannot merge distinct reads.

On the same 5,569,964-alignment server subset, the mixed-hash build took
49.03 seconds total wall time versus 82.41 seconds for cached hashes alone;
rank finalization took 2.263 versus 25.393 seconds. All six decoded BGZF
tables and printed read totals matched exactly. These were one run per build
on a shared host.

On a 27,855,731-alignment coordinate subset, the mixed-hash build completed
all three ranks in 4:25.49 wall time, with 13.972 seconds of concurrent rank
finalization. Family, genus and species finalization took 5.0, 10.4 and
14.0 seconds individually. The earlier two builds were stopped during family
finalization, so their censored elapsed times are not comparable total
runtimes. Peak RSS of the completed run was about 46.6 GiB. This larger test
clears the observed family-merge stall but does not validate the full 14.7 GB
BAM, the private production accession map, or operation above 1 TB. Per-taxon
read sets and metrics still grow with data, and `--memory-limit` is not a hard
RSS cap.

## XR single-rank union and sparse refstats — 6 December 2026

The coordinate-sorted single-rank path already uses the independently mixed
run-wide read union described above. The separate XR-tag grouped path still
merged each taxon's read names into two global sets with the source hash.
It now uses one exact mixed-hash union with a passing flag. Refstats also
skips ANI, coverage and spatial finalization for references below
`--minreads`, while retaining their read sets for totals and BAM filtering.

Five alternating Mac benchmark pairs used the usual 213.47 MB filtered BAM
(8,189,896 alignments), four threads and `--minreads 3`. The XR route used a
species-tagged, XR-sorted derivative of those reads with explicit
`SO:unsorted` / `SS:unsorted:XR:` header metadata. Median XR taxstats wall
time fell from 24.827 to 19.407 seconds (21.8%); median refstats wall time
fell from 9.868 to 8.103 seconds (17.9%). CPU time fell by 13.6% and 21.3%,
respectively. Refstats peak RSS was slightly higher (0.730 versus 0.752 GiB),
and XR taxstats peak RSS was effectively unchanged (1.644 versus 1.639 GiB).
All 21 decoded output comparisons matched byte-for-byte, and 43 repository
tests passed, including new overlap/collision and output-BAM regressions.

These are warm-cache observations on one Mac and do not predict the runtime
of a large validation BAM. The XR change does not affect a coordinate-sorted
single-rank run; that path had already been optimized. A previously launched
server process cannot use a newly built executable until restarted.
