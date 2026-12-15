#include "bcf_gate.h"

#include <assert.h>
#include <stdlib.h>

static _Thread_local uint32_t bcf_gate_slot_hint;

/* A writer must never wait for a lease owned by its own thread. Production
 * callers maintain that rule structurally; white-box builds also track it so
 * a deliberate ownership mutation fails explicitly rather than by deadlock. */
#if defined(DRAUGR_BCF_TESTING) && !defined(__CPROVER__)
static _Thread_local unsigned bcf_gate_test_lease_depth;
#define GATE_ACQUIRE_LEASE() (++bcf_gate_test_lease_depth)
#define GATE_RELEASE_LEASE() do {                                            \
  assert(bcf_gate_test_lease_depth != 0u);                                   \
  --bcf_gate_test_lease_depth;                                               \
} while (0)
#define GATE_ASSERT_NO_LEASE() assert(bcf_gate_test_lease_depth == 0u)
#else
#define GATE_ACQUIRE_LEASE() ((void)0)
#define GATE_RELEASE_LEASE() ((void)0)
#define GATE_ASSERT_NO_LEASE() ((void)0)
#endif

#if defined(DRAUGR_BCF_GATE_TESTING) || defined(DRAUGR_BCF_TESTING)
static bcf_gate_test_hook_t gate_hook;
static void *gate_hook_context;
void bcf_gate_test_set_hook(bcf_gate_test_hook_t hook, void *context) {
  gate_hook = hook;
  gate_hook_context = context;
}
#define GATE_EVENT(phase) do { if (gate_hook != NULL) \
  gate_hook((phase), gate_hook_context); } while (0)
#else
#define GATE_EVENT(phase) ((void)0)
#endif

static void gate_pause(void) {
#if defined(__x86_64__) || defined(__i386__)
  __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
  __asm__ volatile("yield" ::: "memory");
#else
  atomic_signal_fence(memory_order_seq_cst);
#endif
}

/* A failed synchronization primitive on an initialized gate cannot be
 * represented as a negative membership result or an unprotected access. */
static void gate_require(int result) {
  if (result != 0)
    abort();
}

bool bcf_gate_plan(uint32_t requested, uint32_t *count, size_t *bytes) {
  if (count == NULL || bytes == NULL)
    return false;
  *count = 0u;
  *bytes = 0u;
  uint32_t slots = requested == 0u ? 64u : requested;
  if (sizeof(bcf_gate_slot_t) > SIZE_MAX / slots)
    return false;
  *count = slots;
  *bytes = (size_t)slots * sizeof(bcf_gate_slot_t);
  return true;
}

bool bcf_gate_init(bcf_gate_t *gate, uint32_t requested) {
  if (gate == NULL)
    return false;
  uint32_t count;
  size_t bytes;
  if (!bcf_gate_plan(requested, &count, &bytes))
    return false;
  gate->slots = NULL;
  gate->slot_count = 0u;
  atomic_init(&gate->closed, false);
  if (pthread_mutex_init(&gate->writer, NULL) != 0)
    return false;
  bcf_gate_slot_t *slots = aligned_alloc(_Alignof(bcf_gate_slot_t), bytes);
  if (slots == NULL) {
    gate_require(pthread_mutex_destroy(&gate->writer));
    return false;
  }
  for (uint32_t i = 0u; i < count; ++i)
    atomic_init(&slots[i].reserved, false);
  gate->slots = slots;
  gate->slot_count = count;
  return true;
}

void bcf_gate_destroy(bcf_gate_t *gate) {
  if (gate == NULL)
    return;
  assert(gate->slots != NULL);
  gate_require(pthread_mutex_destroy(&gate->writer));
  free(gate->slots);
  gate->slots = NULL;
  gate->slot_count = 0u;
}

void bcf_gate_writer_lock(bcf_gate_t *gate) {
  GATE_ASSERT_NO_LEASE();
  gate_require(pthread_mutex_lock(&gate->writer));
}

void bcf_gate_writer_unlock(bcf_gate_t *gate) {
  gate_require(pthread_mutex_unlock(&gate->writer));
}

/* A single bounded reservation attempt, also used by the handshake proof.
 * Rejection leaves no lease behind. The caller has not read the generation. */
typedef enum { GATE_SLOT_BUSY, GATE_SLOT_ADMITTED, GATE_SLOT_CLOSED }
    gate_slot_result_t;
static gate_slot_result_t gate_try_slot(bcf_gate_t *gate, uint32_t slot) {
  bool expected = false;
  if (!atomic_compare_exchange_strong_explicit(
          &gate->slots[slot].reserved, &expected, true,
          memory_order_seq_cst, memory_order_seq_cst)) {
    return GATE_SLOT_BUSY;
  }
  GATE_ACQUIRE_LEASE();
  GATE_EVENT(BCF_GATE_RESERVED);
  /* A late reservation can appear behind a writer's scan. SC order across
   * both atomics and the second closed check protect representation lifetime. */
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_GATE_RECHECK)
  if (true) {
#else
  if (!atomic_load_explicit(&gate->closed, memory_order_seq_cst)) {
#endif
    GATE_EVENT(BCF_GATE_ADMITTED);
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_GATE_RELEASE_EARLY)
    /* Mutation control: a lease must cover every representation-relative
     * access, not merely successful admission.  The handshake proof's
     * entrant assertions must observe retirement after this early release. */
    bcf_gate_leave(gate, slot);
#endif
    return GATE_SLOT_ADMITTED;
  }
  bcf_gate_leave(gate, slot);
  return GATE_SLOT_CLOSED;
}

static void gate_close(bcf_gate_t *gate) {
  atomic_store_explicit(&gate->closed, true, memory_order_seq_cst);
  GATE_EVENT(BCF_GATE_CLOSED);
}

static bool gate_slot_busy(bcf_gate_t *gate, uint32_t slot) {
  return atomic_load_explicit(&gate->slots[slot].reserved,
                              memory_order_seq_cst);
}

#ifdef __CBMC__
/* Expose the production nonblocking steps, not a duplicate protocol model.
 * The proof bounds attempts rather than suppressing spin-loop unwind checks. */
bool bcf_gate_cbmc_try_slot(bcf_gate_t *gate, uint32_t slot) {
  return gate_try_slot(gate, slot) == GATE_SLOT_ADMITTED;
}
void bcf_gate_cbmc_close(bcf_gate_t *gate) { gate_close(gate); }
bool bcf_gate_cbmc_slot_busy(bcf_gate_t *gate, uint32_t slot) {
  return gate_slot_busy(gate, slot);
}
#endif

/* One-time qualification on a six-core Zen 5 system compared identical
 * level-three static and dynamic-size T/TX states at 75% normalized occupancy,
 * using a 512-base matrix and a 4,096-base confirmation.
 * Dynamic-size scalar lookup cost about 4-22% at one and six threads; batches
 * of 8 were within 4% and batches of 64 within 2%. With 6/12 contenders, one
 * reservation slot required 9-23 attempts per operation, whereas 64 slots
 * stayed within 1.0003 attempts. This supports the distributed 64-slot
 * default and batch-wide leases; it does not justify weakening the SC
 * handshake that protects generation lifetime. */
/* An AArch64 screen on the heterogeneous native host repeated the qualitative
 * result with four high-capacity query workers and periodic aggregates plus
 * one real replacement: one slot reached p99 batch-one latency of 133 us
 * (BCF52T) and 158 us (BCF52TX), while 64 slots were below 0.8 us; 128 slots
 * did not improve on 64. The companion diagnostic build observed roughly
 * 21-22 reservation attempts per admitted operation with one slot and
 * essentially one with 64. The raw F7 screen artifacts were kept in an
 * ignored local directory and are not retained in this checkout. This
 * supports the default; it does not authorize a weaker lifetime handshake. */
uint32_t bcf_gate_enter(bcf_gate_t *gate) {
  assert(gate != NULL && gate->slot_count != 0u);
  uint32_t start = bcf_gate_slot_hint % gate->slot_count;
  for (;;) {
    if (atomic_load_explicit(&gate->closed, memory_order_seq_cst)) {
      /* This path owns no reservation. The writer reopens before unlocking. */
      bcf_gate_writer_lock(gate);
      bcf_gate_writer_unlock(gate);
      continue;
    }
    uint32_t slot = start;
    GATE_EVENT(BCF_GATE_BEFORE_RESERVE);
    do {
      gate_slot_result_t result = gate_try_slot(gate, slot);
      if (result == GATE_SLOT_ADMITTED) {
        bcf_gate_slot_hint = slot;
        return slot;
      }
      if (result == GATE_SLOT_CLOSED)
        break;
      slot = slot == gate->slot_count - 1u ? 0u : slot + 1u;
    } while (slot != start);
    gate_pause();
  }
}

void bcf_gate_leave(bcf_gate_t *gate, uint32_t slot) {
  assert(slot < gate->slot_count);
  atomic_store_explicit(&gate->slots[slot].reserved, false,
                        memory_order_seq_cst);
  GATE_RELEASE_LEASE();
  GATE_EVENT(BCF_GATE_RELEASED);
}

void bcf_gate_close_and_drain(bcf_gate_t *gate) {
  gate_close(gate);
  /* Late unvalidated reservations may appear behind this scan. They cannot
   * touch the representation until a successful check after reopening. */
  for (uint32_t i = 0u; i < gate->slot_count; ++i)
    while (gate_slot_busy(gate, i))
      gate_pause();
  GATE_EVENT(BCF_GATE_DRAINED);
}

void bcf_gate_reopen(bcf_gate_t *gate) {
  atomic_store_explicit(&gate->closed, false, memory_order_seq_cst);
}
