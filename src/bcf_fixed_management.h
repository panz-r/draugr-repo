#ifndef DRAUGR_BCF_FIXED_MANAGEMENT_H
#define DRAUGR_BCF_FIXED_MANAGEMENT_H

#include "bcf_policy.h"
#include "bcf_gate.h"
#include "draugr/bcf_internal.h"

typedef struct {
  bcf_filter_t core;
  bcf_policy_t policy;
  size_t control_bytes;
} bcf_fixed_state_t;

struct bcf53_t { bcf_fixed_state_t state; };
struct bcf36_t { bcf_fixed_state_t state; };
struct bcf52t_t { bcf_fixed_state_t state; bcf_gate_t gate; };

_Static_assert(_Alignof(struct bcf52t_t) >= _Alignof(bcf_gate_t),
               "BCF52T handle allocation must align its embedded gate");
_Static_assert(offsetof(struct bcf52t_t, gate) % _Alignof(bcf_gate_t) == 0u,
               "BCF52T gate member must preserve gate alignment");
_Static_assert(sizeof(struct bcf52t_t) % _Alignof(struct bcf52t_t) == 0u,
               "BCF52T handle size must satisfy aligned_alloc");

typedef bcf_gate_t *(*bcf_fixed_gate_accessor_t)(void *handle);

typedef struct {
  bcf_profile_id_t profile;
  const bcf_config_t *base;
  size_t handle_bytes, alignment;
  /* NULL for single-threaded handles; otherwise returns the named embedded
   * gate member without byte-offset casts. */
  bcf_fixed_gate_accessor_t gate_accessor;
} bcf_fixed_descriptor_t;

typedef bcf_err_t (*bcf_fixed_insert_fn)(bcf_filter_t *, uint64_t);
typedef bcf_err_t (*bcf_fixed_record_reader_fn)(void *, size_t, uint64_t *);

void *bcf_fixed_create(const bcf_fixed_descriptor_t *, const bcf_options_t *,
                       uint32_t level, bcf_err_t *);
void bcf_fixed_destroy(bcf_fixed_state_t *, bcf_gate_t *);
size_t bcf_fixed_owned(const bcf_fixed_state_t *);
bcf_err_t bcf_fixed_grow_insert(bcf_fixed_state_t *, bcf_gate_t *,
                                bcf_fixed_insert_fn, uint64_t);
void *bcf_fixed_merge(const bcf_fixed_descriptor_t *, const bcf_fixed_state_t *,
                      const bcf_fixed_state_t *, const bcf_options_t *, bcf_err_t *);
void *bcf_fixed_restore(const bcf_fixed_descriptor_t *,
                        const bcf_record_stream_info_t *, const uint64_t *, size_t,
                        const bcf_options_t *, bcf_err_t *);
void *bcf_fixed_restore_reader(const bcf_fixed_descriptor_t *,
    const bcf_record_stream_info_t *, bcf_fixed_record_reader_fn, void *, size_t,
    const bcf_options_t *, bcf_err_t *);
/* Used only by the V1 loader after persist_parse() has validated framing,
 * CRC, and every logical record in canonical order. */
void *bcf_fixed_restore_reader_trusted_sorted(const bcf_fixed_descriptor_t *,
    const bcf_record_stream_info_t *, bcf_fixed_record_reader_fn, void *, size_t,
    const bcf_options_t *, bcf_err_t *);

struct bcf53_t *bcf53_internal_restore_reader(const bcf_record_stream_info_t *,
    bcf_fixed_record_reader_fn, void *, size_t, const bcf_options_t *, bcf_err_t *);
struct bcf36_t *bcf36_internal_restore_reader(const bcf_record_stream_info_t *,
    bcf_fixed_record_reader_fn, void *, size_t, const bcf_options_t *, bcf_err_t *);
struct bcf52t_t *bcf52t_internal_restore_reader(const bcf_record_stream_info_t *,
    bcf_fixed_record_reader_fn, void *, size_t, const bcf_options_t *, bcf_err_t *);
void bcf_fixed_info(const bcf_fixed_state_t *, bcf_profile_id_t, uint32_t slots,
                    size_t count, bcf_info_t *);

static inline void bcf_fixed_exclusive_enter(bcf_gate_t *gate) {
  if (gate != NULL) {
    bcf_gate_writer_lock(gate);
    bcf_gate_close_and_drain(gate);
  }
}
static inline void bcf_fixed_exclusive_leave(bcf_gate_t *gate) {
  if (gate != NULL) {
    bcf_gate_reopen(gate);
    bcf_gate_writer_unlock(gate);
  }
}
#endif
