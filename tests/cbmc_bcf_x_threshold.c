/* Production reference-count boundaries. Unlike the compact operation
 * fixtures, these use full 512/511-bit buckets and maximum-width fit counts.
 * Concrete qualification slices include selected nonzero low-remainder
 * boundaries; they are not a theorem over every legal packed partition.
 * No result or post-normalization property is assumed. */
#include "draugr/bcf_internal.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Construct the input directly from the specified unary/tag/payload layout.
 * This avoids proving a quadratic sequence of setup insertions before the
 * operation under test. Native execution also checks every image against the
 * production encoder; the operation oracle decodes and checks both states. */
static void threshold_put(uint8_t image[64], unsigned bit, unsigned width,
                           uint32_t value) {
  assert(bit <= 512u && width <= 512u - bit && width <= 32u);
  for (unsigned i = 0; i < width; ++i)
    if ((value >> i) & 1u)
      image[(bit + i) / 8u] |= (uint8_t)(1u << ((bit + i) % 8u));
}

static bool threshold_encode(bcf_x_profile_t profile, bool back,
    unsigned level, const bcf_x_record_t *records, unsigned count,
    uint8_t image[64]) {
  const unsigned mini = profile == BCF_X_PROFILE_36 ? 36u :
      profile == BCF_X_PROFILE_52T ? 52u : 53u;
  const unsigned low = (profile == BCF_X_PROFILE_36 ? 16u : 8u) - level;
  const unsigned tags = level == 0u ? 0u : level == 1u ? 1u : 2u;
  unsigned payload = mini + count + count * tags;
  memset(image, 0, 64u);
  for (unsigned i = 0; i < count; ++i) {
    const bcf_x_record_t *r = &records[i];
    assert(r->minibucket < mini && r->length <= level &&
           r->low_remainder < (1u << low) &&
           r->extension < (1u << r->length) && r->crumb < 16u);
    assert(i == 0u || records[i - 1u].minibucket < r->minibucket ||
           (records[i - 1u].minibucket == r->minibucket &&
            records[i - 1u].low_remainder <= r->low_remainder));
    threshold_put(image, i + r->minibucket, 1u, 1u);
    threshold_put(image, mini + count + i * tags, tags, r->length);
    unsigned width = low + r->length + (back ? 4u : 0u);
    uint32_t packed = r->low_remainder | (r->extension << low);
    if (back) packed |= r->crumb << (low + r->length);
    threshold_put(image, payload, width, packed);
    payload += width;
  }
  assert(payload <= (profile == BCF_X_PROFILE_52T ? 511u : 512u));
#ifndef __CPROVER__
  uint8_t actual[64];
  assert(bcf_x_test_tiny_encode_bucket(profile, back, level, records, count, actual));
  assert(memcmp(image, actual, 64u) == 0);
#endif
  return true;
}

/* Independent decoded-state predicate used by every full-threshold operation
 * fixture. It deliberately does not call the production validator: exact
 * complete-image comparisons check identity and placement, while this callback
 * checks the lexicographic front-prefix, ownership and bit budgets directly.
 */
typedef struct {
  uint32_t bits[2][8], front_count[8], records;
  uint32_t minimum_back[8], maximum_front[8];
  bool have_back[8], have_front[8];
  unsigned level, remainder_bits, mini, usable;
} threshold_partition_t;

static uint32_t threshold_pair(const bcf_x_record_t *record) {
  return (record->minibucket << 16u) | record->low_remainder;
}

static bool threshold_collect_partition(uint32_t owner, bool back,
    uint32_t bucket, const bcf_x_record_t *record, void *opaque) {
  threshold_partition_t *partition = opaque;
  const unsigned low_bits = partition->remainder_bits - partition->level;
  assert(owner < 8u && bucket < 8u && record->minibucket < partition->mini &&
         record->length <= partition->level &&
         record->low_remainder < (1u << low_bits) &&
         record->extension < (1u << record->length) && record->crumb < 16u);
  const unsigned yard = back ? 1u : 0u;
  partition->bits[yard][bucket] += 1u +
      (partition->level == 0u ? 0u : partition->level == 1u ? 1u : 2u) +
      low_bits + record->length + (back ? 4u : 0u);
  ++partition->records;
  const uint32_t pair = threshold_pair(record);
  if (back) {
    if (!partition->have_back[owner] || pair < partition->minimum_back[owner])
      partition->minimum_back[owner] = pair;
    partition->have_back[owner] = true;
  } else {
    if (!partition->have_front[owner] || pair > partition->maximum_front[owner])
      partition->maximum_front[owner] = pair;
    partition->have_front[owner] = true;
    ++partition->front_count[owner];
  }
  return true;
}

static void threshold_check_partition(bcf_x_profile_t profile,
    bcf_x_test_tiny_table_t *table, const bcf_x_geometry_t *geometry) {
  threshold_partition_t partition = {
      .level = table->level,
      .remainder_bits = geometry->base_remainder_bits,
      .mini = geometry->minibuckets,
      .usable = profile == BCF_X_PROFILE_52T ? 511u : 512u};
  assert(bcf_x_test_tiny_enumerate_locations(profile, table,
      threshold_collect_partition, &partition) == BCF_OK);
  assert(partition.records == table->count);
  for (unsigned i = 0u; i < 8u; ++i) {
    assert(geometry->minibuckets + partition.bits[0][i] <= partition.usable);
    assert(geometry->minibuckets + partition.bits[1][i] <= partition.usable);
    if (partition.have_back[i]) {
      assert(partition.have_front[i]);
      assert(partition.front_count[i] >= table->front_capacity);
      assert(partition.maximum_front[i] <= partition.minimum_back[i]);
    }
  }
}

/* The native qualification executable checks this after every full-threshold
 * operation. Formal runs enable the same independent walk only for the new
 * nonzero-remainder cases, keeping pre-existing compact slices within their
 * established object-model budget. */
#if !defined(__CPROVER__) || defined(BCF_THRESHOLD_PARTITION_CHECK)
#define threshold_check_partition_enabled(profile, table, geometry) \
  threshold_check_partition((profile), (table), (geometry))
#else
#define threshold_check_partition_enabled(profile, table, geometry) ((void)0)
#endif

typedef struct {
  uint32_t counts[2][8], bits[2][8], front_count[8];
  uint32_t minimum_back[8], maximum_front[8];
  uint32_t filler, special, foreign, tied;
  uint32_t level, remainder_bits, mini, usable, tag, extension;
} threshold_oracle_t;

static bool threshold_collect(uint32_t owner, bool back, uint32_t bucket,
    const bcf_x_record_t *r, void *opaque) {
  threshold_oracle_t *o = opaque;
  assert(owner < 8u && bucket < 8u && r->length <= o->level);
  assert(r->minibucket < o->mini);
  assert(r->low_remainder < (1u << (o->remainder_bits - o->level)));
  assert(r->extension < (1u << r->length));
  if (owner == 0u) {
    if (r->minibucket == 0u && r->low_remainder == 0u &&
        r->length == 0u && r->extension == 0u) ++o->filler;
    else if (r->minibucket == 0u && r->low_remainder == 0u &&
             r->length == o->tag && r->extension == o->extension) ++o->tied;
    else {
      assert(r->minibucket == 1u && r->low_remainder == 0u &&
             r->length == o->tag && r->extension == o->extension);
      ++o->special;
    }
  } else {
    assert(owner == 1u && r->minibucket == 0u && r->low_remainder == 0u &&
           r->length == 0u && r->extension == 0u);
    ++o->foreign;
  }
  const unsigned yard = back ? 1u : 0u;
  ++o->counts[yard][bucket];
  o->bits[yard][bucket] += 1u + (o->level == 0u ? 0u : o->level == 1u ? 1u : 2u)
      + o->remainder_bits - o->level + r->length + (back ? 4u : 0u);
  if (back) {
    if (r->minibucket < o->minimum_back[owner])
      o->minimum_back[owner] = r->minibucket;
  } else {
    ++o->front_count[owner];
    if (r->minibucket > o->maximum_front[owner])
      o->maximum_front[owner] = r->minibucket;
  }
  return true;
}

static void threshold_check(bcf_x_profile_t profile,
    bcf_x_test_tiny_table_t *table, const bcf_x_geometry_t *geometry,
    unsigned filler, unsigned special, unsigned foreign, unsigned extension,
    unsigned tied) {
  threshold_check_partition_enabled(profile, table, geometry);
  threshold_oracle_t oracle = {.level = table->level,
      .remainder_bits = geometry->base_remainder_bits,
      .mini = geometry->minibuckets,
      .usable = profile == BCF_X_PROFILE_52T ? 511u : 512u,
      .tag = table->level, .extension = extension};
  for (unsigned i = 0u; i < 8u; ++i) oracle.minimum_back[i] = UINT32_MAX;
  assert(bcf_x_test_tiny_enumerate_locations(profile, table,
                                            threshold_collect, &oracle) == BCF_OK);
  assert(oracle.filler == filler && oracle.special == special &&
         oracle.foreign == foreign && oracle.tied == tied &&
         table->count == filler + special + foreign + tied);
  for (unsigned i = 0u; i < 8u; ++i) {
    assert(geometry->minibuckets + oracle.bits[0][i] <= oracle.usable);
    assert(geometry->minibuckets + oracle.bits[1][i] <= oracle.usable);
    if (oracle.minimum_back[i] != UINT32_MAX) {
      assert(oracle.front_count[i] >= table->front_capacity);
      assert(oracle.maximum_front[i] <= oracle.minimum_back[i]);
    }
  }
}

static void threshold_case(bcf_x_profile_t profile, unsigned level,
                           unsigned extra, bool shared, unsigned extension,
                           bool tied) {
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  const unsigned usable = profile == BCF_X_PROFILE_52T ? 511u : 512u;
  const unsigned tags = level == 0u ? 0u : level == 1u ? 1u : 2u;
  const unsigned threshold = (usable - geometry.minibuckets) /
      (1u + tags + geometry.base_remainder_bits);
  /* Cross-check the independent formula against a production planner. */
  bcf_x_generation_plan_t plan;
  assert(bcf_x_table_plan(profile, 1u, level, &plan) == BCF_OK);
  assert(plan.front_capacity == threshold);
  const unsigned count = threshold - 1u + extra;
  /* At level zero N+1 maximum-width records do not fit. This is an explicit
   * excluded geometry, not an assumption excluding a reachable operation. */
  if (level == 0u && extra == 2u) return;
  if (shared && level == 0u) return;
  if (tied && (level == 0u || extra != 1u)) return;
  bcf_x_test_tiny_table_t table = {.front_capacity = threshold,
      .usable_bits = 0u, .level = level, .count = count};
  bcf_x_record_t records[64] = {{0}};
  assert(count <= 64u);
  assert(threshold_encode(profile, false, level, records, count,
                                       table.front[0]));
  unsigned foreign = 0u;
  if (shared) {
    assert(threshold_encode(profile, false, level, records,
                                         threshold, table.front[1]));
    /* Owner one's first CRUMB shares back 0 with owner zero. */
    records[0].crumb = 2u;
    assert(threshold_encode(profile, true, level, records, 1u,
                                         table.back[0]));
    foreign = threshold + 1u;
    table.count += foreign;
  }
  if (tied) {
    /* An owned record ties the front's structural maximum but is longer.
     * Inserting m=1 into available short-record space must exchange it with
     * this backyard record, even when another owner shares the byte image. */
    bcf_x_record_t back[2] = {
        {.minibucket = 0u, .length = level, .extension = extension, .crumb = 0u},
        {.minibucket = 0u, .crumb = 2u}};
    assert(threshold_encode(profile, true, level, back,
                                         shared ? 2u : 1u, table.back[0]));
    ++table.count;
  }
  threshold_check(profile, &table, &geometry, count, 0u, foreign, extension, tied);
  /* Independent canonical ordinal for owner zero, m=1,r=0 and tag=level. */
  const uint64_t domain = (uint64_t)geometry.minibuckets << geometry.base_remainder_bits;
  const uint64_t key = (UINT64_C(1) << (geometry.base_remainder_bits - level))
      + domain * extension;
  bcf_x_test_events_reset();
  assert(bcf_x_test_tiny_replay(profile, &table, key, level) == BCF_OK);
  if (tied) {
    const bcf_x_test_events_t events = bcf_x_test_events_get();
    assert(events.normalization_swap[0] + events.normalization_swap[1] != 0u);
  }
  threshold_check(profile, &table, &geometry, count, 1u, foreign, extension, tied);
  assert(bcf_x_test_tiny_delete(profile, &table, 0u) == BCF_OK);
  /* When the tied record matches this query, longest-match deletion must
   * remove it rather than an X0 filler. */
  bool removed_tie = tied && extension == 0u;
  threshold_check(profile, &table, &geometry, count - (removed_tie ? 0u : 1u),
      1u, foreign, extension, tied && !removed_tie);
}

typedef struct {
  unsigned old[4], incoming, tag, extension, low_remainder;
} fallback_oracle_t;

static bool fallback_collect(uint32_t owner, bool backyard, uint32_t bucket,
    const bcf_x_record_t *record, void *opaque) {
  (void)bucket;
  fallback_oracle_t *oracle = opaque;
  assert(owner == 0u && record->low_remainder == oracle->low_remainder);
  if (record->minibucket == 0u) {
    assert(record->length <= 3u && record->extension == 0u);
    ++oracle->old[record->length];
  } else {
    assert(backyard && record->minibucket == 1u &&
           record->length == oracle->tag && record->extension == oracle->extension);
    ++oracle->incoming;
  }
  return true;
}

static void threshold_fallback(bcf_x_profile_t profile, unsigned level) {
  assert(level > 0u && level <= 3u);
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  const unsigned available = (profile == BCF_X_PROFILE_52T ? 511u : 512u)
      - geometry.minibuckets;
  const unsigned tag_bits = level == 1u ? 1u : 2u;
  const unsigned front_bits = 1u + tag_bits + geometry.base_remainder_bits - level;
  const unsigned back_bits = front_bits + 4u;
  const unsigned front_count = available / front_bits;
  /* Leave exactly one bit less than the preferred record needs. Since the
   * incoming pair is greater than every front resident, the only local
   * placement is overflow into its aliased backyard. Thus width L fails and
   * L-1 fits, independently of any production width-planning helper. */
  const unsigned free_bits = back_bits + level - 1u;
  const unsigned back_count = (available - free_bits) / back_bits;
  unsigned extra_bits = available - free_bits - back_count * back_bits;
  bcf_x_record_t front[64] = {{0}}, back[64] = {{0}};
  assert(front_count <= 64u && back_count <= 64u);
  unsigned expected[4] = {front_count, 0u, 0u, 0u};
  for (unsigned i = 0u; i < back_count; ++i) {
    back[i].length = extra_bits < level ? extra_bits : level;
    extra_bits -= back[i].length;
    ++expected[back[i].length];
  }
  assert(extra_bits == 0u);
  bcf_x_test_tiny_table_t table = {.level = level,
      .front_capacity = available / (front_bits + level),
      .count = front_count + back_count};
  assert(threshold_encode(profile, false, level, front, front_count,
                                       table.front[0]));
  assert(threshold_encode(profile, true, level, back, back_count,
                                       table.back[0]));
  assert(bcf_x_test_tiny_validate(profile, &table));
  const uint64_t domain = (uint64_t)geometry.minibuckets << geometry.base_remainder_bits;
  const uint64_t hash = (UINT64_C(1) << (geometry.base_remainder_bits - level)) +
      domain * ((1u << level) - 1u);
  bcf_x_test_events_reset();
  assert(bcf_x_test_tiny_insert(profile, &table, hash) == BCF_OK);
  const bcf_x_test_events_t events = bcf_x_test_events_get();
  assert(events.length_selected[level - 1u] == 1u && events.length_selected[level] == 0u);
  fallback_oracle_t oracle = {.tag = level - 1u,
      .extension = (1u << (level - 1u)) - 1u};
  assert(bcf_x_test_tiny_enumerate_locations(profile, &table, fallback_collect,
                                             &oracle) == BCF_OK);
  for (unsigned i = 0u; i < 4u; ++i) assert(oracle.old[i] == expected[i]);
  assert(oracle.incoming == 1u && table.count == front_count + back_count + 1u);
  assert(bcf_x_test_tiny_validate(profile, &table));
}

static void threshold_exchange(unsigned extension, bool shared) {
  /* Actual BCF36X L1 threshold: 26 worst-width records fit. The 26 X0
   * copies leave room for a new m=1,X1 record, but its insertion must bring
   * the older m=0,X1 backyard copy into the front and move m=1 back out.
   * The old m=0 records tie structurally despite their different tags.
   * Both CRUMB choices alias back 0; optionally owner one's first choice
   * shares that bucket. No reduced payload budget is used.
   * Independent expected images establish the complete tagged multiset,
   * ownership, byte budgets, ordered boundary and untouched-bucket frame.
   * No production decoder, validator or prior proof is assumed here. */
  enum { count = (512u - 36u) / 18u };
  assert(extension <= 1u);
  bcf_x_generation_plan_t plan;
  assert(bcf_x_table_plan(BCF_X_PROFILE_36, 1u, 1u, &plan) == BCF_OK);
  assert(plan.front_capacity == count);
  bcf_x_test_tiny_table_t table = {.front_capacity = count,
      .level = 1u, .count = count + 1u};
  bcf_x_record_t front[64] = {{0}};
  bcf_x_record_t tied = {.length = 1u, .extension = extension};
  assert(threshold_encode(BCF_X_PROFILE_36, false, 1u, front, count,
                          table.front[0]));
  bcf_x_record_t back[2] = {tied, {.crumb = 2u}};
  if (shared) {
    assert(threshold_encode(BCF_X_PROFILE_36, false, 1u, front, count,
                            table.front[1]));
    table.count += count + 1u;
  }
  assert(threshold_encode(BCF_X_PROFILE_36, true, 1u, back, shared ? 2u : 1u,
                          table.back[0]));
  bcf_x_test_tiny_table_t expected;
  memcpy(&expected, &table, sizeof(expected));
  ++expected.count;
  front[count] = tied;
  assert(threshold_encode(BCF_X_PROFILE_36, false, 1u, front, count + 1u,
                          expected.front[0]));
  bcf_x_record_t incoming = {.minibucket = 1u, .length = 1u, .extension = extension};
  back[0] = shared ? (bcf_x_record_t){.crumb = 2u} : incoming;
  back[1] = incoming;
  assert(threshold_encode(BCF_X_PROFILE_36, true, 1u, back, shared ? 2u : 1u,
                          expected.back[0]));
  const uint64_t key = (UINT64_C(1) << 15u) +
      (UINT64_C(36) << 16u) * extension;
  assert(bcf_x_test_tiny_replay(BCF_X_PROFILE_36, &table, key, 1u) == BCF_OK);
#ifdef __CPROVER__
  __CPROVER_assert(memcmp(&expected, &table, sizeof(expected)) == 0,
                    "bcf_threshold_exchange_partition");
#ifdef BCF_THRESHOLD_EXCHANGE_REACH
  __CPROVER_assert(false, "bcf_threshold_exchange_reachable");
#endif
#else
  assert(memcmp(&expected, &table, sizeof(expected)) == 0);
#endif
}

static void threshold_repeated_exchange(bool shared) {
  /* BCF36X L2: 25 is the actual maximum-width reference count. The front
   * has 24 X0 copies and one X2 copy, all at (m=0,r=0); the backyard has
   * another X0 and an X1 copy at that same structural pair. Inserting
   * (m=1,r=0,X2) uses 482 front bits. Tie-complete normalization promotes
   * the wider X1 first, using 500 bits and releasing the most backyard
   * space. Promoting X0 next would use 517 bits and must evict that incoming
   * record, leaving 498 bits.
   * Stopping after the first promotion leaves a smaller backyard record
   * behind the front's m=1 maximum.
   * Expected images preserve all tags and duplicate copies independently
   * of production decoding, validation and normalization. */
  enum { count = (512u - 36u) / 19u };
  bcf_x_generation_plan_t plan;
  assert(bcf_x_table_plan(BCF_X_PROFILE_36, 1u, 2u, &plan) == BCF_OK);
  assert(plan.front_capacity == count);
  bcf_x_test_tiny_table_t table = {.front_capacity = count,
      .level = 2u, .count = count + 2u};
  bcf_x_record_t front[64] = {{0}};
  front[count - 1u] = (bcf_x_record_t){.length = 2u, .extension = 3u};
  assert(threshold_encode(BCF_X_PROFILE_36, false, 2u, front, count,
                          table.front[0]));
  bcf_x_record_t back[3] = {{0}, {.length = 1u, .extension = 1u}, {.crumb = 2u}};
  if (shared) {
    /* Owner one's full front permits its extra copy in shared back 0.
     * Its entire front and its backyard record must remain unchanged. */
    assert(threshold_encode(BCF_X_PROFILE_36, false, 2u, front, count,
                            table.front[1]));
    table.count += count + 1u;
  }
  assert(threshold_encode(BCF_X_PROFILE_36, true, 2u, back, shared ? 3u : 2u,
                          table.back[0]));
  bcf_x_test_tiny_table_t expected;
  memcpy(&expected, &table, sizeof(expected));
  ++expected.count;
  front[count] = back[1];
  front[count + 1u] = back[0];
  assert(threshold_encode(BCF_X_PROFILE_36, false, 2u, front, count + 2u,
                          expected.front[0]));
  const bcf_x_record_t incoming = {.minibucket = 1u, .length = 2u, .extension = 3u};
  back[0] = shared ? back[2] : incoming;
  back[1] = incoming;
  assert(threshold_encode(BCF_X_PROFILE_36, true, 2u, back, shared ? 2u : 1u,
                          expected.back[0]));
  const uint64_t key = (UINT64_C(1) << 14u) + (UINT64_C(36) << 16u) * 3u;
  bcf_x_test_events_reset();
  const bcf_err_t status = bcf_x_test_tiny_replay(BCF_X_PROFILE_36, &table, key, 2u);
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(BCF_X_PROFILE_36, &geometry));
  threshold_check_partition_enabled(BCF_X_PROFILE_36, &table, &geometry);
#ifdef __CPROVER__
  __CPROVER_assert(status == BCF_OK &&
                    memcmp(&expected, &table, sizeof(expected)) == 0,
                    "bcf_threshold_repeated_partition");
#ifdef BCF_THRESHOLD_REPEATED_REACH
  __CPROVER_assert(false, "bcf_threshold_repeated_reachable");
#endif
#else
  assert(status == BCF_OK);
  assert(memcmp(&expected, &table, sizeof(expected)) == 0);
  const bcf_x_test_events_t events = bcf_x_test_events_get();
  assert(events.normalization_swap[0] + events.normalization_swap[1] == 2u);
#endif
}

/* Return a concrete legal low remainder. Class two leaves room for the next
 * value, so a same-mini-bucket (r,r+1) boundary remains representable. */
static unsigned threshold_low_class(bcf_x_profile_t profile, unsigned level,
                                    unsigned low_class) {
  const unsigned remainder = profile == BCF_X_PROFILE_36 ? 16u : 8u;
  const unsigned limit = 1u << (remainder - level);
  assert(low_class <= 2u && limit >= 2u);
  return low_class == 0u ? 0u : low_class == 1u ? 1u : limit - 2u;
}

static void threshold_distinct_exchange(unsigned first_choice,
                                        unsigned low_remainder) {
  /* Owner one has distinct choices: back 0/crumb 2 and back 1/crumb 1.
   * Put (m=0,r,X0) in the selected first choice and (m=0,r+1,X1) in
   * the other. Both must enter the full-threshold mixed front, first
   * without eviction and then by exchanging incoming m=1,r. This covers
   * both near-zero and high nonzero same-mini-bucket boundaries.
   * Owner zero shares back 0 but must not participate in either step.
   * The two concrete slices exercise both directions of selection across
   * the backyard pair; all images and identity fields are independent. */
  enum { count = (512u - 36u) / 19u };
  assert(first_choice < 2u);
  assert(low_remainder < (1u << 14u) - 1u);
  bcf_x_generation_plan_t plan;
  assert(bcf_x_table_plan(BCF_X_PROFILE_36, 1u, 2u, &plan) == BCF_OK);
  assert(plan.front_capacity == count);
  bcf_x_test_tiny_table_t table = {.front_capacity = count,
      .level = 2u, .count = 2u * count + 3u};
  bcf_x_record_t front[64] = {{0}};
  front[count - 1u] = (bcf_x_record_t){.length = 2u, .extension = 3u};
  assert(threshold_encode(BCF_X_PROFILE_36, false, 2u, front, count,
                          table.front[0]));
  assert(threshold_encode(BCF_X_PROFILE_36, false, 2u, front, count,
                          table.front[1]));
  const bcf_x_record_t small = {.low_remainder = low_remainder};
  const bcf_x_record_t large = {.low_remainder = low_remainder + 1u,
      .length = 1u, .extension = 1u};
  bcf_x_record_t back0[2] = {{0}, first_choice == 0u ? small : large};
  back0[1].crumb = 2u;
  bcf_x_record_t back1 = first_choice == 1u ? small : large;
  back1.crumb = 1u;
  assert(threshold_encode(BCF_X_PROFILE_36, true, 2u, back0, 2u, table.back[0]));
  assert(threshold_encode(BCF_X_PROFILE_36, true, 2u, &back1, 1u, table.back[1]));
  bcf_x_test_tiny_table_t expected;
  memcpy(&expected, &table, sizeof(expected));
  ++expected.count;
  front[count] = small;
  front[count + 1u] = large;
  assert(threshold_encode(BCF_X_PROFILE_36, false, 2u, front, count + 2u,
                          expected.front[1]));
  /* The backyard selected in the second iteration receives the evicted
   * incoming record with its destination CRUMB. Foreign back0[0] stays put. */
  bcf_x_record_t incoming = {.minibucket = 1u,
      .low_remainder = low_remainder, .length = 2u, .extension = 3u,
      .crumb = first_choice == 0u ? 1u : 2u};
  back0[1] = incoming;
  assert(threshold_encode(BCF_X_PROFILE_36, true, 2u, back0,
                          first_choice == 0u ? 1u : 2u, expected.back[0]));
  assert(threshold_encode(BCF_X_PROFILE_36, true, 2u, &incoming,
                          first_choice == 0u ? 1u : 0u, expected.back[1]));
  const uint64_t key = (UINT64_C(37) << 14u) + low_remainder +
      (UINT64_C(36) << 16u) * 3u;
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(BCF_X_PROFILE_36, &geometry));
  threshold_check_partition_enabled(BCF_X_PROFILE_36, &table, &geometry);
  bcf_x_test_events_reset();
  const bcf_err_t status = bcf_x_test_tiny_replay(BCF_X_PROFILE_36, &table, key, 2u);
#ifdef __CPROVER__
  __CPROVER_assert(status == BCF_OK &&
                    memcmp(&expected, &table, sizeof(expected)) == 0,
                    "bcf_threshold_distinct_partition");
#ifdef BCF_THRESHOLD_DISTINCT_REACH
  __CPROVER_assert(false, "bcf_threshold_distinct_reachable");
#endif
#else
  assert(status == BCF_OK);
  assert(memcmp(&expected, &table, sizeof(expected)) == 0);
  const bcf_x_test_events_t events = bcf_x_test_events_get();
  assert(events.normalization_swap[0] == 1u && events.normalization_swap[1] == 1u);
#endif
  threshold_check_partition_enabled(BCF_X_PROFILE_36, &table, &geometry);
}

static void threshold_normalization_rollback(bcf_x_profile_t profile, bool shared,
                                             unsigned low_remainder) {
  /* BCF36X L3: 23 X0 and four X3 front copies use 480 bits, above the
   * production reference count of 25 but within the full 512-bit budget.
   * Replaying m=1/X0 fits (496 bits). Promoting the tied backyard X0 then
   * fills the front (512 bits). The next tied X3 cannot fit even after
   * evicting the incoming X0: 512 + 19 - 16 = 515. This is a real packing
   * failure after a completed staged promotion, not an injected error.
   * BCF53X and BCF52TX instead use 54 X0 and one X3 front copies. Their
   * corresponding bit totals are 496/504/512 and 495/503/511; the second
   * promotion again exceeds the usable budget by three bits after eviction.
   * Every existing record has m=0 and the same legal low remainder, so the
   * initial partition is valid. Qualification also instantiates this with a
   * nonzero remainder for every X profile.
   * BCF52TX executes real uncontended locks; complete images include their
   * released bits. This does not model competing operations or the gate. */
  assert(profile == BCF_X_PROFILE_53 || profile == BCF_X_PROFILE_36 ||
         profile == BCF_X_PROFILE_52T);
  const unsigned mini = profile == BCF_X_PROFILE_36 ? 36u :
      profile == BCF_X_PROFILE_52T ? 52u : 53u;
  const unsigned remainder = profile == BCF_X_PROFILE_36 ? 16u : 8u;
  const unsigned usable = profile == BCF_X_PROFILE_52T ? 511u : 512u;
  const unsigned count = profile == BCF_X_PROFILE_36 ? 27u : 55u;
  const unsigned long_count = profile == BCF_X_PROFILE_36 ? 4u : 1u;
  const unsigned threshold = (usable - mini) / (3u + remainder);
  const unsigned short_bits = 1u + 2u + (remainder - 3u);
  assert(low_remainder < (1u << (remainder - 3u)));
  assert(mini + count * short_bits + 3u * long_count + 2u * short_bits == usable);
  bcf_x_generation_plan_t plan;
  assert(bcf_x_table_plan(profile, 1u, 3u, &plan) == BCF_OK);
  assert(plan.front_capacity == threshold);
  bcf_x_test_tiny_table_t table = {.front_capacity = threshold,
      .level = 3u, .count = count + 2u};
  bcf_x_record_t front[64] = {{0}};
  for (unsigned i = 0u; i < count; ++i)
    front[i].low_remainder = low_remainder;
  for (unsigned i = count - long_count; i < count; ++i)
    front[i] = (bcf_x_record_t){.length = 3u, .extension = 7u};
  for (unsigned i = count - long_count; i < count; ++i)
    front[i].low_remainder = low_remainder;
  assert(threshold_encode(profile, false, 3u, front, count,
                          table.front[0]));
  bcf_x_record_t back[3] = {{.low_remainder = low_remainder},
      {.low_remainder = low_remainder, .length = 3u, .extension = 7u},
      {.low_remainder = low_remainder, .crumb = 2u}};
  if (shared) {
    assert(threshold_encode(profile, false, 3u, front, count,
                            table.front[1]));
    table.count += count + 1u;
  }
  assert(threshold_encode(profile, true, 3u, back, shared ? 3u : 2u,
                          table.back[0]));
#ifndef __CPROVER__
  /* Native cross-check only; the formal fixture's legality follows from
   * its explicit tags, bit budget, ownership and equal structural pairs. */
  assert(bcf_x_test_tiny_validate(profile, &table));
#endif
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  threshold_check_partition_enabled(profile, &table, &geometry);
  bcf_x_test_tiny_table_t before;
  memcpy(&before, &table, sizeof(before));
  bcf_x_test_events_reset();
  const bcf_err_t status = bcf_x_test_tiny_replay(
      profile, &table, (UINT64_C(1) << (remainder - 3u)) + low_remainder, 0u);
  const bcf_x_test_events_t events = bcf_x_test_events_get();
#ifdef __CPROVER__
  __CPROVER_assert(status == BCF_ERR_FULL &&
                    events.normalization_swap[0] + events.normalization_swap[1] == 1u &&
                    memcmp(&before, &table, sizeof(before)) == 0,
                    "bcf_threshold_normalization_rollback");
#ifdef BCF_CBMC_MUTATE_X_REPLAY_LEAK_FAILURE_LOCK
  /* The actual leaked lock has already failed the complete rollback image
   * check. Do not retry on this intentionally broken state: that would turn
   * the intended lock-release counterexample into an unwinding failure. */
  return;
#endif
#ifdef BCF_THRESHOLD_ROLLBACK_REACH
  __CPROVER_assert(false, "bcf_threshold_normalization_failure_reachable");
#endif
#else
  assert(status == BCF_ERR_FULL);
  assert(events.normalization_swap[0] + events.normalization_swap[1] == 1u);
  assert(memcmp(&before, &table, sizeof(before)) == 0);
#endif
  threshold_check_partition_enabled(profile, &table, &geometry);
  /* A different fitting replay must still work after the failed transaction.
   * Its m=0/X0 copy leaves the original backyard ties valid, so no promotion
   * is needed. Compare the complete result with an independent image. */
  ++before.count;
  front[count].low_remainder = low_remainder;
  assert(threshold_encode(profile, false, 3u, front, count + 1u,
                          before.front[0]));
  assert(bcf_x_test_tiny_replay(profile, &table, low_remainder, 0u) == BCF_OK);
  assert(memcmp(&before, &table, sizeof(before)) == 0);
  threshold_check_partition_enabled(profile, &table, &geometry);
}

static void threshold_fallback_image(unsigned low_remainder) {
  /* At BCF36X L1, 28 X0 front copies consume all 512 bits. Back 0 holds
   * fourteen X1 and seven X0 copies, leaving 21 bits: exactly an X0 back
   * record, and one bit short of X1. The incoming m=1 is larger than every
   * resident m=0, so it must overflow, and both choices alias this backyard.
   * These bit counts independently establish that X1 is impossible under
   * the placement policy and that X0 is the first feasible width. */
  enum { front_count = 28u, back_count = 21u, threshold = 26u };
  bcf_x_generation_plan_t plan;
  assert(bcf_x_table_plan(BCF_X_PROFILE_36, 1u, 1u, &plan) == BCF_OK);
  assert(plan.front_capacity == threshold);
  bcf_x_test_tiny_table_t table = {.front_capacity = threshold,
      .level = 1u, .count = front_count + back_count};
  bcf_x_record_t front[64] = {{0}}, back[64] = {{0}};
  assert(low_remainder < (1u << 15u));
  for (unsigned i = 0u; i < front_count; ++i)
    front[i].low_remainder = low_remainder;
  for (unsigned i = 0u; i < back_count; ++i) {
    back[i].low_remainder = low_remainder;
    if (i < 14u) back[i].length = 1u;
  }
  assert(threshold_encode(BCF_X_PROFILE_36, false, 1u, front, front_count,
                          table.front[0]));
  assert(threshold_encode(BCF_X_PROFILE_36, true, 1u, back, back_count,
                          table.back[0]));
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(BCF_X_PROFILE_36, &geometry));
  threshold_check_partition_enabled(BCF_X_PROFILE_36, &table, &geometry);
  bcf_x_test_tiny_table_t expected;
  memcpy(&expected, &table, sizeof(expected));
  ++expected.count;
  /* Equal loads select choice one. Its crumb is 1 even though both choices
   * address back 0; either token still reconstructs owner zero. */
  back[back_count] = (bcf_x_record_t){.minibucket = 1u,
      .low_remainder = low_remainder, .crumb = 1u};
  assert(threshold_encode(BCF_X_PROFILE_36, true, 1u, back, back_count + 1u,
                          expected.back[0]));
  const uint64_t hash = (UINT64_C(1) << 15u) + low_remainder +
      (UINT64_C(36) << 16u);
  const bcf_err_t status = bcf_x_test_tiny_insert(BCF_X_PROFILE_36, &table, hash);
#ifdef __CPROVER__
  __CPROVER_assert(status == BCF_OK &&
                    memcmp(&expected, &table, sizeof(expected)) == 0,
                    "bcf_threshold_fallback_image");
#else
  assert(status == BCF_OK);
  assert(memcmp(&expected, &table, sizeof(expected)) == 0);
#endif
  threshold_check_partition_enabled(BCF_X_PROFILE_36, &table, &geometry);
}

static void threshold_promotion(void) {
  /* Narrow bridge: one actual deletion at BCF36X's level-zero threshold,
   * with an owned record in the aliased backyard. Construct both expected
   * images independently, avoiding setup insertions and an assumed decoder.
   * This is not an arbitrary-partition normalization theorem. */
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(BCF_X_PROFILE_36, &geometry));
  enum { count = (512u - 36u) / 17u };
  bcf_x_test_tiny_table_t table = {.front_capacity = count,
      .count = count + 1u};
  bcf_x_record_t front[64] = {{0}}, back = {.minibucket = 1u};
  assert(threshold_encode(BCF_X_PROFILE_36, false, 0u, front, count,
                          table.front[0]));
  assert(threshold_encode(BCF_X_PROFILE_36, true, 0u, &back, 1u,
                          table.back[0]));
  bcf_x_test_tiny_table_t expected;
  memcpy(&expected, &table, sizeof(expected));
  expected.count = count;
  front[count - 1u] = back;
  assert(threshold_encode(BCF_X_PROFILE_36, false, 0u, front, count,
                          expected.front[0]));
  memset(expected.back, 0, sizeof(expected.back));
  assert(bcf_x_test_tiny_delete(BCF_X_PROFILE_36, &table, 0u) == BCF_OK);
#ifdef __CPROVER__
  __CPROVER_assert(memcmp(&expected, &table, sizeof(expected)) == 0,
                    "bcf_threshold_promotion_partition");
#else
  assert(memcmp(&expected, &table, sizeof(expected)) == 0);
#endif
}

int main(void) {
#ifdef __CBMC__
#ifdef BCF_THRESHOLD_ROLLBACK
#ifdef BCF_THRESHOLD_LOW_CLASS
  const unsigned rollback_low_class = BCF_THRESHOLD_LOW_CLASS;
#else
  const unsigned rollback_low_class = 0u;
#endif
#ifdef BCF_THRESHOLD_PROFILE
  threshold_normalization_rollback(BCF_THRESHOLD_PROFILE, BCF_THRESHOLD_SHARED,
      threshold_low_class(BCF_THRESHOLD_PROFILE, 3u, rollback_low_class));
#else
  threshold_normalization_rollback(BCF_X_PROFILE_36, BCF_THRESHOLD_SHARED,
      threshold_low_class(BCF_X_PROFILE_36, 3u, rollback_low_class));
#endif
#elif defined(BCF_THRESHOLD_DISTINCT)
#ifdef BCF_THRESHOLD_LOW_CLASS
  const unsigned distinct_low_class = BCF_THRESHOLD_LOW_CLASS;
#else
  const unsigned distinct_low_class = 0u;
#endif
  threshold_distinct_exchange(BCF_THRESHOLD_FIRST_CHOICE,
      threshold_low_class(BCF_X_PROFILE_36, 2u, distinct_low_class));
#elif defined(BCF_THRESHOLD_REPEATED)
  threshold_repeated_exchange(BCF_THRESHOLD_SHARED);
#elif defined(BCF_THRESHOLD_FALLBACK_IMAGE)
#ifdef BCF_THRESHOLD_LOW_CLASS
  threshold_fallback_image(
      threshold_low_class(BCF_X_PROFILE_36, 1u, BCF_THRESHOLD_LOW_CLASS));
#else
  threshold_fallback_image(0u);
#endif
#elif defined(BCF_THRESHOLD_EXCHANGE)
#ifdef BCF_THRESHOLD_EXTENSION
  /* Exhaustive concrete slices cover the same two-value input domain as
   * the symbolic pilot without carrying a symbolic payload through the
   * packed operations. */
  threshold_exchange(BCF_THRESHOLD_EXTENSION, BCF_THRESHOLD_SHARED);
#else
  unsigned extension;
  /* Input domain only: X1 has exactly two representable extension values. */
  __CPROVER_assume(extension <= 1u);
  threshold_exchange(extension, BCF_THRESHOLD_SHARED);
#endif
#elif defined(BCF_THRESHOLD_PROMOTION)
  threshold_promotion();
#elif defined(BCF_THRESHOLD_DECODE)
  /* Concrete prerequisite for full-size packed input images. Later proofs
   * may use only this domain: N records in m=0, zero low remainders, X0
   * fillers and one terminal tag in [0,L]. No decoding result is assumed. */
  const unsigned profile = BCF_THRESHOLD_PROFILE, level = BCF_THRESHOLD_LEVEL;
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  const unsigned tags = level == 0u ? 0u : level == 1u ? 1u : 2u;
  const unsigned count = ((profile == BCF_X_PROFILE_52T ? 511u : 512u) -
      geometry.minibuckets) / (1u + tags + geometry.base_remainder_bits);
  unsigned extension, tag;
  __CPROVER_assume(tag <= level); /* Legal symbolic terminal tag, including X0. */
  __CPROVER_assume(extension < (1u << tag));
  bcf_x_record_t expected[64] = {{0}}, actual[64];
  expected[count - 1u].length = tag;
  expected[count - 1u].extension = extension;
  uint8_t image[64];
  assert(threshold_encode(profile, false, level, expected, count, image));
  uint32_t decoded = 0u;
  assert(bcf_vx_bucket_enumerate(image, &geometry, false, level, actual, 64u, &decoded));
  assert(decoded == count);
  for (unsigned i = 0u; i < count; ++i) {
    assert(actual[i].minibucket == 0u && actual[i].low_remainder == 0u);
    assert(actual[i].length == expected[i].length);
    assert(actual[i].extension == expected[i].extension && actual[i].crumb == 0u);
  }
#elif defined(BCF_THRESHOLD_FALLBACK)
  threshold_fallback(BCF_THRESHOLD_PROFILE, BCF_THRESHOLD_LEVEL);
#else
  unsigned extension;
  __CPROVER_assume(extension < (1u << BCF_THRESHOLD_LEVEL));
  threshold_case(BCF_THRESHOLD_PROFILE, BCF_THRESHOLD_LEVEL,
                  BCF_THRESHOLD_EXTRA, BCF_THRESHOLD_SHARED, extension,
                  BCF_THRESHOLD_TIED);
#endif
#else
  for (unsigned profile = 0u; profile < 3u; ++profile) {
    threshold_normalization_rollback((bcf_x_profile_t)profile, false, 0u);
    threshold_normalization_rollback((bcf_x_profile_t)profile, true, 0u);
    threshold_normalization_rollback((bcf_x_profile_t)profile, true,
        threshold_low_class((bcf_x_profile_t)profile, 3u, 1u));
  }
  for (unsigned low_class = 0u; low_class <= 2u; ++low_class)
    for (unsigned first_choice = 0u; first_choice < 2u; ++first_choice)
      threshold_distinct_exchange(first_choice,
          threshold_low_class(BCF_X_PROFILE_36, 2u, low_class));
  threshold_repeated_exchange(false);
  threshold_repeated_exchange(true);
  threshold_fallback_image(0u);
  threshold_fallback_image(threshold_low_class(BCF_X_PROFILE_36, 1u, 2u));
  for (unsigned extension = 0u; extension < 2u; ++extension)
    for (unsigned shared = 0u; shared < 2u; ++shared)
      threshold_exchange(extension, shared != 0u);
  threshold_promotion();
  for (unsigned p = 0u; p < 3u; ++p)
    for (unsigned l = 0u; l < 4u; ++l)
      for (unsigned e = 0u; e < 3u; ++e)
        for (unsigned s = 0u; s < 2u; ++s)
          for (unsigned x = 0u; x < (1u << l); ++x)
            for (unsigned t = 0u; t < 2u; ++t)
              threshold_case((bcf_x_profile_t)p, l, e, s != 0u, x, t != 0u);
  for (unsigned p = 0u; p < 3u; ++p)
    for (unsigned l = 1u; l < 4u; ++l)
      threshold_fallback((bcf_x_profile_t)p, l);
  puts("Production X threshold and shared-backyard boundary cases passed");
#endif
  return 0;
}
