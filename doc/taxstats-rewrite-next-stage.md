# Next taxstats rewrite stage

The current `dev2_rewrite` branch is an exact in-memory optimization, not a
bounded-memory engine. Its Mac scan remains serial; finalization on the usual
BAM takes about one second. A 64-thread setting alone cannot resolve the
large-file bottleneck. The 2 GiB forced-spill experiment showed that output
remains identical, but peak RSS exceeded the threshold in both versions.
The KapK12136 validation subset inherits about 80.8 million reference-header
entries. Loading that header raised resident memory above 20 GiB
before the alignment scan; a future external engine must budget for this
fixed header/taxonomy cost as well as read and coverage state.

## Proposed implementation

1. Keep the existing fast path for inputs that fit comfortably in memory.
   Build a separate, optional external mode so its additional disk I/O does
   not slow small BAMs.
2. Read the BAM once. Assign every alignment a 64-bit input ordinal. Emit
   compact records to deterministic scratch shards using a hash of the full
   QNAME only for routing. Keep the full name for exact equality. Include
   rank taxids and the observations needed for first-read statistics.
3. Sort and reduce independent shards with fixed memory and a bounded worker
   pool. Deduplicate each `(QNAME, rank, taxid)` exactly. Preserve the earliest
   input ordinal of each read/taxon combination. Reassemble first-read
   observations in ordinal order before floating-point updates, so the
   existing output remains reproducible. Determine passing taxa, then count
   each QNAME once in the appropriate run-wide rank unions.
4. Bound the other growing state before claiming terabyte support: ANI
   observations and median selection; per-reference coverage events and
   spatial positions; per-taxon k-mer sets; and reference-summary arrays.
   Coordinate order may permit a coverage sweep, but an extreme single
   reference still needs a spill fallback. An ANI value-count map alone is
   not a complete replacement because non-finite ANI can make the current
   median depend on observation order.
5. Set explicit budgets for concurrent shards, memory, scratch space, and
   file descriptors. Report phase progress and actual scratch writes. Do not
   equate `--memory-limit` with an RSS cap.

## Required validation gates

Compare all six decoded multi-rank outputs against current `dev2` and the
in-memory rewrite on: small fixtures with QNAME collisions and shared reads
across taxa; odd/even medians and non-finite ANI; forced spill; the usual Mac
BAM; and the representative validation subset. Include one, four, ten, and
eventually 64 requested threads under a suitable server allocation. Measure
wall time, user plus system CPU, peak RSS, scratch bytes, and per-phase time.
Benchmark a single abundant taxon as well as many sparse taxa. Only after
exactness and a useful crossover are established should external mode become
automatic for larger inputs.

Refstats already skips metric finalization for references below `--minreads`.
Further candidates include exact ANI median selection and avoiding redundant
spatial sorting on verified coordinate input. Each change needs a separate
paired output and resource comparison before it enters the branch.
