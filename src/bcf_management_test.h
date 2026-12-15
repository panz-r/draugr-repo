#ifndef DRAUGR_BCF_MANAGEMENT_TEST_H
#define DRAUGR_BCF_MANAGEMENT_TEST_H

/* Deterministic managed-growth scheduling is test-only. Hooks never appear in
 * production objects and must be installed only while unrelated managed calls
 * are quiescent. A callback may block the growing thread at a named boundary. */
#ifdef DRAUGR_BCF_TESTING
typedef enum {
  BCF_MANAGED_TEST_CANDIDATE_ALLOCATED,
  BCF_MANAGED_TEST_BEFORE_CLOSE,
  BCF_MANAGED_TEST_CLOSED_DRAINED,
  BCF_MANAGED_TEST_BEFORE_ADOPT,
  BCF_MANAGED_TEST_BEFORE_DISCARD
} bcf_managed_test_phase_t;
typedef void (*bcf_managed_test_hook_t)(bool dynamic_x,
                                        bcf_managed_test_phase_t phase,
                                        void *context);
void bcf_managed_test_install(bcf_managed_test_hook_t hook, void *context);
void bcf_managed_test_remove(void);
void bcf_managed_test_point(bool dynamic_x, bcf_managed_test_phase_t phase);
/* Force exactly one otherwise-successful pending insertion in an unpublished
 * candidate to fail. This isolates the transaction boundary after migration;
 * it is not an allocation or core-placement fault injector. */
void bcf_managed_test_force_pending_error(bool dynamic_x, bcf_err_t error);
bcf_err_t bcf_managed_test_pending_result(bool dynamic_x, bcf_err_t result);
/* Force exactly one completed unpublished reconstruction to fail, after the
 * optional debug validation and before the pending operation. This test-only
 * boundary stays active even when NDEBUG omits exhaustive audits, so rollback
 * tests can distinguish reconstruction failure from pending-record failure. */
void bcf_managed_test_force_validation_error(bool dynamic_x, bcf_err_t error);
bcf_err_t bcf_managed_test_validation_result(bool dynamic_x, bcf_err_t result);
/* Test-only candidate-allocation failure boundary.  It is injected after
 * policy/peak planning and before the first allocation, so CBMC can prove the
 * public transaction leaves the committed generation untouched without
 * replacing the allocator or weakening production allocation paths. */
void bcf_managed_test_force_candidate_error(bool dynamic_x, bcf_err_t error);
bcf_err_t bcf_managed_test_candidate_result(bool dynamic_x, bcf_err_t result);
#define BCF_MANAGED_TEST_POINT(dynamic_x_, phase_) \
  bcf_managed_test_point((dynamic_x_), (phase_))
#define BCF_MANAGED_TEST_PENDING_RESULT(dynamic_x_, result_) \
  bcf_managed_test_pending_result((dynamic_x_), (result_))
#define BCF_MANAGED_TEST_VALIDATION_RESULT(dynamic_x_, result_) \
  bcf_managed_test_validation_result((dynamic_x_), (result_))
#define BCF_MANAGED_TEST_CANDIDATE_RESULT(dynamic_x_, result_) \
  bcf_managed_test_candidate_result((dynamic_x_), (result_))
#else
#define BCF_MANAGED_TEST_POINT(dynamic_x_, phase_) ((void)0)
#define BCF_MANAGED_TEST_PENDING_RESULT(dynamic_x_, result_) (result_)
#define BCF_MANAGED_TEST_VALIDATION_RESULT(dynamic_x_, result_) (result_)
#define BCF_MANAGED_TEST_CANDIDATE_RESULT(dynamic_x_, result_) (result_)
#endif

#endif
