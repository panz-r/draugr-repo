#include "bcf_native_cases.h"
#include "draugr/bcf_internal.h"
#include "../src/bcf_fixed_management.h"
#include "../src/bcfx_management.h"
#include "../src/bcf_management_test.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DRAUGR_BCF_LIFETIME_ALLOC
/* The lifetime schedule needs one real allocation address to recur in a later
 * production candidate.  Retain only the retired X-table header, whose size
 * is invariant across expansion levels, and return it to the next matching
 * calloc.  The table's payload allocations still use libc normally. */
void *__real_calloc(size_t count, size_t size);
void __real_free(void *pointer);

static void *lifetime_reuse_target;
static void *lifetime_reuse_held;
static void *lifetime_reuse_observed;
static bool lifetime_capture_target;
static bool lifetime_reuse_enabled;
static bool lifetime_fail_next_calloc;
static bool lifetime_fail_observed;

void *__wrap_calloc(size_t count, size_t size) {
  if (lifetime_fail_next_calloc) {
    lifetime_fail_next_calloc = false;
    lifetime_fail_observed = true;
    return NULL;
  }
  if (lifetime_reuse_enabled && lifetime_reuse_held != NULL && count == 1u &&
      size == sizeof(bcf_x_table_t)) {
    void *pointer = lifetime_reuse_held;
    lifetime_reuse_held = NULL;
    lifetime_reuse_observed = pointer;
    memset(pointer, 0, size);
    return pointer;
  }
  return __real_calloc(count, size);
}

void __wrap_free(void *pointer) {
  if (lifetime_capture_target && pointer == lifetime_reuse_target) {
    lifetime_capture_target = false;
    lifetime_reuse_held = pointer;
    return;
  }
  __real_free(pointer);
}

static void lifetime_allocator_begin(void *retired_table) {
  assert(retired_table != NULL);
  lifetime_reuse_target = retired_table;
  lifetime_reuse_held = NULL;
  lifetime_reuse_observed = NULL;
  lifetime_capture_target = true;
  lifetime_reuse_enabled = false;
  lifetime_fail_next_calloc = false;
  lifetime_fail_observed = false;
}

static void lifetime_allocator_fail_candidate(void) {
  assert(lifetime_reuse_held == lifetime_reuse_target);
  lifetime_fail_next_calloc = true;
}

static void lifetime_allocator_enable_reuse(void) {
  assert(lifetime_reuse_held == lifetime_reuse_target);
  lifetime_reuse_enabled = true;
}

static void lifetime_allocator_end(void) {
  assert(!lifetime_capture_target);
  assert(lifetime_reuse_held == NULL);
  assert(lifetime_reuse_observed == lifetime_reuse_target);
  lifetime_reuse_target = NULL;
  lifetime_reuse_observed = NULL;
  lifetime_reuse_enabled = false;
}
#endif

static bcf_err_t bcf52tx_insert_without_info(struct bcf52tx_t *filter,
                                              uint64_t key) {
  return bcf52tx_insert(filter, key, NULL);
}

/* Pause exactly after an unpublished candidate is allocated. The main thread
 * deletes one resident copy while admission is still open; the grower must
 * close/drain, retry the committed generation, discard its candidate, and
 * return success without changing level. This is intentionally a real public
 * T/TX operation sequence, with private setup only to reach a level-0 FULL
 * state without already invoking managed growth. */
typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t condition;
  bool dynamic_x, candidate, resume;
  bcf_managed_test_phase_t stop;
} schedule_t;

typedef struct {
  struct bcf52t_t *filter;
  bcf_err_t result;
} fixed_grow_t;
typedef struct {
  struct bcf52tx_t *filter;
  bcf_err_t result;
} x_grow_t;

static void pause_after_candidate(bool dynamic_x, bcf_managed_test_phase_t phase,
                                  void *opaque) {
  schedule_t *schedule = opaque;
  if (dynamic_x != schedule->dynamic_x ||
      phase != schedule->stop)
    return;
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  schedule->candidate = true;
  assert(pthread_cond_broadcast(&schedule->condition) == 0);
  while (!schedule->resume)
    assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

static void schedule_init(schedule_t *schedule, bool dynamic_x,
                          bcf_managed_test_phase_t stop) {
  *schedule = (schedule_t){.dynamic_x = dynamic_x, .stop = stop};
  assert(pthread_mutex_init(&schedule->mutex, NULL) == 0);
  assert(pthread_cond_init(&schedule->condition, NULL) == 0);
  bcf_managed_test_install(pause_after_candidate, schedule);
}
static void schedule_wait_candidate(schedule_t *schedule) {
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  while (!schedule->candidate)
    assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}
static void schedule_destroy(schedule_t *schedule) {
  bcf_managed_test_remove();
  assert(pthread_cond_destroy(&schedule->condition) == 0);
  assert(pthread_mutex_destroy(&schedule->mutex) == 0);
}

static void *grow_fixed(void *opaque) {
  fixed_grow_t *grow = opaque;
  grow->result = bcf52t_insert(grow->filter, 0u);
  return NULL;
}
static void *grow_x(void *opaque) {
  x_grow_t *grow = opaque;
  grow->result = bcf52tx_reinsert(grow->filter, 0u, 0u);
  return NULL;
}

static void test_fixed_deletion_during_candidate_allocation(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(&filter->state.core, 0u) == BCF_OK)
    ++copies;
  assert(copies != 0u && bcf52t_internal_insert_static(&filter->state.core, 0u) ==
         BCF_ERR_FULL);
  schedule_t schedule;
  schedule_init(&schedule, false, BCF_MANAGED_TEST_CANDIDATE_ALLOCATED);
  fixed_grow_t grow = {.filter = filter, .result = BCF_ERR_INTEGRITY};
  pthread_t thread;
  assert(pthread_create(&thread, NULL, grow_fixed, &grow) == 0);
  schedule_wait_candidate(&schedule);
  assert(bcf52t_delete(filter, 0u) == BCF_OK);
  /* The hook is still paused until this point, so deletion precedes close. */
  assert(pthread_mutex_lock(&schedule.mutex) == 0);
  schedule.resume = true;
  assert(pthread_cond_broadcast(&schedule.condition) == 0);
  assert(pthread_mutex_unlock(&schedule.mutex) == 0);
  assert(pthread_join(thread, NULL) == 0);
  schedule_destroy(&schedule);
  bcf_info_t info;
  assert(grow.result == BCF_OK && bcf52t_get_info(filter, &info) == BCF_OK);
  assert(info.level == 0u && info.count == copies);
  assert(info.peak_allocated_bytes > info.allocated_bytes);
  assert(bcf52t_validate(filter));
  bcf52t_destroy(filter);
}

static void test_x_deletion_during_candidate_allocation(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 3u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf_x_table_replay(filter->state.table, 0u, 0u) == BCF_OK)
    ++copies;
  assert(copies != 0u &&
         bcf_x_table_replay(filter->state.table, 0u, 0u) == BCF_ERR_FULL);
  schedule_t schedule;
  schedule_init(&schedule, true, BCF_MANAGED_TEST_CANDIDATE_ALLOCATED);
  x_grow_t grow = {.filter = filter, .result = BCF_ERR_INTEGRITY};
  pthread_t thread;
  assert(pthread_create(&thread, NULL, grow_x, &grow) == 0);
  /* Candidate exists but grower has not closed admission. */
  assert(pthread_mutex_lock(&schedule.mutex) == 0);
  while (!schedule.candidate)
    assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0);
  assert(pthread_mutex_unlock(&schedule.mutex) == 0);
  assert(bcf52tx_delete(filter, 0u) == BCF_OK);
  assert(pthread_mutex_lock(&schedule.mutex) == 0);
  schedule.resume = true;
  assert(pthread_cond_broadcast(&schedule.condition) == 0);
  assert(pthread_mutex_unlock(&schedule.mutex) == 0);
  assert(pthread_join(thread, NULL) == 0);
  schedule_destroy(&schedule);
  bcf_info_t info;
  assert(grow.result == BCF_OK && bcf52tx_get_info(filter, &info) == BCF_OK);
  assert(info.level == 0u && info.count == copies);
  assert(info.peak_allocated_bytes > info.allocated_bytes);
  assert(bcf52tx_validate(filter));
  bcf52tx_destroy(filter);
}

/* These fingerprints occupy one level-zero front owner while alternating the
 * remainder bit transferred into the doubled front index. A full source thus
 * has room after a level-one migration. This permits two same-key callers to
 * race for growth without relying on scheduler timing: the first holds writer
 * serialization before close; the second must retry the adopted generation. */
static uint64_t split_key(size_t ordinal) {
  return ((uint64_t)(ordinal % 52u) << 8u) |
      (ordinal & 1u ? UINT64_C(0x80) : UINT64_C(0)) |
      (uint64_t)(ordinal / 2u);
}

typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t condition;
  bool started;
} start_t;

static void start_init(start_t *start) {
  *start = (start_t){0};
  assert(pthread_mutex_init(&start->mutex, NULL) == 0);
  assert(pthread_cond_init(&start->condition, NULL) == 0);
}
static void start_signal(start_t *start) {
  assert(pthread_mutex_lock(&start->mutex) == 0);
  start->started = true;
  assert(pthread_cond_broadcast(&start->condition) == 0);
  assert(pthread_mutex_unlock(&start->mutex) == 0);
}
static void start_wait(start_t *start) {
  assert(pthread_mutex_lock(&start->mutex) == 0);
  while (!start->started)
    assert(pthread_cond_wait(&start->condition, &start->mutex) == 0);
  assert(pthread_mutex_unlock(&start->mutex) == 0);
}
static void start_destroy(start_t *start) {
  assert(pthread_cond_destroy(&start->condition) == 0);
  assert(pthread_mutex_destroy(&start->mutex) == 0);
}

typedef struct {
  struct bcf52t_t *filter;
  start_t *started;
  bcf_err_t result;
} fixed_same_grow_t;
typedef struct {
  struct bcf52tx_t *filter;
  start_t *started;
  bcf_err_t result;
} x_same_grow_t;

static void *grow_fixed_same_key(void *opaque) {
  fixed_same_grow_t *grow = opaque;
  if (grow->started != NULL)
    start_signal(grow->started);
  grow->result = bcf52t_insert(grow->filter, split_key(0u));
  return NULL;
}
static void *grow_x_same_key(void *opaque) {
  x_same_grow_t *grow = opaque;
  if (grow->started != NULL)
    start_signal(grow->started);
  grow->result = bcf52tx_reinsert(grow->filter, split_key(0u), 0u);
  return NULL;
}

static void resume_schedule(schedule_t *schedule) {
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  schedule->resume = true;
  assert(pthread_cond_broadcast(&schedule->condition) == 0);
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

static void test_fixed_same_key_growers(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(&filter->state.core,
                                       split_key(copies)) == BCF_OK)
    ++copies;
  assert(copies != 0u);

  schedule_t schedule;
  schedule_init(&schedule, false, BCF_MANAGED_TEST_BEFORE_CLOSE);
  fixed_same_grow_t first = {.filter = filter, .result = BCF_ERR_INTEGRITY};
  pthread_t first_thread;
  assert(pthread_create(&first_thread, NULL, grow_fixed_same_key, &first) == 0);
  schedule_wait_candidate(&schedule);

  start_t second_started;
  start_init(&second_started);
  fixed_same_grow_t second = {.filter = filter, .started = &second_started,
                               .result = BCF_ERR_INTEGRITY};
  pthread_t second_thread;
  assert(pthread_create(&second_thread, NULL, grow_fixed_same_key, &second) == 0);
  start_wait(&second_started);
  resume_schedule(&schedule);
  assert(pthread_join(first_thread, NULL) == 0);
  assert(pthread_join(second_thread, NULL) == 0);
  start_destroy(&second_started);
  schedule_destroy(&schedule);

  bcf_info_t info;
  assert(first.result == BCF_OK && second.result == BCF_OK);
  assert(bcf52t_get_info(filter, &info) == BCF_OK);
  assert(info.level == 1u && info.count == copies + 2u);
  assert(bcf52t_validate(filter));
  bcf52t_destroy(filter);
}

static void test_x_same_key_growers(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf_x_table_replay(filter->state.table, split_key(copies), 0u) == BCF_OK)
    ++copies;
  assert(copies != 0u);

  schedule_t schedule;
  schedule_init(&schedule, true, BCF_MANAGED_TEST_BEFORE_CLOSE);
  x_same_grow_t first = {.filter = filter, .result = BCF_ERR_INTEGRITY};
  pthread_t first_thread;
  assert(pthread_create(&first_thread, NULL, grow_x_same_key, &first) == 0);
  schedule_wait_candidate(&schedule);

  start_t second_started;
  start_init(&second_started);
  x_same_grow_t second = {.filter = filter, .started = &second_started,
                           .result = BCF_ERR_INTEGRITY};
  pthread_t second_thread;
  assert(pthread_create(&second_thread, NULL, grow_x_same_key, &second) == 0);
  start_wait(&second_started);
  resume_schedule(&schedule);
  assert(pthread_join(first_thread, NULL) == 0);
  assert(pthread_join(second_thread, NULL) == 0);
  start_destroy(&second_started);
  schedule_destroy(&schedule);

  bcf_info_t info;
  assert(first.result == BCF_OK && second.result == BCF_OK);
  assert(bcf52tx_get_info(filter, &info) == BCF_OK);
  assert(info.level == 1u && info.count == copies + 2u);
  assert(bcf52tx_validate(filter));
  bcf52tx_destroy(filter);
}

/* This bounded history crosses a real managed-generation adoption. The
 * grower pauses after closing admission; delete/lookup invocations therefore
 * overlap the insertion, and the gate excludes generation-relative access
 * until reopening.
 * An independent multiset specification searches real-time-consistent orders;
 * no production operation is used to predict an observed result. */
typedef enum {
  MANAGED_HISTORY_INSERT,
  MANAGED_HISTORY_DELETE,
  MANAGED_HISTORY_LOOKUP,
  MANAGED_HISTORY_REINSERT,
} managed_history_op_t;

enum {
  MANAGED_HISTORY_LOOKUP_RESULT = 100,
  MANAGED_HISTORY_MAX_RECORDS = 256,
  MANAGED_HISTORY_MAX_CALLS = 6,
};

typedef struct {
  uint64_t fingerprint;
  uint32_t retained_x;
} managed_history_record_t;

typedef struct {
  managed_history_record_t records[MANAGED_HISTORY_MAX_RECORDS];
  size_t count;
} managed_history_snapshot_t;

typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t condition;
  bool dynamic_x;
  bool candidate_ready;
  bool candidate_resume;
  bool gate_closed;
  bool gate_resume;
  unsigned overlap_started;
} managed_history_schedule_t;

typedef struct {
  void *filter;
  managed_history_schedule_t *schedule;
  _Atomic unsigned *clock;
  uint64_t key;
  managed_history_op_t operation;
  bool notify_started;
  unsigned invocation;
  unsigned response;
  int result;
  uint32_t retained_x;
  bcf_x_insert_info_t insert_info;
  bool fail_pending;
} managed_history_call_t;

static void managed_history_growth_hook(bool dynamic_x,
                                        bcf_managed_test_phase_t phase,
                                        void *opaque) {
  managed_history_schedule_t *schedule = opaque;
  if (dynamic_x != schedule->dynamic_x ||
      phase != BCF_MANAGED_TEST_CANDIDATE_ALLOCATED)
    return;
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  schedule->candidate_ready = true;
  assert(pthread_cond_broadcast(&schedule->condition) == 0);
  while (!schedule->candidate_resume)
    assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

static void managed_history_gate_hook(bcf_gate_test_phase_t phase,
                                      void *opaque) {
  managed_history_schedule_t *schedule = opaque;
  if (phase != BCF_GATE_CLOSED)
    return;
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  schedule->gate_closed = true;
  assert(pthread_cond_broadcast(&schedule->condition) == 0);
  while (!schedule->gate_resume)
    assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

static void managed_history_schedule_init(managed_history_schedule_t *schedule,
                                          bool dynamic_x) {
  *schedule = (managed_history_schedule_t){.dynamic_x = dynamic_x};
  assert(pthread_mutex_init(&schedule->mutex, NULL) == 0);
  assert(pthread_cond_init(&schedule->condition, NULL) == 0);
  bcf_managed_test_install(managed_history_growth_hook, schedule);
  bcf_gate_test_set_hook(managed_history_gate_hook, schedule);
}

static void managed_history_wait_candidate(managed_history_schedule_t *schedule) {
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  while (!schedule->candidate_ready)
    assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  schedule->candidate_resume = true;
  assert(pthread_cond_broadcast(&schedule->condition) == 0);
  while (!schedule->gate_closed)
    assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

static void managed_history_release_after_invocations(
    managed_history_schedule_t *schedule, unsigned expected) {
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  while (schedule->overlap_started != expected)
    assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  schedule->gate_resume = true;
  assert(pthread_cond_broadcast(&schedule->condition) == 0);
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

static void managed_history_schedule_destroy(managed_history_schedule_t *schedule) {
  bcf_gate_test_set_hook(NULL, NULL);
  bcf_managed_test_remove();
  assert(pthread_cond_destroy(&schedule->condition) == 0);
  assert(pthread_mutex_destroy(&schedule->mutex) == 0);
}

static int managed_history_apply(void *filter, bool dynamic_x,
                                 managed_history_op_t operation, uint64_t key) {
  if (operation == MANAGED_HISTORY_INSERT)
    return dynamic_x ? (int)bcf52tx_insert(filter, key, NULL)
                     : (int)bcf52t_insert(filter, key);
  if (operation == MANAGED_HISTORY_DELETE)
    return dynamic_x ? (int)bcf52tx_delete(filter, key)
                     : (int)bcf52t_delete(filter, key);
  return MANAGED_HISTORY_LOOKUP_RESULT +
      (dynamic_x ? (int)bcf52tx_lookup(filter, key)
                 : (int)bcf52t_lookup(filter, key));
}

static void *managed_history_worker(void *opaque) {
  managed_history_call_t *call = opaque;
  call->invocation = atomic_fetch_add_explicit(call->clock, 1u,
                                                memory_order_relaxed);
  if (call->notify_started) {
    assert(pthread_mutex_lock(&call->schedule->mutex) == 0);
    ++call->schedule->overlap_started;
    assert(pthread_cond_broadcast(&call->schedule->condition) == 0);
    assert(pthread_mutex_unlock(&call->schedule->mutex) == 0);
  }
  if (call->fail_pending)
    bcf_managed_test_force_pending_error(call->schedule->dynamic_x,
                                         BCF_ERR_INTEGRITY);
  if (call->schedule->dynamic_x && call->operation == MANAGED_HISTORY_INSERT)
    call->result = bcf52tx_insert(call->filter, call->key, &call->insert_info);
  else if (call->operation == MANAGED_HISTORY_REINSERT)
    call->result = bcf52tx_reinsert(call->filter, call->key, call->retained_x);
  else
    call->result = managed_history_apply(call->filter, call->schedule->dynamic_x,
                                         call->operation, call->key);
  call->response = atomic_fetch_add_explicit(call->clock, 1u,
                                              memory_order_relaxed);
  return NULL;
}

static bool managed_history_collect_fixed(uint64_t fingerprint, void *opaque) {
  managed_history_snapshot_t *snapshot = opaque;
  assert(snapshot->count < MANAGED_HISTORY_MAX_RECORDS);
  snapshot->records[snapshot->count++] = (managed_history_record_t){
      .fingerprint = fingerprint, .retained_x = 0u};
  return true;
}

static bool managed_history_collect_x(uint64_t fingerprint, uint32_t retained_x,
                                      void *opaque) {
  managed_history_snapshot_t *snapshot = opaque;
  assert(snapshot->count < MANAGED_HISTORY_MAX_RECORDS);
  snapshot->records[snapshot->count++] = (managed_history_record_t){
      .fingerprint = fingerprint, .retained_x = retained_x};
  return true;
}

static int managed_history_record_compare(const void *left, const void *right) {
  const managed_history_record_t *a = left;
  const managed_history_record_t *b = right;
  if (a->fingerprint != b->fingerprint)
    return a->fingerprint < b->fingerprint ? -1 : 1;
  if (a->retained_x != b->retained_x)
    return a->retained_x < b->retained_x ? -1 : 1;
  return 0;
}

static bool managed_history_snapshot(void *filter, bool dynamic_x,
                                     managed_history_snapshot_t *snapshot) {
  *snapshot = (managed_history_snapshot_t){0};
  bcf_err_t status = dynamic_x
      ? bcf52tx_enumerate(filter, managed_history_collect_x, snapshot)
      : bcf52t_enumerate(filter, managed_history_collect_fixed, snapshot);
  if (status != BCF_OK)
    return false;
  qsort(snapshot->records, snapshot->count, sizeof(snapshot->records[0]),
        managed_history_record_compare);
  return true;
}

static bool managed_history_snapshot_equal(const managed_history_snapshot_t *a,
                                           const managed_history_snapshot_t *b) {
  if (a->count != b->count)
    return false;
  for (size_t i = 0u; i < a->count; ++i)
    if (a->records[i].fingerprint != b->records[i].fingerprint ||
        a->records[i].retained_x != b->records[i].retained_x)
      return false;
  return true;
}

/* Static setup reaches a level-zero placement boundary without invoking the
 * managed policy. `split_key(0)` has an existing copy and is known to fit in
 * the next generation, so its public insertion must commit the first growth. */
static void *managed_history_fixture(bool dynamic_x, uint64_t *trigger,
                                     uint64_t *resident, size_t *count) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error = BCF_ERR_INTEGRITY;
  void *filter = dynamic_x ? (void *)bcf52tx_create(&options, &error)
                           : (void *)bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  if (dynamic_x) {
    struct bcf52tx_t *x = filter;
    while (bcf_x_table_replay(x->state.table, split_key(copies), 0u) == BCF_OK)
      ++copies;
  } else {
    struct bcf52t_t *fixed = filter;
    while (bcf52t_internal_insert_static(&fixed->state.core,
                                         split_key(copies)) == BCF_OK)
      ++copies;
  }
  assert(copies > 1u);
  *trigger = split_key(0u);
  *resident = split_key(1u);
  *count = copies;
  return filter;
}

static void managed_history_destroy_filter(void *filter, bool dynamic_x) {
  if (dynamic_x)
    bcf52tx_destroy(filter);
  else
    bcf52t_destroy(filter);
}

/* These histories use B=1, M=52, R=8. Derive matching directly from
 * h=H mod D and e=floor(H/D) mod 2^x, independently of production codecs.
 * Level changes leave D and every existing record's matching set unchanged. */
static uint64_t managed_history_canonical(uint64_t hash, uint32_t tag) {
  const uint64_t domain = UINT64_C(52) * 256u;
  assert(tag <= 3u);
  return hash % domain + domain * ((hash / domain) % (UINT64_C(1) << tag));
}

static bool managed_history_matches(managed_history_record_t record,
                                     uint64_t hash) {
  return record.fingerprint == managed_history_canonical(hash, record.retained_x);
}

static managed_history_snapshot_t managed_history_initial(size_t count) {
  managed_history_snapshot_t out = {.count = count};
  assert(count <= MANAGED_HISTORY_MAX_RECORDS);
  for (size_t i = 0u; i < count; ++i)
    out.records[i] = (managed_history_record_t){
        managed_history_canonical(split_key(i), 0u), 0u};
  if (count > 1u)
    qsort(out.records, count, sizeof(out.records[0]), managed_history_record_compare);
  return out;
}

static bool managed_history_search(const managed_history_call_t *calls,
    unsigned count, unsigned used, bool dynamic_x,
    const managed_history_snapshot_t *state,
    const managed_history_snapshot_t *expected) {
  if (used == (1u << count) - 1u) {
    managed_history_snapshot_t sorted = *state;
    if (sorted.count > 1u)
      qsort(sorted.records, sorted.count, sizeof(sorted.records[0]),
            managed_history_record_compare);
    return managed_history_snapshot_equal(&sorted, expected);
  }
  for (unsigned i = 0u; i < count; ++i) {
    if ((used & (1u << i)) != 0u) continue;
    bool ready = true;
    for (unsigned j = 0u; j < count; ++j)
      if ((used & (1u << j)) == 0u &&
          calls[j].response < calls[i].invocation) ready = false;
    if (!ready) continue;
    const managed_history_call_t *call = &calls[i];
    managed_history_snapshot_t next = *state;
    bool found = false;
    uint32_t longest = 0u;
    for (size_t j = 0u; j < state->count; ++j)
      if (managed_history_matches(state->records[j], call->key)) {
        found = true;
        if (state->records[j].retained_x > longest)
          longest = state->records[j].retained_x;
      }
    if (call->operation == MANAGED_HISTORY_LOOKUP) {
      if (call->result != MANAGED_HISTORY_LOOKUP_RESULT + (int)found) continue;
    } else if (call->operation == MANAGED_HISTORY_DELETE) {
      if (!found) {
        if (call->result != BCF_ERR_NOT_FOUND) continue;
      } else {
        if (call->result != BCF_OK) continue;
        /* All equally specific matches are permitted. Physical tie order is
         * intentionally absent from the logical specification. */
        for (size_t j = 0u; j < state->count; ++j) {
          if (state->records[j].retained_x != longest ||
              !managed_history_matches(state->records[j], call->key)) continue;
          next = *state;
          next.records[j] = next.records[--next.count];
          if (managed_history_search(calls, count, used | (1u << i),
                                     dynamic_x, &next, expected)) return true;
        }
        continue;
      }
    } else if (call->result == BCF_OK) {
      uint32_t tag = !dynamic_x ? 0u :
          call->operation == MANAGED_HISTORY_REINSERT ? call->retained_x :
          call->insert_info.retained_x;
      if (tag > 3u || next.count == MANAGED_HISTORY_MAX_RECORDS) continue;
      if (dynamic_x && call->operation == MANAGED_HISTORY_INSERT &&
          (call->insert_info.preferred_x > 3u ||
           tag > call->insert_info.preferred_x ||
           call->insert_info.fell_back != (tag < call->insert_info.preferred_x)))
        continue;
      next.records[next.count++] = (managed_history_record_t){
          managed_history_canonical(call->key, tag), tag};
    } else {
      /* Resource failures are supplied by the scheduled operation. This
       * oracle checks their no-effect contract, not packing feasibility. */
      if (call->result != BCF_ERR_FULL && call->result != BCF_ERR_ALLOC &&
          call->result != BCF_ERR_INTEGRITY) continue;
    }
    if (managed_history_search(calls, count, used | (1u << i), dynamic_x,
                               &next, expected)) return true;
  }
  return false;
}

static bool managed_history_check(const managed_history_call_t *calls,
    unsigned count, bool dynamic_x, const managed_history_snapshot_t *before,
    const managed_history_snapshot_t *after) {
  assert(count > 0u && count <= MANAGED_HISTORY_MAX_CALLS);
  for (unsigned i = 0u; i < count; ++i)
    if (calls[i].invocation >= calls[i].response) return false;
  return managed_history_search(calls, count, 0u, dynamic_x, before, after);
}

static void test_managed_growth_history(bool dynamic_x) {
  uint64_t trigger, resident;
  size_t initial_count;
  void *filter = managed_history_fixture(dynamic_x, &trigger, &resident,
                                         &initial_count);
  managed_history_snapshot_t before = managed_history_initial(initial_count);
  managed_history_snapshot_t setup;
  assert(managed_history_snapshot(filter, dynamic_x, &setup));
  assert(managed_history_snapshot_equal(&before, &setup));
  managed_history_schedule_t schedule;
  managed_history_schedule_init(&schedule, dynamic_x);
  _Atomic unsigned clock = 0u;
  managed_history_call_t calls[3] = {
      {.filter = filter,
       .schedule = &schedule,
       .clock = &clock,
       .key = trigger,
       .operation = MANAGED_HISTORY_INSERT},
      {.filter = filter,
       .schedule = &schedule,
       .clock = &clock,
       .key = resident,
       .operation = MANAGED_HISTORY_DELETE,
       .notify_started = true},
      {.filter = filter,
       .schedule = &schedule,
       .clock = &clock,
       .key = trigger,
       .operation = MANAGED_HISTORY_LOOKUP,
       .notify_started = true},
  };
  pthread_t threads[3];
  assert(pthread_create(&threads[0], NULL, managed_history_worker,
                        &calls[0]) == 0);
  managed_history_wait_candidate(&schedule);
  assert(pthread_create(&threads[1], NULL, managed_history_worker,
                        &calls[1]) == 0);
  assert(pthread_create(&threads[2], NULL, managed_history_worker,
                        &calls[2]) == 0);
  managed_history_release_after_invocations(&schedule, 2u);
  for (unsigned i = 0u; i < 3u; ++i)
    assert(pthread_join(threads[i], NULL) == 0);
  managed_history_schedule_destroy(&schedule);

  bcf_info_t actual_info = {0};
  assert((dynamic_x ? bcf52tx_get_info(filter, &actual_info)
                    : bcf52t_get_info(filter, &actual_info)) == BCF_OK);
  assert(calls[0].result == BCF_OK && actual_info.level == 1u);
  assert(actual_info.count == initial_count);
  managed_history_snapshot_t actual_snapshot;
  assert(managed_history_snapshot(filter, dynamic_x, &actual_snapshot));
  assert(dynamic_x ? bcf52tx_validate(filter) : bcf52t_validate(filter));

  assert(managed_history_check(calls, 3u, dynamic_x, &before, &actual_snapshot));
  managed_history_destroy_filter(filter, dynamic_x);
}

static void test_managed_history_oracle(void) {
  const managed_history_snapshot_t empty = {0};
  managed_history_snapshot_t one = {.records = {{0u, 0u}}, .count = 1u};
  managed_history_call_t calls[2] = {
      {.operation = MANAGED_HISTORY_INSERT, .key = 0u,
       .invocation = 0u, .response = 1u, .result = BCF_OK},
      {.operation = MANAGED_HISTORY_LOOKUP, .key = 0u,
       .invocation = 2u, .response = 3u,
       .result = MANAGED_HISTORY_LOOKUP_RESULT + 1}};
  assert(managed_history_check(calls, 2u, false, &empty, &one));
  calls[1].result = MANAGED_HISTORY_LOOKUP_RESULT;
  assert(!managed_history_check(calls, 2u, false, &empty, &one));
  /* A missing duplicate cannot be hidden by a successful lookup. */
  calls[1].operation = MANAGED_HISTORY_INSERT;
  calls[1].result = BCF_OK;
  assert(!managed_history_check(calls, 2u, false, &empty, &one));
  /* Real-time order excludes the otherwise possible insert-before-lookup. */
  calls[1].operation = MANAGED_HISTORY_LOOKUP;
  calls[1].result = MANAGED_HISTORY_LOOKUP_RESULT + 1;
  calls[1].invocation = 0u; calls[1].response = 1u;
  calls[0].invocation = 2u; calls[0].response = 3u;
  assert(!managed_history_check(calls, 2u, false, &empty, &one));
  /* X0 and X1 both match zero: deleting X0 leaves the wrong tagged multiset. */
  const managed_history_snapshot_t mixed = {
      .records = {{0u, 0u}, {0u, 1u}}, .count = 2u};
  calls[0] = (managed_history_call_t){.operation = MANAGED_HISTORY_DELETE,
      .key = 0u, .invocation = 0u, .response = 1u, .result = BCF_OK};
  assert(managed_history_check(calls, 1u, true, &mixed, &one));
  one.records[0].retained_x = 1u;
  assert(!managed_history_check(calls, 1u, true, &mixed, &one));
}

static void test_managed_extended_history(bool dynamic_x, bool rollback) {
  uint64_t trigger, resident;
  size_t initial_count;
  void *filter = managed_history_fixture(dynamic_x, &trigger, &resident,
                                         &initial_count);
  managed_history_snapshot_t before = managed_history_initial(initial_count), after;
  assert(managed_history_snapshot(filter, dynamic_x, &after));
  assert(managed_history_snapshot_equal(&before, &after));
  managed_history_schedule_t schedule;
  managed_history_schedule_init(&schedule, dynamic_x);
  _Atomic unsigned clock = 0u;
  managed_history_call_t calls[6] = {0};
  for (unsigned i = 0u; i < 6u; ++i) {
    calls[i].filter = filter;
    calls[i].schedule = &schedule;
    calls[i].clock = &clock;
    calls[i].key = trigger;
    calls[i].notify_started = i != 0u && i != 5u;
  }
  calls[0].operation = MANAGED_HISTORY_INSERT;
  calls[0].fail_pending = rollback;
  calls[1].operation = MANAGED_HISTORY_INSERT;
  calls[2].operation = MANAGED_HISTORY_DELETE;
  calls[2].key = resident;
  calls[3].operation = MANAGED_HISTORY_LOOKUP;
  calls[4].operation = dynamic_x ? MANAGED_HISTORY_REINSERT : MANAGED_HISTORY_INSERT;
  calls[4].retained_x = dynamic_x ? 1u : 0u;
  /* Exact X1 replay targets the less occupied half of this split fixture;
   * unlike raw insertion it cannot fall back to X0 on local placement FULL. */
  if (dynamic_x) calls[4].key = split_key(40u);
  calls[5].operation = MANAGED_HISTORY_LOOKUP;
  pthread_t threads[5];
  assert(pthread_create(&threads[0], NULL, managed_history_worker, &calls[0]) == 0);
  managed_history_wait_candidate(&schedule);
  for (unsigned i = 1u; i < 5u; ++i)
    assert(pthread_create(&threads[i], NULL, managed_history_worker, &calls[i]) == 0);
  managed_history_release_after_invocations(&schedule, 4u);
  for (unsigned i = 0u; i < 5u; ++i)
    assert(pthread_join(threads[i], NULL) == 0);
  /* A completed post-replacement lookup constrains the search's final state. */
  managed_history_worker(&calls[5]);
  managed_history_schedule_destroy(&schedule);
  assert(calls[0].result == (rollback ? BCF_ERR_INTEGRITY : BCF_OK));
  if (calls[1].result != BCF_OK || calls[2].result != BCF_OK || calls[4].result != BCF_OK)
    fprintf(stderr, "history x=%u rollback=%u results=%d,%d,%d,%d,%d,%d\n",
        (unsigned)dynamic_x, (unsigned)rollback, calls[0].result, calls[1].result,
        calls[2].result, calls[3].result, calls[4].result, calls[5].result);
  assert(calls[1].result == BCF_OK && calls[2].result == BCF_OK &&
         calls[4].result == BCF_OK);
  bcf_info_t info;
  assert((dynamic_x ? bcf52tx_get_info(filter, &info) :
                     bcf52t_get_info(filter, &info)) == BCF_OK);
  assert(info.level == 1u && info.count == initial_count + (rollback ? 1u : 2u));
  assert(managed_history_snapshot(filter, dynamic_x, &after));
  assert(managed_history_check(calls, 6u, dynamic_x, &before, &after));
  assert(dynamic_x ? bcf52tx_validate(filter) : bcf52t_validate(filter));
  managed_history_destroy_filter(filter, dynamic_x);
}

#ifdef DRAUGR_BCF_LIFETIME_ALLOC
/* The reader first observes admission open, then pauses before reserving a
 * slot.  The grower closes and drains that empty gate, pauses before migration,
 * and only then lets the reader make its late reservation.  The production
 * recheck rejects that lease before either old or candidate storage is read. */
typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t condition;
  bool reader_before_reserve;
  bool reader_resume;
  bool reader_released;
  bool grow_drained;
  bool grow_resume;
} lifetime_schedule_t;

typedef struct {
  struct bcf52tx_t *filter;
  uint64_t key;
  _Atomic unsigned *clock;
  unsigned invocation;
  unsigned response;
  bcf_err_t result;
} lifetime_grow_t;

typedef struct {
  struct bcf52tx_t *filter;
  uint64_t key;
  _Atomic unsigned *clock;
  unsigned invocation;
  unsigned response;
  bool found;
} lifetime_lookup_t;

static void lifetime_gate_hook(bcf_gate_test_phase_t phase, void *opaque) {
  lifetime_schedule_t *schedule = opaque;
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  if (phase == BCF_GATE_BEFORE_RESERVE && !schedule->reader_before_reserve) {
    schedule->reader_before_reserve = true;
    assert(pthread_cond_broadcast(&schedule->condition) == 0);
    while (!schedule->reader_resume)
      assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  }
  if (phase == BCF_GATE_RELEASED) {
    schedule->reader_released = true;
    assert(pthread_cond_broadcast(&schedule->condition) == 0);
  }
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

static void lifetime_growth_hook(bool dynamic_x,
                                 bcf_managed_test_phase_t phase,
                                 void *opaque) {
  lifetime_schedule_t *schedule = opaque;
  if (!dynamic_x || phase != BCF_MANAGED_TEST_CLOSED_DRAINED)
    return;
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  schedule->grow_drained = true;
  assert(pthread_cond_broadcast(&schedule->condition) == 0);
  while (!schedule->grow_resume)
    assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

static void lifetime_schedule_init(lifetime_schedule_t *schedule) {
  *schedule = (lifetime_schedule_t){0};
  assert(pthread_mutex_init(&schedule->mutex, NULL) == 0);
  assert(pthread_cond_init(&schedule->condition, NULL) == 0);
  bcf_gate_test_set_hook(lifetime_gate_hook, schedule);
  bcf_managed_test_install(lifetime_growth_hook, schedule);
}

static void lifetime_schedule_destroy(lifetime_schedule_t *schedule) {
  bcf_managed_test_remove();
  bcf_gate_test_set_hook(NULL, NULL);
  assert(pthread_cond_destroy(&schedule->condition) == 0);
  assert(pthread_mutex_destroy(&schedule->mutex) == 0);
}

static void *lifetime_grow(void *opaque) {
  lifetime_grow_t *grow = opaque;
  grow->invocation = atomic_fetch_add_explicit(grow->clock, 1u,
                                                memory_order_relaxed);
  grow->result = bcf52tx_reinsert(grow->filter, grow->key, 0u);
  grow->response = atomic_fetch_add_explicit(grow->clock, 1u,
                                              memory_order_relaxed);
  return NULL;
}

static void *lifetime_lookup(void *opaque) {
  lifetime_lookup_t *lookup = opaque;
  lookup->invocation = atomic_fetch_add_explicit(lookup->clock, 1u,
                                                  memory_order_relaxed);
  lookup->found = bcf52tx_lookup(lookup->filter, lookup->key);
  lookup->response = atomic_fetch_add_explicit(lookup->clock, 1u,
                                                memory_order_relaxed);
  return NULL;
}

static void lifetime_fill_level_one(struct bcf52tx_t *filter) {
  for (size_t i = 0u; i < MANAGED_HISTORY_MAX_RECORDS; ++i) {
    bcf_err_t status =
        bcf_x_table_replay(filter->state.table, split_key(1024u + i), 0u);
    if (status == BCF_ERR_FULL)
      return;
    assert(status == BCF_OK);
  }
  assert(!"level-one fixture did not reach capacity");
}

static void test_managed_lifetime_history(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 2u);
  options.concurrency_slots = 1u;
  bcf_err_t error = BCF_ERR_INTEGRITY;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  for (size_t i = 0u;; ++i) {
    bcf_err_t status = bcf_x_table_replay(filter->state.table, split_key(i), 0u);
    if (status == BCF_ERR_FULL)
      break;
    assert(status == BCF_OK && i < MANAGED_HISTORY_MAX_RECORDS);
  }

  const uint64_t trigger = split_key(0u);
  managed_history_snapshot_t before_first, after_first;
  assert(managed_history_snapshot(filter, true, &before_first));
  void *initial_table = filter->state.table;
  lifetime_allocator_begin(initial_table);
  assert(bcf52tx_reinsert(filter, trigger, 0u) == BCF_OK);
  assert(lifetime_reuse_held == initial_table);
  bcf_info_t info;
  assert(bcf52tx_get_info(filter, &info) == BCF_OK && info.level == 1u);
  assert(managed_history_snapshot(filter, true, &after_first));
  const managed_history_call_t first = {
      .operation = MANAGED_HISTORY_REINSERT,
      .key = trigger,
      .retained_x = 0u,
      .invocation = 0u,
      .response = 1u,
      .result = BCF_OK,
  };
  assert(managed_history_check(&first, 1u, true, &before_first, &after_first));

  lifetime_fill_level_one(filter);
  managed_history_snapshot_t before, unchanged, after;
  assert(managed_history_snapshot(filter, true, &before));
  lifetime_allocator_fail_candidate();
  assert(bcf52tx_reinsert(filter, trigger, 0u) == BCF_ERR_ALLOC);
  assert(lifetime_fail_observed);
  assert(bcf52tx_get_info(filter, &info) == BCF_OK && info.level == 1u);
  assert(managed_history_snapshot(filter, true, &unchanged));
  assert(managed_history_snapshot_equal(&before, &unchanged));

  lifetime_allocator_enable_reuse();
  lifetime_schedule_t schedule;
  lifetime_schedule_init(&schedule);
  _Atomic unsigned clock = 2u;
  lifetime_lookup_t lookup = {.filter = filter, .key = trigger, .clock = &clock};
  pthread_t reader;
  assert(pthread_create(&reader, NULL, lifetime_lookup, &lookup) == 0);
  assert(pthread_mutex_lock(&schedule.mutex) == 0);
  while (!schedule.reader_before_reserve)
    assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0);
  assert(pthread_mutex_unlock(&schedule.mutex) == 0);

  lifetime_grow_t grow = {.filter = filter, .key = trigger, .clock = &clock,
                           .result = BCF_ERR_INTEGRITY};
  pthread_t writer;
  assert(pthread_create(&writer, NULL, lifetime_grow, &grow) == 0);
  assert(pthread_mutex_lock(&schedule.mutex) == 0);
  while (!schedule.grow_drained)
    assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0);
  schedule.reader_resume = true;
  assert(pthread_cond_broadcast(&schedule.condition) == 0);
  while (!schedule.reader_released)
    assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0);
  schedule.grow_resume = true;
  assert(pthread_cond_broadcast(&schedule.condition) == 0);
  assert(pthread_mutex_unlock(&schedule.mutex) == 0);
  assert(pthread_join(writer, NULL) == 0);
  assert(pthread_join(reader, NULL) == 0);
  lifetime_schedule_destroy(&schedule);

  assert(grow.result == BCF_OK && lookup.found);
  assert(lifetime_reuse_observed == initial_table);
  assert(bcf52tx_get_info(filter, &info) == BCF_OK && info.level == 2u);
  assert(managed_history_snapshot(filter, true, &after));
  const managed_history_call_t calls[] = {
      {.operation = MANAGED_HISTORY_REINSERT,
       .key = trigger,
       .retained_x = 0u,
       .invocation = 0u,
       .response = 1u,
       .result = BCF_ERR_ALLOC},
      {.operation = MANAGED_HISTORY_REINSERT,
       .key = trigger,
       .retained_x = 0u,
       .invocation = grow.invocation,
       .response = grow.response,
       .result = grow.result},
      {.operation = MANAGED_HISTORY_LOOKUP,
       .key = trigger,
       .invocation = lookup.invocation,
       .response = lookup.response,
       .result = MANAGED_HISTORY_LOOKUP_RESULT + (int)lookup.found},
  };
  assert(managed_history_check(calls, 3u, true, &before, &after));
  assert(bcf52tx_validate(filter));
  bcf52tx_destroy(filter);
  lifetime_allocator_end();
}
#endif

/* A terminal replacement fails after close. A lookup started in the closed
 * interval must wait for rollback/reopen and observe the original generation,
 * rather than treating contention as a negative query or touching a candidate. */
typedef struct {
  struct bcf52t_t *filter;
  start_t *started;
  bool found;
} fixed_queued_lookup_t;
typedef struct {
  struct bcf52tx_t *filter;
  start_t *started;
  bool found;
} x_queued_lookup_t;

static void *queued_fixed_lookup(void *opaque) {
  fixed_queued_lookup_t *lookup = opaque;
  start_signal(lookup->started);
  lookup->found = bcf52t_lookup(lookup->filter, 0u);
  return NULL;
}
static void *queued_x_lookup(void *opaque) {
  x_queued_lookup_t *lookup = opaque;
  start_signal(lookup->started);
  lookup->found = bcf52tx_lookup(lookup->filter, 0u);
  return NULL;
}

static void test_fixed_rollback_with_queued_lookup(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(&filter->state.core, 0u) == BCF_OK)
    ++copies;
  schedule_t schedule;
  schedule_init(&schedule, false, BCF_MANAGED_TEST_BEFORE_DISCARD);
  fixed_grow_t grow = {.filter = filter, .result = BCF_ERR_INTEGRITY};
  pthread_t grow_thread;
  assert(pthread_create(&grow_thread, NULL, grow_fixed, &grow) == 0);
  schedule_wait_candidate(&schedule);

  start_t started;
  start_init(&started);
  fixed_queued_lookup_t lookup = {.filter = filter, .started = &started};
  pthread_t lookup_thread;
  assert(pthread_create(&lookup_thread, NULL, queued_fixed_lookup, &lookup) == 0);
  start_wait(&started);
  resume_schedule(&schedule);
  assert(pthread_join(grow_thread, NULL) == 0);
  assert(pthread_join(lookup_thread, NULL) == 0);
  start_destroy(&started);
  schedule_destroy(&schedule);

  bcf_info_t info;
  assert(grow.result == BCF_ERR_FULL && lookup.found);
  assert(bcf52t_get_info(filter, &info) == BCF_OK);
  assert(info.level == 0u && info.count == copies);
  assert(bcf52t_validate(filter));
  bcf52t_destroy(filter);
}

static void test_x_rollback_with_queued_lookup(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf_x_table_replay(filter->state.table, 0u, 0u) == BCF_OK)
    ++copies;
  schedule_t schedule;
  schedule_init(&schedule, true, BCF_MANAGED_TEST_BEFORE_DISCARD);
  x_grow_t grow = {.filter = filter, .result = BCF_ERR_INTEGRITY};
  pthread_t grow_thread;
  assert(pthread_create(&grow_thread, NULL, grow_x, &grow) == 0);
  schedule_wait_candidate(&schedule);

  start_t started;
  start_init(&started);
  x_queued_lookup_t lookup = {.filter = filter, .started = &started};
  pthread_t lookup_thread;
  assert(pthread_create(&lookup_thread, NULL, queued_x_lookup, &lookup) == 0);
  start_wait(&started);
  resume_schedule(&schedule);
  assert(pthread_join(grow_thread, NULL) == 0);
  assert(pthread_join(lookup_thread, NULL) == 0);
  start_destroy(&started);
  schedule_destroy(&schedule);

  bcf_info_t info;
  assert(grow.result == BCF_ERR_FULL && lookup.found);
  assert(bcf52tx_get_info(filter, &info) == BCF_OK);
  assert(info.level == 0u && info.count == copies);
  assert(bcf52tx_validate(filter));
  bcf52tx_destroy(filter);
}

/* Force every source replay position to fail after close. A migration error
 * belongs to the unpublished candidate: it must neither publish a partial
 * replacement nor disturb the source bytes while queued callers are absent.
 * BCF52T and BCF52TX exercise the fixed/X migration implementations; their
 * single-threaded profile siblings share those production helpers. */
static void test_fixed_migration_faults(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  bcf_filter_t *core = &filter->state.core;
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(core, split_key(copies)) == BCF_OK)
    ++copies;
  const size_t front_bytes = core->front_allocation_bytes;
  const size_t back_bytes = core->back_allocation_bytes;
  uint8_t *snapshot = malloc(front_bytes + back_bytes);
  assert(copies != 0u && snapshot != NULL);
  memcpy(snapshot, core->front_buckets, front_bytes);
  memcpy(snapshot + front_bytes, core->back_buckets, back_bytes);
  for (size_t ordinal = 1u; ordinal <= copies; ++ordinal) {
    bcf_test_force_generation_migrate_error(ordinal, BCF_ERR_INTEGRITY);
    assert(bcf52t_insert(filter, 0u) == BCF_ERR_INTEGRITY);
    assert(bcf52t_count(filter) == copies && bcf52t_lookup(filter, 0u));
    assert(core->expansion_level == 0u);
    assert(memcmp(snapshot, core->front_buckets, front_bytes) == 0);
    assert(memcmp(snapshot + front_bytes, core->back_buckets, back_bytes) == 0);
    assert(bcf52t_validate(filter));
  }
  bcf_test_force_generation_migrate_error(0u, BCF_OK);
  free(snapshot);
  bcf52t_destroy(filter);
}

static void test_x_migration_faults(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 3u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  bcf_x_table_t *table = filter->state.table;
  size_t copies = 0u;
  while (bcf_x_table_replay(table, split_key(copies), 0u) == BCF_OK)
    ++copies;
  const size_t front_bytes = (size_t)table->front_count * 64u;
  const size_t back_bytes = (size_t)table->back_count * 64u;
  uint8_t *snapshot = malloc(front_bytes + back_bytes);
  assert(copies != 0u && snapshot != NULL);
  memcpy(snapshot, table->front, front_bytes);
  memcpy(snapshot + front_bytes, table->back, back_bytes);
  for (size_t ordinal = 1u; ordinal <= copies; ++ordinal) {
    bcf_x_test_force_generation_migrate_error(ordinal, BCF_ERR_INTEGRITY);
    assert(bcf52tx_reinsert(filter, 0u, 0u) == BCF_ERR_INTEGRITY);
    assert(bcf52tx_count(filter) == copies && bcf52tx_lookup(filter, 0u));
    assert(filter->state.table == table && table->level == 0u);
    assert(memcmp(snapshot, table->front, front_bytes) == 0);
    assert(memcmp(snapshot + front_bytes, table->back, back_bytes) == 0);
    assert(bcf52tx_validate(filter));
  }
  /* Fail after one successful fallback callback, then retry on this handle. */
  assert(copies > 1u);
  managed_history_snapshot_t before_retry, after_failure, after_retry;
  assert(managed_history_snapshot(filter, true, &before_retry));
  const uintptr_t installed_identity = (uintptr_t)table;
  bcf_x_test_force_generation_migrate_error(2u, BCF_ERR_INTEGRITY);
  assert(bcf52tx_reinsert(filter, split_key(0u), 0u) == BCF_ERR_INTEGRITY);
  assert(filter->state.table == table && table->level == 0u);
  assert(!atomic_load_explicit(&filter->gate.closed, memory_order_seq_cst));
  assert(memcmp(snapshot, table->front, front_bytes) == 0);
  assert(memcmp(snapshot + front_bytes, table->back, back_bytes) == 0);
  assert(managed_history_snapshot(filter, true, &after_failure));
  assert(managed_history_snapshot_equal(&before_retry, &after_failure));
  assert(bcf52tx_validate(filter));

  bcf_x_test_force_generation_migrate_error(0u, BCF_OK);
  free(snapshot); /* All retired-generation accesses precede successful adoption. */
  assert(bcf52tx_reinsert(filter, split_key(0u), 0u) == BCF_OK);
  assert((uintptr_t)filter->state.table != installed_identity);
  assert(!atomic_load_explicit(&filter->gate.closed, memory_order_seq_cst));
  assert(bcf52tx_validate(filter));
  assert(managed_history_snapshot(filter, true, &after_retry));
  assert(before_retry.count < MANAGED_HISTORY_MAX_RECORDS);
  before_retry.records[before_retry.count++] = (managed_history_record_t){
      .fingerprint = split_key(0u), .retained_x = 0u};
  qsort(before_retry.records, before_retry.count, sizeof(before_retry.records[0]),
        managed_history_record_compare);
  assert(managed_history_snapshot_equal(&before_retry, &after_retry));
  bcf52tx_destroy(filter);
}

/* A pending insertion occurs only after the complete source has migrated.
 * Force that post-migration step to fail and verify the source remains the
 * published generation. This is distinct from the callback-position sweep
 * above: no source replay fails here. */
static void test_fixed_pending_insertion_fault(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  bcf_filter_t *core = &filter->state.core;
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(core, split_key(copies)) == BCF_OK)
    ++copies;
  size_t front_bytes = core->front_allocation_bytes;
  size_t back_bytes = core->back_allocation_bytes;
  uint8_t *snapshot = malloc(front_bytes + back_bytes);
  assert(copies != 0u && snapshot != NULL);
  memcpy(snapshot, core->front_buckets, front_bytes);
  memcpy(snapshot + front_bytes, core->back_buckets, back_bytes);
  bcf_managed_test_force_pending_error(false, BCF_ERR_INTEGRITY);
  assert(bcf52t_insert(filter, 0u) == BCF_ERR_INTEGRITY);
  assert(core->expansion_level == 0u && bcf52t_count(filter) == copies);
  assert(memcmp(snapshot, core->front_buckets, front_bytes) == 0);
  assert(memcmp(snapshot + front_bytes, core->back_buckets, back_bytes) == 0);
  assert(bcf52t_validate(filter));
  free(snapshot);
  bcf52t_destroy(filter);
}

static void test_x_pending_insertion_fault(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  bcf_x_table_t *table = filter->state.table;
  size_t copies = 0u;
  while (bcf_x_table_replay(table, split_key(copies), 0u) == BCF_OK)
    ++copies;
  size_t front_bytes = (size_t)table->front_count * 64u;
  size_t back_bytes = (size_t)table->back_count * 64u;
  uint8_t *snapshot = malloc(front_bytes + back_bytes);
  assert(copies != 0u && snapshot != NULL);
  memcpy(snapshot, table->front, front_bytes);
  memcpy(snapshot + front_bytes, table->back, back_bytes);
  bcf_managed_test_force_pending_error(true, BCF_ERR_INTEGRITY);
  assert(bcf52tx_reinsert(filter, 0u, 0u) == BCF_ERR_INTEGRITY);
  assert(filter->state.table == table && table->level == 0u);
  assert(bcf52tx_count(filter) == copies);
  assert(memcmp(snapshot, table->front, front_bytes) == 0);
  assert(memcmp(snapshot + front_bytes, table->back, back_bytes) == 0);
  assert(bcf52tx_validate(filter));
  free(snapshot);
  bcf52tx_destroy(filter);
}

/* A retryable pending FULL is different from an integrity rollback: direct
 * migration may have produced a legal candidate whose placement rejects the
 * trigger.  The controller must reset it, replay the committed source at the
 * same level, and commit without an unnecessary further expansion. */
static void test_fixed_direct_pending_full_fallback(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(&filter->state.core, split_key(copies)) ==
         BCF_OK)
    ++copies;
  bcf_managed_test_force_pending_error(false, BCF_ERR_FULL);
  assert(bcf52t_insert(filter, 0u) == BCF_OK);
  assert(bcf52t_count(filter) == copies + 1u &&
         filter->state.core.expansion_level == 1u && bcf52t_validate(filter));
  bcf52t_destroy(filter);
}

static void test_x_direct_pending_full_fallback(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf_x_table_replay(filter->state.table, split_key(copies), 0u) ==
         BCF_OK)
    ++copies;
  bcf_managed_test_force_pending_error(true, BCF_ERR_FULL);
  assert(bcf52tx_reinsert(filter, 0u, 0u) == BCF_OK);
  assert(bcf52tx_count(filter) == copies + 1u &&
         filter->state.table->level == 1u && bcf52tx_validate(filter));
  bcf52tx_destroy(filter);
}

/* The direct source-front transform is deliberately only an optimization.
 * Keep the existing migration ordinal just beyond this source's enumeration:
 * the direct attempt observes the armed hook and returns retryable FULL,
 * while canonical replay consumes every source record without reaching the
 * injected error.  A successful publication therefore proves same-level
 * replay remains available after direct migration itself declines. */
static void test_fixed_direct_migration_full_fallback(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(&filter->state.core, split_key(copies)) ==
         BCF_OK)
    ++copies;
  bcf_test_force_generation_migrate_error(copies + 1u, BCF_ERR_INTEGRITY);
  assert(bcf52t_insert(filter, 0u) == BCF_OK);
  bcf_test_force_generation_migrate_error(0u, BCF_OK);
  assert(bcf52t_count(filter) == copies + 1u &&
         filter->state.core.expansion_level == 1u && bcf52t_validate(filter));
  bcf52t_destroy(filter);
}

static void test_x_direct_migration_full_fallback(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf_x_table_replay(filter->state.table, split_key(copies), 0u) ==
         BCF_OK)
    ++copies;
  bcf_x_test_force_generation_migrate_error(copies + 1u, BCF_ERR_INTEGRITY);
  assert(bcf52tx_reinsert(filter, 0u, 0u) == BCF_OK);
  bcf_x_test_force_generation_migrate_error(0u, BCF_OK);
  assert(bcf52tx_count(filter) == copies + 1u &&
         filter->state.table->level == 1u && bcf52tx_validate(filter));
  bcf52tx_destroy(filter);
}

/* Candidate validation is the final fallible step before adoption. A forced
 * validation failure must discard the entire unpublished generation, just as
 * a pending-record failure does; this exercises the rare production guard
 * rather than a synthetic validation-only helper. */
static void test_fixed_candidate_validation_fault(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  bcf_filter_t *core = &filter->state.core;
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(core, split_key(copies)) == BCF_OK)
    ++copies;
  const size_t front_bytes = core->front_allocation_bytes;
  const size_t back_bytes = core->back_allocation_bytes;
  uint8_t *snapshot = malloc(front_bytes + back_bytes);
  assert(copies != 0u && snapshot != NULL);
  memcpy(snapshot, core->front_buckets, front_bytes);
  memcpy(snapshot + front_bytes, core->back_buckets, back_bytes);
  bcf_managed_test_force_validation_error(false, BCF_ERR_INTEGRITY);
  assert(bcf52t_insert(filter, 0u) == BCF_ERR_INTEGRITY);
  assert(core->expansion_level == 0u && bcf52t_count(filter) == copies);
  assert(memcmp(snapshot, core->front_buckets, front_bytes) == 0);
  assert(memcmp(snapshot + front_bytes, core->back_buckets, back_bytes) == 0);
  assert(bcf52t_validate(filter));
  free(snapshot);
  bcf52t_destroy(filter);
}

static void test_x_candidate_validation_fault(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  bcf_x_table_t *table = filter->state.table;
  size_t copies = 0u;
  while (bcf_x_table_replay(table, split_key(copies), 0u) == BCF_OK)
    ++copies;
  const size_t front_bytes = (size_t)table->front_count * 64u;
  const size_t back_bytes = (size_t)table->back_count * 64u;
  uint8_t *snapshot = malloc(front_bytes + back_bytes);
  assert(copies != 0u && snapshot != NULL);
  memcpy(snapshot, table->front, front_bytes);
  memcpy(snapshot + front_bytes, table->back, back_bytes);
  bcf_managed_test_force_validation_error(true, BCF_ERR_INTEGRITY);
  assert(bcf52tx_reinsert(filter, 0u, 0u) == BCF_ERR_INTEGRITY);
  assert(filter->state.table == table && table->level == 0u);
  assert(bcf52tx_count(filter) == copies);
  assert(memcmp(snapshot, table->front, front_bytes) == 0);
  assert(memcmp(snapshot + front_bytes, table->back, back_bytes) == 0);
  assert(bcf52tx_validate(filter));
  free(snapshot);
  bcf52tx_destroy(filter);
}

/* Keep the first transferred remainder bit fixed and use level-zero
 * mini-buckets 0 and 25. Both map to level-one front bucket zero (with
 * mini-buckets 0 and 50), so that candidate remains full. At level two they
 * map to distinct front buckets. A fresh level-two candidate built from the
 * original source therefore accepts the pending duplicate. This is the
 * direct-target retry rule, not repeated migration through a failed candidate.
 */
static uint64_t retry_key(size_t ordinal) {
  return ((ordinal & 1u ? UINT64_C(25) : UINT64_C(0)) << 8u) |
      ((uint64_t)(ordinal >> 1u) & UINT64_C(0x7f));
}

static void test_fixed_intermediate_candidate_retry(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 2u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf52t_internal_insert_static(&filter->state.core,
                                       retry_key(copies)) == BCF_OK)
    ++copies;
  schedule_t schedule;
  schedule_init(&schedule, false, BCF_MANAGED_TEST_BEFORE_DISCARD);
  fixed_grow_t grow = {.filter = filter, .result = BCF_ERR_INTEGRITY};
  pthread_t thread;
  assert(pthread_create(&thread, NULL, grow_fixed, &grow) == 0);
  schedule_wait_candidate(&schedule);
  resume_schedule(&schedule);
  assert(pthread_join(thread, NULL) == 0);
  schedule_destroy(&schedule);
  bcf_info_t info;
  assert(grow.result == BCF_OK && bcf52t_get_info(filter, &info) == BCF_OK);
  assert(info.level == 2u && info.count == copies + 1u);
  assert(bcf52t_validate(filter));
  bcf52t_destroy(filter);
}

static void test_x_intermediate_candidate_retry(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 3u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t copies = 0u;
  while (bcf_x_table_replay(filter->state.table, retry_key(copies), 0u) == BCF_OK)
    ++copies;
  schedule_t schedule;
  schedule_init(&schedule, true, BCF_MANAGED_TEST_BEFORE_DISCARD);
  x_grow_t grow = {.filter = filter, .result = BCF_ERR_INTEGRITY};
  pthread_t thread;
  assert(pthread_create(&thread, NULL, grow_x, &grow) == 0);
  schedule_wait_candidate(&schedule);
  resume_schedule(&schedule);
  assert(pthread_join(thread, NULL) == 0);
  schedule_destroy(&schedule);
  bcf_info_t info;
  assert(grow.result == BCF_OK && bcf52tx_get_info(filter, &info) == BCF_OK);
  assert(info.level >= 2u && info.level <= 3u && info.count == copies + 1u);
  assert(bcf52tx_validate(filter));
  bcf52tx_destroy(filter);
}

/* Aggregate operations close admission and drain the same leases as growth.
 * Pause an admitted lookup before its first table access, then prove reset
 * cannot complete until that lookup releases its reservation. */
typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t condition;
  bool admitted, closed, resume;
} reset_schedule_t;

static void pause_admitted_lookup(bcf_gate_test_phase_t phase, void *opaque) {
  reset_schedule_t *schedule = opaque;
  assert(pthread_mutex_lock(&schedule->mutex) == 0);
  if (phase == BCF_GATE_CLOSED) {
    schedule->closed = true;
    assert(pthread_cond_broadcast(&schedule->condition) == 0);
  }
  if (phase == BCF_GATE_ADMITTED && !schedule->admitted) {
    schedule->admitted = true;
    assert(pthread_cond_broadcast(&schedule->condition) == 0);
    while (!schedule->resume)
      assert(pthread_cond_wait(&schedule->condition, &schedule->mutex) == 0);
  }
  assert(pthread_mutex_unlock(&schedule->mutex) == 0);
}

#define TEST_RESET_DRAIN(prefix, insert_)                                    \
  typedef struct { struct prefix##_t *filter; bool lookup; bcf_err_t reset; } \
      prefix##_reset_call_t;                                                 \
  static void *prefix##_reset_lookup(void *opaque) {                         \
    prefix##_reset_call_t *call = opaque;                                   \
    call->lookup = prefix##_lookup(call->filter, 1u);                        \
    return NULL;                                                             \
  }                                                                          \
  static void *prefix##_reset_writer(void *opaque) {                         \
    prefix##_reset_call_t *call = opaque;                                   \
    call->reset = prefix##_reset(call->filter);                              \
    return NULL;                                                             \
  }                                                                          \
  static void test_##prefix##_reset_drain(void) {                            \
    bcf_options_t options = BCF_OPTIONS_INIT(4u, 0u);                        \
    options.concurrency_slots = 1u;                                         \
    bcf_err_t error;                                                        \
    struct prefix##_t *filter = prefix##_create(&options, &error);           \
    assert(filter != NULL && insert_(filter, 1u) == BCF_OK);                 \
    reset_schedule_t schedule = {0};                                        \
    assert(pthread_mutex_init(&schedule.mutex, NULL) == 0);                  \
    assert(pthread_cond_init(&schedule.condition, NULL) == 0);               \
    bcf_gate_test_set_hook(pause_admitted_lookup, &schedule);                \
    prefix##_reset_call_t call = {.filter = filter, .reset = BCF_ERR_INTEGRITY}; \
    pthread_t lookup, writer;                                               \
    assert(pthread_create(&lookup, NULL, prefix##_reset_lookup, &call) == 0); \
    assert(pthread_mutex_lock(&schedule.mutex) == 0);                        \
    while (!schedule.admitted)                                               \
      assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0); \
    assert(pthread_create(&writer, NULL, prefix##_reset_writer, &call) == 0); \
    while (!schedule.closed)                                                 \
      assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0); \
    schedule.resume = true;                                                  \
    assert(pthread_cond_broadcast(&schedule.condition) == 0);                \
    assert(pthread_mutex_unlock(&schedule.mutex) == 0);                      \
    assert(pthread_join(lookup, NULL) == 0);                                 \
    assert(pthread_join(writer, NULL) == 0);                                 \
    bcf_gate_test_set_hook(NULL, NULL);                                      \
    assert(call.lookup && call.reset == BCF_OK && prefix##_count(filter) == 0u); \
    prefix##_destroy(filter);                                                \
    assert(pthread_cond_destroy(&schedule.condition) == 0);                  \
    assert(pthread_mutex_destroy(&schedule.mutex) == 0);                     \
  }
TEST_RESET_DRAIN(bcf52t, bcf52t_insert)
TEST_RESET_DRAIN(bcf52tx, bcf52tx_insert_without_info)
#undef TEST_RESET_DRAIN

/* A concurrent query batch owns one admission lease for its complete bounded
 * predecode/query pass. Pause it just after admission, close a reset writer,
 * then release it. Both present bits must be returned before reset can drain.
 * Releasing/reacquiring a lease per element would let reset clear the second
 * key and return a one-bit result instead. */
#define TEST_QUERY_BATCH_DRAIN(prefix, insert_)                              \
  typedef struct {                                                            \
    struct prefix##_t *filter;                                                \
    uint64_t result;                                                          \
    bcf_err_t reset;                                                          \
  } prefix##_batch_call_t;                                                    \
  static void *prefix##_batch_lookup(void *opaque) {                          \
    prefix##_batch_call_t *call = opaque;                                     \
    const uint64_t keys[] = {1u, 2u};                                         \
    call->result = prefix##_batch_query(call->filter, keys, 2u);              \
    return NULL;                                                              \
  }                                                                           \
  static void *prefix##_batch_reset(void *opaque) {                           \
    prefix##_batch_call_t *call = opaque;                                     \
    call->reset = prefix##_reset(call->filter);                               \
    return NULL;                                                              \
  }                                                                           \
  static void test_##prefix##_query_batch_drain(void) {                       \
    bcf_options_t options = BCF_OPTIONS_INIT(4u, 0u);                         \
    options.concurrency_slots = 1u;                                           \
    bcf_err_t error;                                                          \
    struct prefix##_t *filter = prefix##_create(&options, &error);           \
    assert(filter != NULL && error == BCF_OK);                                \
    assert(insert_(filter, 1u) == BCF_OK &&                                   \
           insert_(filter, 2u) == BCF_OK);                                    \
    reset_schedule_t schedule = {0};                                         \
    assert(pthread_mutex_init(&schedule.mutex, NULL) == 0);                   \
    assert(pthread_cond_init(&schedule.condition, NULL) == 0);                \
    bcf_gate_test_set_hook(pause_admitted_lookup, &schedule);                 \
    prefix##_batch_call_t call = {.filter = filter, .reset = BCF_ERR_INTEGRITY}; \
    pthread_t batch, writer;                                                  \
    assert(pthread_create(&batch, NULL, prefix##_batch_lookup, &call) == 0); \
    assert(pthread_mutex_lock(&schedule.mutex) == 0);                         \
    while (!schedule.admitted)                                                \
      assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0);  \
    assert(pthread_create(&writer, NULL, prefix##_batch_reset, &call) == 0); \
    while (!schedule.closed)                                                  \
      assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0);  \
    schedule.resume = true;                                                   \
    assert(pthread_cond_broadcast(&schedule.condition) == 0);                 \
    assert(pthread_mutex_unlock(&schedule.mutex) == 0);                       \
    assert(pthread_join(batch, NULL) == 0);                                   \
    assert(pthread_join(writer, NULL) == 0);                                  \
    bcf_gate_test_set_hook(NULL, NULL);                                       \
    assert(call.result == UINT64_C(3) && call.reset == BCF_OK &&              \
           prefix##_count(filter) == 0u);                                     \
    prefix##_destroy(filter);                                                 \
    assert(pthread_cond_destroy(&schedule.condition) == 0);                   \
    assert(pthread_mutex_destroy(&schedule.mutex) == 0);                      \
  }
TEST_QUERY_BATCH_DRAIN(bcf52t, bcf52t_insert)
TEST_QUERY_BATCH_DRAIN(bcf52tx, bcf52tx_insert_without_info)
#undef TEST_QUERY_BATCH_DRAIN

typedef struct {
  struct bcf52t_t *filter;
  bcf_batch_result_t batch;
  bcf_err_t reset;
} fixed_mutation_batch_call_t;

static void *fixed_mutation_batch_insert(void *opaque) {
  fixed_mutation_batch_call_t *call = opaque;
  uint64_t keys[16];
  for (size_t i = 0u; i < 16u; ++i)
    keys[i] = split_key(80000u + i);
  call->batch = bcf52t_batch_insert(call->filter, keys, 16u);
  return NULL;
}

static void *fixed_mutation_batch_reset(void *opaque) {
  fixed_mutation_batch_call_t *call = opaque;
  call->reset = bcf52t_reset(call->filter);
  return NULL;
}

static void test_bcf52t_mutation_batch_drain(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(64u, 0u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  reset_schedule_t schedule = {0};
  assert(pthread_mutex_init(&schedule.mutex, NULL) == 0);
  assert(pthread_cond_init(&schedule.condition, NULL) == 0);
  bcf_gate_test_set_hook(pause_admitted_lookup, &schedule);
  fixed_mutation_batch_call_t call = {
      .filter = filter,
      .batch = {0u, BCF_ERR_INTEGRITY},
      .reset = BCF_ERR_INTEGRITY};
  pthread_t batch, writer;
  assert(pthread_create(&batch, NULL, fixed_mutation_batch_insert, &call) == 0);
  assert(pthread_mutex_lock(&schedule.mutex) == 0);
  while (!schedule.admitted)
    assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0);
  assert(pthread_create(&writer, NULL, fixed_mutation_batch_reset, &call) == 0);
  while (!schedule.closed)
    assert(pthread_cond_wait(&schedule.condition, &schedule.mutex) == 0);
  schedule.resume = true;
  assert(pthread_cond_broadcast(&schedule.condition) == 0);
  assert(pthread_mutex_unlock(&schedule.mutex) == 0);
  assert(pthread_join(batch, NULL) == 0);
  assert(pthread_join(writer, NULL) == 0);
  bcf_gate_test_set_hook(NULL, NULL);
  assert(call.batch.completed == 16u && call.batch.error == BCF_OK);
  assert(call.reset == BCF_OK && bcf52t_count(filter) == 0u);
  assert(bcf52t_validate(filter));
  bcf52t_destroy(filter);
  assert(pthread_cond_destroy(&schedule.condition) == 0);
  assert(pthread_mutex_destroy(&schedule.mutex) == 0);
}

typedef struct {
  size_t admitted;
  size_t released;
} batch_gate_counts_t;

static void count_batch_gate_events(bcf_gate_test_phase_t phase, void *opaque) {
  batch_gate_counts_t *counts = opaque;
  if (phase == BCF_GATE_ADMITTED)
    ++counts->admitted;
  else if (phase == BCF_GATE_RELEASED)
    ++counts->released;
}

static void test_bcf52t_mutation_batch_admission_count(void) {
  enum { KEY_COUNT = 65 };
  bcf_options_t options = BCF_OPTIONS_INIT(256u, 0u);
  options.concurrency_slots = 4u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  uint64_t keys[KEY_COUNT];
  for (size_t i = 0u; i < KEY_COUNT; ++i)
    keys[i] = (((uint64_t)i * BCF52T_M) << BCF52T_REM_BITS) | i;

  batch_gate_counts_t observed = {0};
  bcf_gate_test_set_hook(count_batch_gate_events, &observed);
  bcf_batch_result_t inserted =
      bcf52t_batch_insert(filter, keys, KEY_COUNT);
  bcf_gate_test_set_hook(NULL, NULL);
  assert(inserted.completed == KEY_COUNT && inserted.error == BCF_OK);
  assert(observed.admitted == 5u && observed.released == 5u);

  observed = (batch_gate_counts_t){0};
  bcf_gate_test_set_hook(count_batch_gate_events, &observed);
  bcf_batch_result_t deleted =
      bcf52t_batch_delete(filter, keys, KEY_COUNT);
  bcf_gate_test_set_hook(NULL, NULL);
  assert(deleted.completed == KEY_COUNT && deleted.error == BCF_OK);
  assert(observed.admitted == 5u && observed.released == 5u);
  assert(bcf52t_count(filter) == 0u && bcf52t_validate(filter));
  bcf52t_destroy(filter);
}

int bcf_case_extended_history(void) {
  test_managed_history_oracle();
  for (unsigned repeat = 0u; repeat < 8u; ++repeat)
    for (unsigned x = 0u; x < 2u; ++x)
      for (unsigned rollback = 0u; rollback < 2u; ++rollback)
        test_managed_extended_history(x != 0u, rollback != 0u);
  puts("Independent managed BCF concurrent histories passed");
  return 0;
}

int bcf_case_managed_schedule(void) {
  test_managed_history_oracle();
  test_fixed_deletion_during_candidate_allocation();
  test_x_deletion_during_candidate_allocation();
  test_fixed_same_key_growers();
  test_x_same_key_growers();
  test_managed_growth_history(false);
  test_managed_growth_history(true);
  test_fixed_rollback_with_queued_lookup();
  test_x_rollback_with_queued_lookup();
  test_fixed_migration_faults();
  test_x_migration_faults();
  test_fixed_pending_insertion_fault();
  test_x_pending_insertion_fault();
  test_fixed_direct_pending_full_fallback();
  test_x_direct_pending_full_fallback();
  test_fixed_direct_migration_full_fallback();
  test_x_direct_migration_full_fallback();
  test_fixed_candidate_validation_fault();
  test_x_candidate_validation_fault();
  test_fixed_intermediate_candidate_retry();
  test_x_intermediate_candidate_retry();
  test_bcf52t_reset_drain();
  test_bcf52tx_reset_drain();
  test_bcf52t_query_batch_drain();
  test_bcf52tx_query_batch_drain();
  test_bcf52t_mutation_batch_drain();
  test_bcf52t_mutation_batch_admission_count();
  puts("Managed BCF growth and aggregate scheduling tests passed");
  return 0;
}

#ifdef DRAUGR_BCF_LIFETIME_ALLOC
int main(int argc, char **argv) {
  if (argc == 1)
    return bcf_case_managed_schedule();
  if (argc == 2 && strcmp(argv[1], "--extended-history") == 0)
    return bcf_case_extended_history();
  if (argc == 2 && strcmp(argv[1], "--lifetime-history") == 0) {
    test_managed_history_oracle();
    test_managed_lifetime_history();
    puts("Managed BCF lifetime, late-reservation, and reuse history passed");
    return 0;
  }
  return 2;
}
#else
/* This case uses the private scheduling helpers above. */
#include "bcf_tx_fallback_tagged_bag.inc"
#endif
