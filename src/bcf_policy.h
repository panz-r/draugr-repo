#ifndef DRAUGR_BCF_POLICY_H
#define DRAUGR_BCF_POLICY_H

#include "draugr/bcf_filter.h"

typedef struct {
  bcf_options_t options;
  size_t peak_owned_bytes;
} bcf_policy_t;

/* handle_bytes includes embedded cores/gates and handle alignment rounding.
 * Slot allocations are added here. Fixed active bytes exclude the embedded
 * core shell; candidate bytes include its temporary standalone shell. */
bcf_err_t bcf_policy_plan(bcf_profile_id_t profile, const bcf_options_t *options,
                          size_t handle_bytes, bcf_plan_t *out);

/* All explicitly owned live allocations, including control storage, must be
 * present in live_bytes. No allocation or diagnostic update is performed. */
bcf_err_t bcf_policy_candidate_peak(const bcf_policy_t *policy,
                                    size_t live_bytes, size_t candidate_bytes,
                                    size_t *peak);

/* Select the next unpublished candidate level. `minimum_level` is zero for a
 * raw insertion and the retained-X tag for exact replay. A rejected policy is
 * FULL; an impossible/internally inconsistent current level is distinguished
 * from a representable increment overflow. The result is cleared on failure. */
bcf_err_t bcf_policy_next_target_level(uint32_t current_level,
                                       uint32_t minimum_level,
                                       uint32_t maximum_level,
                                       uint32_t *next_level);

/* Merge/restore callers preserve duplicate multiplicity only while the
 * logical union count remains representable. The cleared output makes an
 * overflow result unambiguous to cold-path construction code. */
bcf_err_t bcf_policy_count_sum(size_t left, size_t right, size_t *total);

#endif
