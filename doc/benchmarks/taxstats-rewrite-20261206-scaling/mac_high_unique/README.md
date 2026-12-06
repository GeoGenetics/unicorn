# High-unique-QNAME taxstats pilot, 6 December 2026

This complementary Mac stress case used the same 8,189,896-alignment
coordinate BAM as the scaling experiment, but
[`generate_high_unique_bam.py`](../generate_high_unique_bam.py) replaced each
alignment's QNAME with its distinct fixed-width ordinal. All other fields
were preserved by construction; 1,000 records were compared field by field.
The full generated BAM was checked for 8,189,896 distinct ordinal names,
coordinate order, identical header, and Samtools quickcheck. The
[first fixture manifest](fixture_manifest.json) and
[repeat manifest](repeat_fixture_manifest.json) record source/output SHA-256,
counts, sizes, and timings. Regeneration produced the identical BAM SHA-256.

Three matched pairs used the installed `dev2` and current `dev2_rewrite`
executables, family/genus/species, `--minreads 3`, `-k 17`, four threads, and
a 50 GiB soft memory threshold. The first pair ran dev2 then rewrite;
the two repeat pairs ran dev2 then rewrite and rewrite then dev2. All 18
decoded statistics/read-length output comparisons matched by SHA-256 and
row count. No run logged memory-pressure spill. The first pair's
[setup](setup.json), [measurements](pairs.json), and
[decoded digest manifest](decoded_manifest.tsv), plus [repeat evidence](repeat/),
[combined summary](summary.tsv), and short per-run logs are archived here.
The executable hashes and settings matched across
the regeneration; file modification times changed, but BAM content did not.

| Measure | dev2 median (range) | Rewrite median (range) | Median paired change |
|---|---:|---:|---:|
| Wall time | 44.50 s (44.28–45.23) | 38.43 s (37.79–38.90) | −14.7% |
| CPU time, user + system | 51.53 s (51.13–52.09) | 42.20 s (41.54–42.66) | −18.8% |
| Peak RSS | 4.82 GiB (4.78–4.84) | 3.49 GiB (3.49–3.55) | −27.0% |
| Alignment scan | 33.88 s (33.77–34.58) | 29.64 s (29.01–29.88) | −14.3% |
| Rank finalization | 2.70 s (2.69–2.75) | 1.00 s (1.00–1.01) | −62.8% |

![High-unique-QNAME performance](performance.png)

*Figure.* Median whole-command wall time (A), user-plus-system CPU time (B),
and peak resident memory (C) for three matched Mac pairs. Bars show medians;
whiskers span the observed minimum and maximum. The input has one distinct
QNAME per alignment (8,189,896 total). The [PDF figure](performance.pdf) and
[plot script](plot_high_unique.py) are retained.

This artificial pattern tests a larger exact read-identity union than the
ordinary Mac BAM, but it does not predict a 1 TB workload or independent
datasets. The generated BAM and raw statistics outputs were deleted after
archive verification.
