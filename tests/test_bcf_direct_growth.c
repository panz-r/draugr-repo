#include "bcf_native_cases.h"
#include "draugr/bcf_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t *items;
  size_t count;
  size_t capacity;
} fixed_snapshot_t;

typedef struct {
  uint64_t canonical;
  uint32_t retained_x;
} x_item_t;

typedef struct {
  x_item_t *items;
  size_t count;
  size_t capacity;
} x_snapshot_t;

static bool collect_fixed(uint64_t canonical, void *opaque) {
  fixed_snapshot_t *out = opaque;
  if (out->count == out->capacity) {
    size_t next = out->capacity == 0u ? 64u : out->capacity * 2u;
    uint64_t *grown = realloc(out->items, next * sizeof(*grown));
    assert(grown != NULL);
    out->items = grown;
    out->capacity = next;
  }
  out->items[out->count++] = canonical;
  return true;
}

static int compare_u64(const void *left, const void *right) {
  uint64_t a = *(const uint64_t *)left;
  uint64_t b = *(const uint64_t *)right;
  return a < b ? -1 : a != b;
}

static fixed_snapshot_t fixed_snapshot(const bcf_filter_t *table) {
  fixed_snapshot_t out = {0};
  assert(bcf_filter_enumerate(table, collect_fixed, &out) == BCF_OK);
  qsort(out.items, out.count, sizeof(*out.items), compare_u64);
  return out;
}

static void assert_fixed_lock_bits_clear(const bcf_filter_t *table) {
  if (table->cfg.minibuckets != bcf52t_config.minibuckets ||
      table->cfg.rem_bits != bcf52t_config.rem_bits ||
      table->cfg.front_capacity != bcf52t_config.front_capacity)
    return;
  for (uint32_t front = 0u; front < table->num_front_buckets; ++front)
    assert(bcf_test_lock_byte(table, 1u, front) == 0u);
  for (uint32_t back = 0u; back < table->num_back_buckets; ++back)
    assert(bcf_test_lock_byte(table, 0u, back) == 0u);
}

static bool collect_x(uint64_t canonical, uint32_t retained_x, void *opaque) {
  x_snapshot_t *out = opaque;
  if (out->count == out->capacity) {
    size_t next = out->capacity == 0u ? 64u : out->capacity * 2u;
    x_item_t *grown = realloc(out->items, next * sizeof(*grown));
    assert(grown != NULL);
    out->items = grown;
    out->capacity = next;
  }
  out->items[out->count++] = (x_item_t){canonical, retained_x};
  return true;
}

static int compare_x(const void *left, const void *right) {
  const x_item_t *a = left;
  const x_item_t *b = right;
  if (a->canonical != b->canonical)
    return a->canonical < b->canonical ? -1 : 1;
  return a->retained_x < b->retained_x ? -1 :
      a->retained_x != b->retained_x;
}

static x_snapshot_t x_snapshot(const bcf_x_table_t *table) {
  x_snapshot_t out = {0};
  assert(bcf_x_table_enumerate(table, collect_x, &out) == BCF_OK);
  qsort(out.items, out.count, sizeof(*out.items), compare_x);
  return out;
}

static void assert_x_equal(const x_snapshot_t *left, const x_snapshot_t *right) {
  assert(left->count == right->count);
  for (size_t i = 0u; i < left->count; ++i) {
    assert(left->items[i].canonical == right->items[i].canonical);
    assert(left->items[i].retained_x == right->items[i].retained_x);
  }
}

static void assert_x_lock_bits_clear(const bcf_x_table_t *table) {
  bcf_x_test_layout_t layout;
  assert(bcf_x_test_layout(table, &layout));
  if (layout.profile != BCF_X_PROFILE_52T)
    return;
  uint8_t bucket[64];
  for (uint32_t i = 0u; i < layout.front_count; ++i) {
    assert(bcf_x_test_copy_bucket(table, false, i, bucket));
    assert((bucket[63] & UINT8_C(0x80)) == 0u);
  }
  for (uint32_t i = 0u; i < layout.back_count; ++i) {
    assert(bcf_x_test_copy_bucket(table, true, i, bucket));
    assert((bucket[63] & UINT8_C(0x80)) == 0u);
  }
}

static void test_fixed_profile(const bcf_config_t *cfg) {
  /* Exercise both the common one-level path and generic skipped targets. */
  for (uint32_t target_level = 1u; target_level <= 3u; ++target_level) {
    bcf_err_t error = BCF_OK;
    bcf_filter_t *source = bcf_internal_target_create(cfg, 1u, 0u, &error);
    bcf_filter_t *direct =
        bcf_internal_target_create(cfg, 1u, target_level, &error);
    bcf_filter_t *replay =
        bcf_internal_target_create(cfg, 1u, target_level, &error);
    assert(source != NULL && direct != NULL && replay != NULL && error == BCF_OK);
    size_t inserted = 0u;
    for (uint64_t i = 0u; inserted < cfg->front_capacity + 7u; ++i) {
      uint64_t canonical =
          ((i % cfg->minibuckets) << cfg->rem_bits) + i / cfg->minibuckets;
      bcf_err_t status = bcf_internal_generation_replay(source, canonical);
      if (status == BCF_OK)
        ++inserted;
      else
        assert(status == BCF_ERR_FULL);
    }
    assert(bcf_filter_validate(source));
    assert(bcf_filter_count(source) > cfg->front_capacity);
    const size_t front_bytes = source->front_allocation_bytes;
    const size_t back_bytes = source->back_allocation_bytes;
    uint8_t *image = malloc(front_bytes + back_bytes);
    assert(image != NULL);
    memcpy(image, source->front_buckets, front_bytes);
    memcpy(image + front_bytes, source->back_buckets, back_bytes);
    assert(bcf_internal_generation_migrate_direct(source, direct) == BCF_OK);
    assert(bcf_internal_generation_migrate(source, replay) == BCF_OK);
    assert(bcf_filter_validate(direct) && bcf_filter_validate(replay));
    assert_fixed_lock_bits_clear(direct);
    fixed_snapshot_t expected = fixed_snapshot(source);
    fixed_snapshot_t got_direct = fixed_snapshot(direct);
    fixed_snapshot_t got_replay = fixed_snapshot(replay);
    assert(expected.count == got_direct.count && expected.count == got_replay.count);
    assert(memcmp(expected.items, got_direct.items,
                  expected.count * sizeof(*expected.items)) == 0);
    assert(memcmp(expected.items, got_replay.items,
                  expected.count * sizeof(*expected.items)) == 0);
    assert(memcmp(image, source->front_buckets, front_bytes) == 0);
    assert(memcmp(image + front_bytes, source->back_buckets, back_bytes) == 0);
    assert(bcf_internal_configured_reset(direct) == BCF_OK);
    assert(bcf_filter_count(direct) == 0u && bcf_filter_validate(direct));
    assert_fixed_lock_bits_clear(direct);
    free(got_replay.items);
    free(got_direct.items);
    free(expected.items);
    free(image);
    bcf_internal_generation_destroy(replay);
    bcf_internal_generation_destroy(direct);
    bcf_internal_generation_destroy(source);
  }
}

static void test_x_profile(bcf_x_profile_t profile) {
  for (uint32_t target_level = 1u; target_level <= 3u; ++target_level) {
    bcf_x_table_t *source = bcf_x_table_create(profile, 1u, 0u);
    bcf_x_table_t *direct = bcf_x_table_create(profile, 1u, target_level);
    bcf_x_table_t *replay = bcf_x_table_create(profile, 1u, target_level);
    assert(source != NULL && direct != NULL && replay != NULL);
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profile, &geometry));
    bcf_x_test_layout_t layout;
    assert(bcf_x_test_layout(source, &layout));
    /* Source fronts seed directly, so exceed their fixed reference capacity
     * to exercise the distinct source-backyard exact-replay stage. */
    const size_t wanted = (size_t)layout.front_capacity + 7u;
    size_t inserted = 0u;
    for (uint64_t i = 0u; inserted < wanted; ++i) {
      uint64_t canonical =
          ((i % geometry.minibuckets) << geometry.base_remainder_bits) +
          i / geometry.minibuckets;
      bcf_err_t status = bcf_x_table_replay(source, canonical, 0u);
      if (status == BCF_OK)
        ++inserted;
      else
        assert(status == BCF_ERR_FULL);
    }
    assert(bcf_x_table_validate(source));
    assert(bcf_x_table_count(source) > layout.front_capacity);
    assert(bcf_x_test_layout(source, &layout));
    const size_t front_bytes = (size_t)layout.front_count * 64u;
    const size_t back_bytes = (size_t)layout.back_count * 64u;
    uint8_t *image = malloc(front_bytes + back_bytes);
    assert(image != NULL);
    for (uint32_t front = 0u; front < layout.front_count; ++front)
      assert(bcf_x_test_copy_bucket(source, false, front, image +
                                    (size_t)front * 64u));
    for (uint32_t back = 0u; back < layout.back_count; ++back)
      assert(bcf_x_test_copy_bucket(source, true, back, image + front_bytes +
                                    (size_t)back * 64u));
    assert(bcf_x_table_migrate_direct(source, direct) == BCF_OK);
    assert(bcf_x_table_migrate_private(source, replay) == BCF_OK);
    assert(bcf_x_table_validate(direct) && bcf_x_table_validate(replay));
    assert_x_lock_bits_clear(direct);
    x_snapshot_t expected = x_snapshot(source);
    x_snapshot_t got_direct = x_snapshot(direct);
    x_snapshot_t got_replay = x_snapshot(replay);
    assert(expected.count == got_direct.count && expected.count == got_replay.count);
    assert_x_equal(&expected, &got_direct);
    assert_x_equal(&expected, &got_replay);
    for (uint32_t front = 0u; front < layout.front_count; ++front) {
      uint8_t bucket[64];
      assert(bcf_x_test_copy_bucket(source, false, front, bucket));
      assert(memcmp(image + (size_t)front * 64u, bucket, sizeof(bucket)) == 0);
    }
    for (uint32_t back = 0u; back < layout.back_count; ++back) {
      uint8_t bucket[64];
      assert(bcf_x_test_copy_bucket(source, true, back, bucket));
      assert(memcmp(image + front_bytes + (size_t)back * 64u, bucket,
                    sizeof(bucket)) == 0);
    }
    assert(bcf_x_table_reset(direct) == BCF_OK);
    assert(bcf_x_table_count(direct) == 0u && bcf_x_table_validate(direct));
    assert_x_lock_bits_clear(direct);
    free(got_replay.items);
    free(got_direct.items);
    free(expected.items);
    free(image);
    bcf_x_table_destroy(replay);
    bcf_x_table_destroy(direct);
    bcf_x_table_destroy(source);
  }
}

/* Source records may have been inserted at different earlier X levels.  This
 * isolates exact extension/tag preservation across a nonzero source level;
 * membership alone would not detect a widened, shortened, or regenerated
 * retained tag. */
static void test_x_tag_preservation(bcf_x_profile_t profile) {
  const uint32_t source_level = 2u, target_level = 3u;
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  bcf_x_table_t *source = bcf_x_table_create(profile, 1u, source_level);
  bcf_x_table_t *direct = bcf_x_table_create(profile, 1u, target_level);
  bcf_x_table_t *replay = bcf_x_table_create(profile, 1u, target_level);
  assert(source != NULL && direct != NULL && replay != NULL);
  bcf_x_test_layout_t layout;
  assert(bcf_x_test_layout(source, &layout));
  const size_t wanted = (size_t)layout.front_capacity + 7u;
  for (size_t index = 0u; index < wanted; ++index) {
    const uint32_t retained = (uint32_t)(index % (source_level + 1u));
    const uint32_t extension = retained == 0u ? 0u :
        (UINT32_C(1) << retained) - UINT32_C(1);
    uint64_t quotient =
        (uint64_t)geometry.minibuckets * extension + retained;
    uint64_t canonical =
        (quotient << geometry.base_remainder_bits) |
        (uint64_t)(index / (source_level + 1u));
    assert(bcf_x_table_replay(source, canonical, retained) == BCF_OK);
  }
  assert(bcf_x_table_count(source) > layout.front_capacity);
  assert(bcf_x_table_migrate_direct(source, direct) == BCF_OK);
  assert(bcf_x_table_migrate_private(source, replay) == BCF_OK);
  x_snapshot_t expected = x_snapshot(source);
  x_snapshot_t got_direct = x_snapshot(direct);
  x_snapshot_t got_replay = x_snapshot(replay);
  assert_x_equal(&expected, &got_direct);
  assert_x_equal(&expected, &got_replay);
  assert(bcf_x_table_validate(direct) && bcf_x_table_validate(replay));
  assert_x_lock_bits_clear(direct);
  free(got_replay.items);
  free(got_direct.items);
  free(expected.items);
  bcf_x_table_destroy(replay);
  bcf_x_table_destroy(direct);
  bcf_x_table_destroy(source);
}

/* A nonzero source level and odd base put multiple owner fronts into the
 * same physical backyard. Validate that fact from the actual encoded CRUMBs. */
static void test_x_shared_backyard_growth(void) {
  const uint32_t base=3u, level=2u;
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(BCF_X_PROFILE_52T,&geometry));
  bcf_x_table_t *source=bcf_x_table_create(BCF_X_PROFILE_52T,base,level);
  bcf_x_table_t *direct=bcf_x_table_create(BCF_X_PROFILE_52T,base,3u);
  bcf_x_table_t *replay=bcf_x_table_create(BCF_X_PROFILE_52T,base,3u);
  assert(source && direct && replay);
  bcf_x_test_layout_t layout;assert(bcf_x_test_layout(source,&layout));
  for(uint32_t owner=0u;owner<2u;++owner) {
    for(uint32_t i=0u;i<(owner==0u?56u:75u);++i) {
      const uint32_t retained=i%3u, ext=retained==0u?0u:(1u<<retained)-1u;
      const bcf_x_decoded_t row={.front_bucket=owner,.minibucket=(i%12u)*4u,
        .low_remainder=(i%12u)*5u,.extension=ext,.length=retained};
      uint64_t canonical=0u;assert(bcf_x_encode(&geometry,base,level,&row,&canonical));
      assert(bcf_x_table_replay(source,canonical,retained)==BCF_OK);
    }
  }
  assert(bcf_x_table_validate(source));
  uint32_t shared=UINT32_MAX,shared_count=0u,owner_mask=0u,tag_mask=0u;
  for(uint32_t back=0u;back<layout.back_count;++back) {
    uint8_t bucket[64];bcf_x_record_t rows[64];uint32_t count=0u,mask=0u,tags=0u;
    assert(bcf_x_test_copy_bucket(source,true,back,bucket));
    assert(bcf_vx_bucket_enumerate(bucket,&geometry,true,level,rows,64u,&count));
    for(uint32_t i=0u;i<count;++i) {
      uint32_t owner=UINT32_MAX;
      assert(bcf_x_test_backyard_to_front(source,back,rows[i].crumb,&owner));
      assert(owner<layout.front_count);
      if(owner<2u)mask|=1u<<owner;
      tags|=1u<<rows[i].length;
    }
    if((mask&3u)==3u){shared=back;shared_count=count;owner_mask=mask;tag_mask=tags;break;}
  }
  assert(shared!=UINT32_MAX && (owner_mask&3u)==3u && shared_count>=2u);
  assert((tag_mask&(tag_mask-1u))!=0u);
  x_snapshot_t expected=x_snapshot(source);bool duplicate=false;uint32_t widths=0u;
  for(size_t i=0u;i<expected.count;++i) {
    widths|=1u<<expected.items[i].retained_x;
    if(i>0u && expected.items[i].canonical==expected.items[i-1u].canonical &&
       expected.items[i].retained_x==expected.items[i-1u].retained_x)duplicate=true;
  }
  assert(duplicate && (widths&(widths-1u))!=0u);
  const size_t bytes=((size_t)layout.front_count+layout.back_count)*64u;
  uint8_t *before=malloc(bytes);assert(before!=NULL);
  for(uint32_t i=0u;i<layout.front_count;++i)assert(bcf_x_test_copy_bucket(source,false,i,before+(size_t)i*64u));
  for(uint32_t i=0u;i<layout.back_count;++i)assert(bcf_x_test_copy_bucket(source,true,i,before+((size_t)layout.front_count+i)*64u));
  assert(bcf_x_table_migrate_direct(source,direct)==BCF_OK);
  assert(bcf_x_table_migrate_private(source,replay)==BCF_OK);
  assert(bcf_x_table_validate(direct) && bcf_x_table_validate(replay));
  assert_x_lock_bits_clear(source);assert_x_lock_bits_clear(direct);assert_x_lock_bits_clear(replay);
  x_snapshot_t d=x_snapshot(direct),r=x_snapshot(replay);assert_x_equal(&expected,&d);assert_x_equal(&expected,&r);
  /* Reuse the populated direct candidate exactly as the FULL fallback does. */
  bcf_x_test_layout_t candidate_layout;
  assert(bcf_x_test_layout(direct, &candidate_layout));
  assert(bcf_x_table_reset(direct) == BCF_OK);
  assert(bcf_x_table_count(direct) == 0u);
  for (uint32_t tier = 0u; tier < 2u; ++tier) {
    const uint32_t buckets = tier == 0u ? candidate_layout.front_count : candidate_layout.back_count;
    for (uint32_t i = 0u; i < buckets; ++i) {
      uint8_t bucket[64];
      assert(bcf_x_test_copy_bucket(direct, tier != 0u, i, bucket));
      for (size_t j = 0u; j < sizeof(bucket); ++j)
        assert(bucket[j] == 0u);
    }
  }
  assert(bcf_x_table_migrate_private(source, direct) == BCF_OK);
  assert(bcf_x_table_validate(direct));
  assert_x_lock_bits_clear(direct);
  x_snapshot_t reset_replay = x_snapshot(direct);
  assert_x_equal(&expected, &reset_replay);
  free(reset_replay.items);
  for(uint32_t i=0u;i<layout.front_count;++i){uint8_t bucket[64];assert(bcf_x_test_copy_bucket(source,false,i,bucket));assert(memcmp(bucket,before+(size_t)i*64u,64u)==0);}
  for(uint32_t i=0u;i<layout.back_count;++i){uint8_t bucket[64];assert(bcf_x_test_copy_bucket(source,true,i,bucket));assert(memcmp(bucket,before+((size_t)layout.front_count+i)*64u,64u)==0);}
  printf("shared backyard %u: %u rows, owner mask %#x, width mask %#x, %zu tagged occurrences\n",shared,shared_count,owner_mask,tag_mask,expected.count);
  free(r.items);free(d.items);free(expected.items);free(before);
  bcf_x_table_destroy(replay);bcf_x_table_destroy(direct);bcf_x_table_destroy(source);
}

/* Odd base ownership, skipped child ranges, mixed retained tags and equal
 * pair duplicates exercise compact transformed sorting. Compare exact tagged
 * multisets with independent private replay and preserve every source byte. */
static void test_x_compact_growth_children(bcf_x_profile_t profile) {
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  for (uint32_t level = 0u; level < 3u; ++level) {
    bcf_x_table_t *source = bcf_x_table_create(profile, 3u, level);
    bcf_x_table_t *direct = bcf_x_table_create(profile, 3u, 3u);
    bcf_x_table_t *replay = bcf_x_table_create(profile, 3u, 3u);
    assert(source != NULL && direct != NULL && replay != NULL);
    bcf_x_test_layout_t layout;
    assert(bcf_x_test_layout(source, &layout));
    for (uint32_t front = 0u; front < layout.front_count; ++front) {
      for (uint32_t index = 0u; index < 24u; ++index) {
        const uint32_t retained = index % (level + 1u);
        const uint32_t low_bits = geometry.base_remainder_bits - level;
        const uint32_t low_mask = (UINT32_C(1) << low_bits) - 1u;
        const uint32_t extension_mask = (UINT32_C(1) << retained) - 1u;
        const bcf_x_decoded_t record = {
            .front_bucket = front,
            .minibucket = index % 3u == 0u ? 0u : index % 3u == 1u
                ? geometry.minibuckets - 1u : geometry.minibuckets / 2u,
            .low_remainder = (index / 3u) % 4u == 0u ? 0u
                : (index / 3u) % 4u == 1u ? low_mask
                : (((index / 3u) % 4u) << (low_bits - 3u)) & low_mask,
            .extension = (index / 3u) & extension_mask,
            .length = retained};
        uint64_t fingerprint = 0u;
        assert(bcf_x_encode(&geometry, 3u, level, &record, &fingerprint));
        assert(bcf_x_table_replay(source, fingerprint, retained) == BCF_OK);
      }
    }
    assert(bcf_x_table_validate(source));
    const size_t bytes = ((size_t)layout.front_count + layout.back_count) * 64u;
    uint8_t *before = malloc(bytes);
    assert(before != NULL);
    for (uint32_t front = 0u; front < layout.front_count; ++front)
      assert(bcf_x_test_copy_bucket(source, false, front,
                                    before + (size_t)front * 64u));
    for (uint32_t back = 0u; back < layout.back_count; ++back)
      assert(bcf_x_test_copy_bucket(source, true, back,
          before + ((size_t)layout.front_count + back) * 64u));
    bcf_x_record_t expected_records[24][64] = {{{0}}};
    uint32_t expected_counts[24] = {0};
    for (uint32_t front = 0u; front < layout.front_count; ++front) {
      bcf_x_record_t records[64];
      uint32_t count = 0u;
      assert(bcf_vx_bucket_enumerate(before + (size_t)front * 64u,
                                     &geometry, false, level, records, 64u,
                                     &count));
      assert(count == 24u);
      for (uint32_t index = 0u; index < count; ++index) {
        const uint64_t canonical =
            (((uint64_t)front * geometry.minibuckets +
              records[index].minibucket) <<
             (geometry.base_remainder_bits - level)) |
            records[index].low_remainder;
        const uint64_t ordinal = canonical >> (geometry.base_remainder_bits - 3u);
        const uint32_t child = (uint32_t)(ordinal / geometry.minibuckets);
        assert(child < 24u && expected_counts[child] < 64u);
        bcf_x_record_t transformed = records[index];
        transformed.minibucket = (uint32_t)(ordinal % geometry.minibuckets);
        transformed.low_remainder = (uint32_t)(canonical &
            ((UINT64_C(1) << (geometry.base_remainder_bits - 3u)) - 1u));
        expected_records[child][expected_counts[child]++] = transformed;
      }
    }
    assert(bcf_x_table_migrate_direct(source, direct) == BCF_OK);
    assert(bcf_x_table_migrate_private(source, replay) == BCF_OK);
    assert(bcf_x_table_validate(direct) && bcf_x_table_validate(replay));
    for (uint32_t child = 0u; child < 24u; ++child) {
      const uint32_t count = expected_counts[child];
      bcf_x_record_t *records = expected_records[child];
      /* Stable independent order: extension/length never break pair ties. */
      for (uint32_t index = 1u; index < count; ++index) {
        const bcf_x_record_t record = records[index];
        uint32_t cursor = index;
        while (cursor != 0u &&
               (record.minibucket < records[cursor - 1u].minibucket ||
                (record.minibucket == records[cursor - 1u].minibucket &&
                 record.low_remainder < records[cursor - 1u].low_remainder))) {
          records[cursor] = records[cursor - 1u];
          --cursor;
        }
        records[cursor] = record;
      }
      uint8_t expected_image[64] = {0}, got_image[64];
      assert(bcf_x_test_seed_front_private(expected_image, profile, 3u,
                                            records, count));
      assert(bcf_x_test_copy_bucket(direct, false, child, got_image));
      assert(memcmp(expected_image, got_image, sizeof(got_image)) == 0);
    }
    x_snapshot_t expected = x_snapshot(source);
    x_snapshot_t got = x_snapshot(direct);
    x_snapshot_t other = x_snapshot(replay);
    assert_x_equal(&expected, &got);
    assert_x_equal(&expected, &other);
    assert_x_lock_bits_clear(direct);
    for (uint32_t index = 0u; index < layout.front_count + layout.back_count;
         ++index) {
      uint8_t bucket[64];
      assert(bcf_x_test_copy_bucket(source, index >= layout.front_count,
          index < layout.front_count ? index : index - layout.front_count,
          bucket));
      assert(memcmp(before + (size_t)index * 64u, bucket, sizeof(bucket)) == 0);
    }
    free(before);
    free(expected.items);
    free(got.items);
    free(other.items);
    bcf_x_table_destroy(replay);
    bcf_x_table_destroy(direct);
    bcf_x_table_destroy(source);
  }
}

/* Mode G is intentionally tested through forced targets rather than public
 * merge planning. This exercises unequal sources, same-target construction,
 * and skipped targets against exact private replay with identical inputs. */
static void test_fixed_sparse_levels(const bcf_config_t *cfg) {
  uint32_t triples[][3] = {
      {0u, 0u, 0u}, {0u, 1u, 1u}, {1u, 0u, 2u},
      {0u, 2u, 3u}, {2u, 1u, 3u}, {3u, 3u, 3u},
      {0u, cfg->rem_bits - 2u, cfg->rem_bits - 1u},
  };
  for (size_t case_index = 0u;
       case_index < sizeof(triples) / sizeof(*triples); ++case_index) {
    const uint32_t left_level = triples[case_index][0];
    const uint32_t right_level = triples[case_index][1];
    const uint32_t target_level = triples[case_index][2];
    bcf_err_t error = BCF_OK;
    bcf_filter_t *left =
        bcf_internal_target_create(cfg, 1u, left_level, &error);
    bcf_filter_t *right =
        bcf_internal_target_create(cfg, 1u, right_level, &error);
    bcf_filter_t *direct =
        bcf_internal_target_create(cfg, 1u, target_level, &error);
    bcf_filter_t *replay =
        bcf_internal_target_create(cfg, 1u, target_level, &error);
    assert(left != NULL && right != NULL && direct != NULL && replay != NULL);
    for (uint64_t i = 0u; i < 12u; ++i) {
      uint64_t a = ((i % cfg->minibuckets) << cfg->rem_bits) +
          i / cfg->minibuckets;
      uint64_t b = (((i + 11u) % cfg->minibuckets) << cfg->rem_bits) +
          (i + 11u) / cfg->minibuckets;
      assert(bcf_internal_generation_replay(left, a) == BCF_OK);
      assert(bcf_internal_generation_replay(right, b) == BCF_OK);
    }
    fixed_snapshot_t before_left = fixed_snapshot(left);
    fixed_snapshot_t before_right = fixed_snapshot(right);
    assert(bcf_internal_generation_merge_direct_sparse(left, right, direct) ==
           BCF_OK);
    assert(bcf_internal_generation_migrate(left, replay) == BCF_OK);
    assert(bcf_internal_generation_migrate(right, replay) == BCF_OK);
    fixed_snapshot_t expected = fixed_snapshot(replay);
    fixed_snapshot_t actual = fixed_snapshot(direct);
    fixed_snapshot_t after_left = fixed_snapshot(left);
    fixed_snapshot_t after_right = fixed_snapshot(right);
    assert(bcf_filter_validate(direct) && bcf_filter_validate(replay));
    assert_fixed_lock_bits_clear(direct);
    assert(expected.count == actual.count);
    assert(memcmp(expected.items, actual.items,
                  expected.count * sizeof(*expected.items)) == 0);
    assert(before_left.count == after_left.count &&
           before_right.count == after_right.count);
    assert(memcmp(before_left.items, after_left.items,
                  before_left.count * sizeof(*before_left.items)) == 0);
    assert(memcmp(before_right.items, after_right.items,
                  before_right.count * sizeof(*before_right.items)) == 0);
    free(after_right.items);
    free(after_left.items);
    free(actual.items);
    free(expected.items);
    free(before_right.items);
    free(before_left.items);
    bcf_internal_generation_destroy(replay);
    bcf_internal_generation_destroy(direct);
    bcf_internal_generation_destroy(right);
    bcf_internal_generation_destroy(left);
  }
}

static void test_x_sparse_levels(bcf_x_profile_t profile) {
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  for (uint32_t left_level = 0u; left_level <= 3u; ++left_level) {
    for (uint32_t right_level = 0u; right_level <= 3u; ++right_level) {
      const uint32_t first = left_level > right_level ? left_level : right_level;
      for (uint32_t target_level = first; target_level <= 3u; ++target_level) {
        bcf_x_table_t *left = bcf_x_table_create(profile, 1u, left_level);
        bcf_x_table_t *right = bcf_x_table_create(profile, 1u, right_level);
        bcf_x_table_t *direct = bcf_x_table_create(profile, 1u, target_level);
        bcf_x_table_t *replay = bcf_x_table_create(profile, 1u, target_level);
        assert(left != NULL && right != NULL && direct != NULL && replay != NULL);
        for (uint32_t i = 0u; i < 10u; ++i) {
          uint32_t lx = i % (left_level + 1u);
          uint32_t rx = (i + 1u) % (right_level + 1u);
          uint64_t lq = (uint64_t)geometry.minibuckets *
              (lx == 0u ? 0u : (UINT32_C(1) << lx) - UINT32_C(1)) + lx;
          uint64_t rq = (uint64_t)geometry.minibuckets *
              (rx == 0u ? 0u : (UINT32_C(1) << rx) - UINT32_C(1)) + rx;
          assert(bcf_x_table_replay(left,
              (lq << geometry.base_remainder_bits) | i, lx) == BCF_OK);
          assert(bcf_x_table_replay(right,
              (rq << geometry.base_remainder_bits) | (i + 17u), rx) == BCF_OK);
        }
        x_snapshot_t before_left = x_snapshot(left);
        x_snapshot_t before_right = x_snapshot(right);
        assert(bcf_x_table_merge_direct_sparse(left, right, direct) == BCF_OK);
        assert(bcf_x_table_migrate_private(left, replay) == BCF_OK);
        assert(bcf_x_table_migrate_private(right, replay) == BCF_OK);
        x_snapshot_t expected = x_snapshot(replay);
        x_snapshot_t actual = x_snapshot(direct);
        x_snapshot_t after_left = x_snapshot(left);
        x_snapshot_t after_right = x_snapshot(right);
        assert(bcf_x_table_validate(direct) && bcf_x_table_validate(replay));
        assert_x_lock_bits_clear(direct);
        assert_x_equal(&expected, &actual);
        assert_x_equal(&before_left, &after_left);
        assert_x_equal(&before_right, &after_right);
        free(after_right.items);
        free(after_left.items);
        free(actual.items);
        free(expected.items);
        free(before_right.items);
        free(before_left.items);
        bcf_x_table_destroy(replay);
        bcf_x_table_destroy(direct);
        bcf_x_table_destroy(right);
        bcf_x_table_destroy(left);
      }
    }
  }
}

/* A source front must be completely checked before migration consumes its
 * records, including malformed tags after otherwise valid earlier records. */
static void test_x_malformed_migration_front(bcf_x_profile_t profile) {
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  bcf_x_table_t *source = bcf_x_table_create(profile, 1u, 2u);
  bcf_x_table_t *target = bcf_x_table_create(profile, 1u, 3u);
  assert(source != NULL && target != NULL);
  const uint32_t low_bits = geometry.base_remainder_bits - 2u;
  for (uint32_t i = 0u; i < 3u; ++i) {
    const uint64_t canonical = ((uint64_t)i << low_bits) | (i + 1u);
    assert(bcf_x_table_replay(source, canonical, i) == BCF_OK);
  }
  uint8_t valid[64];
  assert(bcf_x_test_copy_bucket(source, false, 0u, valid));
  bcf_x_record_t records[64];
  uint32_t count = 0u, metadata = 0u;
  assert(bcf_vx_bucket_enumerate(valid, &geometry, false, 2u, records, 64u,
                                &count));
  assert(count == 3u);
  assert(bcf_x_test_metadata_extent(valid, geometry.minibuckets, &metadata,
                                   &count));
  for (uint32_t failure = 0u; failure < 2u; ++failure) {
    uint8_t invalid[64];
    memcpy(invalid, valid, sizeof(invalid));
    if (failure == 0u) {
      const uint32_t last_tag = metadata + (count - 1u) * 2u;
      for (uint32_t bit = last_tag; bit < last_tag + 2u; ++bit)
        invalid[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
    } else {
      memset(invalid, 255, sizeof(invalid));
      if (geometry.concurrent)
        invalid[63] &= UINT8_C(0x7f);
    }
    assert(bcf_x_test_replace_bucket(source, false, 0u, invalid));
    uint32_t untouched = UINT32_MAX;
    assert(!bcf_vx_bucket_enumerate(invalid, &geometry, false, 2u, records,
                                   64u, &untouched));
    assert(untouched == UINT32_MAX);
    assert(bcf_x_table_migrate_direct(source, target) == BCF_ERR_INTEGRITY);
    assert(bcf_x_table_count(target) == 0u && bcf_x_table_validate(target));
    uint8_t after[64];
    assert(bcf_x_test_copy_bucket(source, false, 0u, after));
    assert(memcmp(after, invalid, sizeof(after)) == 0);
  }
  assert(bcf_x_test_replace_bucket(source, false, 0u, valid));
  assert(bcf_x_table_migrate_direct(source, target) == BCF_OK);
  assert(bcf_x_table_validate(source) && bcf_x_table_validate(target));
  assert(bcf_x_table_count(source) == bcf_x_table_count(target));
  bcf_x_table_destroy(target);
  bcf_x_table_destroy(source);
}

int bcf_case_direct_growth(void) {
  test_fixed_profile(&bcf53_config);
  test_fixed_profile(&bcf36_config);
  test_fixed_profile(&bcf52t_config);
  test_x_profile(BCF_X_PROFILE_53);
  test_x_profile(BCF_X_PROFILE_36);
  test_x_profile(BCF_X_PROFILE_52T);
  test_x_malformed_migration_front(BCF_X_PROFILE_53);
  test_x_malformed_migration_front(BCF_X_PROFILE_36);
  test_x_malformed_migration_front(BCF_X_PROFILE_52T);
  test_x_compact_growth_children(BCF_X_PROFILE_53);
  test_x_compact_growth_children(BCF_X_PROFILE_36);
  test_x_compact_growth_children(BCF_X_PROFILE_52T);
  test_x_tag_preservation(BCF_X_PROFILE_53);
  test_x_tag_preservation(BCF_X_PROFILE_36);
  test_x_tag_preservation(BCF_X_PROFILE_52T);
  test_x_shared_backyard_growth();
  test_fixed_sparse_levels(&bcf53_config);
  test_fixed_sparse_levels(&bcf36_config);
  test_fixed_sparse_levels(&bcf52t_config);
  test_x_sparse_levels(BCF_X_PROFILE_53);
  test_x_sparse_levels(BCF_X_PROFILE_36);
  test_x_sparse_levels(BCF_X_PROFILE_52T);
  return 0;
}
