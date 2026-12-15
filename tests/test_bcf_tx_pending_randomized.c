#include "bcf_native_cases.h"
#include "draugr/bcf_internal.h"
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t key; uint32_t width; } item_t;
typedef struct { item_t item[512]; size_t count; } bag_t;
static uint64_t state;
static uint32_t rnd(void) {
  state ^= state >> 12u; state ^= state << 25u; state ^= state >> 27u;
  return (uint32_t)((state * UINT64_C(2685821657736338717)) >> 32u);
}
static bool collect(uint64_t key, uint32_t width, void *arg) {
  bag_t *b = arg; assert(b->count < sizeof(b->item) / sizeof(b->item[0]));
  b->item[b->count++] = (item_t){key, width}; return true;
}
static int compare(const void *a, const void *b) {
  const item_t *x = a, *y = b;
  if (x->key != y->key) return x->key < y->key ? -1 : 1;
  return x->width < y->width ? -1 : x->width != y->width;
}
static void equal_bag(bag_t *expected, const bcf_x_table_t *table) {
  bag_t actual = {0}; assert(bcf_x_table_enumerate(table, collect, &actual) == BCF_OK);
  qsort(expected->item, expected->count, sizeof(expected->item[0]), compare);
  qsort(actual.item, actual.count, sizeof(actual.item[0]), compare);
  assert(expected->count == actual.count && bcf_x_table_count(table) == actual.count);
  for (size_t i = 0; i < actual.count; ++i)
    assert(expected->item[i].key == actual.item[i].key && expected->item[i].width == actual.item[i].width);
}
static uint8_t *save_bytes(const bcf_x_table_t *table, bcf_x_test_layout_t layout) {
  size_t n = (size_t)layout.front_count + layout.back_count;
  uint8_t *result = malloc(n * 64u); assert(result != NULL);
  for (uint32_t i = 0; i < layout.front_count; ++i)
    assert(bcf_x_test_copy_bucket(table, false, i, result + (size_t)i * 64u));
  for (uint32_t i = 0; i < layout.back_count; ++i)
    assert(bcf_x_test_copy_bucket(table, true, i, result + ((size_t)layout.front_count + i) * 64u));
  return result;
}
static bool unchanged(const bcf_x_table_t *table, bcf_x_test_layout_t layout, const uint8_t *before) {
  uint8_t *after = save_bytes(table, layout);
  bool same = memcmp(before, after, ((size_t)layout.front_count + layout.back_count) * 64u) == 0;
  free(after); return same;
}
int bcf_case_tx_pending_randomized(void) {
  const uint32_t bases[] = {1u, 3u, 7u};
  size_t cases=0, success=0, full=0, raw_ok=0, raw_full=0, raw_short=0, replay_ok=0, replay_full=0, observations=0;
  bcf_x_geometry_t geometry; assert(bcf_x_geometry(BCF_X_PROFILE_52T, &geometry));
  for (size_t b=0; b<sizeof(bases)/sizeof(bases[0]); ++b)
   for (uint32_t old=0; old<3u; ++old)
    for (uint32_t target=old+1u; target<=3u; ++target)
     for (uint32_t mode=0; mode<4u; ++mode)
      for (uint32_t seed=0; seed<8u; ++seed) {
       state=UINT64_C(0x9e3779b97f4a7c15) ^ ((uint64_t)bases[b]<<48u) ^ ((uint64_t)old<<40u) ^ ((uint64_t)target<<32u) ^ ((uint64_t)mode<<16u) ^ seed;
       bcf_x_table_t *source=bcf_x_table_create(BCF_X_PROFILE_52T,bases[b],old);
       bcf_x_table_t *candidate=bcf_x_table_create(BCF_X_PROFILE_52T,bases[b],target);
       assert(source != NULL && candidate != NULL);
       bcf_x_test_layout_t layout; assert(bcf_x_test_layout(source,&layout));
       bag_t expected={0};
       for (uint32_t j=0;j<160u;++j) {
        uint64_t key; uint32_t width;
        if (j>0u && (j%7u)==0u && expected.count>0u) {
         item_t item=expected.item[rnd()%expected.count];key=item.key;width=item.width;
        } else {
         width=rnd()%(old+1u);uint32_t mask=(1u<<width)-1u;
         uint32_t front=mode<2u ? rnd()%(layout.front_count<2u?1u:2u) : rnd()%layout.front_count;
         uint32_t mini=mode==0u ? rnd()%4u : rnd()%52u;
         uint32_t low=mode==1u ? rnd()%4u : rnd()%(1u<<(8u-old));
         bcf_x_decoded_t row={.front_bucket=front,.minibucket=mini,.low_remainder=low,.extension=rnd()&mask,.length=width};
         assert(bcf_x_encode(&geometry,bases[b],old,&row,&key));
        }
        bcf_err_t status=bcf_x_table_replay(source,key,width);
        assert(status==BCF_OK || status==BCF_ERR_FULL);
        if(status==BCF_OK) {
         expected.item[expected.count++]=(item_t){key,width};
        }
       }
       assert(bcf_x_table_validate(source)); equal_bag(&expected,source);
       uint8_t *before=save_bytes(source,layout);bcf_err_t result=bcf_x_table_migrate_direct(source,candidate);
       assert(result==BCF_OK || result==BCF_ERR_FULL);assert(unchanged(source,layout,before));
       if(result==BCF_OK){
        assert(bcf_x_table_validate(candidate));equal_bag(&expected,candidate);++success;
        bcf_x_test_layout_t target_layout;assert(bcf_x_test_layout(candidate,&target_layout));
        uint64_t raw=((uint64_t)rnd()<<32u)|rnd();uint32_t selected=UINT32_MAX;
        uint8_t *candidate_before=save_bytes(candidate,target_layout);
        bcf_err_t pending=bcf_x_table_insert_dynamic_52t_with_info(candidate,raw,&selected);
        assert(pending==BCF_OK || pending==BCF_ERR_FULL);
        if(pending==BCF_OK){
         assert(selected<=target);const uint64_t domain=(uint64_t)bases[b]*52u*256u;
         const uint64_t canonical=raw%domain+domain*((raw/domain)&((UINT64_C(1)<<selected)-1u));
         assert(expected.count<512u);expected.item[expected.count++]=(item_t){canonical,selected};
         ++raw_ok;raw_short+=(selected<target);
        }else{++raw_full;assert(selected==UINT32_MAX && unchanged(candidate,target_layout,candidate_before));}
        free(candidate_before);assert(bcf_x_table_validate(candidate));equal_bag(&expected,candidate);
        const item_t requested=expected.item[rnd()%expected.count];candidate_before=save_bytes(candidate,target_layout);
        pending=bcf_x_table_replay(candidate,requested.key,requested.width);
        assert(pending==BCF_OK || pending==BCF_ERR_FULL);
        if(pending==BCF_OK){assert(expected.count<512u);expected.item[expected.count++]=requested;++replay_ok;}
        else{++replay_full;assert(unchanged(candidate,target_layout,candidate_before));}
        free(candidate_before);assert(bcf_x_table_validate(candidate));equal_bag(&expected,candidate);
        assert(unchanged(source,layout,before));observations+=expected.count;
       }else ++full;
       ++cases;
       free(before);bcf_x_table_destroy(candidate);bcf_x_table_destroy(source);
      }
  assert(cases==576u && success>0u && raw_ok>0u && replay_ok>0u && raw_short>0u);
  printf("PASS cases=%zu direct_ok=%zu direct_full=%zu raw_ok=%zu raw_full=%zu raw_short=%zu replay_ok=%zu replay_full=%zu checked_occurrences=%zu\n",cases,success,full,raw_ok,raw_full,raw_short,replay_ok,replay_full,observations);
  return 0;
}
