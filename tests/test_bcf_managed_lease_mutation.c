/* The intentionally mutated point operation retains its admission lease when
 * it enters managed growth. Test-only gate bookkeeping turns that forbidden
 * self-wait into SIGABRT, so this sensitivity test proves the ownership rule
 * without accepting a timeout as evidence. */
#include "draugr/bcf_internal.h"
#include "../src/bcf_fixed_management.h"
#include "../src/bcfx_management.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static uint64_t split_key(size_t ordinal) {
  return ((ordinal & 1u ? UINT64_C(27) : UINT64_C(0)) << 8u) |
      ((uint64_t)(ordinal >> 1u) & UINT64_C(0x7f));
}

static void trigger_fixed_growth(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t index = 0u;
  while (bcf52t_internal_insert_static(&filter->state.core,
                                       split_key(index)) == BCF_OK)
    ++index;
  (void)bcf52t_insert(filter, split_key(index));
  bcf52t_destroy(filter);
}

static void trigger_fixed_batch_growth(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t index = 0u;
  while (bcf52t_internal_insert_static(&filter->state.core,
                                       split_key(index)) == BCF_OK)
    ++index;
  const uint64_t keys[] = {split_key(index), split_key(index + 1u)};
  (void)bcf52t_batch_insert(filter, keys, 2u);
  bcf52t_destroy(filter);
}

static void trigger_x_growth(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t index = 0u;
  while (bcf_x_table_replay(filter->state.table, split_key(index), 0u) ==
         BCF_OK)
    ++index;
  (void)bcf52tx_reinsert(filter, split_key(index), 0u);
  bcf52tx_destroy(filter);
}

static void require_explicit_lease_violation(void (*trigger)(void)) {
  const pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    trigger();
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}

int main(void) {
  require_explicit_lease_violation(trigger_fixed_growth);
  require_explicit_lease_violation(trigger_fixed_batch_growth);
  require_explicit_lease_violation(trigger_x_growth);
  puts("Managed BCF retained-lease mutation was rejected explicitly");
  return 0;
}
