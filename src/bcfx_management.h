#ifndef DRAUGR_BCFX_MANAGEMENT_H
#define DRAUGR_BCFX_MANAGEMENT_H

#include "bcf_gate.h"
#include "bcf_policy.h"
#include "draugr/bcf_internal.h"

struct bcf_x_table {
  bcf_x_profile_t profile;
  bcf_x_geometry_t geometry;
  uint8_t *front, *back;
  uint32_t base_front_count, front_count, back_count, back_scale, level;
  uint32_t front_capacity, back_capacity;
  size_t count;
};

typedef struct {
  bcf_x_table_t *table;
  bcf_policy_t policy;
  size_t control_bytes;
} bcf_x_state_t;
struct bcf53x_t { bcf_x_state_t state; };
struct bcf36x_t { bcf_x_state_t state; };
struct bcf52tx_t { bcf_x_state_t state; bcf_gate_t gate; };

_Static_assert(_Alignof(struct bcf52tx_t) >= _Alignof(bcf_gate_t),
               "BCF52TX handle allocation must align its embedded gate");
_Static_assert(offsetof(struct bcf52tx_t, gate) % _Alignof(bcf_gate_t) == 0u,
               "BCF52TX gate member must preserve gate alignment");
_Static_assert(sizeof(struct bcf52tx_t) % _Alignof(struct bcf52tx_t) == 0u,
               "BCF52TX handle size must satisfy aligned_alloc");

typedef bcf_gate_t *(*bcf_x_gate_accessor_t)(void *handle);

typedef struct {
  bcf_profile_id_t profile;
  bcf_x_profile_t x_profile;
  size_t handle_bytes, alignment;
  /* NULL for single-threaded handles; otherwise returns the named embedded
   * gate member without byte-offset casts. */
  bcf_x_gate_accessor_t gate_accessor;
} bcf_x_descriptor_t;

typedef enum { BCF_X_PENDING_RAW, BCF_X_PENDING_REPLAY } bcf_x_pending_kind_t;
typedef struct {
  bcf_x_pending_kind_t kind;
  uint64_t fingerprint;
  uint32_t retained_x;
} bcf_x_pending_t;
/* Raw insertion optionally reports the actual retained-X tag chosen after
 * placement fallback. The output is used only by the public observability
 * API; ordinary internal callers pass NULL. */
typedef bcf_err_t (*bcf_x_insert_fn)(bcf_x_table_t *, uint64_t, uint32_t *);
typedef bcf_err_t (*bcf_x_record_reader_fn)(void *, size_t, bcf_x_fingerprint_t *);

void *bcf_x_managed_create(const bcf_x_descriptor_t *, const bcf_options_t *,
                          uint32_t level, bcf_err_t *);
void bcf_x_managed_destroy(bcf_x_state_t *, bcf_gate_t *);
size_t bcf_x_managed_owned(const bcf_x_state_t *);
bcf_err_t bcf_x_managed_grow(bcf_x_state_t *, bcf_gate_t *, bcf_x_insert_fn,
                            const bcf_x_pending_t *, uint32_t *retained_x,
                            uint32_t *preferred_x);
void *bcf_x_managed_merge(const bcf_x_descriptor_t *, const bcf_x_state_t *,
    const bcf_x_state_t *, const bcf_options_t *, bcf_err_t *);
void *bcf_x_managed_restore(const bcf_x_descriptor_t *,
    const bcf_record_stream_info_t *, const bcf_x_fingerprint_t *, size_t,
    const bcf_options_t *, bcf_err_t *);
void *bcf_x_managed_restore_reader(const bcf_x_descriptor_t *,
    const bcf_record_stream_info_t *, bcf_x_record_reader_fn, void *, size_t,
    const bcf_options_t *, bcf_err_t *);
void *bcf_x_managed_restore_reader_trusted_sorted(const bcf_x_descriptor_t *,
    const bcf_record_stream_info_t *, bcf_x_record_reader_fn, void *, size_t,
    const bcf_options_t *, bcf_err_t *);
struct bcf53x_t *bcf53x_internal_restore_reader(const bcf_record_stream_info_t *,
    bcf_x_record_reader_fn, void *, size_t, const bcf_options_t *, bcf_err_t *);
struct bcf36x_t *bcf36x_internal_restore_reader(const bcf_record_stream_info_t *,
    bcf_x_record_reader_fn, void *, size_t, const bcf_options_t *, bcf_err_t *);
struct bcf52tx_t *bcf52tx_internal_restore_reader(const bcf_record_stream_info_t *,
    bcf_x_record_reader_fn, void *, size_t, const bcf_options_t *, bcf_err_t *);
void bcf_x_managed_info(const bcf_x_state_t *, bcf_profile_id_t, uint32_t,
                         bcf_info_t *);
#endif
