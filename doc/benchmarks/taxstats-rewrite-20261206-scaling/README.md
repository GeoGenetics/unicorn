# Mac taxstats scaling evidence (6 December 2026)

The source was the coordinate-sorted, ANI 93–100, ALLTOP derivative of
`Lib_LV7008960905_collapsed.bam`, with 8,189,896 alignments and source
SHA-256 `9b3b34ee281951326e2e73203ef5ddf2e197dad6355079cb776b8f7bf9c74f28`.
`generate_scaling_bam.py` made 2× and 4× copies with distinct suffixes for
each original query name. The fixture manifests record counts, hashes,
coordinate-order checks, and sampled field checks. Generated BAMs were
deleted after validation.

`benchmark_scaling.py` ran three matched pairs per input and condition.
Within each pair it compared the decoded SHA-256 and row count of all six
family/genus/species statistics and read-length outputs. `mac_50g_evidence/`
contains nine pairs and 54 matches; `mac_2g_evidence/` contains six pairs and
36 matches. Each evidence subdirectory has setup, paired measurements, the
decoded digest manifest, and short per-run result/log files. No raw output
table is retained. The 2 GiB runs all logged memory-pressure spill.

The two `mac_*_summary.tsv` tables contain medians, observed ranges, and
paired changes for wall time, CPU time, and peak RSS. `plot_scaling.py`
generates the figures in the parent `doc/` directory. The baseline executable
was the installed `dev2` build, SHA-256
`ea545c331b70bef5088f333f32ab6ba0348278f5c51b97dca6650ed1253878e6`;
the rewrite executable was SHA-256
`c14b1bcd915725c79e3b93404ecbda563491565f99bec537eb12be08b96675cf`.

[`mac_high_unique/`](mac_high_unique/README.md) is a separate three-pair
stress case with one distinct QNAME per alignment (8,189,896 names).
`generate_high_unique_bam.py` regenerates its scratch BAM. Its 18 decoded
output comparisons matched exactly; it has a separate table, figure, and
evidence because its read-name pattern differs from the scaling copies.

[`server_kapk12136/`](server_kapk12136/README.md) contains a separate
real-validation subset comparison on Dandy: 9,794,132 alignments, 94,761
distinct QNAMEs, and an 80.8-million-reference header. All 12 decoded
outputs matched across two opposite run orders. Peak RSS was about 0.6 GiB
lower for the rewrite; shared-node timing drift prevents a reliable speed
ranking. The server archive includes build and subset manifests, run logs,
resource monitors, and checksums, but no raw BAM or output tables.

These copied alignments retain one source's taxon/reference pattern. They
are a controlled scale experiment, not evidence that a 1 TB BAM will fit or
finish. `--memory-limit` is a soft trigger; the 2 GiB runs exceeded it in
peak RSS. Scratch files are private and unlinked, so the benchmark's visible
directory-size monitor does not quantify total scratch writes.
