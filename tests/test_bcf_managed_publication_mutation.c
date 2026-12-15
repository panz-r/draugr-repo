/* Mutation sensitivity for the managed transaction boundary.  This target
 * deliberately compiles only the BCF management objects with
 * BCF_MUTATE_PUBLISH_BEFORE_PENDING.  Normal rollback tests require the
 * inverse state below; observing this state proves that they would reject an
 * early publication rather than merely checking eventual validity. */
#include "draugr/bcf_internal.h"
#include "../src/bcf_fixed_management.h"
#include "../src/bcf_management_test.h"
#include "../src/bcfx_management.h"

#include <assert.h>
#include <stdio.h>

static uint64_t split_key(size_t ordinal) {
  return ((ordinal & 1u ? UINT64_C(27) : UINT64_C(0)) << 8u) |
      ((uint64_t)(ordinal >> 1u) & UINT64_C(0x7f));
}

static void fixed_mutation_is_observable(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  bcf_err_t error;
  struct bcf53_t *filter = bcf53_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t count = 0u;
  uint64_t trigger = 0u;
  for (size_t i = 0u; i < 256u; ++i) {
    const uint64_t key = split_key(i);
    const bcf_err_t status =
        bcf53_internal_insert_static(&filter->state.core, key);
    if (status == BCF_ERR_FULL) {
      trigger = key;
      break;
    }
    assert(status == BCF_OK);
    ++count;
  }
  assert(count != 0u);
  bcf_managed_test_force_pending_error(false, BCF_ERR_INTEGRITY);
  assert(bcf53_insert(filter, trigger) == BCF_ERR_INTEGRITY);
  assert(filter->state.core.expansion_level == 1u &&
         bcf53_count(filter) == count + 1u);
  bcf53_destroy(filter);
}

static void x_mutation_is_observable(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  bcf_err_t error;
  struct bcf53x_t *filter = bcf53x_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t count = 0u;
  uint64_t trigger = 0u;
  for (size_t i = 0u; i < 256u; ++i) {
    const uint64_t key = split_key(i);
    const bcf_err_t status = bcf_x_table_replay(filter->state.table, key, 0u);
    if (status == BCF_ERR_FULL) {
      trigger = key;
      break;
    }
    assert(status == BCF_OK);
    ++count;
  }
  assert(count != 0u);
  bcf_managed_test_force_pending_error(true, BCF_ERR_INTEGRITY);
  assert(bcf53x_reinsert(filter, trigger, 0u) == BCF_ERR_INTEGRITY);
  assert(filter->state.table->level == 1u &&
         bcf53x_count(filter) == count + 1u);
  bcf53x_destroy(filter);
}

int main(void) {
  fixed_mutation_is_observable();
  x_mutation_is_observable();
  puts("Managed BCF early-publication mutation was observed");
  return 0;
}
