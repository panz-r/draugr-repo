#ifndef DRAUGR_BCF_TEST_FIXTURES_H
#define DRAUGR_BCF_TEST_FIXTURES_H

#include "../src/bcf_fixed_management.h"
#include "../src/bcfx_management.h"
#include <stdlib.h>
#include <string.h>

/* Explicit-level fixtures for private kernel/transform tests. Their public
 * handles have growth disabled at the chosen level, so a placement test cannot
 * silently turn into a resize test. These are not application compatibility
 * wrappers; tests of the managed contract call the v2 API directly. */
static inline void bcf_fixture_error(bcf_err_t *out, bcf_err_t error) {
  if (out != NULL) *out = error;
}

static inline void *bcf_fixture_wrap_fixed(const bcf_fixed_descriptor_t *d,
                                           bcf_filter_t *core, bcf_err_t *error) {
  if (core == NULL) return NULL;
  bcf_options_t options = BCF_OPTIONS_INIT(core->base_num_front_buckets,
                                          core->expansion_level);
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(d->profile, &options, d->handle_bytes, &plan);
  bcf_fixed_state_t *state = status == BCF_OK
      ? aligned_alloc(d->alignment, d->handle_bytes) : NULL;
  if (state == NULL) {
    bcf_internal_generation_destroy(core);
    bcf_fixture_error(error, status == BCF_OK ? BCF_ERR_ALLOC : status);
    return NULL;
  }
  memset(state, 0, d->handle_bytes);
  bcf_gate_t *gate = d->gate_accessor == NULL ? NULL :
      d->gate_accessor(state);
  if (gate != NULL && !bcf_gate_init(gate, 0u)) {
    free(state);
    bcf_internal_generation_destroy(core);
    bcf_fixture_error(error, BCF_ERR_ALLOC);
    return NULL;
  }
  state->core = *core;
  free(core);
  state->policy.options = options;
  state->control_bytes = plan.control_bytes;
  state->policy.peak_owned_bytes = bcf_fixed_owned(state);
  bcf_fixture_error(error, BCF_OK);
  return state;
}

static inline void *bcf_fixture_wrap_x(const bcf_x_descriptor_t *d,
                                       bcf_x_table_t *table, bcf_err_t *error) {
  if (table == NULL) return NULL;
  bcf_options_t options = BCF_OPTIONS_INIT(table->base_front_count, table->level);
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(d->profile, &options, d->handle_bytes, &plan);
  bcf_x_state_t *state = status == BCF_OK
      ? aligned_alloc(d->alignment, d->handle_bytes) : NULL;
  if (state == NULL) {
    bcf_x_table_destroy(table);
    bcf_fixture_error(error, status == BCF_OK ? BCF_ERR_ALLOC : status);
    return NULL;
  }
  memset(state, 0, d->handle_bytes);
  bcf_gate_t *gate = d->gate_accessor == NULL ? NULL :
      d->gate_accessor(state);
  if (gate != NULL && !bcf_gate_init(gate, 0u)) {
    free(state);
    bcf_x_table_destroy(table);
    bcf_fixture_error(error, BCF_ERR_ALLOC);
    return NULL;
  }
  state->table = table;
  state->policy.options = options;
  state->control_bytes = plan.control_bytes;
  state->policy.peak_owned_bytes = bcf_x_managed_owned(state);
  bcf_fixture_error(error, BCF_OK);
  return state;
}

#define BCF_FIXED_FIXTURE(prefix, id_, config_, gate_accessor_)               \
  static const bcf_fixed_descriptor_t prefix##_fixture_descriptor = {       \
    id_, &(config_), sizeof(struct prefix##_t), _Alignof(struct prefix##_t), \
    gate_accessor_};                                                          \
  static inline struct prefix##_t *prefix##_fixture_create_level(size_t fronts, \
      uint32_t level, bcf_err_t *error) {                                    \
    bcf_options_t options = BCF_OPTIONS_INIT(fronts, level);                  \
    return bcf_fixed_create(&prefix##_fixture_descriptor, &options, level, error); \
  }                                                                         \
  static inline struct prefix##_t *prefix##_fixture_create(size_t fronts) {  \
    return prefix##_fixture_create_level(fronts, 0u, NULL);                   \
  }                                                                         \
  static inline struct prefix##_t *prefix##_fixture_expand(const struct prefix##_t *f, \
      bcf_err_t *error) {                                                   \
    bcf_filter_t *core = bcf_filter_expand(prefix##_internal_core_const(f), error); \
    return bcf_fixture_wrap_fixed(&prefix##_fixture_descriptor, core, error); \
  }                                                                         \
  static inline struct prefix##_t *prefix##_fixture_merge(const struct prefix##_t *a, \
      const struct prefix##_t *b, bcf_err_t *error) {                         \
    bcf_filter_t *core = bcf_filter_merge(prefix##_internal_core_const(a),    \
                                         prefix##_internal_core_const(b), error); \
    return bcf_fixture_wrap_fixed(&prefix##_fixture_descriptor, core, error); \
  }
static inline bcf_gate_t *bcf52t_fixture_gate(void *handle) {
  return &((struct bcf52t_t *)handle)->gate;
}
BCF_FIXED_FIXTURE(bcf53, BCF_PROFILE_53, bcf53_config, NULL)
BCF_FIXED_FIXTURE(bcf36, BCF_PROFILE_36, bcf36_config, NULL)
BCF_FIXED_FIXTURE(bcf52t, BCF_PROFILE_52T, bcf52t_config, bcf52t_fixture_gate)
#undef BCF_FIXED_FIXTURE

#define BCF_X_FIXTURE(prefix, id_, xprofile_, gate_accessor_)                 \
  static const bcf_x_descriptor_t prefix##_fixture_descriptor = {             \
    id_, xprofile_, sizeof(struct prefix##_t), _Alignof(struct prefix##_t),  \
    gate_accessor_};                                                          \
  static inline struct prefix##_t *prefix##_fixture_create_level(size_t fronts, \
      uint32_t level, bcf_err_t *error) {                                    \
    bcf_options_t options = BCF_OPTIONS_INIT(fronts, level);                  \
    return bcf_x_managed_create(&prefix##_fixture_descriptor, &options, level, error); \
  }                                                                         \
  static inline struct prefix##_t *prefix##_fixture_create(size_t fronts) {  \
    return prefix##_fixture_create_level(fronts, 0u, NULL);                   \
  }                                                                         \
  static inline struct prefix##_t *prefix##_fixture_expand(const struct prefix##_t *f, \
      bcf_err_t *error) {                                                   \
    bcf_x_table_t *table = bcf_x_table_expand(f == NULL ? NULL : f->state.table, error); \
    return bcf_fixture_wrap_x(&prefix##_fixture_descriptor, table, error);     \
  }                                                                         \
  static inline struct prefix##_t *prefix##_fixture_merge(const struct prefix##_t *a, \
      const struct prefix##_t *b, bcf_err_t *error) {                         \
    bcf_x_table_t *table = bcf_x_table_merge(a == NULL ? NULL : a->state.table, \
                                             b == NULL ? NULL : b->state.table, error); \
    return bcf_fixture_wrap_x(&prefix##_fixture_descriptor, table, error);     \
  }
static inline bcf_gate_t *bcf52tx_fixture_gate(void *handle) {
  return &((struct bcf52tx_t *)handle)->gate;
}
BCF_X_FIXTURE(bcf53x, BCF_PROFILE_53X, BCF_X_PROFILE_53, NULL)
BCF_X_FIXTURE(bcf36x, BCF_PROFILE_36X, BCF_X_PROFILE_36, NULL)
BCF_X_FIXTURE(bcf52tx, BCF_PROFILE_52TX, BCF_X_PROFILE_52T,
              bcf52tx_fixture_gate)
#undef BCF_X_FIXTURE
#endif
