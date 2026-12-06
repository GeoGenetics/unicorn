#define _XOPEN_SOURCE 700
#include "unicorn_internal.h"
#include "klib/kthread.h"
#include "klib/kvec.h"

#include "genesisC.h"


/* DUST depends only on the packed sequence and its length. A small exact
 * cache catches repeated mappings/orientations without retaining query history. */
typedef struct {
  uint8_t sequence[4][128];
  uint32_t lengths[4];
  int32_t scores[4];
  unsigned valid, next;
} dust_cache_t;

static int32_t cached_dust(const bam1_t *b, dust_cache_t *cache)
{
  uint32_t length = b->core.l_qseq;
  size_t bytes = ((size_t)length + 1) / 2;
  const uint8_t *sequence = bam_get_seq(b);
  if (length <= 256) {
    for (unsigned i = 0; i < cache->valid; ++i)
      if (cache->lengths[i] == length && (!bytes || !memcmp(cache->sequence[i], sequence, bytes))) return cache->scores[i];
  }
  int32_t score = (int32_t)(0.5 + dust(sequence, length, 64, NULL));
  if (length <= 256) {
    unsigned i = cache->next;
    if (bytes) memcpy(cache->sequence[i], sequence, bytes);
    cache->lengths[i] = length; cache->scores[i] = score;
    cache->next = (i + 1) % 4;
    if (cache->valid < 4) ++cache->valid;
  }
  return score;
}

#define TAX_PUSH(type, v, item, failure) do { \
  if ((v).n == (v).m) { \
    size_t next = (v).m ? (v).m * 2 : 2; \
    if (next < (v).m || next > SIZE_MAX/sizeof(type)) { failure; } \
    void *a = unicorn_mem_resize(&unicorn_spill_threshold, (v).a, next*sizeof(type)); \
    if (!a) { failure; } \
    (v).a = a; (v).m = next; \
  } \
  (v).a[(v).n++] = (item); \
} while (0)
typedef struct  pipeline {
  unicorn_t *u;
  unicorn_stat_t *stats;
  utax_t *utax;
  void *forpool;
  unicorn_readunion_t *reads;
  int failed;
} pipeline_t;

typedef kvec_t(taxstat_t *) taxstatpq_t;

typedef struct step {
  bamq_t *queue;
  uint8_t nqueue;
  taxstatpq_t *taxq;
  const unicorn_t *u;
  const unicorn_stat_t *stats;
  int failed;
} step_t;

KSORT_INIT(_tid_sfloat, float, ks_lt_generic)

static inline float _fMEDIAN(float *v, size_t n)
{
  if ( n%2 )
    return v[n/2];
  return (v[n/2 - 1] + v[n/2]) / 2.0;
}

/* Only the middle ANI observation is needed. Keep the old sort for values
 * whose ordering is ambiguous and as a bound on selection's worst case. */
static float tax_ani_median(float *v, size_t n)
{
  if (!n) return NAN;
  if (n <= 32) {
    ks_introsort(_tid_sfloat, n, v);
    return _fMEDIAN(v, n);
  }
  for (size_t i=0; i<n; ++i) {
    if (!isfinite(v[i]) || (v[i] == 0.0f && signbit(v[i]))) {
      ks_introsort(_tid_sfloat, n, v);
      return _fMEDIAN(v, n);
    }
  }

  size_t k = n/2, lo = 0, hi = n;
  unsigned depth = 0;
  for (size_t m=n; m>1; m>>=1) ++depth;
  depth *= 2;
  while (hi-lo > 32) {
    if (!depth) {
      ks_introsort(_tid_sfloat, n, v);
      return _fMEDIAN(v, n);
    }
    --depth;
    float a=v[lo], b=v[lo+(hi-lo)/2], c=v[hi-1], tmp;
    if (a>b) { tmp=a; a=b; b=tmp; }
    if (b>c) { tmp=b; b=c; c=tmp; }
    if (a>b) { tmp=a; a=b; b=tmp; }
    float pivot = b;
    size_t lt=lo, i=lo, gt=hi;
    while (i<gt) {
      if (v[i]<pivot) { tmp=v[lt]; v[lt++]=v[i]; v[i++]=tmp; }
      else if (v[i]>pivot) { tmp=v[--gt]; v[gt]=v[i]; v[i]=tmp; }
      else ++i;
    }
    if (k<lt) hi=lt;
    else if (k>=gt) lo=gt;
    else break;
  }
  if (hi-lo <= 32) {
    for (size_t i=lo+1; i<hi; ++i) {
      float item=v[i];
      size_t j=i;
      while (j>lo && item<v[j-1]) { v[j]=v[j-1]; --j; }
      v[j]=item;
    }
  }
  if (n&1) return v[k];
  float lower=v[0];
  for (size_t i=1; i<k; ++i) if (v[i]>lower) lower=v[i];
  return (lower+v[k])/2.0;
}

static FILE *length_output;
static int length_error;
int unicorn_readlength_error(void) {return length_error || (length_output && ferror(length_output));}
void unicorn_set_readlength_output(FILE *fp) { length_output = fp; length_error = 0; }
static const char *ref_metric_names[UNICORN_REF_METRICS] = {"breadth", "mean_cov", "mean_covcovered", "evenness_cov", "breadth_ratio", "entropy", "gini", "norm_entropy", "norm_gini", "ks_linear", "kuiper_linear", "kuiper_circular"};
KSORT_INIT(tax_summary_double, double, ks_lt_generic)
static double tax_quantile(const taxmetricq_t *v, double q)
{
  if (!v->n) return NAN;
  double pos = (v->n-1)*q; size_t i = (size_t)pos;
  return v->a[i] + (i+1 < v->n ? (pos-i)*(v->a[i+1]-v->a[i]) : 0);
}
static int tax_medians(taxstat_t *ts)
{
  uint32_t mode; uint64_t n;
  if (unicorn_histogram_median(ts->length_hist, &ts->readl_median, &ts->readl_mode, &n) ||
      unicorn_histogram_median(ts->nm_hist, &ts->median_nm, &mode, &n) ||
      unicorn_histogram_median(ts->dust_hist, &ts->median_dust, &mode, &n)) return -1;
  return 0;
}
/* Preserve one observation per aligned reference for unweighted summaries. */
static int tax_reference_finished(taxstat_t *ts, const _covstats_t *c,
                                  uint32_t length, const spatial_t *spatial)
{
  ts->spatial_nalns += spatial->valid;
  ts->spatial_invalid += spatial->invalid;
  ts->spatial_nrefs += spatial->valid > 0;
  double breadth = (float)(c->covbases/(double)length);
  double expected = -expm1f(-(float)c->meancov);
  float sd = sqrtf(c->varoncov);
  double values[UNICORN_REF_METRICS] = {breadth, (float)c->meancov, (float)c->meanoncov,
    c->meanoncov ? sd/(float)c->meanoncov : 0,
    expected > 0 ? (float)(breadth/expected) : 1,
    c->entropy, c->gini, c->nentropy, c->ngini, spatial->ks, spatial->kuiper, spatial->circular};
  ts->expected_covbases += length*expected;
  for (int m=0; m<UNICORN_REF_METRICS; ++m) if (m < 9 || isfinite(values[m])) TAX_PUSH(double, ts->ref_metrics[m], values[m], return -1);
  return 0;
}
static int tax_reference(taxstat_t *ts, const _covstats_t *c, uint32_t length, spatial_t *spatial)
{
  unicorn_spatial_finish(spatial);
  return tax_reference_finished(ts,c,length,spatial);
}
/* Each reference has equal weight; these are not pooled genomic metrics. */
static void tax_summaries(taxstat_t *ts)
{
  for (int m=0; m<UNICORN_REF_METRICS; ++m) {
    taxmetricq_t *v = &ts->ref_metrics[m]; double sum=0;
    for (size_t i=0;i<v->n;++i) sum+=v->a[i];
    if(v->n>1) ks_introsort(tax_summary_double, v->n, v->a);
    ts->ref_summary[m][0] = v->n ? sum/v->n : NAN;
    ts->ref_summary[m][1] = tax_quantile(v, .5);
    ts->ref_summary[m][2] = tax_quantile(v, .25);
    ts->ref_summary[m][3] = tax_quantile(v, .75);
    unicorn_mem_free(&unicorn_spill_threshold, v->a); *v = (taxmetricq_t){0};
  }
}
static void tax_header(FILE *fp)
{
  size_t n = strlen(TIDSTATSTR);
  fwrite(TIDSTATSTR, 1, n-1, fp);
  fprintf(fp,"\t29:ts_median_alnnm\t30:ts_median_dust");
  int col=31; const char *summary[4]={"mean","median","q25","q75"};
  for (int m=0;m<UNICORN_REF_METRICS;++m) for (int q=0;q<4;++q)
    fprintf(fp,"\t%d:ts_ref_%s_%s",col++,summary[q],ref_metric_names[m]);
  fprintf(fp,"\t%d:ts_spatial_nalns\t%d:ts_spatial_invalid\t%d:ts_ref_spatial_nvalid\n",col,col+1,col+2);
}
static int length_cmp(const void *a,const void *b) {uint32_t x=*(const uint32_t*)a,y=*(const uint32_t*)b;return (x>y)-(x<y);}
static void tax_lengths(const taxstat_t *ts)
{
  if (!length_output || !ts->length_hist) return;
  /* Ordering is deterministic and the number of lengths is usually small. */
  size_t n=kh_size(ts->length_hist), j=0;
  uint32_t *keys = unicorn_mem_alloc(&unicorn_spill_threshold,n*sizeof(*keys),0);
  if (!keys) { length_error=1; return; }
  khint_t k; kh_foreach(ts->length_hist,k) keys[j++]=kh_key(ts->length_hist,k);
  qsort(keys,n,sizeof(*keys),length_cmp);
  for(size_t i=0;i<n;++i) fprintf(length_output,"%u\t%u\t%"PRIu64"\n",ts->_ntid,keys[i],kh_val(ts->length_hist,int32int64map_get(ts->length_hist,keys[i])));
  unicorn_mem_free(&unicorn_spill_threshold,keys);
}
static int _taxmapstats(unicorn_stat_t *stats, const char *rank,
                        int numeric_reads, uint64_t read_id_count)
{
  char union_label[32];
  snprintf(union_label, sizeof(union_label), "%s/union", rank ? rank : "assigned");
  taxmap_t *taxmap = (taxmap_t *)stats->__map;
  uint64_t _falns  = 0, _frefs = 0;;
  unicorn_readunion_t *reads = numeric_reads ?
    unicorn_readunion_new_ids(read_id_count) :
    unicorn_readunion_new();
  if (!reads) return -1;
  int32q_t rmq;
  kv_init(rmq);
  khint_t ktax, kref;
  //Loop over taxids
  if (VERBOSE) {
    fprintf(stderr, "[unicorn::taxstats] finalizing %s: %u taxids\n",
            rank ? rank : "assigned", kh_size(taxmap));
  }
  struct timespec start, stop;
  clock_gettime(CLOCK_MONOTONIC, &start);
  time_t last_report = start.tv_sec;
  uint64_t processed_taxa = 0;
  //TODO parallelize
  kh_foreach(taxmap, ktax) {
    uint32_t taxid = kh_key(taxmap, ktax);
    taxstat_t taxstat = kh_val(taxmap, ktax);
    ++processed_taxa;
    if (VERBOSE && (processed_taxa % 256 == 0)) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      if (now.tv_sec - last_report >= 60) {
        fprintf(stderr, "[unicorn::taxstats] %s: visiting %"PRIu64"/%u taxids\n",
                rank ? rank : "assigned", processed_taxa, kh_size(taxmap));
        last_report = now.tv_sec;
      }
    }
    int rejected = (unicorn_readset_size(taxstat.readset) < stats->minnreads) ||
                   (taxstat.alnani_mean < stats->minmani);
    /* A passing taxon sets a flag on each exact run-wide read name. */
    if (unicorn_readunion_merge(reads, taxstat.readset, !rejected,
                                union_label)) {
      unicorn_readunion_free(reads);
      kv_destroy(rmq);
      return -1;
    }
    if (rejected) { //filter out
        unicorn_readset_free(taxstat.readset);
        taxrefmap_free(taxstat.refmap);
        unicorn_mem_free(&unicorn_spill_threshold, taxstat.a_ani.a);
        lint2int_destroy(taxstat.camex);
        u64set_destroy(taxstat.camex_set);
        int32int64map_destroy(taxstat.length_hist); int32int64map_destroy(taxstat.nm_hist); int32int64map_destroy(taxstat.dust_hist);
        for (int m=0; m<UNICORN_REF_METRICS; ++m)
          unicorn_mem_free(&unicorn_spill_threshold,taxstat.ref_metrics[m].a);
        /* A later allocation failure must not leave freed pointers in the map. */
        kh_val(taxmap, ktax) = (taxstat_t){0};
        kv_push(int32_t, rmq, taxid); //tid is added to a removal queue
        continue;
    }
    // Duplicity is the fraction of distinct canonical k-mers observed.
    khint_t k;
    uint64_t nkmers = numeric_reads ? taxstat.total_kmers : 0;
    if (!numeric_reads) kh_foreach(taxstat.camex, k)
      nkmers += kh_val(taxstat.camex, k);
    taxstat.duplicity = nkmers ? (float)(numeric_reads ?
      kh_size(taxstat.camex_set) : kh_size(taxstat.camex))/(float)nkmers : 0.0f;
    if (numeric_reads) {
      u64set_destroy(taxstat.camex_set);
      taxstat.camex_set = NULL;
      kh_val(taxmap, ktax) = taxstat;
    }
    _falns  += taxstat.nalns;
    if (tax_medians(&taxstat)) {
      unicorn_readunion_free(reads);
      kv_destroy(rmq); return -1;
    }
    if (taxstat.a_ani.n) {
      taxstat.alnani_median = tax_ani_median(taxstat.a_ani.a, taxstat.a_ani.n);
    }
    unicorn_mem_free(&unicorn_spill_threshold, taxstat.a_ani.a);
    taxstat.a_ani.n = taxstat.a_ani.m = 0;
    taxstat.a_ani.a = NULL;
    kh_val(taxmap, ktax) = taxstat; // cleanup must not retain freed ANI storage
    taxrefmap_t *refmap = taxstat.refmap;
    _frefs  += taxstat.nrefs;
    //Add coverage histograms for all references
    uint64_t _tcov = taxstat.covbases, _tdepth = taxstat.covdepth_sum;
    long double _tsumsq = taxstat.covsumsq_sum;
    kh_foreach(refmap, kref) {
      ueventq_t events = kh_val(refmap, kref).aEVENT;
      unicorn_sorturange(events.n, events.a);
      _covstats_t covstats = {0};
      _tdepth += _taxrefcoverage(events, kh_val(refmap, kref).REFLEN, &covstats);
      if (tax_reference(&taxstat, &covstats, kh_val(refmap,kref).REFLEN, &kh_val(refmap,kref).spatial)) {
        kh_val(taxmap, ktax) = taxstat;
        unicorn_readunion_free(reads);
        kv_destroy(rmq); return -1;
      }
      _tcov += covstats.covbases;
      _tsumsq += (long double)covstats.covbases *
                 (covstats.varoncov +
                  (covstats.meanoncov * covstats.meanoncov));
      unicorn_mem_free(&unicorn_spill_threshold, events.a);
      kh_val(refmap, kref).aEVENT = (ueventq_t){0};
    }
    taxstat.covbases  = _tcov;
    taxstat.covmean   = (double)_tdepth / (double)taxstat.reflen;
    taxstat.meanoncov = _tcov ? (double)_tdepth / (double)_tcov : 0.0;
    taxstat.varoncov  = _tcov ? _tsumsq / _tcov -
                         (taxstat.meanoncov * taxstat.meanoncov) : 0.0;
    if (taxstat.varoncov < 0.0f) taxstat.varoncov = 0.0f;
    tax_summaries(&taxstat);
    kh_val(taxmap, ktax) = taxstat;
  }
  for (uint32_t i = 0; i < rmq.n; i++) {
    ktax = taxmap_get(taxmap, rmq.a[i]);
    taxmap_del(taxmap, ktax);
  }
   kv_destroy(rmq);
   clock_gettime(CLOCK_MONOTONIC, &stop);
  if (VERBOSE) {
    uint64_t ns = (stop.tv_sec - start.tv_sec) * 1000000000 + (stop.tv_nsec - start.tv_nsec);
    fprintf(stderr, "\t%f seconds\n", (double)ns/1000000000.f);
  }
  stats->_nreads = unicorn_readunion_size(reads);
  stats->_nfreads = unicorn_readunion_passed(reads);
  stats->_nfrefs = _frefs;
  stats->_nfalns  = _falns;
  unicorn_readunion_free(reads);
  return 0;
}

#define LOADALNS_BATCH 1000

static void _loadalns(bamq_t *q, uint8_t *n, unicorn_t *u, utax_t *t, uint32_t qsize)
{
  (void)t;
  uint8_t nq = *n;
  *n = 0;
  bam1_t *b = bam_init1();
  if (!b) return;
  for (uint8_t i = 0; i < nq; i++) {
    kv_init(q[i]);
    // Seed this queue with the first alignment (from cache or file)
    bam1_t *first = bam_init1();
    if (!first) break;
    if (u->dcache) {
      if (!bam_copy1(first, u->daln)) break;
      u->dcache = 0;
    } else {
      if (sam_read1(u->_FP, u->hdr, b) < 0) {
        bam_destroy1(first);
        break; // EOF
      }
      if (!bam_copy1(first, b)) break;
    }
    kv_push(bam1_t *, q[i], first);
    // Taxid of the current group comes from the XR tag
    uint8_t *xtag = bam_aux_get(first, "XR");
    int32_t group_xr = xtag ? bam_aux2i(xtag) : INT32_MIN;
    // Keep loading until >= LOADALNS_BATCH, then extend until the *current*
    // XR taxid changes. This avoids splitting a taxid group when the initial
    // group is smaller than LOADALNS_BATCH and we spill into the next taxid.
    while (1) {
      if (sam_read1(u->_FP, u->hdr, b) < 0) {
        // EOF: commit this queue and stop
        *n = i + 1;
        goto done;
      }
      uint8_t *ntag  = bam_aux_get(b, "XR");
      int32_t next_xr = ntag ? bam_aux2i(ntag) : INT32_MIN;
			//fprintf(stderr, "READING ALN WITH XR=%d\n", next_xr);
			if (q[i].n >= qsize && next_xr != group_xr) {
        // Batch limit reached and taxid boundary crossed: cache for next call
        if (!bam_copy1(u->daln, b)) break;
        u->dcache = 1;
        break;
      }
      bam1_t *cp = bam_init1();
      if (!cp) break;
      if (!bam_copy1(cp, b)) break;
      kv_push(bam1_t *, q[i], cp);
      if (next_xr != group_xr) {
				group_xr = next_xr;
			}
    }
    *n = i + 1;
  }
  done:
    bam_destroy1(b);
}

/* Taxon read lengths count names once; ANI, NM and DUST count alignments. */
static int _addaln(taxstat_t *ts,
                   const unicorn_t *u,
                   const unicorn_stat_t *stats,
                   bam1_t *b,
                   genesis_encoder_t enc, dust_cache_t *cache)
{
  if (!ts || !u || !stats || !b) return -1;
  if (!ts->readset || !ts->refmap) return -1;
  if (_unmapped(b)) return 0;
  if (b->core.tid < 0) return 0;
  if (_reftooshort(u->hdr, b->core.tid, stats->minrefl)) return 0;
  if (!_ASCHECK(b, stats->minalnas)) return 0;
  int32_t dusts = cached_dust(b, cache);
  if (dusts > stats->maxdust) return 0;
  int absent;
  int32_t tid   = b->core.tid;
  uint32_t qlen = b->core.l_qseq;
  uint64_t naln = ++ts->nalns;
  absent = unicorn_readset_add(ts->readset, bam_get_qname(b), 0);
  if (absent < 0) return -1;
  double mean, delta;
  if (absent) {
    // Read-length stats (unique reads only)
    if (unicorn_histogram_add(&ts->length_hist, qlen, 1)) return -1;
    uint64_t n = unicorn_readset_size(ts->readset);
    mean = ts->readl_mean;
    delta = qlen - mean;
    ts->readl_mean += delta/n;
    ts->_M += delta * (qlen - ts->readl_mean);
    ts->readl_var = n>1 ? (ts->_M / (n-1)) : 0.0f;
    ts->readl_min = qlen < ts->readl_min ? qlen : ts->readl_min;
    ts->readl_max = qlen > ts->readl_max ? qlen : ts->readl_max;
    // Complexity proxy (camex)
    uint8_t ksize = stats->ksize;
    if (ts->camex && enc) {
      char seq[256] = {0};
      uint8_t *s = bam_get_seq(b);
      for (uint32_t i = 0; i < qlen && i < 255; i++)
        seq[i] = seq_nt16_str[bam_seqi(s, i)];
      uint64_t indices[256];
      if (qlen >= ksize)
        genesis_getcamexidx_bulk(enc, seq, qlen < 255 ? qlen : 255, ksize, indices);
      for (uint32_t i = 0; qlen >= ksize && i < qlen-ksize+1 && i < 255-ksize; i++) {
        uint64_t kmeridx = indices[i];
        khint_t k = lint2int_put(ts->camex, kmeridx, &absent);
        if (absent) kh_val(ts->camex, k) = 1;
        else kh_val(ts->camex, k)++;
      }
    }
  }
  // Per-reference stats
  taxref_t refstat = {0};
  khint_t kref = taxrefmap_put(ts->refmap, tid, &absent);
  if (absent) {
    ts->nrefs++;
    ts->reflen += u->hdr->target_len[tid];
    kv_init(refstat.aEVENT);
    kh_val(ts->refmap, kref) = refstat;
  }
  refstat = kh_val(ts->refmap, kref);
  refstat.REFLEN = u->hdr->target_len[tid];
  _urangeevent s = {b->core.pos, 1};
  _urangeevent e = {bam_endpos(b), 0};
  TAX_PUSH(_urangeevent, refstat.aEVENT, s, return -1);
  TAX_PUSH(_urangeevent, refstat.aEVENT, e, return -1);
  kh_val(ts->refmap, kref) = refstat;
  if (unicorn_spatial_add(&kh_val(ts->refmap,kref).spatial,b->core.pos,bam_endpos(b),refstat.REFLEN)) return -1;
  // Alignment ANI/NM
  uint32_t NM;
  float ani = _ANINM(b, &NM);
  if (unicorn_histogram_add(&ts->nm_hist, NM, 1) || unicorn_histogram_add(&ts->dust_hist, dusts, 1)) return -1;
  TAX_PUSH(float, ts->a_ani, ani, return -1);
  mean = ts->alnani_mean;
  delta = ani-mean;
  ts->alnani_mean += delta/naln;
  ts->_MANI += delta * (ani - ts->alnani_mean);
  ts->alnani_var = naln > 1 ? (ts->_MANI / (naln - 1)) : 0.0f;
  ts->nmsum += NM;
  ts->alnnm_mean = (double)ts->nmsum / naln;
  // Alignment dust
  mean = ts->mdust;
  delta = dusts - mean;
  ts->mdust += delta/naln;
  ts->_MDUST += delta * (dusts - ts->mdust);
  ts->vdust = naln > 1 ? (ts->_MDUST / (naln - 1)) : 0.0f;
  return 0;
}

static int _taxafinalize(taxstat_t *ts)
{
  if (!ts || !ts->readset || !ts->refmap) return -1;
  // Duplicity is the fraction of distinct canonical k-mers observed.
  if (ts->camex && kh_size(ts->camex)) {
    khint_t k;
    uint64_t nkmers = 0;
    kh_foreach(ts->camex, k) {
      nkmers += kh_val(ts->camex, k);
    }
    ts->duplicity = nkmers ? (float)kh_size(ts->camex)/(float)nkmers : 0.0f;
  }
  if (tax_medians(ts)) return -1;
  if (ts->a_ani.n) {
    ts->alnani_median = tax_ani_median(ts->a_ani.a, ts->a_ani.n);
  }
  unicorn_mem_free(&unicorn_spill_threshold, ts->a_ani.a);
  ts->a_ani.n = ts->a_ani.m = 0;
  ts->a_ani.a = NULL;
  /* Pool covered bases and depth across aligned references, retaining each
   * reference's own coverage distribution for the separate summaries. */
  uint64_t tcov = 0, tdepth = 0;
  long double tsumsq = 0.0L;
  khint_t kref;
  kh_foreach(ts->refmap, kref) {
    ueventq_t events = kh_val(ts->refmap, kref).aEVENT;
    unicorn_sorturange(events.n, events.a);
    _covstats_t covstats = {0};
    tdepth += _taxrefcoverage(events, kh_val(ts->refmap, kref).REFLEN, &covstats);
    if (tax_reference(ts, &covstats, kh_val(ts->refmap,kref).REFLEN, &kh_val(ts->refmap,kref).spatial)) return -1;
    tcov += covstats.covbases;
    tsumsq += (long double)covstats.covbases *
              (covstats.varoncov +
               (covstats.meanoncov * covstats.meanoncov));
    unicorn_mem_free(&unicorn_spill_threshold, events.a);
    kh_val(ts->refmap, kref).aEVENT = (ueventq_t){0};
  }
  ts->covbases  = tcov;
  ts->covmean   = ts->reflen ? (double)tdepth / (double)ts->reflen : 0.0;
  ts->meanoncov = tcov ? (double)tdepth / (double)tcov : 0.0;
  ts->varoncov  = tcov ? tsumsq / tcov -
                   (ts->meanoncov * ts->meanoncov) : 0.0;
  if (ts->varoncov < 0.0f) ts->varoncov = 0.0f;
  tax_summaries(ts);
  return 0;
}

static int _compute(unicorn_t *u,
                    unicorn_stat_t *stats,
                    utax_t *utax)
{
  int ret = -1, absent;
  uint8_t ksize = stats->ksize;
  genesis_encoder_t enc = genesis_encoderinit(ksize);
  chrset_t *missing = NULL;
  if (!u || !stats || !utax) goto exit;;
  bam1_t *b = bam_init1();
  uint64_t taln = 0, kaln = 0, ns;
  uint32_t nabsent = 0;
  taxmap_t *taxmap = (taxmap_t *)stats->__map;
  missing = chrset_init();
  if (!missing) goto exit;
  const char *rank = utax->rank;
  int32_t cached_tid = -1;
  uint32_t cached_taxid = 0;
  int cached_missing = 0;
  khint_t ktax, kref;
  struct timespec start, stop;
  clock_gettime(CLOCK_MONOTONIC, &start);
  dust_cache_t cache = {0};
  // Accumulate taxon summaries from passing alignments in one BAM pass.
  while (sam_read1(u->_FP, u->hdr, b) >= 0) {
    taln++;
    if (_unmapped(b)) continue;
    if (_reftooshort(u->hdr, b->core.tid, stats->minrefl)) continue;
    if ( !_ASCHECK(b, stats->minalnas) ) continue; //Check for alignment score
    int32_t dusts = cached_dust(b, &cache);
    if ( dusts > stats->maxdust ) continue; //Check for dust score
    int32_t tid   = b->core.tid;
    /* Accession assignment is cached because consecutive alignments often
     * share a reference; a missing ancestor follows taxonomy fallback rules. */
    if (tid != cached_tid) {
      uint8_t rank_missing = 0;
      cached_taxid = utax_gettaxid(utax, u->hdr->target_name[tid], &absent);
      if (rank) cached_taxid = utax_getidatrank(utax, cached_taxid, rank, &rank_missing);
      cached_missing = absent || rank_missing;
      cached_tid = tid;
    }
    uint32_t taxid = cached_taxid;
    if (cached_missing) {
      chrset_put(missing, u->hdr->target_name[tid], &absent);
      nabsent++;
      continue;
    }
    kaln++;
    uint32_t qlen = b->core.l_qseq;
    taxstat_t taxstat = {0};
    ktax = taxmap_get(taxmap, taxid); //query taxid
    if ( ktax == kh_end(taxmap) ) {
      // New taxid, initialize stats and insert in map
      taxstat.readset = unicorn_readset_new(0);   //queryid set
      taxstat.refmap  = taxrefmap_init2(&unicorn_spill_threshold);  //refid set
      taxstat.camex = lint2int_init2(&unicorn_spill_threshold);
      kv_init(taxstat.a_ani);
      taxstat.reflen  = 0;
      taxstat.readl_min = 0xffffffffU;
      ktax = taxmap_put(taxmap, taxid, &absent);
      kh_val(taxmap, ktax) = taxstat;
      kh_key(taxmap, ktax) = taxid;
    }
    taxstat_t *current = &kh_val(taxmap, ktax);
    // update stats
    double mean, delta;
    uint64_t naln = ++current->nalns;
    //Add read name to read set to count number of reads to tid
    absent = unicorn_readset_add(current->readset, bam_get_qname(b), 0);
    if (absent < 0) goto exit;
    //mean, median, and variance  Welford's online algorithm
    if (absent) { //Only first instance of query, no counting same read twice
      //Read length mean, variance, median, mode, min, max
      if (unicorn_histogram_add(&current->length_hist, qlen, 1)) goto exit; //Count read length
      uint64_t n = unicorn_readset_size(current->readset);
      mean = current->readl_mean;                         //Get current mean
      delta = qlen - mean;                               //Compute difference
      current->readl_mean += delta/n;                     //Running mean
      current->_M += delta * (qlen - current->readl_mean); //Keep track of m
      current->readl_var  = n>1 ? (current->_M / (n-1)) : 0.0f; //Running variance
      current->readl_min = qlen < current->readl_min ? qlen :  current->readl_min;
      current->readl_max = qlen > current->readl_max ? qlen :  current->readl_max;
      // Add this distinct read's k-mers to the duplicity estimate.
      char seq[256] = {0};
      for (uint32_t i = 0; i < qlen && i < 255; i++) {
        seq[i] = seq_nt16_str[bam_seqi(bam_get_seq(b), i)];
      }
      uint64_t indices[256];
      if (qlen >= ksize)
        genesis_getcamexidx_bulk(enc, seq, qlen < 255 ? qlen : 255, ksize, indices);
      for (uint32_t i = 0; qlen >= ksize && i < qlen-ksize+1 && i < 255-ksize; i++) {
        uint64_t kmeridx = indices[i];
        khint_t k = lint2int_put(current->camex, kmeridx, &absent);
        if (absent) {
          kh_val(current->camex, k) = 1;
        } else {
          kh_val(current->camex, k)++;
        }
      }
    }
    //Add ref tid to refmap to count number of references at tid
    taxref_t refstat = {0};
    kref = taxrefmap_put(current->refmap, tid, &absent);
    if (absent) {
      current->nrefs++;
      current->reflen += u->hdr->target_len[tid];
      kv_init(refstat.aEVENT);
      kh_val(current->refmap, kref) = refstat;
    }
    //Add alignment event to corresponding reference
    refstat = kh_val(current->refmap, kref); //Get reference
    refstat.REFLEN = u->hdr->target_len[tid];
    _urangeevent s = {b->core.pos,   1};
    _urangeevent e = {bam_endpos(b), 0};
    TAX_PUSH(_urangeevent, refstat.aEVENT, s, goto exit);
    TAX_PUSH(_urangeevent, refstat.aEVENT, e, goto exit);
    // Store the updated reference event vector in the taxon map.
    kh_val(current->refmap, kref) = refstat;
    if (unicorn_spatial_add(&kh_val(current->refmap,kref).spatial,b->core.pos,bam_endpos(b),refstat.REFLEN)) goto exit;
    //Alignment ANI
    uint32_t NM;
    float ani = _ANINM(b, &NM);
    if (unicorn_histogram_add(&current->nm_hist, NM, 1) || unicorn_histogram_add(&current->dust_hist, dusts, 1)) goto exit;
    TAX_PUSH(float, current->a_ani, ani, goto exit);
    mean = current->alnani_mean;
    delta = ani-mean;
    current->alnani_mean += delta/naln;
    current->_MANI += delta * (ani - current->alnani_mean);
    current->alnani_var = naln > 1 ? (current->_MANI / (naln - 1)) : 0.0f;
    //Alignment NM
    current->nmsum += NM;
    current->alnnm_mean = (double)current->nmsum / naln;
    //Alignment dust
    mean = current->mdust;
    delta = dusts - mean;
    current->mdust += delta/naln;
    current->_MDUST += delta * (dusts - current->mdust);
    current->vdust = naln > 1 ? (current->_MDUST / (naln - 1)) : 0.0f;
    // The taxon map already owns the updated statistics object.

  }
  clock_gettime(CLOCK_MONOTONIC, &stop);
  stats->_nalns  = taln;
  if (!kaln) goto exit; // No alignments found
  if (VERBOSE) {
    fprintf(stderr, "[libunicorn::%s] Finished parsing alignment file\n", __func__);
    fprintf(stderr, "\tobtained data for %u taxids\n", kh_size(taxmap));
    fprintf(stderr, "\tskipped %u alignments due to", nabsent);
    fprintf(stderr, " %u missing accessions from taxonomy.\n",
                     kh_size(missing));
    ns = (stop.tv_sec - start.tv_sec) * 1000000000 + (stop.tv_nsec - start.tv_nsec);
    fprintf(stderr, "\t%f seconds\n", (double)ns/1000000000.f);
  }
  if (kaln && _taxmapstats(stats, utax->rank, 0, 0)) goto exit;
  bam_destroy1(b);
  stats->fc = 1;
  genesis_encoderfree(enc);
  ret = 0;
  exit:
    if (missing) chrset_destroy(missing);
    return ret;
}

/* Update one rank after the shared BAM decode, taxonomy lookup, DUST and ANI
 * calculation. Each rank keeps its own exact read names and coverage state. */
typedef struct {
  char seq[256];
  uint64_t indices[256];
  int ready;
} multi_kmer_cache_t;

static int _multi_addaln(unicorn_t *u, unicorn_stat_t *stats,
                         bam1_t *b,
                         uint32_t taxid, int32_t dusts, float ani,
                         uint32_t NM, uint64_t read_id,
                         genesis_encoder_t enc, taxstat_t **active_taxstat,
                         multi_kmer_cache_t *kmers, int stream_ref,
                         int first_ref_alignment)
{
  int absent;
  if (!*active_taxstat) {
    taxmap_t *taxmap = (taxmap_t *)stats->__map;
    khint_t ktax = taxmap_get(taxmap, taxid);
    if (ktax == kh_end(taxmap)) {
      taxstat_t fresh = {0};
      fresh.readset = unicorn_readset_new(1);
      fresh.refmap = taxrefmap_init2(&unicorn_spill_threshold);
      fresh.camex_set = u64set_init2(&unicorn_spill_threshold);
      fresh.readl_min = UINT32_MAX;
      if (!fresh.readset || !fresh.refmap || !fresh.camex_set) {
        unicorn_readset_free(fresh.readset);
        taxrefmap_free(fresh.refmap);
        u64set_destroy(fresh.camex_set);
        return -1;
      }
      ktax = taxmap_put(taxmap, taxid, &absent);
      if (absent < 0) {
        unicorn_readset_free(fresh.readset);
        taxrefmap_free(fresh.refmap);
        u64set_destroy(fresh.camex_set);
        return -1;
      }
      kh_val(taxmap, ktax) = fresh;
    }
    *active_taxstat = &kh_val(taxmap, ktax);
  }
  taxstat_t *current = *active_taxstat;
  uint32_t qlen = b->core.l_qseq;
  uint64_t naln = ++current->nalns;
  absent = unicorn_readset_add(current->readset, NULL, read_id);
  if (absent < 0) return -1;
  double mean, delta;
  if (absent) {
    if (unicorn_histogram_add(&current->length_hist, qlen, 1)) return -1;
    uint64_t n = unicorn_readset_size(current->readset);
    mean = current->readl_mean;
    delta = qlen - mean;
    current->readl_mean += delta/n;
    current->_M += delta * (qlen - current->readl_mean);
    current->readl_var = n>1 ? current->_M/(n-1) : 0.0f;
    current->readl_min = qlen < current->readl_min ? qlen : current->readl_min;
    current->readl_max = qlen > current->readl_max ? qlen : current->readl_max;
    if (!kmers->ready) {
      memset(kmers->seq, 0, sizeof(kmers->seq));
      for (uint32_t i=0; i<qlen && i<255; ++i)
        kmers->seq[i] = seq_nt16_str[bam_seqi(bam_get_seq(b),i)];
      if (qlen >= stats->ksize)
        genesis_getcamexidx_bulk(enc, kmers->seq, qlen<255 ? qlen : 255,
                                 stats->ksize, kmers->indices);
      kmers->ready = 1;
    }
    for (uint32_t i=0; qlen >= stats->ksize && i < qlen-stats->ksize+1 &&
                       i < 255-stats->ksize; ++i) {
      uint64_t idx = kmers->indices[i];
      u64set_put(current->camex_set, idx, &absent);
      if (absent < 0) return -1;
      ++current->total_kmers;
    }
  }
  int32_t tid = b->core.tid;
  if (stream_ref) {
    if (first_ref_alignment) {
      current->nrefs++;
      current->reflen += u->hdr->target_len[tid];
    }
  } else {
    khint_t kref = taxrefmap_put(current->refmap, tid, &absent);
    if (absent < 0) return -1;
    if (absent) {
      current->nrefs++;
      current->reflen += u->hdr->target_len[tid];
      kh_val(current->refmap,kref) = (taxref_t){0};
    }
    taxref_t *ref = &kh_val(current->refmap,kref);
    ref->REFLEN = u->hdr->target_len[tid];
    _urangeevent start = {b->core.pos, 1};
    _urangeevent end = {bam_endpos(b), 0};
    TAX_PUSH(_urangeevent, ref->aEVENT, start, return -1);
    TAX_PUSH(_urangeevent, ref->aEVENT, end, return -1);
    if (unicorn_spatial_add(&ref->spatial,b->core.pos,bam_endpos(b),
                            ref->REFLEN)) return -1;
  }
  if (unicorn_histogram_add(&current->nm_hist,NM,1) ||
      unicorn_histogram_add(&current->dust_hist,dusts,1)) return -1;
  TAX_PUSH(float, current->a_ani, ani, return -1);
  mean = current->alnani_mean;
  delta = ani-mean;
  current->alnani_mean += delta/naln;
  current->_MANI += delta*(ani-current->alnani_mean);
  current->alnani_var = naln>1 ? current->_MANI/(naln-1) : 0.0f;
  current->nmsum += NM;
  current->alnnm_mean = (double)current->nmsum/naln;
  mean = current->mdust;
  delta = dusts-mean;
  current->mdust += delta/naln;
  current->_MDUST += delta*(dusts-current->mdust);
  current->vdust = naln>1 ? current->_MDUST/(naln-1) : 0.0f;
  return 0;
}

/* Coordinate order makes a reference's coverage and spatial statistics
 * identical at every rank. Finish it once, then add the same observation to
 * each rank's taxon without retaining three copies of its event arrays. */
static int _multi_finish_reference(unicorn_stat_t **stats,
                                   const uint32_t *taxids,
                                   const uint8_t *seen, size_t nranks,
                                   taxref_t *ref)
{
  if (!ref->aEVENT.n) return 0;
  unicorn_sorturange(ref->aEVENT.n,ref->aEVENT.a);
  _covstats_t cov = {0};
  uint64_t depth = _taxrefcoverage(ref->aEVENT,ref->REFLEN,&cov);
  unicorn_spatial_finish(&ref->spatial);
  for (size_t r=0; r<nranks; ++r) {
    if (!seen[r]) continue;
    taxmap_t *map = (taxmap_t *)stats[r]->__map;
    khint_t k = taxmap_get(map,taxids[r]);
    if (k == kh_end(map)) return -1;
    taxstat_t *ts = &kh_val(map,k);
    if (tax_reference_finished(ts,&cov,ref->REFLEN,&ref->spatial)) return -1;
    ts->covbases += cov.covbases;
    ts->covdepth_sum += depth;
    ts->covsumsq_sum += (long double)cov.covbases *
                       (cov.varoncov + cov.meanoncov*cov.meanoncov);
  }
  unicorn_mem_free(&unicorn_spill_threshold,ref->aEVENT.a);
  *ref = (taxref_t){0};
  return 0;
}

typedef struct {
  unicorn_stat_t **stats;
  const char **ranks;
  const uint64_t *kept;
  uint64_t read_id_count;
  int failed;
} multi_finalize_t;

/* Rank maps are disjoint. The shared memory-pressure counters are atomic, and
 * each spill allocation owns a separate temporary file. */
static void _multi_finalize_rank(void *data, long rank, int worker)
{
  (void)worker;
  multi_finalize_t *final = (multi_finalize_t *)data;
  const char *rank_name = final->ranks[rank] ? final->ranks[rank] : "assigned";
  struct timespec start, stop;
  if (VERBOSE) {
    clock_gettime(CLOCK_MONOTONIC, &start);
    fprintf(stderr, "[unicorn::taxstats] starting %s rank finalization\n",
            rank_name);
  }
  if (!final->kept[rank] || _taxmapstats(final->stats[rank], final->ranks[rank],
                                         1, final->read_id_count)) {
    __atomic_store_n(&final->failed, 1, __ATOMIC_RELAXED);
    return;
  }
  final->stats[rank]->fc = 1;
  if (VERBOSE) {
    clock_gettime(CLOCK_MONOTONIC, &stop);
    double seconds = (double)(stop.tv_sec-start.tv_sec) +
                     (double)(stop.tv_nsec-start.tv_nsec)*1e-9;
    fprintf(stderr, "[unicorn::taxstats] finished %s rank finalization in %.1f s\n",
            rank_name, seconds);
  }
}

int unicorn_tidstat_compute_multi(unicorn_t *u, unicorn_stat_t **stats,
                                  utax_t *utax, const char **ranks,
                                  size_t nranks)
{
  if (!u || !stats || !stats[0] || !utax || !ranks || !nranks) return -1;
  taxref_t active_ref = {0};
  bam1_t *b = bam_init1();
  genesis_encoder_t enc = genesis_encoderinit(stats[0]->ksize);
  unicorn_readindex_t *readindex = unicorn_readindex_new();
  uint32_t *taxids = calloc(nranks,sizeof(*taxids));
  uint8_t *missing = calloc(nranks,sizeof(*missing));
  uint8_t *seen = calloc(nranks,sizeof(*seen));
  taxstat_t **active_taxstats = calloc(nranks,sizeof(*active_taxstats));
  uint64_t *kept = calloc(nranks,sizeof(*kept));
  if (!b || !enc || !readindex || !taxids || !missing || !seen ||
      !active_taxstats || !kept)
    goto error;
  for (size_t r=0; r<nranks; ++r) {
    if (!stats[r] || stats[r]->ksize != stats[0]->ksize) goto error;
  }
  int32_t cached_tid = -1;
  uint64_t total = 0;
  dust_cache_t cache = {0};
  multi_kmer_cache_t kmers = {0};
  int stream_refs = !!(u->sorted & COORDSORTED);
  int read_status;
  struct timespec scan_start, scan_stop, final_stop;
  clock_gettime(CLOCK_MONOTONIC, &scan_start);
  uint64_t next_progress = VERBOSE ? 1000000ULL : UINT64_MAX;
  time_t last_progress = scan_start.tv_sec;
  while ((read_status = sam_read1(u->_FP,u->hdr,b)) >= 0) {
    ++total;
    if (total >= next_progress) {
      next_progress += 1000000ULL;
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      if (now.tv_sec - last_progress >= 60) {
        double seconds = (double)(now.tv_sec-scan_start.tv_sec) +
                         (double)(now.tv_nsec-scan_start.tv_nsec)*1e-9;
        fprintf(stderr, "[unicorn::taxstats] scanned %"PRIu64" alignments in %.1f s\n",
                total, seconds);
        last_progress = now.tv_sec;
      }
    }
    if (_unmapped(b) || b->core.tid < 0) continue;
    if (_reftooshort(u->hdr,b->core.tid,stats[0]->minrefl) ||
        !_ASCHECK(b,stats[0]->minalnas)) continue;
    int32_t dusts = cached_dust(b,&cache);
    if (dusts > stats[0]->maxdust) continue;
    int32_t tid = b->core.tid;
    if (tid != cached_tid) {
      if (stream_refs && cached_tid >= 0 && tid < cached_tid) {
        fprintf(stderr,"[libunicorn::taxstats] BAM header claims coordinate order, but reference IDs decrease.\n");
        goto error;
      }
      if (stream_refs && _multi_finish_reference(stats,taxids,seen,nranks,
                                                  &active_ref)) goto error;
      memset(seen,0,nranks);
      memset(active_taxstats,0,nranks*sizeof(*active_taxstats));
      int absent = 0;
      uint32_t assigned = utax_gettaxid(utax,u->hdr->target_name[tid],&absent);
      for (size_t r=0; r<nranks; ++r) {
        uint8_t rank_missing = 0;
        taxids[r] = assigned;
        if (ranks[r] && strcmp(ranks[r],"assigned"))
          taxids[r] = utax_getidatrank(utax,assigned,ranks[r],&rank_missing);
        missing[r] = absent || rank_missing;
      }
      cached_tid = tid;
    }
    uint32_t NM;
    float ani = _ANINM(b,&NM);
    kmers.ready = 0;
    int have_rank = 0;
    uint64_t read_id = 0;
    for (size_t r=0; r<nranks; ++r) {
      if (missing[r]) continue;
      if (!have_rank && unicorn_readindex_get(readindex,
                                              bam_get_qname(b), &read_id))
        goto error;
      have_rank = 1;
      ++kept[r];
      if (_multi_addaln(u,stats[r],b,taxids[r],dusts,ani,NM,read_id,
                        enc,&active_taxstats[r],&kmers,stream_refs,!seen[r]))
        goto error;
      seen[r] = 1;
    }
    if (stream_refs && have_rank) {
      active_ref.REFLEN = u->hdr->target_len[tid];
      _urangeevent start = {b->core.pos,1};
      _urangeevent end = {bam_endpos(b),0};
      TAX_PUSH(_urangeevent,active_ref.aEVENT,start,goto error);
      TAX_PUSH(_urangeevent,active_ref.aEVENT,end,goto error);
      if (unicorn_spatial_add(&active_ref.spatial,b->core.pos,bam_endpos(b),
                              active_ref.REFLEN)) goto error;
    }
  }
  if (read_status < -1) goto error;
  if (stream_refs && _multi_finish_reference(stats,taxids,seen,nranks,
                                              &active_ref)) goto error;
  uint64_t read_id_count = unicorn_readindex_size(readindex);
  unicorn_readindex_free(readindex);
  readindex = NULL;
  clock_gettime(CLOCK_MONOTONIC, &scan_stop);
  if (VERBOSE)
    fprintf(stderr, "[unicorn::taxstats] scan complete: %"PRIu64" alignments; starting rank finalization\n",
            total);
  for (size_t r=0; r<nranks; ++r) stats[r]->_nalns = total;
  multi_finalize_t final = {.stats=stats, .ranks=ranks, .kept=kept,
                            .read_id_count=read_id_count, .failed=0};
  int workers = u->nthreads;
  if ((size_t)workers > nranks) workers = (int)nranks;
  int memory_pressure = unicorn_memory_pressure_now();
  if (workers < 1 || memory_pressure) workers = 1;
  if (VERBOSE)
    fprintf(stderr, "[unicorn::taxstats] rank finalization using %d worker%s%s\n",
            workers, workers == 1 ? "" : "s",
            memory_pressure ? " (memory pressure)" : "");
  kt_for(workers, _multi_finalize_rank, &final, (long)nranks);
  if (__atomic_load_n(&final.failed, __ATOMIC_RELAXED)) goto error;
  clock_gettime(CLOCK_MONOTONIC, &final_stop);
  double scan_seconds = (double)(scan_stop.tv_sec-scan_start.tv_sec) +
                        (double)(scan_stop.tv_nsec-scan_start.tv_nsec)*1e-9;
  double final_seconds = (double)(final_stop.tv_sec-scan_stop.tv_sec) +
                         (double)(final_stop.tv_nsec-scan_stop.tv_nsec)*1e-9;
  fprintf(stderr,"[unicorn::taxstats] multi-rank scan %.3f s; "
                 "rank finalization %.3f s (%d worker%s)\n",
          scan_seconds,final_seconds,workers,workers==1 ? "" : "s");
  free(taxids); free(missing); free(seen); free(active_taxstats); free(kept);
  unicorn_readindex_free(readindex);
  genesis_encoderfree(enc); bam_destroy1(b);
  return 0;
error:
  unicorn_mem_free(&unicorn_spill_threshold,active_ref.aEVENT.a);
  unicorn_spatial_free(&active_ref.spatial);
  free(taxids); free(missing); free(seen); free(active_taxstats); free(kept);
  unicorn_readindex_free(readindex);
  if (enc) genesis_encoderfree(enc);
  if (b) bam_destroy1(b);
  return -1;
}

static taxstat_t *_taxstat_new(void)
{
  taxstat_t *t = calloc(1, sizeof(*t));
  if (!t) return NULL;
  t->readset = unicorn_readset_new(0);
  t->refmap = taxrefmap_init2(&unicorn_spill_threshold);
  t->camex = lint2int_init2(&unicorn_spill_threshold);
  kv_init(t->a_ani);
  t->readl_min = 0xffffffffU;
  if (!t->readset || !t->refmap || !t->camex) {
    if (t->readset) unicorn_readset_free(t->readset);
    if (t->refmap) taxrefmap_free(t->refmap);
    if (t->camex) lint2int_destroy(t->camex);
    unicorn_mem_free(&unicorn_spill_threshold, t->a_ani.a);
    free(t);
    return NULL;
  }
  return t;
}

static void _taxstat_free(taxstat_t *t)
{
  if (!t) return;
  if (t->readset) unicorn_readset_free(t->readset);
  if (t->refmap) taxrefmap_free(t->refmap);
  if (t->camex) lint2int_destroy(t->camex);
  unicorn_mem_free(&unicorn_spill_threshold, t->a_ani.a);
  int32int64map_destroy(t->length_hist); int32int64map_destroy(t->nm_hist); int32int64map_destroy(t->dust_hist);
  for(int i=0;i<UNICORN_REF_METRICS;++i) unicorn_mem_free(&unicorn_spill_threshold,t->ref_metrics[i].a);
  free(t);
}

static step_t *_step_new(void)
{
	step_t *s = calloc(1, sizeof(step_t));
	if (!s) return NULL;
	s->queue  = NULL;
	s->nqueue = 0;
	s->taxq   = NULL;
	s->u      = NULL;
	s->stats  = NULL;
	return s;
}

static void _step_free(step_t *s)
{
  if (!s) return;
  if (s->queue) {
    for (uint8_t i = 0; i < s->nqueue; i++) {
      bamq_t *q = &s->queue[i];
      for (uint32_t j = 0; j < q->n; j++) {
        if (q->a[j]) bam_destroy1(q->a[j]);
      }
      kv_destroy(*q);
    }
    free(s->queue);
  }
  if (s->taxq) {
    for (uint8_t i = 0; i < s->nqueue; i++) {
      taxstatpq_t *tq = &s->taxq[i];
      for (uint32_t j = 0; j < tq->n; j++) {
        _taxstat_free(tq->a[j]);
      }
      kv_destroy(*tq);
    }
    free(s->taxq);
  }
  free(s);
}

static step_t *_loadtaxa(unicorn_t *u,
												 const unicorn_stat_t *stats,
												 utax_t *utax)
{
	step_t *s = calloc(1, sizeof(step_t));
	if (!s) return NULL;
	s->queue = calloc(u->nthreads, sizeof(bamq_t));
	s->nqueue  = u->nthreads;
	_loadalns(s->queue, &s->nqueue, u, utax, stats->qsize);
	if (s->nqueue == 0) {
		if (s->queue) free(s->queue);
		free(s);
		return NULL;
	}
	s->taxq = calloc(s->nqueue, sizeof(taxstatpq_t));
	if (!s->taxq) {
		_step_free(s);
		return NULL;
	}
	for (uint8_t i = 0; i < s->nqueue; i++) kv_init(s->taxq[i]);
	s->u = u;
	s->stats = stats;
	return s;
}

static void _statfor(void *data, long i, int tid)
{
  (void)tid;
  step_t *s = (step_t *)data;
  if (!s || !s->queue) return;
  if (i < 0 || i >= (long)s->nqueue) return;
  bamq_t *q = &s->queue[i];
  if ( q->n == 0 ) return;
  if (!s->taxq) return;
  if (!s->u || !s->stats) return;
  uint8_t ksize = s->stats->ksize;
  genesis_encoder_t enc = genesis_encoderinit(ksize);
  if (!enc) return;
  taxstat_t *cur = _taxstat_new();
  if (!cur) {
    genesis_encoderfree(enc);
    return;
  }
  taxstatpq_t *out = &s->taxq[i];
  dust_cache_t cache = {0};
  int32_t prev_xr = INT32_MIN;
  for (uint32_t j = 0; j < q->n; j++) {
    bam1_t *b = q->a[j];
    uint8_t *xtag = bam_aux_get(b, "XR");
    int32_t xr = xtag ? bam_aux2i(xtag) : INT32_MIN;
    if (j == 0) prev_xr = xr;
    if (xr != prev_xr) {
      cur->_ntid = prev_xr;
      if (_taxafinalize(cur)) __atomic_store_n(&s->failed, 1, __ATOMIC_RELAXED);
      kv_push(taxstat_t *, *out, cur);
      cur = _taxstat_new();
      if (!cur) break;
      prev_xr = xr;
    }
    if (_addaln(cur, s->u, s->stats, b, enc, &cache)) {
      __atomic_store_n(&s->failed, 1, __ATOMIC_RELAXED);
      break;
    }
    bam_destroy1(b);
    q->a[j] = NULL;
  }
  if (cur) {
    cur->_ntid = prev_xr;
    if (_taxafinalize(cur)) __atomic_store_n(&s->failed, 1, __ATOMIC_RELAXED);
    kv_push(taxstat_t *, *out, cur);
  }
  genesis_encoderfree(enc);
}

static void _printtaxstats(FILE *fp, const taxstat_t taxstat, const utax_t *utax)
{
	if (!fp) return;
  float breath = taxstat.reflen ? (float)(taxstat.covbases/(double)taxstat.reflen) : 0.0f;
  float expbreath = taxstat.reflen ? taxstat.expected_covbases/taxstat.reflen : 0;
  float stdevoncov = sqrtf(taxstat.varoncov);
  float evenness = taxstat.meanoncov ? stdevoncov/taxstat.meanoncov : 0.0f;
  float breath_ratio = (expbreath > 0.0f) ? (breath/expbreath) : 1.0f;
	fprintf(fp, TIDFMTSTR, taxstat._ntid,
	                         utax_getname(utax, taxstat._ntid),
	                         taxstat.nrefs,
	                         taxstat.reflen,
	                         taxstat.nalns,
	                         unicorn_readset_size(taxstat.readset),
	                         taxstat.readl_mean,
	                         sqrt(taxstat.readl_var),
	                         taxstat.readl_median,
	                         taxstat.readl_mode,
	                         taxstat.readl_min,
	                         taxstat.readl_max,
	                         taxstat.alnnm_mean,
	                         taxstat.alnani_mean,
	                         sqrt(taxstat.alnani_var),
	                         taxstat.alnani_median,
	                         taxstat.covbases,
	                         taxstat.covmean,
	                         breath,
	                         expbreath,
	                         breath_ratio,
	                         taxstat.meanoncov,
	                         stdevoncov,
	                         evenness,
	                         1000.0f * breath,
	                         taxstat.duplicity,
	                         taxstat.mdust,
	                         sqrt(taxstat.vdust)
	            );
  fprintf(fp,"%f\t%f",taxstat.median_nm,taxstat.median_dust);
  for(int m=0;m<UNICORN_REF_METRICS;++m) for(int q=0;q<4;++q) fprintf(fp,"\t%.9g",taxstat.ref_summary[m][q]);
  fprintf(fp,"\t%"PRIu64"\t%"PRIu64"\t%"PRIu64,taxstat.spatial_nalns,taxstat.spatial_invalid,taxstat.spatial_nrefs);
  fputc('\n',fp);
  tax_lengths(&taxstat);
}

static void *_taxstats_pipeline(void *data, int step, void *in)
{
  pipeline_t *p = (pipeline_t *)data;
	if      ( 0 == step ) { //Load alignments
		step_t *s = _loadtaxa(p->u, p->stats, p->utax);
		if (!s) return 0;
		if (p->stats && s->queue) {
			uint64_t n = 0;
			for (uint8_t i = 0; i < s->nqueue; i++) {
				n += s->queue[i].n;
			}
			p->stats->_nalns += n;
		}
    return s;
  } //Load queries
  else if ( 1 == step ) { //Compute statistics
		step_t *s = (step_t *)in;
		if (s && s->nqueue)
      kt_forpool(p->forpool, _statfor, s, s->nqueue);
		return s;
  }
  else if (2  == step ) { //Write output
    step_t *s = (step_t *)in;
    if (__atomic_load_n(&s->failed, __ATOMIC_RELAXED)) {
      p->failed = 1; _step_free(s); return NULL;
    }
		unicorn_stat_t *stats = p->stats;
		for (uint8_t i = 0; i < s->nqueue; i++) { //Loop over queues
      taxstatpq_t *tq = &s->taxq[i];
      for (uint32_t j = 0; j < tq->n; j++) { //Loop over taxstats
				taxstat_t *ts = tq->a[j];
        // Accumulate global stats
        stats->_nreads += unicorn_readset_size(ts->readset);
        stats->_nrefs  += ts->nrefs;
        /* One exact union counts all names and marks names in passing taxa. */
        int passes = ts->readset &&
                     unicorn_readset_size(ts->readset) >= stats->minnreads &&
                     ts->alnani_mean >= stats->minmani;
        if (unicorn_readunion_merge(p->reads, ts->readset, passes,
                                    "XR/union")) p->failed = 1;
        if (passes) {
          stats->_nfalns += ts->nalns;
          stats->_nfrefs += ts->nrefs;
          _printtaxstats(p->u->ofp, *ts, p->utax);
        }
      }
    }
		_step_free(s);
	}
  return 0;
}

static int _sorted_compute(unicorn_t *u,
                            unicorn_stat_t *stats,
                            utax_t *utax)
{
  int ret = -1;
  if (!u || !stats || !utax) return ret;
  stats->_nalns = 0;
  stats->_nreads = 0;
  stats->_nfreads = 0;
  stats->_nfalns = 0;
  stats->_nfrefs = 0;
  pipeline_t p = {.u=u, .stats=stats, .utax=utax};
  p.reads = unicorn_readunion_new();
  if (!p.reads) return -1;
  p.forpool = kt_forpool_init(u->nthreads);
  if (!p.forpool) {
    unicorn_readunion_free(p.reads); return ret;
  }
  tax_header(u->ofp);
	kt_pipeline(3, _taxstats_pipeline, &p, 3);
  kt_forpool_destroy(p.forpool);
  stats->_nreads  = unicorn_readunion_size(p.reads);
  stats->_nfreads = unicorn_readunion_passed(p.reads);
  unicorn_readunion_free(p.reads);
  ret = p.failed || ferror(u->ofp) ? -1 : 0;
  return ret;
}

int unicorn_tidstat_compute(unicorn_t *u,
                            unicorn_stat_t *stats,
                            utax_t *utax)
{
  if (u->sorted & COORDSORTED) {
    const char *rank = utax->rank;
    return unicorn_tidstat_compute_multi(u,&stats,utax,&rank,1);
  }
  /* XR may have been written for a different rank. Assigned taxids must
   * always be resolved from the reference accession, even on XR-sorted BAMs. */
  if ( (u->sorted & XRSORTED) && utax->rank ) {
    return _sorted_compute(u, stats, utax);
  }
  return _compute(u, stats, utax);
}

void unicorn_taxstat_print(const unicorn_t *u,
                           const unicorn_stat_t *stats,
                           FILE *fp,
                           utax_t *utax)
{
  if (!stats || !fp || !u || !utax) return;
  if (!stats->fc) return;
  tax_header(fp);
  taxmap_t *taxmap = (taxmap_t *)stats->__map;
  if (!taxmap) return;

  if (stats->_taxorder.n) {
    for(size_t i=0;i<stats->_taxorder.n;++i) {
      khint_t k=taxmap_get(taxmap,stats->_taxorder.a[i]); if(k==kh_end(taxmap)) continue;
      taxstat_t ts=kh_val(taxmap,k);ts._ntid=stats->_taxorder.a[i];_printtaxstats(fp,ts,utax);
    }
  } else {
    khint_t k;kh_foreach(taxmap,k) {taxstat_t ts=kh_val(taxmap,k);ts._ntid=kh_key(taxmap,k);_printtaxstats(fp,ts,utax);}
  }
}
