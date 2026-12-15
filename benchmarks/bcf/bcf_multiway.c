/* Single-threaded experiment on quiescent cores. Keep construction,
 * intermediate reclamation and verification boundaries identical. */
#define _POSIX_C_SOURCE 200809L
#include "draugr/bcf_internal.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void check(bool ok, const char *what) {
  if (!ok) {
    fprintf(stderr, "bcf_multiway: %s\n", what);
    exit(2);
  }
}

static uint64_t now(void) {
  struct timespec t;
  check(!clock_gettime(CLOCK_MONOTONIC, &t), "clock");
  return UINT64_C(1000000000) * t.tv_sec + t.tv_nsec;
}

static uint64_t mix(uint64_t x) {
  x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
  return x ^ (x >> 31);
}

typedef struct {
  const bcf_config_t *cfg;
  bcf_x_profile_t profile;
  unsigned fronts;
  bool x;
} layout_t;

static void *create(layout_t l, unsigned level) {
  bcf_err_t err;
  void *p = l.x ? (void *)bcf_x_table_create(l.profile, l.fronts, level)
                : (void *)bcf_internal_target_create(l.cfg, l.fronts, level, &err);
  check(p != NULL, "allocation");
  return p;
}

static void destroy(layout_t l, void *p) {
  if (l.x)
    bcf_x_table_destroy(p);
  else
    bcf_internal_generation_destroy(p);
}

typedef struct {
  uint64_t *records;
  size_t used, capacity;
} snapshot_t;

static bool collect(uint64_t h, uint32_t length, void *ctx) {
  snapshot_t *s = ctx;
  if (s->used == s->capacity || h > (UINT64_MAX >> 2) || length > 3)
    return false;
  s->records[s->used++] = (h << 2) | length;
  return true;
}

static bool fixed_collect(uint64_t h, void *ctx) {
  return collect(h, 0, ctx);
}

static int order(const void *p, const void *q) {
  uint64_t a = *(const uint64_t *)p, b = *(const uint64_t *)q;
  return (a > b) - (a < b);
}

static void verify(layout_t l, void *out, const snapshot_t *expected) {
  snapshot_t got = {.capacity = expected->used};
  got.records = malloc(got.capacity * sizeof(*got.records));
  check(got.records != NULL, "verification scratch");
  check(l.x ? bcf_x_table_validate(out) : bcf_filter_validate(out), "invalid image");
  bcf_err_t status = l.x ? bcf_x_table_enumerate(out, collect, &got)
                         : bcf_filter_enumerate(out, fixed_collect, &got);
  check(status == BCF_OK && got.used == expected->used, "cardinality");
  qsort(got.records, got.used, sizeof(*got.records), order);
  for (size_t i = 0; i < got.used; ++i)
    check(got.records[i] == expected->records[i], "tagged multiset");
  free(got.records);
}

/* Depth-first so the tree need not hold a whole intermediate level.
 * The 16-way X tree combines pairs at the original level first. */
static bcf_err_t tree(layout_t l, void **inputs, unsigned n, unsigned level, unsigned target,
                      void **result) {
  if (n == 1) {
    *result = inputs[0];
    return BCF_OK;
  }
  void *child[2];
  unsigned half = n / 2;
  for (unsigned j = 0; j < 2; ++j) {
    bcf_err_t rc = tree(l, inputs + j * half, half, level, target > level ? target - 1 : level, &child[j]);
    if (rc != BCF_OK) {
      if (j && half > 1)
        destroy(l, child[0]);
      return rc;
    }
  }
  void *out = create(l, target);
  bcf_err_t rc = l.x ? bcf_x_table_merge_direct(child[0], child[1], out)
                     : bcf_internal_generation_merge_runs(child[0], child[1], out);
  if (half > 1) {
    destroy(l, child[0]);
    destroy(l, child[1]);
  }
  if (rc != BCF_OK)
    destroy(l, out);
  else
    *result = out;
  return rc;
}

static void trial(layout_t l, const char *name, unsigned n, unsigned level,
                  unsigned target, unsigned load, unsigned seed) {
  void *inputs[16];
  const bcf_filter_t *fixed[16];
  const bcf_x_table_t *tagged[16];
  size_t population = ((size_t)l.fronts << target) * load;
  snapshot_t want = {.capacity = population};
  want.records = malloc(population * sizeof(uint64_t));
  check(want.records != NULL, "input scratch");
  uint64_t domain = ((uint64_t)l.fronts * l.cfg->minibuckets) << l.cfg->rem_bits;
  for (unsigned j = 0; j < n; ++j) {
    void *s = inputs[j] = create(l, level);
    fixed[j] = s;
    tagged[j] = s;
    for (size_t i = j; i < population; i += n) {
      uint32_t length = level ? (uint32_t)(mix(i + seed) % (level + 1)) : 0;
      uint64_t h = mix(((uint64_t)seed << 40) + i) % (domain << length);
      bcf_err_t rc = l.x ? bcf_x_table_replay(s, h, length)
                         : bcf_internal_generation_replay(s, h);
      check(rc == BCF_OK && collect(h, length, &want), "source fill");
    }
  }
  qsort(want.records, population, sizeof(uint64_t), order);
  for (unsigned pass = 0; pass < 2; ++pass) {
    bool fused = (pass ^ seed) & 1;
    void *out = NULL;
    uint64_t start = now();
    bcf_err_t rc;
    if (fused) {
      out = create(l, target);
      rc = l.x ? bcf_x_table_merge_many(tagged, n, out)
               : bcf_internal_merge_many(fixed, n, out);
    } else {
      rc = tree(l, inputs, n, level, target, &out);
    }
    uint64_t elapsed = now() - start;
    check(rc == BCF_OK || rc == BCF_ERR_FULL, "unexpected builder error");
    if (rc == BCF_OK)
      verify(l, out, &want);
    printf("merge profile=%s inputs=%u base=%u from=%u to=%u load=%u seed=%u "
           "method=%s records=%zu status=%s ns=%" PRIu64 "\n",
           name, n, l.fronts, level, target, load, seed, fused ? "fused" : "tree",
           population, rc == BCF_OK ? "ok" : "full", elapsed);
    if (out)
      destroy(l, out);
  }
  free(want.records);
  for (unsigned j = 0; j < n; ++j)
    destroy(l, inputs[j]);
}

/* F=1024, tile q=1. The primary buckets 8..15 and secondary buckets
 * 1+17j are disjoint. Every owner has 45 X1 copies followed by d
 * larger X0/X1 copies. For d<=8 a 4/4 split (or smaller) charges
 * at most 8*4*14=448 bits to any endpoint. For d=9 even 13-bit
 * copies exceed the total 16*459 bits. */
static void tile(unsigned d, unsigned seed) {
  layout_t l = {&bcf53_config, BCF_X_PROFILE_53, 512, true};
  bcf_x_geometry_t g;
  check(bcf_x_geometry(l.profile, &g), "geometry");
  bcf_x_table_t *a = create(l, 1), *b = create(l, 1);
  const bcf_x_table_t *pair[] = {a, b};
  uint64_t records[64 * 54];
  snapshot_t want = {records, 0, 64 * 54};
  for (unsigned f = 64; f < 128; ++f) {
    uint64_t bits = mix((uint64_t)seed * 128 + f);
    for (unsigned i = 0; i < 45 + d; ++i) {
      unsigned length = i <= 45 ? 1 : i == 46 ? 0 : (unsigned)((bits >> i) & 1u);
      bcf_x_decoded_t r = {.front_bucket = f, .minibucket = i / 2,
          .low_remainder = i, .length = length, .extension = length};
      uint64_t key;
      check(bcf_x_encode(&g, l.fronts, 1, &r, &key) &&
            bcf_x_table_replay(i % 2 ? a : b, key, length) == BCF_OK &&
            collect(key, length, &want), "tile source");
    }
  }
  qsort(records, want.used, sizeof(*records), order);
  for (unsigned pass = 0; pass < 2; ++pass) {
    bool fused = (pass ^ seed) & 1;
    bcf_x_merge_benchmark_reset();
    uint64_t start = now();
    bcf_x_table_t *out = create(l, 1);
    bcf_err_t rc = fused ? bcf_x_table_merge_many(pair, 2, out)
                         : bcf_x_table_merge_direct(a, b, out);
    uint64_t ns = now() - start;
    check(rc == BCF_OK || rc == BCF_ERR_FULL, "tile merge");
    check(d < 9 || rc == BCF_ERR_FULL, "impossible tile accepted");
    check(!fused || d == 9 || rc == BCF_OK, "balanced tile rejected");
    if (rc == BCF_OK)
      verify(l, out, &want);
    printf("tile seed=%u rank=49 demand=%u method=%s ns=%" PRIu64 " status=%s",
           seed, d, fused ? "fused" : "binary", ns, rc == BCF_OK ? "ok" : "full");
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
    bcf_merge_benchmark_stats_t stats;
    bcf_x_merge_benchmark_read(&stats);
    printf(" blocked=%" PRIu64 " moves=%" PRIu64 " searches=%" PRIu64
           " repaired=%" PRIu64 " local_rank=%" PRIu64,
           stats.x_blocked, stats.x_moves, stats.x_searches,
           stats.x_reassigned, stats.max_cycle_rank);
#endif
    puts("");
    destroy(l, out);
  }
  destroy(l, a);
  destroy(l, b);
}

static unsigned number(const char *text, unsigned limit) {
  char *end;
  unsigned long n = strtoul(text, &end, 10);
  check(*text && !*end && n && n <= limit, "invalid argument");
  return (unsigned)n;
}

int main(int argc, char **argv) {
  check(argc <= 3, "usage: bcf_multiway [base-fronts 1..8192] [trials 1..100]");
  unsigned fronts = argc > 1 ? number(argv[1], 8192) : 64;
  unsigned trials = argc > 2 ? number(argv[2], 100) : 1;
  for (unsigned d = 2; d <= 9; ++d)
    for (unsigned i = 0; i < trials; ++i)
      tile(d, 42 + i);
  const bcf_config_t *cfg[] = {&bcf53_config, &bcf36_config, &bcf52t_config};
  const char *names[] = {"53","36","52T","53X","36X","52TX"};
  for (unsigned p = 0; p < 6; ++p) {
    layout_t l = {cfg[p % 3], (bcf_x_profile_t)(p % 3), fronts, p >= 3};
    bool small = p % 3 == 1;
    for (unsigned k = 2; k <= 4; ++k)
      for (unsigned i = 0; i < trials; ++i) {
        unsigned target = l.x && k == 4 ? 3 : k;
        trial(l, names[p], 1u << k, 0, target, small ? 14 : 26, 42+i);
        trial(l, names[p], 1u << k, 0, target, small ? 23 : 43, 42+i);
        if (l.x)
          trial(l, names[p], 1u << k, 3, 3, small ? 21 : 37, 42+i);
      }
  }
  return 0;
}
