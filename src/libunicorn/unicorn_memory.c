#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <errno.h>
#include "unicorn_internal.h"

/* File-backed allocations preserve the exact algorithms. The OS may evict
 * their pages under memory pressure. This is not a hard process-RSS cap. */
size_t unicorn_spill_threshold = 64ULL << 20;
#ifdef __APPLE__
#include <mach/mach.h>
#endif
static uint64_t rss_limit;
static unsigned pressure_calls, pressure_latched, projected_spill_reported;
void unicorn_set_memory_limit(uint64_t bytes)
{
  rss_limit = bytes;
  pressure_calls = pressure_latched = projected_spill_reported = 0;
}
static int current_rss(uint64_t *rss)
{
#ifdef __APPLE__
  mach_task_basic_info_data_t info;
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return -1;
  *rss = info.resident_size;
#else
  FILE *fp = fopen("/proc/self/statm", "r");
  unsigned long total, resident;
  if (!fp) return -1;
  int ok = fscanf(fp, "%lu %lu", &total, &resident) == 2;
  fclose(fp);
  long page_size = sysconf(_SC_PAGESIZE);
  if (!ok || page_size <= 0) return -1;
  *rss = (uint64_t)resident * (uint64_t)page_size;
#endif
  return 0;
}
static int latch_memory_pressure(uint64_t rss)
{
  if (rss >= rss_limit) {
    if (!__atomic_exchange_n(&pressure_latched, 1, __ATOMIC_RELAXED))
      fprintf(stderr, "[unicorn::memory] RSS spill threshold reached; growing eligible buffers and queues will use scratch disk. This is not a hard RSS cap.\n");
    return 1;
  }
  return 0;
}
/* A rank-worker decision occurs only once, so sample RSS immediately. If
 * RSS cannot be read under an active limit, use one worker conservatively. */
int unicorn_memory_pressure_now(void)
{
  if (!rss_limit) return 0;
  if (__atomic_load_n(&pressure_latched, __ATOMIC_RELAXED)) return 1;
  uint64_t rss;
  if (current_rss(&rss)) return 1;
  return latch_memory_pressure(rss);
}
int unicorn_memory_pressure(void)
{
  if (!rss_limit) return 0;
  if (__atomic_load_n(&pressure_latched, __ATOMIC_RELAXED)) return 1;
  if ((__atomic_fetch_add(&pressure_calls, 1, __ATOMIC_RELAXED) & 1023) != 0) return 0;
  uint64_t rss;
  if (current_rss(&rss)) return 0;
  return latch_memory_pressure(rss);
}
/* Return -1 if RSS is unavailable so callers can retain the size-based spill
 * policy. A projected spill does not latch pressure for later allocations. */
static int projected_memory_pressure(size_t growth)
{
  if (__atomic_load_n(&pressure_latched, __ATOMIC_RELAXED)) return 1;
  uint64_t rss;
  if (current_rss(&rss)) return -1;
  if (latch_memory_pressure(rss)) return 1;
  if ((uint64_t)growth < rss_limit - rss) return 0;
  if (!__atomic_exchange_n(&projected_spill_reported, 1, __ATOMIC_RELAXED))
    fprintf(stderr, "[unicorn::memory] Buffer growth would exceed the soft RSS limit; spilling this allocation to scratch.\n");
  return 1;
}
static int disk_allocation(size_t size, size_t growth)
{
  if (!rss_limit) return size >= unicorn_spill_threshold;
  if (size < 65536 && size < unicorn_spill_threshold) return 0;
  int pressure = projected_memory_pressure(growth);
  return pressure < 0 ? size >= unicorn_spill_threshold :
         size >= 65536 && pressure;
}
typedef union {
  max_align_t alignment;
  struct { size_t size; FILE *file; } value;
} memory_header_t;

static char *temporary_directory;
int unicorn_set_temp_directory(const char *path)
{
  if (!path) return 0;
  struct stat info;
  if (stat(path, &info) || !S_ISDIR(info.st_mode) || access(path, W_OK|X_OK)) return -1;
  char *copy = strdup(path);
  if (!copy) return -1;
  free(temporary_directory); temporary_directory = copy;
  return 0;
}

FILE *unicorn_tmpfile(void)
{
  const char *directory = temporary_directory ? temporary_directory : getenv("TMPDIR");
  if (!directory || !*directory) directory = "/tmp";
  size_t length = strlen(directory);
  if (length > SIZE_MAX - 24) return NULL;
  char *path = malloc(length + 24);
  if (!path) return NULL;
  snprintf(path, length + 24, "%s/unicorn-XXXXXX", directory);
  int fd = mkstemp(path);
  if (fd < 0) { free(path); return NULL; }
  unlink(path); free(path);
  FILE *file = fdopen(fd, "w+b");
  if (!file) close(fd);
  return file;
}

void *unicorn_mem_alloc(void *context, size_t size, int clear)
{
  if (!context) return clear ? calloc(1, size) : malloc(size);
  if (size > SIZE_MAX - sizeof(memory_header_t)) return NULL;
  size_t total = sizeof(memory_header_t) + size;
  memory_header_t *h;
  if (disk_allocation(size, size)) {
    FILE *file = unicorn_tmpfile();
    if (!file) return NULL;
    if ((uint64_t)total > INT64_MAX || ftruncate(fileno(file), (off_t)total)) {
      fclose(file); return NULL;
    }
    h = mmap(NULL, total, PROT_READ|PROT_WRITE, MAP_SHARED, fileno(file), 0);
    if (h == MAP_FAILED) { fclose(file); return NULL; }
    h->value.file = file;
  } else {
    h = clear ? calloc(1, total) : malloc(total);
    if (!h) return NULL;
    h->value.file = NULL;
  }
  h->value.size = size;
  return h + 1;
}

void unicorn_mem_free(void *context, void *pointer)
{
  if (!pointer) return;
  if (!context) { free(pointer); return; }
  memory_header_t *h = (memory_header_t *)pointer - 1;
  FILE *file = h->value.file;
  size_t total = sizeof(*h) + h->value.size;
  if (file) { munmap(h, total); fclose(file); }
  else free(h);
}

void *unicorn_mem_resize(void *context, void *pointer, size_t size)
{
  if (!context) return realloc(pointer, size);
  if (!pointer) return unicorn_mem_alloc(context, size, 0);
  if (size > SIZE_MAX - sizeof(memory_header_t)) return NULL;
  memory_header_t *old = (memory_header_t *)pointer - 1;
  size_t old_size = old->value.size, total = sizeof(*old) + size;
  FILE *file = old->value.file;
  if (file) {
    if (size == old_size) return pointer;
    /* Vectors/hash tables only grow. Supporting shrink by allocating a new
     * buffer avoids truncating a still-mapped region. */
    if (size > old_size) {
      if ((uint64_t)total > INT64_MAX || ftruncate(fileno(file), (off_t)total)) return NULL;
      memory_header_t *h = mmap(NULL, total, PROT_READ|PROT_WRITE, MAP_SHARED, fileno(file), 0);
      if (h == MAP_FAILED) return NULL;
      munmap(old, sizeof(*old) + old_size);
      h->value.size = size;
      h->value.file = file;
      return h + 1;
    }
  } else if (!disk_allocation(size, size > old_size ? size - old_size : 0)) {
    memory_header_t *h = realloc(old, total);
    if (!h) return NULL;
    h->value.size = size;
    return h + 1;
  }
  void *result = unicorn_mem_alloc(context, size, 0);
  if (!result) return NULL;
  memcpy(result, pointer, size < old_size ? size : old_size);
  unicorn_mem_free(context, pointer);
  return result;
}

int unicorn_record_write(FILE *fp, const bam1_t *b)
{
  return fwrite(&b->core, sizeof(b->core), 1, fp) != 1 ||
         fwrite(&b->l_data, sizeof(b->l_data), 1, fp) != 1 ||
         fwrite(b->data, 1, b->l_data, fp) != (size_t)b->l_data ? -1 : 0;
}
int unicorn_record_read(FILE *fp, bam1_t *b)
{
  int32_t size;
  if (fread(&b->core, sizeof(b->core), 1, fp) != 1 ||
      fread(&size, sizeof(size), 1, fp) != 1 || size < 0) return -1;
  if ((uint32_t)size > b->m_data) {
    uint8_t *data = realloc(b->data, size);
    if (!data) return -1;
    b->data = data; b->m_data = size;
  }
  b->l_data = size;
  return fread(b->data, 1, size, fp) == (size_t)size ? 0 : -1;
}

/* Full names resolve hash collisions exactly. Stable arenas allow the name
 * table and the strings themselves to spill without dangling string pointers. */
KHASHL_SET_INIT(static, exact_names_t, exact_names, const char *, kh_hash_str, kh_eq_str)
/* A second mixer decorrelates run-wide insertion from source-set bucket order. */
static khint_t readunion_hash_str(const char *name)
{
  return kh_hash_uint32(kh_hash_str(name));
}
KHASHL_CMAP_INIT(static, exact_status_t, exact_status, const char *, uint8_t, readunion_hash_str, kh_eq_str)
KHASHL_CMAP_INIT(static, exact_index_t, exact_index, const char *, uint64_t, readunion_hash_str, kh_eq_str)
/* The cached-map macro omits init2; retain the managed spill allocator. */
static exact_status_t *exact_status_init2(void *km)
{
  return exact_status_cm_init2(km);
}
static exact_index_t *exact_index_init2(void *km)
{
  return exact_index_cm_init2(km);
}
typedef struct name_chunk {
  struct name_chunk *next;
  char *data;
  size_t used, capacity;
  int mapped;
} name_chunk_t;
struct unicorn_readindex {
  exact_index_t *names;
  name_chunk_t *chunks;
  size_t heap_bytes;
  uint64_t next_id;
};
struct unicorn_readset {
  u64set_t *ids;
  exact_names_t *names;
  name_chunk_t *chunks;
  size_t heap_bytes;
};

/* Grouped input can use exact sequential IDs; other orders retain full names
 * so distinct reads remain distinct even when their hashes collide. */
unicorn_readset_t *unicorn_readset_new(int grouped)
{
  unicorn_readset_t *set = calloc(1, sizeof(*set));
  if (!set) return NULL;
  if (grouped) set->ids = u64set_init2(&unicorn_spill_threshold);
  else set->names = exact_names_init2(&unicorn_spill_threshold);
  if (!set->ids && !set->names) { free(set); return NULL; }
  return set;
}

uint64_t unicorn_readset_size(const unicorn_readset_t *set)
{
  return !set ? 0 : set->ids ? kh_size(set->ids) : kh_size(set->names);
}

static char *arena_name(name_chunk_t **chunks, size_t *heap_bytes, const char *name)
{
  size_t length = strlen(name) + 1;
  name_chunk_t *chunk = *chunks;
  if (!chunk || length > chunk->capacity - chunk->used) {
    size_t capacity = chunk ? chunk->capacity * 2 : 256;
    if (capacity > (1ULL<<20)) capacity = 1ULL<<20;
    if (capacity < length) capacity = length;
    chunk = calloc(1, sizeof(*chunk));
    if (!chunk) return NULL;
    chunk->capacity = capacity;
    int pressure = rss_limit ? projected_memory_pressure(capacity) : -1;
    int default_policy = !rss_limit || pressure < 0;
    if (pressure > 0 || (default_policy &&
        (capacity > unicorn_spill_threshold ||
         *heap_bytes > unicorn_spill_threshold - capacity))) {
      size_t minimum = pressure > 0 ? (64ULL<<10) : (64ULL<<20);
      if (chunk->capacity < minimum) chunk->capacity = minimum;
      FILE *file = unicorn_tmpfile();
      if (!file) { free(chunk); return NULL; }
      if (ftruncate(fileno(file), chunk->capacity)) { fclose(file); free(chunk); return NULL; }
      chunk->data = mmap(NULL, chunk->capacity, PROT_READ|PROT_WRITE, MAP_SHARED, fileno(file), 0);
      fclose(file); /* A fixed mapping stays valid without an open descriptor. */
      if (chunk->data == MAP_FAILED) { free(chunk); return NULL; }
      chunk->mapped = 1;
    } else {
      chunk->data = malloc(capacity);
      if (!chunk->data) { free(chunk); return NULL; }
      *heap_bytes += capacity;
    }
    chunk->next = *chunks; *chunks = chunk;
  }
  char *result = chunk->data + chunk->used;
  memcpy(result, name, length); chunk->used += length;
  return result;
}

unicorn_readindex_t *unicorn_readindex_new(void)
{
  unicorn_readindex_t *index = calloc(1, sizeof(*index));
  if (!index) return NULL;
  index->names = exact_index_init2(&unicorn_spill_threshold);
  if (!index->names) { free(index); return NULL; }
  return index;
}

uint64_t unicorn_readindex_size(const unicorn_readindex_t *index)
{
  return index ? index->next_id : 0;
}

int unicorn_readindex_get(unicorn_readindex_t *index, const char *name,
                          uint64_t *id)
{
  if (!index || !name || !id) return -1;
  khint_t k = exact_index_get(index->names, name);
  if (k != kh_end(index->names)) {
    *id = kh_val(index->names, k);
    return 0;
  }
  if (index->next_id == UINT64_MAX || kh_size(index->names) >= (3ULL<<29))
    return -1;
  char *stored = arena_name(&index->chunks, &index->heap_bytes, name);
  if (!stored) return -1;
  int absent;
  k = exact_index_put(index->names, stored, &absent);
  if (absent < 0) return -1;
  if (absent) kh_val(index->names, k) = index->next_id++;
  *id = kh_val(index->names, k);
  return 0;
}

int unicorn_readset_add(unicorn_readset_t *set, const char *name, uint64_t id)
{
  if (!set) return -1;
  int absent;
  if (set->ids) {
    if (kh_size(set->ids) >= (3ULL<<29)) {
      if (u64set_get(set->ids, id) != kh_end(set->ids)) return 0;
      return -1;
    }
    u64set_put(set->ids, id, &absent);
    return absent < 0 ? -1 : absent;
  }
  if (exact_names_get(set->names, name) != kh_end(set->names)) return 0;
  if (kh_size(set->names) >= (3ULL<<29)) return -1;
  char *stored = arena_name(&set->chunks, &set->heap_bytes, name);
  if (!stored) return -1;
  exact_names_put(set->names, stored, &absent);
  return absent < 0 ? -1 : absent;
}

static void free_name_chunks(name_chunk_t *chunk)
{
  while (chunk) {
    name_chunk_t *next = chunk->next;
    if (chunk->mapped) munmap(chunk->data, chunk->capacity);
    else free(chunk->data);
    free(chunk); chunk = next;
  }
}

void unicorn_readindex_free(unicorn_readindex_t *index)
{
  if (!index) return;
  exact_index_destroy(index->names);
  free_name_chunks(index->chunks);
  free(index);
}

void unicorn_readset_free(unicorn_readset_t *set)
{
  if (!set) return;
  u64set_destroy(set->ids); exact_names_destroy(set->names);
  free_name_chunks(set->chunks);
  free(set);
}

/* Merge exact identities for run-wide totals without reducing names to hashes. */
int unicorn_readset_merge(unicorn_readset_t *destination, const unicorn_readset_t *source,
                          const char *label)
{
  if (!destination || !source || !!destination->ids != !!source->ids) return -1;
  if (destination == source) return 0;
  khint_t k;
  if (source->ids) {
    kh_foreach(source->ids, k)
      if (unicorn_readset_add(destination, NULL, kh_key(source->ids, k)) < 0) return -1;
  } else {
    uint64_t processed = 0, total = kh_size(source->names);
    int report = VERBOSE;
    struct timespec last = {0}, now;
    if (report) clock_gettime(CLOCK_MONOTONIC, &last);
    kh_foreach(source->names, k) {
      if (unicorn_readset_add(destination, kh_key(source->names, k), 0) < 0) return -1;
      if (report && (++processed & 16383U) == 0) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - last.tv_sec >= 60) {
          fprintf(stderr, "[unicorn::readset] %s: merged %"PRIu64"/%"PRIu64
                          " names; union has %"PRIu64" distinct names\n",
                  label ? label : "union", processed, total,
                  unicorn_readset_size(destination));
          last = now;
        }
      }
    }
  }
  return 0;
}

/* One exact run-wide name table records whether any passing taxon contains a
 * read. Taxon readsets remain unchanged and can be released independently. */
struct unicorn_readunion {
  exact_status_t *names;
  name_chunk_t *chunks;
  size_t heap_bytes;
  uint8_t *id_states;
  uint64_t id_count;
  uint64_t seen;
  uint64_t passed;
};

unicorn_readunion_t *unicorn_readunion_new(void)
{
  unicorn_readunion_t *union_names = calloc(1, sizeof(*union_names));
  if (!union_names) return NULL;
  union_names->names = exact_status_init2(&unicorn_spill_threshold);
  if (!union_names->names) { free(union_names); return NULL; }
  return union_names;
}

/* Two bits per exact read ID: unseen, seen, or present in a passing taxon. */
unicorn_readunion_t *unicorn_readunion_new_ids(uint64_t count)
{
  if (count > (uint64_t)SIZE_MAX - 3) return NULL;
  unicorn_readunion_t *union_ids = calloc(1, sizeof(*union_ids));
  if (!union_ids) return NULL;
  size_t bytes = ((size_t)count + 3) / 4;
  union_ids->id_states = unicorn_mem_alloc(&unicorn_spill_threshold,
                                           bytes ? bytes : 1, 1);
  if (!union_ids->id_states) { free(union_ids); return NULL; }
  union_ids->id_count = count;
  return union_ids;
}

void unicorn_readunion_free(unicorn_readunion_t *union_names)
{
  if (!union_names) return;
  if (union_names->names) exact_status_destroy(union_names->names);
  unicorn_mem_free(&unicorn_spill_threshold, union_names->id_states);
  free_name_chunks(union_names->chunks);
  free(union_names);
}

uint64_t unicorn_readunion_size(const unicorn_readunion_t *union_names)
{
  return !union_names ? 0 : union_names->id_states ? union_names->seen :
         kh_size(union_names->names);
}

uint64_t unicorn_readunion_passed(const unicorn_readunion_t *union_names)
{
  return union_names ? union_names->passed : 0;
}

static int readunion_add(unicorn_readunion_t *union_names, const char *name,
                         int passes)
{
  khint_t k = exact_status_get(union_names->names, name);
  if (k != kh_end(union_names->names)) {
    if (passes && !kh_val(union_names->names, k)) {
      kh_val(union_names->names, k) = 1;
      ++union_names->passed;
    }
    return 0;
  }
  if (kh_size(union_names->names) >= (3ULL<<29)) return -1;
  char *stored = arena_name(&union_names->chunks, &union_names->heap_bytes,
                            name);
  if (!stored) return -1;
  int absent;
  k = exact_status_put(union_names->names, stored, &absent);
  if (absent < 0) return -1;
  if (absent) kh_val(union_names->names, k) = 0;
  if (passes && !kh_val(union_names->names, k)) {
    kh_val(union_names->names, k) = 1;
    ++union_names->passed;
  }
  return 0;
}

static int readunion_add_id(unicorn_readunion_t *union_ids, uint64_t id,
                            int passes)
{
  if (id >= union_ids->id_count) return -1;
  uint8_t *byte = &union_ids->id_states[id >> 2];
  unsigned shift = (unsigned)(id & 3) * 2;
  unsigned old = (*byte >> shift) & 3U;
  if (!old) {
    ++union_ids->seen;
    if (passes) ++union_ids->passed;
    *byte |= (uint8_t)((passes ? 3U : 1U) << shift);
  } else if (passes && old != 3U) {
    ++union_ids->passed;
    *byte |= (uint8_t)(3U << shift);
  }
  return 0;
}

int unicorn_readunion_merge(unicorn_readunion_t *union_names,
                            const unicorn_readset_t *source, int passes,
                            const char *label)
{
  if (!union_names || !source || (!!source->ids != !!union_names->id_states))
    return -1;
  if (source->ids) {
    khint_t k;
    kh_foreach(source->ids, k)
      if (readunion_add_id(union_names, kh_key(source->ids, k), passes))
        return -1;
    return 0;
  }
  uint64_t processed = 0, total = kh_size(source->names);
  int report = VERBOSE;
  struct timespec last = {0}, now;
  if (report) clock_gettime(CLOCK_MONOTONIC, &last);
  khint_t k;
  kh_foreach(source->names, k) {
    if (readunion_add(union_names, kh_key(source->names, k), passes)) return -1;
    if (report && (++processed & 16383U) == 0) {
      clock_gettime(CLOCK_MONOTONIC, &now);
      if (now.tv_sec - last.tv_sec >= 60) {
        fprintf(stderr, "[unicorn::readset] %s: merged %"PRIu64"/%"PRIu64
                        " names; union has %"PRIu64" distinct, %"PRIu64" passed\n",
                label ? label : "union", processed, total,
                unicorn_readunion_size(union_names), union_names->passed);
        last = now;
      }
    }
  }
  return 0;
}
