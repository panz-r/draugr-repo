/* Under the mutation build, an X0 replay is rejected exactly when the
 * maximum-X normalization count is reached. The ordinary public managed test
 * proves the next X0 record fits; this companion establishes its sensitivity. */
#include "draugr/bcf_internal.h"
#include "../src/bcfx_management.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
  bcf_x_table_t *table = bcf_x_table_create(BCF_X_PROFILE_53, 8u, 3u);
  assert(table != NULL);
  const size_t capacity = bcf_x_table_max_x_slot_capacity(table);
  for (size_t i = 0u; i < capacity; ++i) {
    const uint64_t front = i % table->front_count;
    const uint64_t mini = (i / table->front_count) % 53u;
    const uint64_t low =
        (i / ((size_t)table->front_count * 53u)) & UINT64_C(0x1f);
    const uint64_t canonical = ((front * 53u + mini) << 5u) | low;
    assert(bcf_x_table_replay(table, canonical, 0u) == BCF_OK);
  }
  const uint64_t canonical = (UINT64_C(48) << 5u) | UINT64_C(1);
  assert(bcf_x_table_replay(table, canonical, 0u) == BCF_ERR_FULL);
  assert(bcf_x_table_count(table) == capacity);
  bcf_x_table_destroy(table);
  puts("X normalization-capacity mutation was observed");
  return 0;
}
