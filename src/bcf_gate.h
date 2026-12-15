#ifndef DRAUGR_BCF_GATE_H
#define DRAUGR_BCF_GATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>

/* Coordination storage is separate from the filter's 64-byte buckets. */
typedef struct {
  _Alignas(64) atomic_bool reserved;
} bcf_gate_slot_t;

typedef struct {
  _Alignas(64) atomic_bool closed;
  _Alignas(64) pthread_mutex_t writer;
  bcf_gate_slot_t *slots;
  uint32_t slot_count;
} bcf_gate_t;

_Static_assert(sizeof(bcf_gate_slot_t) % 64u == 0u,
               "admission slots must occupy separate cache lines");

/* Pure allocation arithmetic; zero requested slots selects 64. */
bool bcf_gate_plan(uint32_t requested, uint32_t *count, size_t *bytes);
/* The containing allocation must satisfy _Alignof(bcf_gate_t). */
bool bcf_gate_init(bcf_gate_t *gate, uint32_t requested);
/* Destruction requires no active, queued, or future callers. */
void bcf_gate_destroy(bcf_gate_t *gate);

/* No protected representation access is permitted before enter returns or
 * after leave. The returned index is an operation lease, not thread ownership. */
uint32_t bcf_gate_enter(bcf_gate_t *gate);
void bcf_gate_leave(bcf_gate_t *gate, uint32_t slot);

/* Lock writer serialization only with no lease or bucket lock held.
 * close/drain and reopen require writer ownership. Ordinary operations may
 * continue between writer_lock and close, permitting allocation while open. */
void bcf_gate_writer_lock(bcf_gate_t *gate);
void bcf_gate_close_and_drain(bcf_gate_t *gate);
void bcf_gate_reopen(bcf_gate_t *gate);
void bcf_gate_writer_unlock(bcf_gate_t *gate);

#ifdef __CBMC__
bool bcf_gate_cbmc_try_slot(bcf_gate_t *gate, uint32_t slot);
void bcf_gate_cbmc_close(bcf_gate_t *gate);
bool bcf_gate_cbmc_slot_busy(bcf_gate_t *gate, uint32_t slot);
#endif

#if defined(DRAUGR_BCF_GATE_TESTING) || defined(DRAUGR_BCF_TESTING)
typedef enum {
  BCF_GATE_BEFORE_RESERVE,
  BCF_GATE_RESERVED,
  BCF_GATE_ADMITTED,
  BCF_GATE_RELEASED,
  BCF_GATE_CLOSED,
  BCF_GATE_DRAINED
} bcf_gate_test_phase_t;
/* Install/remove only while all gate callers are quiescent. Test objects
 * expose this; production objects contain neither hook nor global state. */
typedef void (*bcf_gate_test_hook_t)(bcf_gate_test_phase_t, void *);
void bcf_gate_test_set_hook(bcf_gate_test_hook_t hook, void *context);
#endif

#endif
