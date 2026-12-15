/* Included by bcf_filter.c to share its packed accessors. Both inputs are
 * quiescent. Only the private destination generation is writable. */

#ifdef DRAUGR_BCF_MERGE_BENCHMARK
#include <time.h>
#define RUN_ADD(field, amount) (bcf_fixed_merge_benchmark_counters()->field += (amount))
static uint64_t merge_clock_ns(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now))
    return 0;
  return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}
#define RUN_START(name) const uint64_t name = merge_clock_ns()
#define RUN_STOP(name, field) do {                                           \
  uint64_t end = merge_clock_ns();                                           \
  if (name && end >= name) RUN_ADD(field, end - name);                       \
} while (0)
#else
#define RUN_ADD(field, amount) ((void)0)
#define RUN_START(name) ((void)0)
#define RUN_STOP(name, field) ((void)0)
#endif

#if defined(__GNUC__) || defined(__clang__)
#define RUN_LIKELY(condition) __builtin_expect(!!(condition), 1)
#define RUN_UNLIKELY(condition) __builtin_expect(!!(condition), 0)
#else
#define RUN_LIKELY(condition) (condition)
#define RUN_UNLIKELY(condition) (condition)
#endif

/* A C*C tile contains C primary and C secondary addresses per input.
 * For owner C*C*q + C*i + j these are C*q + i and q + j*(scale+1).
 * Each address belongs to at most one tile per role. Cache by physical
 * address, so an overlap of the two roles in one tile costs one scan.
 * Decode lazily: nonfull fronts never request a backyard. */
enum { MERGE_TILE_BUCKETS = 2 * BCF53_FRONT_BACK_RATIO };
typedef struct {
  uint64_t slots[MERGE_TILE_BUCKETS];
  uint32_t values[BCF53_BACK_CAPACITY];
  uint8_t minis[BCF53_BACK_CAPACITY];
} merge_back_image_t;

typedef struct {
  uint32_t tile, used;
  uint32_t addresses[MERGE_TILE_BUCKETS];
  merge_back_image_t *images;
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  bool delta_base;
#endif
} merge_source_cache_t;

#ifdef DRAUGR_BCF_TESTING
static _Thread_local size_t merge_test_scans;
size_t bcf_test_merge_source_scans(void) { return merge_test_scans; }
#endif

static bcf_err_t merge_back_image(const bcf_filter_t *s, uint32_t owner,
                                  uint32_t address, merge_source_cache_t *cache,
                                  const merge_back_image_t **result) {
  const uint32_t C = s->cfg.front_back_ratio;
  const uint32_t tile = owner >> (2 * bcf_config_log2_ratio(&s->cfg));
  RUN_ADD(source_back_visits, 1);
  if (cache->tile != tile) {
    cache->tile = tile;
    cache->used = 0;
  }
  for (uint32_t i = 0; i < cache->used; ++i) {
    if (cache->addresses[i] == address) {
      *result = &cache->images[i];
      return BCF_OK;
    }
  }
  if (RUN_UNLIKELY(cache->used >= 2 * C || address >= s->num_back_buckets))
    return BCF_ERR_INTEGRITY;
  if (!cache->images) {
    cache->images = malloc(2 * C * sizeof(*cache->images));
    if (!cache->images)
      return BCF_ERR_ALLOC;
  }
  merge_back_image_t *image = &cache->images[cache->used];
  cache->addresses[cache->used++] = address;
  const uint8_t *p = s->back_buckets + (size_t)address * s->back_bucket_bytes;
  bcf_bucket_view_t view = bcf_bucket_view_load(p, s->back_meta_bits);
  if (RUN_UNLIKELY(view.count > s->cfg.back_capacity))
    return BCF_ERR_INTEGRITY;
#ifdef DRAUGR_BCF_TESTING
  ++merge_test_scans;
#endif
  RUN_ADD(source_back_scans, 1);
  RUN_ADD(source_back_decoded, view.count);
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  if (cache->delta_base)
    RUN_ADD(base_back_decoded, view.count);
#endif
  memset(image->slots, 0, sizeof(image->slots));
  uint32_t bit = 0, mini = 0;
  for (uint32_t i = 0; i < view.count; ++i) {
    if (RUN_UNLIKELY(!bcf_meta_view_next_occupied(&view.metadata, &bit, &mini) ||
                     mini >= s->cfg.minibuckets))
      return BCF_ERR_INTEGRITY;
    const uint32_t packed = back_read_for_filter(s, p, i);
    const uint32_t code = packed >> s->cfg.rem_bits;
    image->slots[code] |= UINT64_C(1) << i;
    image->minis[i] = (uint8_t)mini;
    image->values[i] = packed & ((UINT32_C(1) << s->cfg.rem_bits) - 1u);
  }
  *result = image;
  return BCF_OK;
}

typedef struct {
  const uint8_t *bucket;
  bcf_meta_view_t meta;
  uint32_t slot;
} merge_front_t;

typedef struct {
  const merge_back_image_t *image;
  uint64_t slots;
} merge_back_t;

typedef struct {
  uint64_t runs[2];
  merge_front_t front[2];
  merge_back_t back[4];
  unsigned backs;
} merge_sources_t;

/* A marked zero terminates a nonempty run. Its rank among zeros is the
 * mini-bucket number. Carry bit 63 into the second word before extracting
 * marks. Padding zeros cannot be marked after the final delimiter. */
static void merge_mark_runs(uint64_t runs[2], const bcf_meta_view_t *v) {
  uint64_t lo = v->lo, hi = v->hi;
  uint64_t marks[2] = {(lo << 1) & ~lo, ((hi << 1) | (lo >> 63)) & ~hi};
  unsigned base = 64u - (unsigned)__builtin_popcountll(lo);
#if defined(BCF_BMI2_DISPATCH) && defined(__BMI2__)
  runs[0] |= _pext_u64(marks[0], ~lo);
  if (marks[1]) {
    uint64_t upper = _pext_u64(marks[1], ~hi);
    if (base < 64)
      runs[0] |= upper << base;
    if (base)
      runs[1] |= upper >> (64 - base);
  }
#else
  for (unsigned w = 0; w < 2; ++w) {
    uint64_t separators = w ? ~hi : ~lo;
    for (uint64_t bits = marks[w]; bits; bits &= bits - 1) {
      uint64_t preceding = (bits & -bits) - 1u;
      unsigned m = (w ? base : 0u) +
                   (unsigned)__builtin_popcountll(separators & preceding);
      runs[m / 64] |= UINT64_C(1) << (m % 64);
    }
  }
#endif
}

static bcf_err_t merge_run_open(const bcf_filter_t *s, uint32_t owner,
                                merge_sources_t *sources, unsigned index,
                                merge_source_cache_t *cache) {
  const uint8_t *p = s->front_buckets + (size_t)owner * s->front_bucket_bytes;
  bcf_bucket_view_t view = bcf_bucket_view_load(p, s->front_meta_bits);
  uint32_t last = s->cfg.minibuckets + view.count - 1u;
  if (RUN_UNLIKELY(view.count > s->cfg.front_capacity ||
                   (last < 64 ? (view.metadata.lo >> last) | view.metadata.hi
                              : view.metadata.hi >> (last - 64))))
    return BCF_ERR_INTEGRITY;
  sources->front[index] = (merge_front_t){p, view.metadata, 0};
  merge_mark_runs(sources->runs, &view.metadata);
  if (!cache || view.count < s->cfg.front_capacity)
    return BCF_OK;
  uint32_t b[2], code[2];
  bcf_frontyard_to_backyard_hash(&s->cfg, owner, s->scale, &b[0], &b[1],
                                  &code[0], &code[1]);
  bool alias = b[0] == b[1];
  for (unsigned i = 0; i < (alias ? 1u : 2u); ++i) {
    const merge_back_image_t *image;
    bcf_err_t err = merge_back_image(s, owner, b[i], cache, &image);
    if (err != BCF_OK)
      return err;
    /* Physical slot order is mini-bucket order. Union the masks on an
     * alias so every copy occurs exactly once, including identical values. */
    uint64_t slots = image->slots[code[i]];
    if (alias)
      slots |= image->slots[code[1]];
    if (!slots)
      continue;
    sources->back[sources->backs++] = (merge_back_t){image, slots};
    for (; slots; slots &= slots - 1) {
      unsigned m = image->minis[__builtin_ctzll(slots)];
      sources->runs[m / 64] |= UINT64_C(1) << (m % 64);
    }
  }
  return BCF_OK;
}

/* MSD radix selection. Only the partition containing the cut needs another
 * bit. Equal values straddling the cut are interchangeable copies. */
static void merge_run_select(uint32_t *r, size_t n, size_t keep, uint32_t bit) {
  size_t lo = 0, hi = n;
  for (; bit && lo < keep && keep < hi; bit >>= 1) {
    size_t i = lo, j = hi;
    while (i < j) {
      if (!(r[i] & bit)) {
        ++i;
      } else {
        uint32_t tmp = r[--j];
        r[j] = r[i];
        r[i] = tmp;
      }
    }
    if (i < keep)
      lo = i;
    else
      hi = i;
  }
}

typedef struct {
  bcf_direct_merge_record_t *records;
  size_t count, capacity;
} merge_run_tail_t;

/* Each front and each of its two backyards contributes at most its
 * capacity, so LIMIT below bounds both inward-growing halves together. */
static inline void merge_split_value(uint32_t *values, size_t *low,
                                     size_t *upper, uint32_t high, uint32_t r) {
  const size_t side = (r & high) != 0;
  *upper -= side;
  values[side ? *upper : *low] = r & (high - 1u);
  *low += 1u - side;
}

enum { MERGE_SEARCH_LIMIT = 64 };
typedef struct {
  size_t scans_left;
  bool closed;
} merge_delta_search_t;

/* A blocked delta needs one slot at either choice. Search only the
 * occupied edges of the private copy and propagate a vacancy backwards.
 * Each hop exchanges equal-cost slots without changing an owner's prefix.
 * Exhausting the queue budget still routes to complete reassignment. */
static bcf_err_t merge_delta_make_room(bcf_filter_t *out, uint32_t owner,
                                        merge_delta_search_t *search) {
  enum { LIMIT = MERGE_SEARCH_LIMIT };
  struct step {
    uint32_t bucket, old;
    uint8_t parent, mini, code;
  } path[LIMIT];
  uint32_t a, b, ca, cb;
  bcf_frontyard_to_backyard_hash(&out->cfg, owner, out->scale, &a, &b, &ca, &cb);
  path[0].bucket = a;
  path[1].bucket = b;
  const unsigned roots = 1u + (a != b);
  unsigned end = roots;
  for (unsigned i = 0; i < end && end < LIMIT; ++i) {
    if (!search->scans_left)
      return BCF_ERR_FULL;
    --search->scans_left;
    uint32_t bucket = path[i].bucket;
    const uint8_t *p = out->back_buckets + (size_t)bucket * out->back_bucket_bytes;
    bcf_bucket_view_t view = bcf_bucket_view_load(p, out->back_meta_bits);
    if (view.count != out->cfg.back_capacity)
      return BCF_ERR_INTEGRITY;
    uint32_t pos = 0, m = 0;
    uint32_t seen = 0;
    for (unsigned k = 0; k < view.count && end < LIMIT; ++k) {
      if (!bcf_meta_view_next_occupied(&view.metadata, &pos, &m))
        return BCF_ERR_INTEGRITY;
      uint32_t value = back_read_for_filter(out, p, k);
      RUN_ADD(delta_examined, 1);
      uint32_t tag = value >> out->cfg.rem_bits;
      if (tag >= 2u * out->cfg.front_back_ratio)
        return BCF_ERR_INTEGRITY;
      if (seen & (1u << tag))
        continue;
      seen |= 1u << tag;
      uint32_t f;
      if (!bcf_backyard_to_front_bucket_impl(out, bucket, tag, &f))
        return BCF_ERR_INTEGRITY;
      bcf_frontyard_to_backyard_hash(&out->cfg, f, out->scale, &a, &b, &ca, &cb);
      uint32_t next = (tag & 1u) ? a : b;
      unsigned j = 0;
      while (j < end && path[j].bucket != next)
        ++j;
      if (j < end)
        continue;
      uint32_t code = (tag & 1u) ? ca : cb;
      path[end++] = (struct step){next, value, (uint8_t)i, (uint8_t)m,
                                  (uint8_t)code};
      const uint8_t *dst = out->back_buckets + (size_t)next * out->back_bucket_bytes;
      if (bucket_count(dst, out->back_meta_bits, out->cfg.minibuckets) >=
          out->cfg.back_capacity)
        continue;
      for (; j >= roots; j = path[j].parent) {
        const struct step *s = &path[j];
        uint32_t rem = s->old & ((1u << out->cfg.rem_bits) - 1u);
        uint32_t value = ((uint32_t)s->code << out->cfg.rem_bits) | rem;
        if (!remove_back_bucket(out, path[s->parent].bucket, s->mini, s->old) ||
            insert_back_bucket(out, s->bucket, s->mini, value).evict_m >= 0)
          return BCF_ERR_INTEGRITY;
        RUN_ADD(delta_moves, 1);
      }
      return BCF_OK;
    }
  }
  /* Only exhaustion below LIMIT proves a closed cut. Every resident
   * copy then has both choices in this saturated set, as does the new
   * spill. Subsequent fixed-width additions cannot reduce that demand. */
  search->closed = end < LIMIT;
  return BCF_ERR_FULL;
}

static bcf_err_t merge_run_parent(const bcf_filter_t *left,
                                  const bcf_filter_t *right, uint32_t parent,
                                  bcf_filter_t *out, merge_run_tail_t *tail,
                                  merge_source_cache_t cache[2],
                                  merge_delta_search_t *search) {
  merge_sources_t sources = {0};
  const bool split = out->expansion_level != left->expansion_level;
  bcf_err_t err = merge_run_open(left, parent, &sources, 0, tail ? cache : NULL);
  if (err == BCF_OK)
    err = merge_run_open(right, parent, &sources, 1, &cache[left != right]);
  if (RUN_UNLIKELY(err != BCF_OK))
    return err;

  const uint32_t M = out->cfg.minibuckets;
  const uint32_t high = UINT32_C(1) << out->cfg.rem_bits;
  enum { LIMIT = 2 * (BCF_MAX_FRONT_CAPACITY + 2 * BCF53_BACK_CAPACITY) };
  uint32_t values[LIMIT];
  bcf_front_pair_t front[2][BCF_MAX_FRONT_CAPACITY];
  size_t filled[2] = {0, 0};
  for (unsigned word = 0; word < 2; ++word) {
    for (uint64_t runs = sources.runs[word]; runs; runs &= runs - 1) {
      uint32_t m = 64u * word + (uint32_t)__builtin_ctzll(runs);
      size_t low = 0, upper = LIMIT;
      for (unsigned i = 0; i < 2; ++i) {
        merge_front_t *f = &sources.front[i];
        uint32_t pos = m + f->slot;
#if BCF_USE_UINT128
        __uint128_t header = f->meta.lo | ((__uint128_t)f->meta.hi << 64);
        uint64_t bits = (uint64_t)(header >> pos);
#else
        uint64_t bits = pos >= 64 ? f->meta.hi >> (pos - 64) : f->meta.lo >> pos;
        if (pos && pos < 64)
          bits |= f->meta.hi << (64 - pos);
#endif
        /* No run can contain 64 ones. The front has at most 51 slots. */
        uint32_t end = f->slot + (uint32_t)__builtin_ctzll(~bits);
        for (; f->slot < end; ++f->slot) {
          uint32_t r = front_read_element(f->bucket, left->front_meta_bits,
                                          f->slot, left->front_element_bits,
                                          left->front_data_bit_offset,
                                          left->front_bucket_bytes);
          merge_split_value(values, &low, &upper, high, r);
        }
      }
      for (unsigned i = 0; i < sources.backs; ++i) {
        merge_back_t *b = &sources.back[i];
        while (b->slots) {
          unsigned slot = (unsigned)__builtin_ctzll(b->slots);
          if (b->image->minis[slot] != m)
            break;
          merge_split_value(values, &low, &upper, high, b->image->values[slot]);
          b->slots &= b->slots - 1;
          RUN_ADD(source_back_records, 1);
        }
      }
      for (uint32_t half = 0; half <= (uint32_t)split; ++half) {
        uint32_t u = (m << split) + half, child = u >= M, mini = u - child * M;
        uint32_t *run = half ? values + upper : values;
        size_t n = half ? LIMIT - upper : low;
        size_t room = out->cfg.front_capacity - filled[child];
        size_t keep = n < room ? n : room;
        if (RUN_UNLIKELY(keep && keep < n)) {
          RUN_ADD(split_runs, 1);
          merge_run_select(run, n, keep, high >> 1);
        }
        for (size_t j = 0; j < keep; ++j)
          front[child][filled[child]++] = (bcf_front_pair_t){mini, run[j]};
        for (size_t j = keep; j < n; ++j) {
          bcf_direct_merge_record_t record = {(parent << split) + child, mini, run[j]};
          if (!tail) {
            if (!insert_to_backyard_silent(out, parent, mini, run[j])) {
              err = merge_delta_make_room(out, parent, search);
              if (err != BCF_OK)
                return err;
              if (!insert_to_backyard_silent(out, parent, mini, run[j]))
                return BCF_ERR_INTEGRITY;
            }
            continue;
          }
          if (RUN_UNLIKELY(!bcf_direct_merge_append_tail(
                  &tail->records, &tail->count, &tail->capacity, &record)))
            return BCF_ERR_ALLOC;
        }
      }
    }
  }
  for (unsigned i = 0; i < 2; ++i)
    if (filled[i])
      write_front_pairs_direct_impl(out, (parent << split) + i, front[i], filled[i]);
  return BCF_OK;
}

/* Tail records are already consecutive by owner. Endpoints retain their
 * original choice number even when two owners name a pair in reverse order. */
typedef struct {
  size_t start, demand, take0, vertex[2], edge;
  uint32_t crumb[2];
} merge_owner_t;

typedef struct {
  uint32_t bucket;
  size_t endpoint; /* twice the owner index plus the choice */
} merge_endpoint_t;

typedef struct {
  size_t begin, end, degree, remaining, local;
} merge_vertex_t;

typedef struct {
  size_t owner, demand, take_low;
  bool assigned;
} merge_edge_t;

typedef struct {
  merge_owner_t *owners;
  merge_endpoint_t *ends;
  merge_vertex_t *vertices;
  merge_edge_t *edges;
  size_t vertex_count, edge_count, bucket_count;
} merge_graph_t;

/* For dense tails, bucket numbers are already a bounded counting-sort
 * domain. Stage both numbers in the owner until its endpoints have been
 * scattered. The normal vertex pass below compacts holes in either case. */
static bcf_err_t merge_count_endpoints(merge_graph_t *g, size_t n,
                                       size_t buckets) {
  size_t *next = calloc(buckets, sizeof(*next));
  if (!next)
    return BCF_ERR_ALLOC;
  for (size_t i = 0; i < n; ++i) {
    uint32_t b = g->ends[i].bucket;
    g->owners[i / 2].vertex[i % 2] = b;
    ++next[b];
  }
  size_t pos = 0;
  for (size_t b = 0; b < buckets; ++b) {
    size_t count = next[b];
    next[b] = pos;
    pos += count;
  }
  for (size_t i = 0; i < n; ++i) {
    uint32_t b = (uint32_t)g->owners[i / 2].vertex[i % 2];
    g->ends[next[b]++] = (merge_endpoint_t){.bucket = b, .endpoint = i};
  }
  free(next);
  return BCF_OK;
}

/* Compress only active bucket numbers. Four stable byte passes keep the
 * bound linear even for sparse geometries with unreachable interior holes. */
static bcf_err_t merge_radix_endpoints(merge_graph_t *g, size_t n) {
  merge_endpoint_t *tmp = calloc(n, sizeof(*tmp));
  if (!tmp)
    return BCF_ERR_ALLOC;
  merge_endpoint_t *src = g->ends, *dst = tmp;
  for (unsigned shift = 0; shift < 32; shift += 8) {
    size_t pos[256] = {0};
    for (size_t i = 0; i < n; ++i)
      ++pos[(src[i].bucket >> shift) & 255u];
    size_t sum = 0;
    for (unsigned i = 0; i < 256; ++i) {
      size_t count = pos[i];
      pos[i] = sum;
      sum += count;
    }
    for (size_t i = 0; i < n; ++i)
      dst[pos[(src[i].bucket >> shift) & 255u]++] = src[i];
    merge_endpoint_t *swap = src;
    src = dst;
    dst = swap;
  }
  free(tmp);
  return BCF_OK;
}

static bcf_err_t merge_index_vertices(merge_graph_t *g, size_t n, size_t cap) {
  bcf_err_t status = g->bucket_count && (g->bucket_count - 1) / 2 < n
      ? merge_count_endpoints(g, n, g->bucket_count)
      : merge_radix_endpoints(g, n);
  if (status != BCF_OK)
    return status;
  const merge_endpoint_t *src = g->ends;
  for (size_t i = 0; i < n; ++i) {
    if (!i || src[i].bucket != src[i - 1].bucket)
      g->vertices[g->vertex_count++] =
          (merge_vertex_t){.begin = i, .remaining = cap, .local = SIZE_MAX};
    size_t v = g->vertex_count - 1, e = src[i].endpoint;
    g->vertices[v].end = i + 1;
    g->owners[e / 2].vertex[e % 2] = v;
  }
  return BCF_OK;
}

static size_t merge_low(const merge_owner_t *o) {
  return o->vertex[0] < o->vertex[1] ? o->vertex[0] : o->vertex[1];
}

static size_t merge_other(const merge_owner_t *o, size_t v) {
  return o->vertex[0] == v ? o->vertex[1] : o->vertex[0];
}

static bcf_err_t merge_group_edges(merge_graph_t *g, size_t groups) {
  for (size_t i = 0; i < groups; ++i) {
    merge_owner_t *o = &g->owners[i];
    size_t lo = merge_low(o), hi = merge_other(o, lo);
    merge_vertex_t *v = &g->vertices[lo];
    if (lo == hi) {
      RUN_ADD(alias_groups, 1);
      if (v->remaining < o->demand)
        return BCF_ERR_FULL;
      v->remaining -= o->demand;
      o->take0 = o->demand;
      o->edge = SIZE_MAX;
      continue;
    }
    /* At most 2C codes reach a bucket. Stable indexing puts earlier owners
     * first, so searching their incident pairs takes bounded work. */
    size_t edge = g->edge_count;
    for (size_t j = v->begin; j < v->end; ++j) {
      size_t previous = g->ends[j].endpoint / 2;
      if (previous >= i)
        break;
      merge_owner_t *p = &g->owners[previous];
      if (merge_other(p, lo) == hi) {
        edge = p->edge;
        break;
      }
    }
    if (edge == g->edge_count) {
      ++g->edge_count;
      g->edges[edge].owner = i;
      ++v->degree;
      ++g->vertices[hi].degree;
    } else {
      RUN_ADD(combined_groups, 1);
    }
    o->edge = edge;
    g->edges[edge].demand += o->demand;
  }
  return BCF_OK;
}

/* Only the first owner of a distinct pair represents it in graph walks. */
static merge_edge_t *merge_incident(const merge_graph_t *g, size_t j) {
  size_t i = g->ends[j].endpoint / 2, id = g->owners[i].edge;
  if (id == SIZE_MAX || g->edges[id].owner != i || g->edges[id].assigned)
    return NULL;
  return &g->edges[id];
}

static bcf_err_t merge_peel(merge_graph_t *g, size_t *queue) {
  size_t count = 0;
  for (size_t i = 0; i < g->vertex_count; ++i)
    if (g->vertices[i].degree == 1)
      queue[count++] = i;
  for (size_t i = 0; i < count; ++i) {
    size_t id = queue[i];
    merge_vertex_t *v = &g->vertices[id];
    if (!v->degree)
      continue;
    for (size_t j = v->begin; j < v->end; ++j) {
      merge_edge_t *edge = merge_incident(g, j);
      if (!edge)
        continue;
      /* Moving any spare demand to this leaf only frees neighbor space. */
      merge_owner_t *o = &g->owners[edge->owner];
      size_t other = merge_other(o, id);
      merge_vertex_t *u = &g->vertices[other];
      size_t here = edge->demand < v->remaining ? edge->demand : v->remaining;
      size_t there = edge->demand - here;
      if (there > u->remaining)
        return BCF_ERR_FULL;
      RUN_ADD(peeled_edges, 1);
      edge->take_low = id < other ? here : there;
      edge->assigned = true;
      v->remaining -= here;
      u->remaining -= there;
      --v->degree;
      if (--u->degree == 1)
        queue[count++] = other;
      break;
    }
    if (v->degree)
      return BCF_ERR_INTEGRITY;
  }
  return BCF_OK;
}

/* A connected core of degree two is a simple cycle after aggregation.
 * With incoming transfer x, leave as much outgoing demand as possible
 * here. The resulting transfer is max(0, x + demand - capacity). One
 * lap composes to max(K, x + total_demand - total_capacity). For a
 * nonpositive total difference the first lap from zero gives K, the
 * least fixed point. Check each local bound again starting there. */
static bcf_err_t merge_solve_cycle(merge_graph_t *g, size_t root, size_t count) {
  size_t carry = 0;
  for (unsigned lap = 0; lap < 2; ++lap) {
    size_t here = root, previous = SIZE_MAX, initial = carry;
    for (size_t i = 0; i < count; ++i) {
      merge_vertex_t *v = &g->vertices[here];
      if (carry > v->remaining)
        return BCF_ERR_FULL;
      merge_edge_t *edge = NULL;
      size_t next = SIZE_MAX;
      for (size_t j = v->begin; j < v->end; ++j) {
        merge_edge_t *candidate = merge_incident(g, j);
        if (!candidate)
          continue;
        next = merge_other(&g->owners[candidate->owner], here);
        if (next != previous) {
          edge = candidate;
          break;
        }
      }
      if (!edge)
        return BCF_ERR_INTEGRITY;
      size_t room = v->remaining - carry;
      size_t keep = room < edge->demand ? room : edge->demand;
      carry = edge->demand - keep;
      if (lap) {
        edge->take_low = here < next ? keep : carry;
        edge->assigned = true;
      }
      previous = here;
      here = next;
    }
    if (here != root || (lap && carry != initial))
      return BCF_ERR_INTEGRITY;
  }
  return BCF_OK;
}

/* Solve one connected residual core. The existing integral solver accepts
 * uniform capacities. A forced, single-choice row reserves the slots already
 * charged by aliases and peeled edges at each vertex. */
static bcf_err_t merge_solve_core(merge_graph_t *g, size_t root, size_t cap,
                                  size_t *queue) {
  size_t count = 1, rows = 0;
  bool cycle = true, fits = true;
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  size_t edge_count = 0;
#endif
  uint64_t needed = 0, available = 0;
  queue[0] = root;
  /* Use local as a provisional load while discovering the component.
   * Keep the true residual budgets intact for the exact solver. */
  g->vertices[root].local = 0;
  for (size_t i = 0; i < count; ++i) {
    size_t id = queue[i];
    merge_vertex_t *v = &g->vertices[id];
    cycle &= v->degree == 2;
    available += v->remaining;
    rows += v->remaining != cap;
    for (size_t j = v->begin; j < v->end; ++j) {
      merge_edge_t *edge = merge_incident(g, j);
      if (!edge)
        continue;
      size_t other = merge_other(&g->owners[edge->owner], id);
      merge_vertex_t *u = &g->vertices[other];
      if (u->local == SIZE_MAX) {
        u->local = 0;
        queue[count++] = other;
      }
      if (id >= other)
        continue;
      ++rows;
      needed += edge->demand;
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
      ++edge_count;
#endif
      /* An integer split that balances the free slots is already a
       * witness if every edge fits. Failure says nothing about feasibility. */
      if (fits) {
        size_t a = v->remaining - v->local, b = u->remaining - u->local;
        if (edge->demand > a + b) {
          fits = false;
          continue;
        }
        size_t spare = (a + b - edge->demand) / 2;
        size_t take = a > spare ? a - spare : 0;
        if (take > edge->demand)
          take = edge->demand;
        edge->take_low = take;
        v->local += take;
        u->local += edge->demand - take;
      }
    }
  }
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  size_t rank = edge_count + 1 - count;
  if (rank > bcf_fixed_merge_benchmark_counters()->max_cycle_rank)
    bcf_fixed_merge_benchmark_counters()->max_cycle_rank = rank;
#endif
  if (needed > available)
    return BCF_ERR_FULL;
  if (cycle) {
    RUN_ADD(simple_cycles, 1);
    return merge_solve_cycle(g, root, count);
  }
  if (fits) {
    for (size_t i = 0; i < count; ++i) {
      merge_vertex_t *v = &g->vertices[queue[i]];
      for (size_t j = v->begin; j < v->end; ++j) {
        merge_edge_t *edge = merge_incident(g, j);
        if (edge)
          edge->assigned = true;
      }
    }
    RUN_ADD(certified_cores, 1);
    return BCF_OK;
  }
  if (count > UINT32_MAX)
    return BCF_ERR_OVERFLOW;
  for (size_t i = 0; i < count; ++i)
    g->vertices[queue[i]].local = i;
  RUN_ADD(flow_calls, 1);
  RUN_START(flow_begin);
  size_t *demand = calloc(rows, sizeof(*demand));
  size_t *take = calloc(rows, sizeof(*take));
  uint32_t *a = calloc(rows, sizeof(*a)), *b = calloc(rows, sizeof(*b));
  merge_edge_t **edge_at = calloc(rows, sizeof(*edge_at));
  bcf_err_t result = BCF_ERR_ALLOC;
  if (!demand || !take || !a || !b || !edge_at)
    goto done;
  size_t k = 0;
  for (size_t i = 0; i < count; ++i) {
    size_t id = queue[i];
    merge_vertex_t *v = &g->vertices[id];
    if (v->remaining != cap) {
      a[k] = b[k] = (uint32_t)i;
      demand[k++] = cap - v->remaining;
    }
    for (size_t j = v->begin; j < v->end; ++j) {
      merge_edge_t *edge = merge_incident(g, j);
      if (!edge)
        continue;
      size_t other = merge_other(&g->owners[edge->owner], id);
      if (id < other) {
        a[k] = (uint32_t)i;
        b[k] = (uint32_t)g->vertices[other].local;
        edge_at[k] = edge;
        demand[k++] = edge->demand;
      }
    }
  }
  bcf_merge_assign_stats_t stats;
  bcf_merge_assign_status_t status = bcf_solve_two_choice_assignment(
      rows, count, cap, demand, a, b, take, &stats);
  if (status == BCF_MERGE_ASSIGN_OK) {
    for (size_t i = 0; i < rows; ++i)
      if (edge_at[i]) {
        edge_at[i]->take_low = take[i];
        edge_at[i]->assigned = true;
      }
    result = BCF_OK;
  } else if (status == BCF_MERGE_ASSIGN_INFEASIBLE) {
    result = BCF_ERR_FULL;
  } else if (status != BCF_MERGE_ASSIGN_ALLOC) {
    result = BCF_ERR_INTEGRITY;
  }
done:
  free(edge_at);
  free(b);
  free(a);
  free(take);
  free(demand);
  RUN_STOP(flow_begin, flow_ns);
  return result;
}

static bcf_err_t merge_assign_groups(merge_graph_t *g, size_t groups,
                                     size_t cap) {
  bcf_err_t status = merge_index_vertices(g, 2 * groups, cap);
  if (status != BCF_OK)
    return status;
  RUN_ADD(active_buckets, g->vertex_count);
  status = merge_group_edges(g, groups);
  if (status != BCF_OK)
    return status;
  size_t *queue = calloc(g->vertex_count, sizeof(*queue));
  if (!queue)
    return BCF_ERR_ALLOC;
  status = merge_peel(g, queue);
  for (size_t i = 0; status == BCF_OK && i < g->vertex_count; ++i)
    if (g->vertices[i].degree && g->vertices[i].local == SIZE_MAX) {
      RUN_ADD(cyclic_components, 1);
      status = merge_solve_core(g, i, cap, queue);
    }
  free(queue);
  if (status != BCF_OK)
    return status;

  for (size_t i = 0; i < groups; ++i) {
    merge_owner_t *o = &g->owners[i];
    if (o->edge == SIZE_MAX)
      continue;
    merge_edge_t *edge = &g->edges[o->edge];
    if (!edge->assigned || edge->take_low > edge->demand ||
        o->demand > edge->demand)
      return BCF_ERR_INTEGRITY;
    size_t low = o->demand < edge->take_low ? o->demand : edge->take_low;
    o->take0 = o->vertex[0] < o->vertex[1] ? low : o->demand - low;
    edge->take_low -= low;
    edge->demand -= o->demand;
  }
  return BCF_OK;
}

/* Each endpoint contributes a contiguous slice of its owner's ordered tail.
 * Interleave these slices directly into the empty private bucket. */
static bcf_err_t merge_write_backs(const merge_graph_t *g,
                                   const merge_run_tail_t *tail,
                                   bcf_filter_t *out) {
  size_t emitted = 0;
  for (size_t v = 0; v < g->vertex_count; ++v) {
    const merge_vertex_t *vertex = &g->vertices[v];
    uint32_t bucket = g->ends[vertex->begin].bucket;
    uint8_t *p = out->back_buckets + (size_t)bucket * out->back_bucket_bytes;
    size_t begin[2 * BCF53_FRONT_BACK_RATIO], end[2 * BCF53_FRONT_BACK_RATIO];
    uint32_t tags[2 * BCF53_FRONT_BACK_RATIO];
    size_t streams = 0;
    for (size_t j = vertex->begin; j < vertex->end; ++j) {
      size_t e = g->ends[j].endpoint;
      const merge_owner_t *o = &g->owners[e / 2];
      size_t first = (e & 1u) ? o->take0 : 0;
      size_t last = (e & 1u) ? o->demand : o->take0;
      if (first == last)
        continue;
      if (streams == 2 * BCF53_FRONT_BACK_RATIO || last > o->demand)
        return BCF_ERR_INTEGRITY;
      begin[streams] = o->start + first;
      end[streams] = o->start + last;
      tags[streams++] = o->crumb[e & 1u] << out->cfg.rem_bits;
    }
    uint32_t slot = 0;
    while (streams) {
      size_t i = 0;
      for (size_t j = 1; j < streams; ++j)
        if (tail->records[begin[j]].m < tail->records[begin[i]].m)
          i = j;
      const bcf_direct_merge_record_t *r = &tail->records[begin[i]++];
      if (slot >= out->cfg.back_capacity || r->m >= out->cfg.minibuckets)
        return BCF_ERR_INTEGRITY;
      uint32_t pos = r->m + slot;
      p[pos / 8] |= (uint8_t)(1u << (pos % 8));
      back_write_for_filter(out, p, slot++, tags[i] | r->r);
      if (begin[i] == end[i]) {
        --streams;
        begin[i] = begin[streams];
        end[i] = end[streams];
        tags[i] = tags[streams];
      }
    }
    emitted += slot;
  }
  return emitted == tail->count ? BCF_OK : BCF_ERR_INTEGRITY;
}

static bcf_err_t merge_place_runs(bcf_filter_t *out,
                                  const merge_run_tail_t *tail) {
  size_t groups = 1;
  for (size_t i = 1; i < tail->count; ++i)
    groups += tail->records[i].f != tail->records[i - 1].f;
  if (groups > SIZE_MAX / 2)
    return BCF_ERR_OVERFLOW;
  const size_t vertices = 2 * groups < out->num_back_buckets
      ? 2 * groups : out->num_back_buckets;
  merge_graph_t g = {
      .bucket_count = out->num_back_buckets,
      .owners = calloc(groups, sizeof(*g.owners)),
      .edges = calloc(groups, sizeof(*g.edges)),
      .vertices = calloc(vertices, sizeof(*g.vertices)),
      .ends = calloc(2 * groups, sizeof(*g.ends))};
  bcf_err_t status = BCF_ERR_ALLOC;
  if (!g.owners || !g.edges || !g.vertices || !g.ends)
    goto done;
  size_t start = 0;
  for (size_t i = 0; i < groups; ++i) {
    uint32_t owner = tail->records[start].f;
    merge_owner_t *o = &g.owners[i];
    o->start = start;
    do {
      ++start;
    } while (start < tail->count && tail->records[start].f == owner);
    o->demand = start - o->start;
    merge_endpoint_t *e = &g.ends[2 * i];
    bcf_frontyard_to_backyard_hash(&out->cfg, owner, out->scale,
                                    &e[0].bucket, &e[1].bucket,
                                    &o->crumb[0], &o->crumb[1]);
    if (e[0].bucket >= out->num_back_buckets ||
        e[1].bucket >= out->num_back_buckets) {
      status = BCF_ERR_INTEGRITY;
      goto done;
    }
    e[0].endpoint = 2 * i;
    e[1].endpoint = 2 * i + 1;
  }
  RUN_START(begin);
  status = merge_assign_groups(&g, groups, out->cfg.back_capacity);
  RUN_STOP(begin, assign_ns);
  if (status == BCF_ERR_FULL)
    RUN_ADD(infeasible_tails, 1);
  if (status == BCF_OK)
    status = merge_write_backs(&g, tail, out);
done:
  free(g.ends);
  free(g.vertices);
  free(g.edges);
  free(g.owners);
  return status;
}

static bool merge_runs_supported(const bcf_filter_t *s) {
  return s->cfg.front_capacity <= BCF_MAX_FRONT_CAPACITY &&
         s->cfg.back_capacity <= BCF53_BACK_CAPACITY &&
         s->cfg.front_back_ratio <= BCF53_FRONT_BACK_RATIO;
}

#if BCF_USE_UINT128
/* Slot position in the ordered concatenation of the two children. All
 * remainders with a clear high bit precede those with a set high bit
 * within a source run. Fill inward from both ends of that interval. */
static inline void merge_pack_slot(uint64_t image[2][9], uint32_t m, uint32_t r,
                                   uint32_t *low, uint32_t *end,
                                   uint32_t left_count, uint32_t M,
                                   uint32_t width) {
  uint32_t bit = r >> width;
  *end -= bit;
  uint32_t rank = bit ? *end : *low;
  *low += 1u - bit;
  uint32_t side = rank >= left_count;
  uint32_t slot = rank - side * left_count;
  uint32_t pos = 2 * m + bit - side * M + slot;
  uint64_t *words = image[side];
  words[pos / 64] |= bcf_metadata_word_from_le(UINT64_C(1) << (pos % 64));
  /* The last slot starts at bit 469 (36) or 454 (53/52T) at most.
   * A 32-bit access, even unaligned, stays within the 64-byte image. */
  uint32_t payload = (width == 15 ? 64u : 104u) + slot * width;
  uint8_t *p = (uint8_t *)words + payload / 8;
  uint32_t packed;
  memcpy(&packed, p, sizeof(packed));
  packed |=
      bcf_metadata_word32_from_le((r & ((1u << width) - 1)) << (payload % 8));
  memcpy(p, &packed, sizeof(packed));
}

static inline uint32_t merge_read_raw(const uint8_t *p, uint32_t i,
                                      uint32_t width) {
  if (width == 7)
    return p[13 + i];
  return p[8 + 2 * i] | ((uint32_t)p[9 + 2 * i] << 8);
}

#if defined(BCF_BMI2_DISPATCH)
/* Two adjacent runs, up to three copies. The key packs four two-bit
 * lengths (A0,A1,B0,B1), then the routing bits in A,B payload order.
 * Bits 0..6 of the result encode four unary runs. Bits 8..13 give
 * the source index of each successive payload in two-bit fields.
 * The native test reconstructs all 209 reachable entries independently. */
const uint16_t bcf_merge_blocks[2048] = {
    [0] = 0x0000, [1] = 0x0001, [2] = 0x0403, [3] = 0x2407,
    [4] = 0x0004, [5] = 0x0409, [6] = 0x2413, [8] = 0x040c,
    [9] = 0x2419, [12] = 0x241c, [16] = 0x0001, [17] = 0x0403,
    [18] = 0x2407, [20] = 0x0109, [21] = 0x1813, [24] = 0x1219,
    [32] = 0x0403, [33] = 0x2407, [36] = 0x0913, [48] = 0x2407,
    [64] = 0x0004, [65] = 0x0409, [66] = 0x2413, [68] = 0x040c,
    [69] = 0x2419, [72] = 0x241c, [80] = 0x0409, [81] = 0x2413,
    [84] = 0x2119, [96] = 0x2413, [128] = 0x040c, [129] = 0x2419,
    [132] = 0x241c, [144] = 0x2419, [192] = 0x241c, [257] = 0x0002,
    [258] = 0x0105, [259] = 0x090b, [260] = 0x0008, [261] = 0x040a,
    [262] = 0x2115, [264] = 0x0114, [265] = 0x241a, [268] = 0x092c,
    [272] = 0x0002, [273] = 0x0105, [274] = 0x090b, [276] = 0x0111,
    [277] = 0x1215, [280] = 0x0629, [288] = 0x0105, [289] = 0x090b,
    [292] = 0x0923, [304] = 0x090b, [320] = 0x0008, [321] = 0x040a,
    [322] = 0x2115, [324] = 0x0114, [325] = 0x241a, [328] = 0x092c,
    [336] = 0x040a, [337] = 0x2115, [340] = 0x0929, [352] = 0x2115,
    [384] = 0x0114, [385] = 0x241a, [388] = 0x092c, [400] = 0x241a,
    [448] = 0x092c, [514] = 0x0405, [515] = 0x180b, [517] = 0x0411,
    [518] = 0x2415, [520] = 0x0414, [521] = 0x1829, [524] = 0x182c,
    [529] = 0x0405, [530] = 0x180b, [532] = 0x010a, [533] = 0x1823,
    [536] = 0x1229, [544] = 0x0405, [545] = 0x180b, [548] = 0x0615,
    [560] = 0x180b, [577] = 0x0411, [578] = 0x2415, [580] = 0x0414,
    [581] = 0x1829, [584] = 0x182c, [592] = 0x0411, [593] = 0x2415,
    [596] = 0x211a, [608] = 0x2415, [640] = 0x0414, [641] = 0x1829,
    [644] = 0x182c, [656] = 0x1829, [704] = 0x182c, [770] = 0x0406,
    [771] = 0x120d, [773] = 0x0412, [774] = 0x2416, [776] = 0x0418,
    [777] = 0x182a, [780] = 0x1234, [785] = 0x0406, [786] = 0x120d,
    [788] = 0x0112, [789] = 0x1225, [792] = 0x1231, [800] = 0x0406,
    [801] = 0x120d, [804] = 0x0625, [816] = 0x120d, [833] = 0x0412,
    [834] = 0x2416, [836] = 0x0418, [837] = 0x182a, [840] = 0x1234,
    [848] = 0x0412, [849] = 0x2416, [852] = 0x092a, [864] = 0x2416,
    [896] = 0x0418, [897] = 0x182a, [900] = 0x1234, [912] = 0x182a,
    [960] = 0x1234, [1027] = 0x240b, [1030] = 0x2423, [1033] = 0x2429,
    [1036] = 0x242c, [1042] = 0x240b, [1045] = 0x1815, [1048] = 0x121a,
    [1057] = 0x240b, [1060] = 0x0915, [1072] = 0x240b, [1090] = 0x2423,
    [1093] = 0x2429, [1096] = 0x242c, [1105] = 0x2423, [1108] = 0x2129,
    [1120] = 0x2423, [1153] = 0x2429, [1156] = 0x242c, [1168] = 0x2429,
    [1216] = 0x242c, [1283] = 0x210d, [1286] = 0x2125, [1289] = 0x242a,
    [1292] = 0x2134, [1298] = 0x210d, [1301] = 0x1816, [1304] = 0x062a,
    [1313] = 0x210d, [1316] = 0x0925, [1328] = 0x210d, [1346] = 0x2125,
    [1349] = 0x242a, [1352] = 0x2134, [1361] = 0x2125, [1364] = 0x2131,
    [1376] = 0x2125, [1409] = 0x242a, [1412] = 0x2134, [1424] = 0x242a,
    [1472] = 0x2134, [1539] = 0x240d, [1542] = 0x2425, [1545] = 0x2431,
    [1548] = 0x2434, [1554] = 0x240d, [1557] = 0x1825, [1560] = 0x122a,
    [1569] = 0x240d, [1572] = 0x0916, [1584] = 0x240d, [1602] = 0x2425,
    [1605] = 0x2431, [1608] = 0x2434, [1617] = 0x2425, [1620] = 0x212a,
    [1632] = 0x2425, [1665] = 0x2431, [1668] = 0x2434, [1680] = 0x2431,
    [1728] = 0x2434, [1795] = 0x240e, [1798] = 0x2426, [1801] = 0x2432,
    [1804] = 0x2438, [1810] = 0x240e, [1813] = 0x1826, [1816] = 0x1232,
    [1825] = 0x240e, [1828] = 0x0926, [1840] = 0x240e, [1858] = 0x2426,
    [1861] = 0x2432, [1864] = 0x2438, [1873] = 0x2426, [1876] = 0x2132,
    [1888] = 0x2426, [1921] = 0x2432, [1924] = 0x2438, [1936] = 0x2432,
    [1984] = 0x2438,
};

static inline uint64_t merge_pack_load(const uint8_t *bucket, unsigned byte) {
  /* Empty slices may start one past the bucket. They contribute no bits. */
  unsigned start = byte < 56 ? byte : 56;
  uint64_t value;
  memcpy(&value, bucket + start, sizeof(value));
  return value >> (((byte - start) & 7u) * 8);
}

static inline __attribute__((target("bmi2"))) void merge_pack_block(
    uint64_t image[2][9], const uint8_t *a, const uint8_t *b, unsigned i,
    unsigned j, unsigned na, unsigned nb, unsigned ma, unsigned mb,
    unsigned m, unsigned left, unsigned M, unsigned width) {
  unsigned bits = width + 1, base = width == 7 ? 13 : 8;
  uint64_t x = merge_pack_load(a, base + i * (bits / 8));
  uint64_t y = merge_pack_load(b, base + j * (bits / 8));
  unsigned n = na + nb + ma + mb, shift = (na + ma) * bits;
  uint64_t values = _bzhi_u64(_bzhi_u64(x, shift) | (y << shift), n * bits);
  unsigned routes = (unsigned)_pext_u64(values, width == 7 ? 0x808080 :
                                       UINT64_C(0x800080008000));
  unsigned key = na | (ma << 2) | (nb << 4) | (mb << 6) | (routes << 8);
  unsigned entry = bcf_merge_blocks[key];
  unsigned side = m >= M / 2, slot = i + j - side * left;
  unsigned pos = 2 * m - side * M + slot;
  uint8_t *p = (uint8_t *)image[side] + pos / 8;
  uint16_t fragment;
  memcpy(&fragment, p, sizeof(fragment));
  fragment |= (uint16_t)((entry & 127u) << (pos % 8));
  memcpy(p, &fragment, sizeof(fragment));
  uint64_t payload = 0;
  for (unsigned t = 0; t < 3; ++t) {
    unsigned src = (entry >> (8 + 2 * t)) & 3u;
    payload |= ((values >> (src * bits)) & ((1u << width) - 1)) << (width * t);
  }
  unsigned off = base * 8 + slot * width;
  p = (uint8_t *)image[side] + off / 8;
  uint64_t word;
  memcpy(&word, p, sizeof(word));
  word |= _bzhi_u64(payload, width * n) << (off % 8);
  memcpy(p, &word, sizeof(word));
}
#endif

static inline bool merge_pack_parent(const uint8_t *a, const uint8_t *b,
                                     uint8_t *dst, uint32_t M,
                                     uint32_t capacity, uint32_t width) {
  bcf_bucket_view_t va = bcf_bucket_view_load(a, M + capacity);
  bcf_bucket_view_t vb = bcf_bucket_view_load(b, M + capacity);
  if (va.count >= capacity || vb.count >= capacity)
    return false;
  __uint128_t x = va.metadata.lo | ((__uint128_t)va.metadata.hi << 64);
  __uint128_t y = vb.metadata.lo | ((__uint128_t)vb.metadata.hi << 64);
  /* A canonical unary stream ends in a delimiter. A stray one past
   * the last run must never feed a zero word to ctz or index a child. */
  if ((x >> (M + va.count - 1)) || (y >> (M + vb.count - 1)))
    return false;
  /* Only the odd layout can straddle the child boundary within a run. */
  const uint32_t rank = M / 2 - 1;
  uint32_t left_count = 0;
  for (unsigned i = 0; i < 2; ++i) {
    const bcf_meta_view_t *view = i ? &vb.metadata : &va.metadata;
    if (M == 53) {
      uint32_t before, after;
      bcf_meta_view_find_adjacent_zeros(view, rank, &before, &after);
      left_count += before - rank;
      for (uint32_t j = before - rank; j < after - rank - 1; ++j)
        left_count += (i ? b : a)[13 + j] < 128;
    } else {
      left_count += bcf_meta_view_find_zero(view, rank) - rank;
    }
  }
  if (left_count > capacity || va.count + vb.count - left_count > capacity)
    return false;
  uint64_t image[2][9] = {{0}};
  uint32_t i = 0, j = 0, m = 0;
#if defined(BCF_BMI2_DISPATCH)
  const bool blocks = BCF_HAVE_BMI2_RUNTIME();
#endif
  /* Each normalized stream starts at the same mini-bucket. At most
   * M-1 empty mini-buckets can precede the next occupied run, and a
   * nonfull run contains fewer than 64 payloads. */
  while (x | y) {
    unsigned gap = (unsigned)__builtin_ctzll((uint64_t)(x | y));
    x >>= gap;
    y >>= gap;
    m += gap;
    unsigned na = (unsigned)__builtin_ctzll(~(uint64_t)x);
    unsigned nb = (unsigned)__builtin_ctzll(~(uint64_t)y);
#if defined(BCF_BMI2_DISPATCH)
    /* Keep the middle run of odd M separate. Both destination runs of
     * each source run must be in the same child as their neighbors. */
    if (blocks && m + 1 < M &&
        (m + 1 < M / 2 || m >= (M + 1) / 2)) {
      unsigned ma = (unsigned)__builtin_ctzll(~(uint64_t)(x >> (na + 1)));
      unsigned mb = (unsigned)__builtin_ctzll(~(uint64_t)(y >> (nb + 1)));
      if (na + ma + nb + mb <= 3) {
        merge_pack_block(image, a, b, i, j, na, nb, ma, mb, m, left_count, M, width);
        i += na + ma;
        j += nb + mb;
        x >>= na + ma + 2;
        y >>= nb + mb + 2;
        m += 2;
        continue;
      }
    }
#endif
    uint32_t low = i + j, end = low + na + nb;
    x >>= na + 1;
    y >>= nb + 1;
    for (unsigned stop = i + na; i < stop; ++i)
      merge_pack_slot(image, m, merge_read_raw(a, i, width), &low, &end,
                      left_count, M, width);
    for (unsigned stop = j + nb; j < stop; ++j)
      merge_pack_slot(image, m, merge_read_raw(b, j, width), &low, &end,
                      left_count, M, width);
    ++m;
  }
  memcpy(dst, image[0], 64);
  memcpy(dst + 64, image[1], 64);
  return true;
}
#endif

static bcf_err_t merge_fixed_runs(const bcf_filter_t *left,
                                  const bcf_filter_t *right,
                                  bcf_filter_t *out) {
  merge_run_tail_t tail = {0};
  merge_source_cache_t cache[2] = {0};
#ifdef DRAUGR_BCF_TESTING
  merge_test_scans = 0;
#endif
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  cache[0].delta_base = left->expansion_level == out->expansion_level;
#endif
#if BCF_USE_UINT128
  const uint32_t M = left->cfg.minibuckets;
  const bool packed =
      left->expansion_level != out->expansion_level &&
      left->front_bucket_bytes == 64 && right->front_bucket_bytes == 64 &&
      out->front_bucket_bytes == 64 &&
      (bcf_is_bcf36_front_layout(left) || bcf_is_bcf53_front_layout(left) ||
       (M == BCF52T_M && left->cfg.front_capacity == BCF52T_FRONT_CAPACITY &&
        left->cfg.rem_bits == BCF52T_REM_BITS &&
        left->front_data_bit_offset == 0));
#endif
  bcf_err_t status = BCF_OK;
  for (uint32_t f = 0; f < left->num_front_buckets; ++f) {
#if BCF_USE_UINT128
    if (packed) {
      const uint8_t *a = left->front_buckets + (size_t)f * 64,
                    *b = right->front_buckets + (size_t)f * 64;
      uint8_t *dst = out->front_buckets + (size_t)f * 128;
      const bool done =
          M == BCF36_M
              ? merge_pack_parent(a, b, dst, BCF36_M, BCF36_FRONT_CAPACITY, 15)
          : M == BCF53_M
              ? merge_pack_parent(a, b, dst, BCF53_M, BCF53_FRONT_CAPACITY, 7)
              : merge_pack_parent(a, b, dst, BCF52T_M, BCF52T_FRONT_CAPACITY,
                                  7);
      if (done) {
        RUN_ADD(packed_parents, 1);
        continue;
      }
    }
#endif
    status = merge_run_parent(left, right, f, out, &tail, cache, NULL);
    if (status != BCF_OK)
      break;
  }
  free(cache[0].images);
  free(cache[1].images);
  RUN_ADD(tail_records, tail.count);
  if (status == BCF_OK && tail.count)
    status = merge_place_runs(out, &tail);
  free(tail.records);
  return status;
}

#if BCF_USE_UINT128
/* At unchanged geometry, a fitting delta changes neither the mini-bucket
 * nor the payload width. Process incoming slots from right to left, using
 * the original separators throughout. Each displaced base slice moves
 * just once, including when several new copies share a separator. */
static inline bool merge_delta_pack(uint8_t *dst, const uint8_t *src,
                                    const bcf_bucket_view_t *base,
                                    const bcf_bucket_view_t *delta,
                                    unsigned bytes) {
  unsigned offset = bytes == 2 ? 8 : 13;
  __uint128_t header = base->metadata.lo | ((__uint128_t)base->metadata.hi << 64);
  uint64_t lo = delta->metadata.lo, hi = delta->metadata.hi;
  uint32_t end = base->count;
  for (uint32_t n = delta->count; n; --n) {
    unsigned bit;
    if (hi) {
      bit = 127u - (unsigned)__builtin_clzll(hi);
      hi ^= UINT64_C(1) << (bit - 64);
    } else {
      bit = 63u - (unsigned)__builtin_clzll(lo);
      lo ^= UINT64_C(1) << bit;
    }
    unsigned m = bit - (n - 1);
    unsigned separator = bcf_meta_view_find_zero(&base->metadata, m);
    if (RUN_UNLIKELY(separator >= base->metadata.bits || separator < m ||
                     separator - m > end))
      return false;
    unsigned slot = separator - m;
    __uint128_t mark = (__uint128_t)1 << separator;
    header = (header & (mark - 1)) | mark | ((header & ~(mark - 1)) << 1);
    uint8_t *p = dst + offset + (slot + n) * bytes;
    memmove(p, dst + offset + slot * bytes, (end - slot) * bytes);
    memcpy(p - bytes, src + offset + (n - 1) * bytes, bytes);
    end = slot;
  }
  uint64_t lower = bcf_metadata_word_from_le((uint64_t)header);
  memcpy(dst, &lower, 8);
  if (bytes == 1) {
    uint64_t upper = bcf_metadata_word_from_le((uint64_t)(header >> 64));
    memcpy(dst + 8, &upper, 5);
  }
  return true;
}
#endif

/* At unchanged geometry the old front already precedes every old spill.
 * Adding records can only lower its cutoff. Keep the old backyards in
 * place and visit just the incoming owners, in a private copy. */
bcf_err_t bcf_internal_generation_merge_delta(const bcf_filter_t *base,
                                             const bcf_filter_t *delta,
                                             size_t delta_count,
                                             bcf_filter_t *out) {
  if (!bcf_filters_merge_compatible(base, delta) ||
      !bcf_filters_merge_compatible(base, out) || base == out || delta == out ||
      !merge_runs_supported(base))
    return BCF_ERR_INVALID_PARAM;
#ifdef DRAUGR_BCF_TESTING
  if (g_bcf_test_generation_migrate_ordinal)
    return BCF_ERR_FULL;
#endif
  RUN_ADD(cloned_bytes, base->front_allocation_bytes + base->back_allocation_bytes);
  memcpy(out->front_buckets, base->front_buckets, base->front_allocation_bytes);
  memcpy(out->back_buckets, base->back_buckets, base->back_allocation_bytes);
  merge_source_cache_t cache[2] = {0};
  /* With more than one incoming copy per owner on average and a
   * graph larger than the queue, repeated short searches can cost
   * more than a complete solve. Still try the ordinary placements. */
  const bool local = delta_count <= out->num_front_buckets ||
                     out->num_back_buckets <= MERGE_SEARCH_LIMIT;
  merge_delta_search_t search = {
      .scans_left = local ? 96u + out->num_front_buckets / 32u : 0u};
  bcf_err_t status = BCF_OK;
#if BCF_USE_UINT128
  const bool aligned = !delta->expansion_level &&
      delta->front_bucket_bytes == 64 && !delta->front_data_bit_offset &&
      ((delta->front_element_bits == 16 && delta->front_meta_bits == 64) ||
       (delta->front_element_bits == 8 &&
        (delta->front_meta_bits == 104 || delta->front_meta_bits == 103)));
#endif
  for (uint32_t f = 0; f < delta->num_front_buckets; ++f) {
    const uint8_t *p = delta->front_buckets + (size_t)f * delta->front_bucket_bytes;
    bcf_bucket_view_t view = bcf_bucket_view_load(p, delta->front_meta_bits);
    if (!view.count)
      continue;
    RUN_ADD(delta_touched, 1);
#if BCF_USE_UINT128
    if (aligned && view.count < delta->cfg.front_capacity) {
      uint8_t *dst = out->front_buckets + (size_t)f * 64;
      bcf_bucket_view_t old = bcf_bucket_view_load(dst, out->front_meta_bits);
      if (old.count + view.count <= delta->cfg.front_capacity) {
        bool ok = delta->front_element_bits == 16
            ? merge_delta_pack(dst, p, &old, &view, 2)
            : merge_delta_pack(dst, p, &old, &view, 1);
        if (!ok) {
          status = BCF_ERR_INTEGRITY;
          break;
        }
        RUN_ADD(delta_packed, 1);
        continue;
      }
    }
#endif
    /* A handful of decoded inserts costs less than unpacking and
     * rebuilding the entire old front. A full delta front may also
     * own overflow and must take the complete run path. */
    if (view.count <= 8 && view.count < delta->cfg.front_capacity) {
      uint32_t pos = 0, m = 0;
      for (uint32_t slot = 0; slot < view.count; ++slot) {
        if (!bcf_meta_view_next_occupied(&view.metadata, &pos, &m) ||
            m >= delta->cfg.minibuckets) {
          status = BCF_ERR_INTEGRITY;
          break;
        }
        uint32_t r = front_read_element(p, delta->front_meta_bits, slot,
                                        delta->front_element_bits,
                                        delta->front_data_bit_offset,
                                        delta->front_bucket_bytes);
        status = bcf_internal_insert_decoded(out, f, m, r);
        if (status == BCF_ERR_FULL) {
          status = merge_delta_make_room(out, f, &search);
          if (status == BCF_OK)
            status = bcf_internal_insert_decoded(out, f, m, r);
        }
        if (status != BCF_OK)
          break;
      }
    } else {
      status = merge_run_parent(base, delta, f, out, NULL, cache, &search);
    }
    if (status != BCF_OK)
      break;
  }
  free(cache[0].images);
  free(cache[1].images);
  if (status != BCF_ERR_FULL)
    return status;
  if (search.closed) {
    RUN_ADD(infeasible_tails, 1);
    return BCF_ERR_FULL;
  }
  /* A previous spill may have to change sides. Rebuild all owners and
   * solve the complete tail in the same unpublished allocation. */
  RUN_ADD(delta_rebuilds, 1);
  memset(out->front_buckets, 0, out->front_allocation_bytes);
  memset(out->back_buckets, 0, out->back_allocation_bytes);
  return merge_fixed_runs(base, delta, out);
}

#undef RUN_ADD
#undef RUN_START
#undef RUN_STOP
#undef RUN_LIKELY
#undef RUN_UNLIKELY

#ifdef DRAUGR_BCF_TESTING
unsigned bcf_test_merge_block_entry(unsigned key) {
#if BCF_USE_UINT128 && defined(BCF_BMI2_DISPATCH)
  assert(key < 2048);
  return bcf_merge_blocks[key];
#else
  (void)key;
  return UINT32_MAX;
#endif
}

/* Feed the same small graphs as the exhaustive assignment oracle into
 * the production reduction, without manufacturing unrelated bucket data. */
bcf_err_t bcf_test_merge_run_assignment(size_t count, size_t capacity,
                                        const size_t *demand,
                                        const uint32_t *a, const uint32_t *b,
                                        size_t *take0) {
  if (count > 8)
    return BCF_ERR_INVALID_PARAM;
  merge_owner_t owners[8] = {0};
  merge_vertex_t vertices[16] = {0};
  merge_edge_t edges[8] = {0};
  merge_endpoint_t ends[16];
  merge_graph_t g = {.owners = owners, .vertices = vertices,
                     .edges = edges, .ends = ends};
  size_t n = 0;
  for (size_t i = 0; i < count; ++i) {
    take0[i] = 0;
    if (!demand[i])
      continue;
    uint32_t last = a[i] > b[i] ? a[i] : b[i];
    if (last >= g.bucket_count)
      g.bucket_count = last == UINT32_MAX ? SIZE_MAX : (size_t)last + 1;
    owners[n].start = i;
    owners[n].demand = demand[i];
    ends[2 * n] = (merge_endpoint_t){a[i], 2 * n};
    ends[2 * n + 1] = (merge_endpoint_t){b[i], 2 * n + 1};
    ++n;
  }
  bcf_err_t status = n ? merge_assign_groups(&g, n, capacity) : BCF_OK;
  if (status == BCF_OK)
    for (size_t i = 0; i < n; ++i)
      take0[owners[i].start] = owners[i].take0;
  return status;
}
#endif
