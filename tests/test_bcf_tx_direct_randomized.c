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
int bcf_case_tx_direct_randomized(void) {
  const uint32_t bases[] = {1u, 3u, 7u};
  size_t cases=0, success=0, full=0, fallback_ok=0, fallback_full=0, success_back=0, success_shared=0, success_mixed=0, back_cases=0, shared_cases=0, duplicate_cases=0, mixed_cases=0, observations=0;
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
       bag_t expected={0}; bool duplicate=false; uint32_t widths=0;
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
         for(size_t i=0;i<expected.count;++i)
          if(expected.item[i].key==key && expected.item[i].width==width) duplicate=true;
         widths|=1u<<width; expected.item[expected.count++]=(item_t){key,width};
        }
       }
       assert(bcf_x_table_validate(source)); equal_bag(&expected,source);
       size_t backrows=0;bool shared=false;
       for(uint32_t i=0;i<layout.back_count;++i) {
        uint8_t bytes[64];bcf_x_record_t rows[64];uint32_t count=0,first=UINT32_MAX;
        assert(bcf_x_test_copy_bucket(source,true,i,bytes));
        assert(bcf_vx_bucket_enumerate(bytes,&geometry,true,old,rows,64u,&count));backrows+=count;
        for(uint32_t k=0;k<count;++k){uint32_t owner;assert(bcf_x_test_backyard_to_front(source,i,rows[k].crumb,&owner));
         if(first==UINT32_MAX) first=owner; else if(first!=owner) shared=true;}
       }
       uint8_t *before=save_bytes(source,layout);bcf_err_t result=bcf_x_table_migrate_direct(source,candidate);
       assert(result==BCF_OK || result==BCF_ERR_FULL);assert(unchanged(source,layout,before));
       if(result==BCF_OK){assert(bcf_x_table_validate(candidate));equal_bag(&expected,candidate);++success;success_back+=(backrows!=0u);success_shared+=shared;success_mixed+=((widths&(widths-1u))!=0u);observations+=expected.count;}
       else {
        ++full;assert(bcf_x_table_reset(candidate)==BCF_OK && bcf_x_table_count(candidate)==0u);
        bcf_err_t replay=bcf_x_table_migrate_private(source,candidate);
        assert(replay==BCF_OK || replay==BCF_ERR_FULL);assert(unchanged(source,layout,before));
        if(replay==BCF_OK){assert(bcf_x_table_validate(candidate));equal_bag(&expected,candidate);++fallback_ok;observations+=expected.count;}
        else ++fallback_full;
       }
       ++cases;back_cases+=(backrows!=0u);shared_cases+=shared;duplicate_cases+=duplicate;mixed_cases+=((widths&(widths-1u))!=0u);
       free(before);bcf_x_table_destroy(candidate);bcf_x_table_destroy(source);
      }
  assert(cases==576u && success>0u && back_cases>0u && shared_cases>0u && duplicate_cases>0u && mixed_cases>0u && success_back>0u && success_shared>0u && success_mixed>0u);
  printf("PASS cases=%zu direct_ok=%zu full=%zu fallback_ok=%zu fallback_full=%zu ok_back=%zu ok_shared=%zu ok_mixed=%zu source_back=%zu shared_back=%zu duplicate=%zu mixed_width=%zu checked_occurrences=%zu\n",cases,success,full,fallback_ok,fallback_full,success_back,success_shared,success_mixed,back_cases,shared_cases,duplicate_cases,mixed_cases,observations);
  return 0;
}
