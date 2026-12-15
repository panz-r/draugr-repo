/* Last resort for mixed-width merges. Restrict changes to a connected
 * neighborhood of the blocked copy. Frozen owners keep their placements.
 * Failure, including work exhaustion, only declines this private candidate.
 * The controller still has its ordinary replay and growth policies. */
enum { XF_EDGES = 4, XF_VERTICES = XF_EDGES + 1, XF_BITS = 480,
       XF_RECORDS = 160, XF_NONE = UINT16_MAX,
       XF_COMPILE_LIMIT = 2000000, XF_SEARCH_LIMIT = 256 };

typedef struct {
  uint32_t owner, v[2], code[2], count;
  vx_compact_record_t rows[XF_RECORDS];
  /* Indexed by the charge on v[0]. Finite entries strictly decrease. */
  uint16_t right[XF_BITS + 1];
  unsigned choices, take;
} xf_edge_t;

typedef struct {
  uint32_t bucket, count;
  vx_compact_record_t rows[64];
} xf_vertex_t;

typedef struct {
  xf_edge_t edges[XF_EDGES];
  xf_vertex_t vertices[XF_VERTICES];
  unsigned ne, nv, work;
} xf_graph_t;

static unsigned xf_add_owner(xf_graph_t *g, const bcf_x_table_t *t, uint32_t f) {
  for (unsigned i = 0; i < g->ne; ++i)
    if (g->edges[i].owner == f)
      return i;
  if (g->ne == XF_EDGES)
    return XF_EDGES;
  xf_edge_t *e = &g->edges[g->ne];
  e->owner = f;
  e->count = 0;
  uint32_t b[2];
  x_map_back(t, f, b, e->code);
  for (unsigned i = 0; i < 2; ++i) {
    unsigned v = 0;
    while (v < g->nv && g->vertices[v].bucket != b[i])
      ++v;
    /* Every owner after the first shares at least one known endpoint. */
    if (v == g->nv) {
      assert(v < XF_VERTICES);
      g->vertices[g->nv++].bucket = b[i];
    }
    e->v[i] = v;
  }
  return g->ne++;
}

/* All groups before the first overflowing tie can be kept in full.
 * Promoting any omitted copies there only frees backyard space. Within
 * that tie enumerate inclusion-maximal front counts by width. The last
 * (most common) width takes every copy that still fits. Equal-width
 * occurrences remain distinct when materializing a witness. */
static bool xf_compile(const bcf_x_table_t *t, xf_edge_t *e, unsigned budget,
                       unsigned *work, uint8_t *route) {
  unsigned start = 0, end = 0, avail = budget, freq[4] = {0};
  const unsigned unit = x_stored_record_bits(t, false, 0);
  while (start < e->count) {
    unsigned cost = 0;
    end = start;
    do {
      cost += unit + e->rows[end++].length;
    } while (end < e->count && x_merge_key(e->rows[end]) == x_merge_key(e->rows[start]));
    if (cost > avail)
      break;
    avail -= cost;
    start = end;
  }
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  if (end - start > bcf_x_merge_benchmark_counters()->x_max_tie)
    bcf_x_merge_benchmark_counters()->x_max_tie = end - start;
#endif
  unsigned last = 0;
  for (unsigned i = start; i < end; ++i) {
    unsigned w = e->rows[i].length;
    if (++freq[w] > freq[last])
      last = w;
  }
  if (!route)
    memset(e->right, 0xff, sizeof(e->right));
  unsigned keep[4] = {0};
  for (;;) {
    unsigned bits = 0, kept = start;
    for (unsigned w = 0; w < 4; ++w)
      if (w != last) {
        bits += keep[w] * (unit + w);
        kept += keep[w];
      }
    if (!*work)
      return false;
    --*work;
    if (bits <= avail) {
      keep[last] = (avail - bits) / (unit + last);
      if (keep[last] > freq[last])
        keep[last] = freq[last];
      kept += keep[last];
      bits += keep[last] * (unit + last);
      bool maximal = kept == e->count || kept >= t->front_capacity;
      for (unsigned w = 0; w < 4; ++w)
        if (keep[w] < freq[w] && bits + unit + w <= avail)
          maximal = false;
      if (maximal) {
        /* One predecessor byte per sum suffices. Descending updates
         * ensure a physical occurrence is never selected twice. */
        uint64_t sums[8] = {1};
        uint8_t pred[512];
        unsigned used[4] = {0}, total = 0;
        unsigned limit = e->v[0] == e->v[1] ? 0 : budget;
        if (route)
          memset(route, 0, e->count);
        for (unsigned i = start; i < e->count; ++i) {
          unsigned w = e->rows[i].length;
          if (i < end && used[w]++ < keep[w])
            continue;
          if (route)
            route[i] = 2;
          unsigned cost = unit + w + 4;
          total += cost;
          unsigned hi = total < limit ? total : limit;
          if (*work < hi)
            return false;
          *work -= hi;
          for (int j = (int)(hi / 64); j >= 0; --j) {
            uint64_t added = sums[j] << cost;
            if (j)
              added |= sums[j - 1] >> (64 - cost);
            if (route)
              for (uint64_t bits = added & ~sums[j]; bits; bits &= bits - 1)
                pred[64 * j + __builtin_ctzll(bits)] = (uint8_t)i;
            sums[j] |= added;
          }
        }
        if (route) {
          unsigned s = e->take;
          if ((sums[s / 64] >> (s % 64) & 1u) && total == s + e->right[s]) {
            while (s) {
              unsigned i = pred[s];
              route[i] = 1;
              s -= unit + e->rows[i].length + 4;
            }
            return true;
          }
        } else {
          for (unsigned j = 0; j <= limit / 64; ++j) {
            for (uint64_t bits = sums[j]; bits; bits &= bits - 1) {
              unsigned s = j * 64 + (unsigned)__builtin_ctzll(bits);
              if (s <= limit && total - s <= budget && total - s < e->right[s])
                e->right[s] = (uint16_t)(total - s);
            }
          }
        }
      }
    }
    unsigned w = 0;
    for (; w < 4; ++w) {
      if (w != last && ++keep[w] <= freq[w])
        break;
      keep[w] = 0;
    }
    if (w == 4)
      break;
  }
  if (route)
    return false;
  unsigned best = XF_NONE;
  e->choices = 0;
  for (unsigned s = 0; s <= budget; ++s) {
    if (e->right[s] < best) {
      best = e->right[s];
      ++e->choices;
    } else {
      e->right[s] = XF_NONE;
    }
  }
  return e->choices != 0;
}

/* Given the room at v, minimize the opposite charge. */
static unsigned xf_transfer(xf_edge_t *e, unsigned v, unsigned room) {
  if (v == e->v[0]) {
    for (unsigned i = room + 1; i; --i)
      if (e->right[i - 1] != XF_NONE) {
        e->take = i - 1;
        return e->right[e->take];
      }
  } else {
    for (unsigned i = 0; i <= XF_BITS; ++i)
      if (e->right[i] <= room) {
        e->take = i;
        return i;
      }
  }
  return XF_NONE;
}

static unsigned xf_other(const xf_edge_t *e, unsigned v) {
  return e->v[0] ^ e->v[1] ^ v;
}

/* A cycle's closing charge is monotone from zero. A fixed point
 * supplies all witnesses, including for a two-edge parallel cycle. */
static bool xf_cycle(xf_graph_t *g, const unsigned *incident,
                     const unsigned *room, unsigned first) {
  unsigned closing = 0;
  while (closing <= room[first]) {
    unsigned v = first, incoming = closing, prev = 0;
    do {
      unsigned bit = incident[v] & ~prev;
      prev = bit & (0u - bit);
      xf_edge_t *e = &g->edges[__builtin_ctz(prev)];
      if (incoming > room[v])
        return false;
      incoming = xf_transfer(e, v, room[v] - incoming);
      v = xf_other(e, v);
    } while (v != first);
    if (incoming == closing)
      return true;
    closing = incoming;
  }
  return false;
}

/* Enumerate the smallest non-bridge frontier first. Deleting these
 * chords preserves connectivity and leaves a maximum-weight spanning
 * tree (weight log of frontier size) if continued through the last cycle. */
static bool xf_solve(xf_graph_t *g, unsigned mask, unsigned *room) {
  while (mask) {
    if (!g->work)
      return false;
    --g->work;
    unsigned incident[XF_VERTICES] = {0};
    for (unsigned bits = mask; bits; bits &= bits - 1) {
      unsigned i = (unsigned)__builtin_ctz(bits);
      xf_edge_t *e = &g->edges[i];
      incident[e->v[0]] |= 1u << i;
      incident[e->v[1]] |= 1u << i;
    }
    unsigned first = XF_VERTICES;
    bool cycle = true;
    for (unsigned v = 0; v < g->nv; ++v) {
      if (!incident[v])
        continue;
      if (first == XF_VERTICES || room[v] < room[first])
        first = v;
      unsigned degree = (unsigned)__builtin_popcount(incident[v]);
      if (degree == 1) {
        xf_edge_t *e = &g->edges[__builtin_ctz(incident[v])];
        unsigned other = xf_other(e, v);
        unsigned charge = xf_transfer(e, v, room[v]);
        if (charge > room[other])
          return false;
        room[other] -= charge;
        mask ^= incident[v];
        first = XF_VERTICES;
        break;
      }
      cycle &= degree == 2;
    }
    if (first == XF_VERTICES)
      continue;
    if (cycle)
      return xf_cycle(g, incident, room, first);

    unsigned chord = XF_EDGES;
    for (unsigned bits = mask; bits; bits &= bits - 1) {
      unsigned i = (unsigned)__builtin_ctz(bits);
      xf_edge_t *e = &g->edges[i];
      if (chord != XF_EDGES && e->choices >= g->edges[chord].choices)
        continue;
      unsigned reached = 1u << e->v[0], before;
      do {
        before = reached;
        for (unsigned rest = mask ^ (1u << i); rest; rest &= rest - 1) {
          xf_edge_t *a = &g->edges[__builtin_ctz(rest)];
          unsigned ends = (1u << a->v[0]) | (1u << a->v[1]);
          if (reached & ends)
            reached |= ends;
        }
      } while (before != reached);
      if (reached & (1u << e->v[1]))
        chord = i;
    }
    if (chord == XF_EDGES)
      return false;
    xf_edge_t *e = &g->edges[chord];
    for (unsigned s = 0; s <= room[e->v[0]]; ++s) {
      if (e->right[s] > room[e->v[1]])
        continue;
      unsigned next[XF_VERTICES];
      memcpy(next, room, sizeof(next));
      next[e->v[0]] -= s;
      next[e->v[1]] -= e->right[s];
      e->take = s;
      if (xf_solve(g, mask ^ (1u << chord), next))
        return true;
    }
    return false;
  }
  return true;
}

#ifdef DRAUGR_BCF_MERGE_BENCHMARK
#include <time.h>
static uint64_t xf_clock(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now))
    return 0;
  return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}
#endif

static bcf_err_t x_merge_reassign(bcf_x_table_t *t, const bcf_x_decoded_t *item) {
  X_RUN_ADD(x_searches, 1);
  xf_graph_t g;
  g.nv = g.ne = 0;
  g.work = XF_COMPILE_LIMIT;
  const unsigned budget = vx_usable_bits(&t->geometry) - t->geometry.minibuckets;
  assert(budget <= XF_BITS);
  xf_add_owner(&g, t, item->front_bucket);
  g.edges[0].rows[g.edges[0].count++] = (vx_compact_record_t){
      .minibucket = (uint8_t)item->minibucket, .low_remainder = (uint16_t)item->low_remainder,
      .extension = (uint8_t)item->extension, .length = (uint8_t)item->length};
  unsigned room[XF_VERTICES] = {0};
  for (unsigned v = 0; v < g.nv; ++v) {
    xf_vertex_t *b = &g.vertices[v];
    unsigned count;
    if (!x_merge_decode(t, x_back_const(t, b->bucket), true, b->rows, &count))
      return BCF_ERR_INTEGRITY;
    b->count = 0;
    room[v] = budget;
    for (unsigned j = 0; j < count; ++j) {
      vx_compact_record_t r = b->rows[j];
      uint32_t f;
      if (!x_backyard_to_front(t, b->bucket, r.crumb, &f))
        return BCF_ERR_INTEGRITY;
      unsigned id = xf_add_owner(&g, t, f);
      if (id == XF_EDGES) {
        b->rows[b->count++] = r;
        room[v] -= x_stored_record_bits(t, true, r.length);
      } else {
        r.crumb = 0;
        xf_edge_t *e = &g.edges[id];
        if (e->count == XF_RECORDS)
          return BCF_ERR_FULL;
        e->rows[e->count++] = r;
      }
    }
  }
  X_RUN_ADD(active_buckets, g.nv);
  unsigned mask = 0;
  for (unsigned i = 0; i < g.ne; ++i) {
    xf_edge_t *e = &g.edges[i];
    unsigned count;
    vx_compact_record_t front[64];
    if (!x_merge_decode(t, x_front_const(t, e->owner), false, front, &count))
      return BCF_ERR_INTEGRITY;
    if (count + e->count > XF_RECORDS)
      return BCF_ERR_FULL;
    memcpy(e->rows + e->count, front, count * sizeof(*front));
    e->count += count;
    x_merge_sort(e->rows, e->count);
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
    uint64_t begin = xf_clock();
#endif
    bool compiled = xf_compile(t, e, budget, &g.work, NULL);
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
    uint64_t end = xf_clock();
    if (begin && end >= begin)
      X_RUN_ADD(x_compile_ns, end - begin);
#endif
    if (!compiled)
      return BCF_ERR_FULL;
    X_RUN_ADD(x_pairs, e->choices);
    if (e->v[0] == e->v[1]) {
      e->take = 0;
      if (e->right[0] > room[e->v[0]])
        return BCF_ERR_FULL;
      room[e->v[0]] -= e->right[0];
    } else {
      mask |= 1u << i;
    }
  }
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  unsigned rank = (unsigned)__builtin_popcount(mask) + 1 - g.nv;
  if (rank > bcf_x_merge_benchmark_counters()->max_cycle_rank)
    bcf_x_merge_benchmark_counters()->max_cycle_rank = rank;
#endif
  g.work = XF_SEARCH_LIMIT;
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  uint64_t start = xf_clock();
#endif
  bool solved = xf_solve(&g, mask, room);
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  uint64_t stop = xf_clock();
  if (start && stop >= start)
    X_RUN_ADD(assign_ns, stop - start);
#endif
  if (!solved)
    return BCF_ERR_FULL;
  /* Recompute only the selected witnesses. Their total cost cannot
   * exceed the budget already consumed by full frontier construction. */
  g.work = XF_COMPILE_LIMIT;
  for (unsigned i = 0; i < g.ne; ++i) {
    xf_edge_t *e = &g.edges[i];
    uint8_t route[XF_RECORDS];
    if (!xf_compile(t, e, budget, &g.work, route))
      return BCF_ERR_INTEGRITY;
    unsigned n = 0;
    for (unsigned j = 0; j < e->count; ++j) {
      vx_compact_record_t r = e->rows[j];
      if (!route[j]) {
        e->rows[n++] = r;
      } else {
        unsigned side = route[j] - 1;
        xf_vertex_t *v = &g.vertices[e->v[side]];
        r.crumb = (uint8_t)e->code[side];
        if (v->count >= 64)
          return BCF_ERR_INTEGRITY;
        v->rows[v->count++] = r;
      }
    }
    if (!vx_encode_records_fitted(x_front(t, e->owner), &t->geometry, false,
                                  t->level, e->rows, n))
      return BCF_ERR_INTEGRITY;
  }
  for (unsigned i = 0; i < g.nv; ++i) {
    xf_vertex_t *v = &g.vertices[i];
    x_merge_sort(v->rows, v->count);
    if (!vx_encode_records_fitted(x_back(t, v->bucket), &t->geometry, true,
                                  t->level, v->rows, v->count))
      return BCF_ERR_INTEGRITY;
  }
#ifdef DRAUGR_BCF_TESTING
  ++g_bcf_x_test_events.merge_reassigned;
#endif
  X_RUN_ADD(x_reassigned, 1);
  x_count_increment(t);
  return BCF_OK;
}

#ifdef DRAUGR_BCF_TESTING
bool bcf_x_test_merge_tie(const bcf_x_table_t *t, unsigned before,
                          const uint8_t *widths, unsigned n, uint16_t *right) {
  xf_edge_t e = {.v = {0, 1}, .count = before + n};
  assert(e.count <= XF_RECORDS);
  for (unsigned i = 0; i < n; ++i) {
    e.rows[before + i].minibucket = 1;
    e.rows[before + i].length = widths[i];
  }
  unsigned budget = vx_usable_bits(&t->geometry) - t->geometry.minibuckets;
  unsigned work = XF_COMPILE_LIMIT;
  if (!xf_compile(t, &e, budget, &work, NULL))
    return false;
  memcpy(right, e.right, (budget + 1) * sizeof(*right));
  for (unsigned a = 0; a <= budget; ++a) {
    if (right[a] == XF_NONE)
      continue;
    e.take = a;
    uint8_t route[XF_RECORDS];
    work = XF_COMPILE_LIMIT;
    if (!xf_compile(t, &e, budget, &work, route))
      return false;
    unsigned bits[3] = {0}, front = 0;
    for (unsigned i = 0; i < e.count; ++i) {
      if (route[i] > 2 || (i < before && route[i]))
        return false;
      front += !route[i];
      bits[route[i]] += x_stored_record_bits(t, route[i] != 0, e.rows[i].length);
    }
    if (bits[1] != a || bits[2] != right[a] || bits[0] > budget ||
        (front < e.count && front < t->front_capacity))
      return false;
  }
  return true;
}

/* Small connected graphs with integer endpoint budgets up to eight. */
bool bcf_x_test_merge_graph(unsigned n, const uint8_t *ends, const uint8_t *limits,
                            const uint8_t *options, uint8_t *chosen) {
  xf_graph_t g = {.ne = n, .work = XF_SEARCH_LIMIT};
  unsigned room[XF_VERTICES] = {0};
  assert(n && n <= XF_EDGES);
  for (unsigned i = 0; i < n; ++i) {
    xf_edge_t *e = &g.edges[i];
    for (unsigned j = 0; j < 2; ++j) {
      unsigned v = ends[2 * i + j];
      assert(v < XF_VERTICES);
      e->v[j] = v;
      room[v] = limits[v];
      if (v >= g.nv)
        g.nv = v + 1;
    }
    memset(e->right, 0xff, sizeof(e->right));
    for (unsigned a = 0; a <= 8; ++a)
      if (options[9 * i + a] <= 8) {
        e->right[a] = options[9 * i + a];
        ++e->choices;
      }
  }
  if (!xf_solve(&g, (1u << n) - 1, room))
    return false;
  for (unsigned i = 0; i < n; ++i)
    chosen[i] = (uint8_t)g.edges[i].take;
  return true;
}
#endif
