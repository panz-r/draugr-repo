#include "bcf_native_cases.h"
#include "draugr/bcf_internal.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct { uint64_t key; uint32_t width; } item_t;
typedef struct { item_t items[256]; size_t count; } snapshot_t;
static bool collect(uint64_t key,uint32_t width,void *opaque) {
  snapshot_t *s=opaque;assert(s->count<sizeof(s->items)/sizeof(s->items[0]));
  s->items[s->count++]=(item_t){key,width};return true;
}
static int compare(const void *left,const void *right) {
  const item_t *a=left,*b=right;
  if(a->key!=b->key)return a->key<b->key?-1:1;
  return a->width<b->width?-1:a->width!=b->width;
}
static snapshot_t snapshot(const bcf_x_table_t *table) {
  snapshot_t out={0};assert(bcf_x_table_enumerate(table,collect,&out)==BCF_OK);
  qsort(out.items,out.count,sizeof(out.items[0]),compare);return out;
}
static uint64_t tier_count(const bcf_x_table_t *table,const bcf_x_geometry_t *geometry,
                           const bcf_x_test_layout_t *layout,bool back,uint32_t level) {
  uint64_t total=0u;const uint32_t buckets=back?layout->back_count:layout->front_count;
  for(uint32_t i=0u;i<buckets;++i){
    uint8_t bytes[64];bcf_x_record_t rows[64];uint32_t count=0u;
    assert(bcf_x_test_copy_bucket(table,back,i,bytes));
    assert(bcf_vx_bucket_enumerate(bytes,geometry,back,level,rows,64u,&count));total+=count;
  }
  return total;
}
int bcf_case_tx_direct_component_movement(void) {
  const uint32_t base=1u,old_level=0u,new_level=3u;
  bcf_x_geometry_t geometry;assert(bcf_x_geometry(BCF_X_PROFILE_52T,&geometry));
  bcf_x_table_t *source=bcf_x_table_create(BCF_X_PROFILE_52T,base,old_level);
  bcf_x_table_t *candidate=bcf_x_table_create(BCF_X_PROFILE_52T,base,new_level);
  assert(source!=NULL && candidate!=NULL);
  bcf_x_test_layout_t source_layout,candidate_layout;
  assert(bcf_x_test_layout(source,&source_layout));assert(bcf_x_test_layout(candidate,&candidate_layout));
  const size_t wanted=(size_t)source_layout.front_capacity+7u;size_t inserted=0u;
  for(uint64_t i=0u;inserted<wanted;++i){
    const uint64_t key=((i%geometry.minibuckets)<<geometry.base_remainder_bits)+i/geometry.minibuckets;
    const bcf_err_t status=bcf_x_table_replay(source,key,0u);
    if(status==BCF_OK)++inserted;else assert(status==BCF_ERR_FULL);
  }
  assert(bcf_x_table_validate(source));const snapshot_t before=snapshot(source);
  const uint64_t sf=tier_count(source,&geometry,&source_layout,false,old_level);
  const uint64_t sb=tier_count(source,&geometry,&source_layout,true,old_level);
  assert(sb>0u && sf+sb==before.count);
  assert(bcf_x_table_migrate_direct(source,candidate)==BCF_OK);
  assert(bcf_x_table_validate(candidate));const snapshot_t after=snapshot(candidate);
  const uint64_t cf=tier_count(candidate,&geometry,&candidate_layout,false,new_level);
  const uint64_t cb=tier_count(candidate,&geometry,&candidate_layout,true,new_level);
  assert(before.count==after.count && sf+sb==cf+cb);
  for(size_t i=0u;i<before.count;++i)assert(before.items[i].key==after.items[i].key && before.items[i].width==after.items[i].width);
  assert(cf>sf && cb<sb);
  printf("PASS TX direct migration preserves %zu tagged rows while physical tiers change: source front=%llu back=%llu, candidate front=%llu back=%llu\n",before.count,(unsigned long long)sf,(unsigned long long)sb,(unsigned long long)cf,(unsigned long long)cb);
  bcf_x_table_destroy(candidate);bcf_x_table_destroy(source);return 0;
}
