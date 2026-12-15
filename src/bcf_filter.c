#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/**
 * bcf_filter.c - Breadcrumb Filter (BCF) implementation
 *
 * Implements the BCF from:
 *   Krapivin, Rangarajan, Conway, Farach-Colton, Johnson, and Pandey.
 *   "Breadcrumb Filters: Fast Fully Featured Filters."
 *   Proc. ACM Manag. Data 4, 1 (SIGMOD), Article 15, 2026.
 *
 * Portability notes:
 *   - metadata helpers use a __uint128_t fast path for meta_bits <= 128.
 *     Wider metadata and compilers without __uint128_t use the scalar path.
 */

#define DRAUGR_BCF_CORE_IMPLEMENTATION 1
#include "draugr/bcf_internal.h"
#include "bcf_fixed_management.h"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Differential tests call selected scalar kernels directly. Production keeps
 * those implementation details translation-unit local. */
#ifdef DRAUGR_BCF_TESTING
#define BCF_TEST_VISIBLE
#else
#define BCF_TEST_VISIBLE static
#endif

#ifndef DRAUGR_BCF_TESTING
typedef struct {
  uint32_t m;
  uint32_t r;
} bcf_front_pair_t;
#endif

static bool bcf_backyard_to_front_bucket_impl(const bcf_filter_t *bf,
                                              uint32_t back_bucket,
                                              uint32_t crumb,
                                              uint32_t *front_bucket_out);

#ifdef DRAUGR_BCF_TESTING
static _Thread_local bcf_test_operation_events_t g_bcf_operation_events;
static _Thread_local bcf_test_query_kernel_counts_t g_bcf_query_kernel_counts;
static _Thread_local uint32_t g_bcf_schedule_thread_tag;
static bcf_test_schedule_hook_t g_bcf_schedule_hook;
static void *g_bcf_schedule_context;
#define BCF_TEST_EVENT(field_) (++g_bcf_operation_events.field_)
#define BCF_TEST_QUERY_KERNEL(family_, kernel_)                               \
  (++g_bcf_query_kernel_counts.calls[(family_)][(kernel_)])

void bcf_test_schedule_install(bcf_test_schedule_hook_t hook, void *context) {
  assert(g_bcf_schedule_hook == NULL);
  g_bcf_schedule_context = context;
  g_bcf_schedule_hook = hook;
}

void bcf_test_schedule_remove(void) {
  g_bcf_schedule_hook = NULL;
  g_bcf_schedule_context = NULL;
}

void bcf_test_schedule_set_thread_tag(uint32_t tag) {
  g_bcf_schedule_thread_tag = tag;
}

void bcf_test_schedule_point(bcf_test_schedule_operation_t operation,
                             bcf_test_schedule_phase_t phase, bool dynamic_x,
                             uint32_t front, uint32_t back_low,
                             uint32_t back_high) {
  if (g_bcf_schedule_hook != NULL)
    g_bcf_schedule_hook(operation, phase, dynamic_x, front, back_low, back_high,
                        g_bcf_schedule_thread_tag, g_bcf_schedule_context);
}

#endif

#ifndef DRAUGR_BCF_TESTING
#define BCF_TEST_QUERY_KERNEL(family_, kernel_) ((void)0)
#define BCF_TEST_EVENT(field_) ((void)0)
#endif

/*
 * Internal front-yard query entry points.
 *
 * query_front_bucket() is used by production lookup and batch paths
 * and must exist independently of test instrumentation.
 */
static bcf_query_result_t query_front_bucket_core(const bcf_filter_t *bf,
                                                  uint32_t f, uint32_t m,
                                                  uint32_t r,
                                                  bool track_dispatch);

static inline uint32_t remainder_fast(const bcf_filter_t *bf,
                                      uint64_t fingerprint);

static inline bcf_query_result_t
query_front_bucket(const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {
  return query_front_bucket_core(bf, f, m, r, true);
}

/* ── Inlined BCF query dispatch + AVX2 kernel ───────────────
 * The AVX2 kernel uses a function-level target attribute so the library stays
 * safe to load on machines without AVX2.
 */
#include <stdatomic.h>

static void bcf_bind_generation_lookup(bcf_filter_t *bf);

/* Runtime CPU feature probe for BCF36 SIMD kernels.
 *
 * Produces a single binary that can safely select scalar or AVX2 at runtime
 * depending on host capabilities. On x86-64 with
 * GCC/Clang this uses __builtin_cpu_init / __builtin_cpu_supports; on
 * other platforms the dispatcher returns all-zeros (scalar fallback).
 *
 * When DRAUGR_BCF_RUNTIME_DISPATCH is not defined the library falls back
 * to compile-time #if guards only — zero added branch in that mode.
 */

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)

/* ─── Init-state machine ────────────────────────────────────────
 * 0 = UNINITIALIZED    No thread has begun probing.
 * 1 = INITIALIZING     One thread is probing; losers spin/yield.
 * 2 = READY            Complete, published features available.
 *
 * State transitions use stdatomic operations with explicit
 * memory_order_acquire / memory_order_release to prevent any
 * reader from seeing partially-written feature fields.              */
#define STATE_UNINITIALIZED 0U
#define STATE_INITIALIZING 1U
#define STATE_READY 2U

static _Atomic unsigned g_dispatch_init_state;

/* Published dispatch table — all fields written before state→READY.  */
static bcf_cpu_features_t g_dispatch_state;

/* Level-zero public fixed lookups use one selected leaf per profile.  The
 * bind step runs before STATE_READY is released, so production queries need
 * only an indirect call rather than re-reading and branching on CPU features.
 * Keep the profile dispatch cells and candidates independent rather than
 * coupling all fixed variants through one combined lookup table. */
typedef bcf_query_result_t (*bcf_base_front_query_fn)(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r);
typedef bool (*bcf_base_lookup_decoded_fn)(const bcf_filter_t *bf, uint32_t f,
                                           uint32_t m, uint32_t r);

static bcf_base_front_query_fn g_bcf53_base_query;
static bcf_base_front_query_fn g_bcf36_base_query;
static bcf_base_front_query_fn g_bcf52t_base_query;
static bcf_base_front_query_fn g_bcf52t_base_back_query;
#if defined(__CBMC__)
static bcf53_partial_insert_fn g_bcf53_partial_insert;
#else
static bcf53_partial_insert_fn g_bcf53_partial_insert =
    bcf53_front_partial_insert_portable;
static bcf36_partial_insert_fn g_bcf36_partial_insert =
    bcf36_front_partial_insert_portable;
static bcf36_partial_delete_fn g_bcf36_partial_delete =
    bcf36_front_partial_delete_portable;
static bcf_fixed_base_insert_key_fn g_bcf53_base_insert_key =
    bcf53_base_insert_key_portable;
static bcf_fixed_base_insert_key_fn g_bcf36_base_insert_key =
    bcf36_base_insert_key_portable;
static bcf_fixed_base_delete_key_fn g_bcf36_base_delete_key =
    bcf36_base_delete_key_portable;
static bcf_fixed_base_delete_key_fn g_bcf53_base_delete_key =
    bcf53_base_delete_key_portable;
#endif
static bcf_base_lookup_decoded_fn g_bcf53_base_lookup;
static bcf_base_lookup_decoded_fn g_bcf36_base_lookup;
/* Published with the immutable dispatch leaves before READY. Benchmark
 * overrides require the same external quiescence as the other dispatch cells. */
static bool g_bcf_fixed_vector_promotion;

static bool bcf53_lookup_base_selected(const bcf_filter_t *, uint32_t,
                                       uint32_t, uint32_t);
static bool bcf36_lookup_base_selected(const bcf_filter_t *, uint32_t,
                                       uint32_t, uint32_t);
static bcf_query_result_t query_back_bucket_bcf52t_base_scalar(
    const bcf_filter_t *, uint32_t, uint32_t, uint32_t);

#if defined(DRAUGR_BCF_AVX2) && defined(__GNUC__) &&                         \
    !defined(BCF_NO_BMI2) &&                                                 \
    (defined(__x86_64__) || defined(__i386__))
static __attribute__((target("avx2,bmi2"))) bool
bcf53_lookup_base_fused_avx2(const bcf_filter_t *, uint32_t, uint32_t,
                             uint32_t);
static __attribute__((target("avx2,bmi2"))) bool
bcf36_lookup_base_fused_avx2(const bcf_filter_t *, uint32_t, uint32_t,
                             uint32_t);
/* Keep this decoded entry for callers that do not benefit from fusion:
 * inlining after the bounded reciprocal change introduced register saves.
 * Twenty paired AMD 9600X PMU trials cut absent-lookup cycles by 3.3%
 * with this tail-call boundary; mutation work was unchanged. Later whole-key
 * fusion removed its register saves by ending decoded operand lifetimes
 * before front selection. An earlier contended confirmation was inconclusive;
 * a symmetric-preparation retry saved 1.6% present and 2.8% absent cycles
 * across twenty paired seeds. Fuse only the general-geometry whole-key entry;
 * retain this decoded boundary for its other callers. */
static __attribute__((target("avx512f,avx512bw,bmi2"), noinline)) bool
bcf53_lookup_base_fused_avx512(const bcf_filter_t *, uint32_t, uint32_t,
                               uint32_t);
static __attribute__((target("avx512f,avx512bw,bmi2"))) bool
bcf36_lookup_base_fused_avx512(const bcf_filter_t *, uint32_t, uint32_t,
                               uint32_t);
#if defined(DRAUGR_BCF_AVX512)
static __attribute__((target("avx512f,avx512bw,bmi2"))) bool
bcf36_lookup_base_fused_vbmi(const bcf_filter_t *, uint32_t, uint32_t,
                            uint32_t);
#endif
static __attribute__((target("bmi2"))) bcf_query_result_t
query_back_bucket_bcf52t_base_bmi2(const bcf_filter_t *, uint32_t, uint32_t,
                                   uint32_t);
#endif

static void bcf_bind_base_query_dispatch(const bcf_cpu_features_t *features);

#ifdef DRAUGR_BCF_TESTING
static _Atomic bool g_dispatch_test_pause;
static _Atomic bool g_dispatch_test_claimed;
static _Atomic uint32_t g_dispatch_test_waiters;
static _Atomic bool g_dispatch_test_spurious_once;
#endif

/* ─── CPU feature probe into an OUT parameter struct ────────────
 * Never writes g_dispatch_state directly — caller publishes after
 * validating force policy.                                              */
#if (defined(__GNUC__) || defined(__clang__)) &&                               \
    (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) ||            \
     defined(_M_IX86))

static void probe_cpu_features_into(bcf_cpu_features_t *out) {
  __builtin_cpu_init();
  out->has_avx2 = __builtin_cpu_supports("avx") &&
                  __builtin_cpu_supports("avx2");
  out->has_avx512bw = __builtin_cpu_supports("avx512f") &&
                      __builtin_cpu_supports("avx512bw");
  out->has_avx512vbmi = out->has_avx512bw &&
                         __builtin_cpu_supports("avx512vbmi");
  out->has_bmi2 = __builtin_cpu_supports("bmi2");
}

#elif defined(__ARM_NEON) || defined(_M_ARM64)

static void probe_cpu_features_into(bcf_cpu_features_t *out) {
  out->has_avx2 = false;
}

#else

static void probe_cpu_features_into(bcf_cpu_features_t *out) {
  memset(out, 0, sizeof(*out));
}

#endif

/* ─── Internal helper: publish a fully-built dispatch table ───── */
static void publish_dispatch(const bcf_cpu_features_t *tbl) {
  /* Publish callable leaves before READY makes this feature image visible.
   * Test-only overrides use this same path under their documented quiescence
   * precondition. */
  bcf_bind_base_query_dispatch(tbl);
  g_dispatch_state = *tbl; /* whole struct copy           */
  atomic_store_explicit(&g_dispatch_init_state, STATE_READY,
                        memory_order_release);
}

/* ─── Internal helper: relax while state==INITIALIZING ────────── */
static inline void bcf_dispatch_relax(void) {
#if defined(__CBMC__)
  /* PAUSE is a processor hint only; CBMC models the state transition. */
  atomic_signal_fence(memory_order_seq_cst);
#elif defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
  __asm__ __volatile__("yield" : : : "memory");
#else
  __asm__ __volatile__("" : : : "memory");
#endif
}

static void wait_for_ready(void) {
  unsigned s =
      atomic_load_explicit(&g_dispatch_init_state, memory_order_acquire);
#ifdef DRAUGR_BCF_TESTING
  bool counted = false;
#endif
  while (s == STATE_INITIALIZING) {
#ifdef DRAUGR_BCF_TESTING
    if (!counted) {
      atomic_fetch_add_explicit(&g_dispatch_test_waiters, 1u,
                                memory_order_relaxed);
      counted = true;
    }
#endif
    /* Use acquire-load per iteration so each reader sees the
     * state→READY publication from the winner's release store.
     * PAUSE/YIELD reduces contention without adding a scheduler-scale
     * first-use delay. (TSan does not support atomic_thread_fence.) */
    bcf_dispatch_relax();
    s = atomic_load_explicit(&g_dispatch_init_state, memory_order_acquire);
  }
}

/* Public API ------------------------------------------------------------ */

/** Initialize the CPU feature probe.  Thread-safe: exactly one thread
 * probes CPU, all others yield until the winner publishes.              *
 * Uses stdatomic _Unsigned state machine:
 *   CAS  UNINITIALIZED→INITIALIZING  (winner proceeds)
 *   probe + apply force policy
 *   atomically store READY with release
 *   losers spin/yield then load READY with acquire.
 *
 * For production builds (no DRAUGR_BCF_TESTING) this runs once at
 * first access and never resets.                                       */
void bcf_runtime_dispatch_init(void) {
  /* Fast path: if already READY and force mode hasn't changed, just
   * return immediately.  Use acquire load to see published data.     */
  if (atomic_load_explicit(&g_dispatch_init_state, memory_order_acquire) ==
      STATE_READY) {
    return;
  }

  for (;;) {
    unsigned expected = STATE_UNINITIALIZED;
    bool simulate_spurious = false;
#ifdef DRAUGR_BCF_TESTING
    simulate_spurious = atomic_exchange_explicit(
        &g_dispatch_test_spurious_once, false, memory_order_relaxed);
#endif
    if (!simulate_spurious &&
        atomic_compare_exchange_weak_explicit(
            &g_dispatch_init_state, &expected, STATE_INITIALIZING,
            memory_order_acq_rel, memory_order_acquire))
      break; /* won the init race           */

    if (expected == STATE_READY)
      return;
    if (expected == STATE_INITIALIZING) {
      wait_for_ready();
      return;
    }
    /* A weak compare-exchange may fail spuriously while the state is still
     * UNINITIALIZED. Retry instead of returning before publication. */
  }

#ifdef DRAUGR_BCF_TESTING
  if (atomic_load_explicit(&g_dispatch_test_pause, memory_order_acquire)) {
    atomic_store_explicit(&g_dispatch_test_claimed, true,
                          memory_order_release);
    while (atomic_load_explicit(&g_dispatch_test_pause,
                                memory_order_acquire)) {
      bcf_dispatch_relax();
    }
  }
#endif

  /* Winner probes into a local temporary, then publishes the complete
   * immutable table with a release store. */
  bcf_cpu_features_t tmp;
  memset(&tmp, 0, sizeof(tmp));
  probe_cpu_features_into(&tmp);

  publish_dispatch(&tmp); /* state→READY with release      */
}

/* GCC/Clang GNU/Linux builds initialize the immutable production dispatch
 * before main. bcf_internal_configured_create() retains its idempotent call
 * as a fallback for static-link and test-reset paths. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor)) static void bcf_runtime_dispatch_constructor(void) {
  bcf_runtime_dispatch_init();
}
#endif

int bcf_runtime_dispatch_get_selected_kernel(void) {
  /* Constructors initialize and publish this immutable table before a filter
   * can reach a lookup. Avoid an atomic readiness load in the hot path. */
  if (g_dispatch_state.has_avx512bw)
    return 2;
  if (g_dispatch_state.has_avx2)
    return 1;
  return 0;
}

bool bcf_runtime_dispatch_has_bmi2(void) {
  return g_dispatch_state.has_bmi2;
}

bool bcf_runtime_dispatch_has_avx512vbmi(void) {
  return g_dispatch_state.has_avx512vbmi;
}

bool bcf_runtime_dispatch_select_for_benchmark(int kernel) {
  bcf_cpu_features_t available;
  memset(&available, 0, sizeof(available));
  probe_cpu_features_into(&available);
  if (kernel < -1 || kernel > 2 ||
      (kernel == 1 && !available.has_avx2) ||
      (kernel == 2 && !available.has_avx512bw))
    return false;
#if !defined(DRAUGR_BCF_AVX2)
  if (kernel >= 1)
    return false;
#endif
#if !defined(DRAUGR_BCF_AVX512)
  if (kernel == 2)
    return false;
#endif
  bcf_cpu_features_t selected = available;
  if (kernel >= 0) {
    selected.has_avx2 = kernel >= 1;
    selected.has_avx512bw = kernel >= 2;
    selected.has_avx512vbmi = selected.has_avx512vbmi && kernel >= 2;
  }
  publish_dispatch(&selected);
  return true;
}

#ifdef DRAUGR_BCF_TESTING
void bcf_internal_test_dispatch_race_arm(void) {
  memset(&g_dispatch_state, 0, sizeof(g_dispatch_state));
  atomic_store_explicit(&g_dispatch_test_waiters, 0u, memory_order_relaxed);
  atomic_store_explicit(&g_dispatch_test_claimed, false, memory_order_relaxed);
  atomic_store_explicit(&g_dispatch_test_pause, true, memory_order_release);
  atomic_store_explicit(&g_dispatch_test_spurious_once, false,
                        memory_order_relaxed);
  atomic_store_explicit(&g_dispatch_init_state, STATE_UNINITIALIZED,
                        memory_order_release);
}

void bcf_internal_test_dispatch_spurious_once(void) {
  memset(&g_dispatch_state, 0, sizeof(g_dispatch_state));
  atomic_store_explicit(&g_dispatch_test_pause, false, memory_order_relaxed);
  atomic_store_explicit(&g_dispatch_test_claimed, false, memory_order_relaxed);
  atomic_store_explicit(&g_dispatch_test_waiters, 0u, memory_order_relaxed);
  atomic_store_explicit(&g_dispatch_test_spurious_once, true,
                        memory_order_relaxed);
  atomic_store_explicit(&g_dispatch_init_state, STATE_UNINITIALIZED,
                        memory_order_release);
}

bool bcf_internal_test_dispatch_race_claimed(void) {
  return atomic_load_explicit(&g_dispatch_test_claimed, memory_order_acquire);
}

uint32_t bcf_internal_test_dispatch_race_waiters(void) {
  return atomic_load_explicit(&g_dispatch_test_waiters, memory_order_acquire);
}

void bcf_internal_test_dispatch_race_release(void) {
  atomic_store_explicit(&g_dispatch_test_pause, false, memory_order_release);
}

bool bcf_test_runtime_dispatch_select(int kernel) {
  return bcf_runtime_dispatch_select_for_benchmark(kernel);
}

bool bcf_test_runtime_dispatch_select_without_bmi2(int kernel) {
  if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
    return false;
  bcf_cpu_features_t selected = g_dispatch_state;
  selected.has_bmi2 = false;
  publish_dispatch(&selected);
  return true;
}

bool bcf_test_runtime_dispatch_select_without_avx512vbmi(int kernel) {
  if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
    return false;
  bcf_cpu_features_t selected = g_dispatch_state;
  selected.has_avx512vbmi = false;
  publish_dispatch(&selected);
  return true;
}
#endif

#endif /* DRAUGR_BCF_RUNTIME_DISPATCH */

#if !defined(DRAUGR_BCF_RUNTIME_DISPATCH)
int bcf_runtime_dispatch_get_selected_kernel(void) { return 0; }
bool bcf_runtime_dispatch_select_for_benchmark(int kernel) {
  return kernel == -1 || kernel == 0;
}
#endif

/* Paper-width BCF36 AVX2 front-remainder scan. */
#if defined(DRAUGR_BCF_AVX2)

#include <immintrin.h>

#if !defined(DRAUGR_BCF_RUNTIME_DISPATCH)
static bool bcf_host_has_avx2(void) {
#if (defined(__GNUC__) || defined(__clang__)) &&                               \
    (defined(__x86_64__) || defined(__i386__))
  __builtin_cpu_init();
  return __builtin_cpu_supports("avx2");
#else
  return false;
#endif
}
#endif

#endif /* DRAUGR_BCF_AVX2 */

/* ============================================================================
 * __uint128_t portability
 * ============================================================================
 */
#if defined(DRAUGR_BCF_TEST_FORCE_NO_UINT128)
/* Build-time qualification switch: select the production scalar fallback
 * without enabling any testing hooks or internal APIs. */
#define BCF_USE_UINT128 0
#elif defined(__SIZEOF_INT128__) && __SIZEOF_INT128__ >= 16
/* This is a target capability, not a compiler-family capability.  GCC and
 * Clang can target ABIs which do not provide their __uint128_t extension. */
#define BCF_USE_UINT128 1
#else
/* __uint128_t is unavailable for this target; use scalar metadata and
 * reciprocal-reduction fallbacks. */
#define BCF_USE_UINT128 0
#endif

#if BCF_USE_UINT128
/* Verify compiler supports 128-bit integers at compile time */
static_assert(sizeof(__uint128_t) >= 16,
              "__uint128_t must be at least 128 bits");
#endif

#ifdef DRAUGR_BCF_TESTING
/* Test hook: mode 1 makes a direct-shuffled merge reject its staged backyard
 * tail before placing records; mode 2 skips greedy replay and exercises the
 * exact fallback. The transform hooks inject one callback reinsertion error.
 *
 * QUIESCENT-ONLY: set this only while no merge is in progress; no lock is
 * held across the read inside bcf_filter_merge_direct_shuffled().      */
static volatile int g_bcf_test_force_merge_tail_fail = 0;
static volatile bcf_err_t g_bcf_test_force_expand_insert_error = BCF_OK;
static volatile bcf_err_t g_bcf_test_force_merge_insert_error = BCF_OK;
static volatile bcf_err_t g_bcf_test_force_direct_front_merge_error = BCF_OK;
static _Thread_local size_t g_bcf_test_generation_migrate_ordinal;
static _Thread_local bcf_err_t g_bcf_test_generation_migrate_error = BCF_OK;
#endif /* DRAUGR_BCF_TESTING -- failure-injection hooks */

/* Forward declaration for metadata helpers. */
static inline size_t meta_byte_width(uint32_t meta_bits);

static inline uint8_t bcf_metadata_padding_mask(uint32_t meta_bits) {
  return (meta_bits & 7u) == 0 ? 0u : (uint8_t)(1u << (meta_bits & 7u));
}

static inline uint8_t *bcf_metadata_lock_ptr(uint8_t *bucket,
                                             uint32_t meta_bits) {
  return bucket + (meta_bits >> 3);
}

/* Copy logical metadata while treating the byte shared with the padding lock
 * as atomic. This is required by the C memory model: an atomic bit update and
 * a non-atomic wider load of the same byte constitute a data race. */
static inline void bcf_metadata_snapshot(uint8_t *dst, const uint8_t *src,
                                         uint32_t meta_bits) {
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
  /* Earlier cbmc_bcf_scalar_snapshot proves this complete byte copy and frame;
   * the callback asserts both buffer identities and the exact width. */
  extern void bcf_cbmc_scalar_snapshot(uint8_t *, const uint8_t *, uint32_t);
  bcf_cbmc_scalar_snapshot(dst, src, meta_bits);
#else
  size_t bytes = ((size_t)meta_bits + 7u) / 8u;
  if (bytes == 0)
    return;
  if ((meta_bits & 7u) == 0) {
    memcpy(dst, src, bytes);
    return;
  }
  if (bytes > 1)
    memcpy(dst, src, bytes - 1u);
  dst[bytes - 1u] = __atomic_load_n(src + bytes - 1u, __ATOMIC_RELAXED);
#endif
}

/* Commit logical metadata without ever transiently clearing padding bits.
 * Bucket-local waiters atomically manipulate the first padding bit, so the
 * shared final byte must also be updated atomically. */
static inline void bcf_metadata_commit(uint8_t *dst, const uint8_t *src,
                                       uint32_t meta_bits) {
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
  /* Earlier cbmc_bcf_scalar_commit{,_minimal} establishes bits and frame
   * under the documented CBMC atomic model. No edit result is summarized. */
  extern void bcf_cbmc_scalar_commit(uint8_t *, const uint8_t *, uint32_t);
  bcf_cbmc_scalar_commit(dst, src, meta_bits);
#else
  size_t bytes = ((size_t)meta_bits + 7u) / 8u;
  if ((meta_bits & 7u) == 0) {
    memcpy(dst, src, bytes);
    return;
  }
  if (bytes > 1)
    memcpy(dst, src, bytes - 1u);
  uint8_t logical_mask = (uint8_t)((1u << (meta_bits & 7u)) - 1u);
  uint8_t *last = dst + bytes - 1u;
  uint8_t old = __atomic_load_n(last, __ATOMIC_RELAXED);
  uint8_t desired;
  do {
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_MUTATE_LOCK)
    desired = (uint8_t)(src[bytes - 1u] & logical_mask);
#else
    desired = (uint8_t)((src[bytes - 1u] & logical_mask) |
                        (old & (uint8_t)~logical_mask));
#endif
  } while (!__atomic_compare_exchange_n(last, &old, desired, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED));
#endif
}

#if defined(__CBMC__) && defined(DRAUGR_BCF_TESTING)
void bcf_test_scalar_storage(uint8_t *dst, const uint8_t *src,
                              uint32_t meta_bits, bool commit) {
  if (commit) bcf_metadata_commit(dst, src, meta_bits);
  else bcf_metadata_snapshot(dst, src, meta_bits);
}
#endif

/* ==========================================================================
 * Geometry helpers — bit-range predicates and disjointness assertion.
 * Defined here so bcf_internal_configured_create (below) can call
 * bcf_assert_padding_lock_layout. The element-access helpers and
 * bcf_test_lock_byte live later in this file.
 * ========================================================================== */

#ifdef DRAUGR_BCF_TESTING
static inline uint32_t bucket_remainder_max_bits(const bcf_filter_t *bf,
                                                 bool is_front) {
  uint32_t mb = is_front ? bf->front_meta_bits : bf->back_meta_bits;
  uint32_t ub = is_front ? bf->front_bucket_bytes : bf->back_bucket_bytes;
  /* Inline ceil(meta_bits/8)*8 to avoid forward-dep on meta_byte_width. */
  uint32_t meta_bytes = (mb + 7) / 8;
  return (ub - meta_bytes) * 8;
}

/* Logical-slot-0 data range [begin, end), using the per-tier runtime element
 * offset. */
static inline void bcf_logical_slot0_range(const bcf_filter_t *bf,
                                           bool is_front, uint32_t *out_begin,
                                           uint32_t *out_end) {
  uint32_t cap = is_front ? bf->cfg.front_capacity : bf->cfg.back_capacity;
  if (cap == 0) {
    *out_begin = UINT32_MAX;
    *out_end = 0;
    return;
  }
  uint32_t elem_bits =
      is_front ? bf->front_element_bits : bf->back_element_bits;
  uint32_t data_off =
      is_front ? bf->front_data_bit_offset : bf->back_data_bit_offset;
  *out_begin = data_off;
  *out_end = data_off + elem_bits;
}

/* Return the total number of logical-element slots in a tier. */
static inline uint32_t bcf_logical_slot_count(const bcf_filter_t *bf,
                                              bool is_front) {
  return is_front ? bf->cfg.front_capacity : bf->cfg.back_capacity;
}

/* Return the per-element remainder width in bits for a tier. */
static inline uint32_t bcf_element_bits(const bcf_filter_t *bf, bool is_front) {
  return is_front ? bf->front_element_bits : bf->back_element_bits;
}

/* ------------------------------------------------------------------
 * Per-tier padding-lock layout assertions.
 *
 * Each validates:
 *   - bucket-local mode has a metadata padding bit
 *   - the element region retains a zero runtime offset
 *   - the full logical element range fits inside remainder storage
 *
 * The lock bit precedes the byte-aligned element region, so no element-slot
 * subtraction or nonzero element offset is part of the published layout.
 * ====================================================================== */

static void bcf_assert_front_padding_lock_layout(const bcf_filter_t *bf) {
  uint32_t s0_b, s0_e;
  bcf_logical_slot0_range(bf, true, &s0_b, &s0_e);

  (void)s0_e;
  if (s0_b != UINT32_MAX) {
    uint32_t n_slots = bcf_logical_slot_count(bf, true);
    uint32_t elem_bits = bcf_element_bits(bf, true);
    uint32_t rem_max = bucket_remainder_max_bits(bf, true);
    uint32_t data_end = s0_b + n_slots * elem_bits;
    (void)n_slots;
    (void)elem_bits;
    (void)rem_max;
    (void)data_end;
    assert(data_end <= rem_max &&
           "front: logical element range exceeds remainder storage");
  }
}

static void bcf_assert_back_padding_lock_layout(const bcf_filter_t *bf) {
  uint32_t s0_b, s0_e;
  bcf_logical_slot0_range(bf, false, &s0_b, &s0_e);

  (void)s0_e;
  if (s0_b != UINT32_MAX) {
    uint32_t n_slots = bcf_logical_slot_count(bf, false);
    uint32_t elem_bits = bcf_element_bits(bf, false);
    uint32_t rem_max = bucket_remainder_max_bits(bf, false);
    uint32_t data_end = s0_b + n_slots * elem_bits;
    (void)n_slots;
    (void)elem_bits;
    (void)rem_max;
    (void)data_end;
    assert(data_end <= rem_max &&
           "back: logical element range exceeds remainder storage");
  }
}

/* Unified: validates both tiers in one pass (convenience wrapper). */
static void bcf_assert_padding_lock_layout(const bcf_filter_t *bf) {
  bcf_assert_front_padding_lock_layout(bf);
  bcf_assert_back_padding_lock_layout(bf);
}
#endif

/* ============================================================================
 * Pre-defined configurations
 * ============================================================================
 */

const bcf_config_t bcf53_config = {
    .num_front_buckets = 0, /* set at creation */
    .num_back_buckets = 0,
    .front_capacity = BCF53_FRONT_CAPACITY,
    .back_capacity = BCF53_BACK_CAPACITY,
    .minibuckets = BCF53_M,
    .rem_bits = BCF53_REM_BITS,
    .crumb_bits = BCF53_CRUMB_BITS,
    .front_back_ratio = BCF53_FRONT_BACK_RATIO,
    .bucket_bytes = BCF53_BUCKET_BYTES,
};

const bcf_config_t bcf36_config = {
    .num_front_buckets = 0,
    .num_back_buckets = 0,
    .front_capacity = BCF36_FRONT_CAPACITY,
    .back_capacity = BCF36_BACK_CAPACITY,
    .minibuckets = BCF36_M,
    .rem_bits = BCF36_REM_BITS,
    .crumb_bits = BCF36_CRUMB_BITS,
    .front_back_ratio = BCF36_FRONT_BACK_RATIO,
    .bucket_bytes = BCF36_BUCKET_BYTES,
};

/* BCF52T reduces the mini-bucket count from 53 to 52, freeing one metadata
 * bit for the in-bucket lock in every front- and backyard cache line. */
const bcf_config_t bcf52t_config = {
    .num_front_buckets = 0,
    .num_back_buckets = 0,
    .front_capacity = BCF52T_FRONT_CAPACITY,
    .back_capacity = BCF52T_BACK_CAPACITY,
    .minibuckets = BCF52T_M,
    .rem_bits = BCF52T_REM_BITS,
    .crumb_bits = BCF52T_CRUMB_BITS,
    .front_back_ratio = BCF52T_FRONT_BACK_RATIO,
    .bucket_bytes = BCF52T_BUCKET_BYTES,
};

/* ============================================================================
 * CRUMB Hashing (Algorithm 1 from the paper)
 *
 * Maps a front-yard bucket index f to two backyard buckets (b0, b1)
 * and two crumbs (c0, c1). The crumb encodes:
 *   - digit: log2(C) bits identifying a digit of f in base-C representation
 *   - choice: 1 bit (0 = h1, 1 = h2)
 * Crumb encoding: crumb = (digit << 1) | choice
 *
 * Algorithm 1, with Draugr's arbitrary-F ceiling extension:
 *   B  = ceil(F / C) (nominal first-choice group count)
 *   scale = floor(B / C)
 *   b0 = f / C       (drop last digit)
 *   c0 = f % C       (last digit, for inverting h1)
 *   b1 = floor(b0 / C) + c0 * (scale + 1)  (rotate digits)
 *   c1 = b0 % C      (first digit of b0, for inverting h2)
 * The allocated backyard span ends at the greatest b0/b1 produced; it is not
 * the nominal B and can contain unreachable interior buckets.
 * ============================================================================
 */

void bcf_frontyard_to_backyard_hash(
    const bcf_config_t *cfg, uint32_t front_bucket,
    uint32_t scale, /* precomputed: floor(B/C); callers MUST pass bf->scale */
    uint32_t *b0, uint32_t *b1, uint32_t *c0, uint32_t *c1) {
  if (b0 == NULL || b1 == NULL || c0 == NULL || c1 == NULL)
    return;
  *b0 = 0;
  *b1 = 0;
  *c0 = 0;
  *c1 = 0;
  if (cfg == NULL || cfg->front_back_ratio == 0 ||
      (cfg->front_back_ratio & (cfg->front_back_ratio - 1u)) != 0) {
    return;
  }
  uint32_t front_back_ratio = cfg->front_back_ratio;
  uint32_t ratio_shift = bcf_config_log2_ratio(cfg);

  /* Algorithm 1 (paper): b0 = floor(f / C), c0 = f mod C.
   * Using bitwise ops: / C = >> ratio_shift, % C = & (C - 1). */
  *b0 = front_bucket >> ratio_shift;
  uint32_t c0_val = front_bucket & (front_back_ratio - 1u);

  /* Algorithm 1 (paper): b = floor(b0 / C), c1 = b0 mod C. */
  uint32_t b = *b0 >> ratio_shift;
  uint32_t c1_val = *b0 & (front_back_ratio - 1u);

  /* Algorithm 1 (paper): b1 = b + c0 * (scale + 1).
   * The scale parameter is precomputed as floor(B/C) by the caller, where
   * B=ceil(F/C) is Draugr's nominal ceiling-padded group count.
   * Callers MUST pass bf->scale (already divided by C). Passing raw nb would
   * omit the required division by C; this function performs no additional
   * scale division. */
  uint64_t b1_wide = (uint64_t)b + (uint64_t)c0_val * ((uint64_t)scale + 1u);
  if (b1_wide > UINT32_MAX) {
    *b0 = 0;
    return;
  }
  *b1 = (uint32_t)b1_wide;

  /* Crumb encoding: crumb = (digit << 1) | choice */
  *c0 = (c0_val << 1) | 0u;
  *c1 = (c1_val << 1) | 1u;
}

/* Every published fixed profile uses front/back ratio C=8. Internal
 * fixed-family operations
 * have already validated their filter and output storage, so expose that
 * geometry directly to the scalar optimizer while retaining the general
 * checked helper above for public and configurable-filter calls. */
static inline void bcf_fixed_c8_front_to_back(uint32_t front_bucket,
                                               uint32_t scale, uint32_t *b0,
                                               uint32_t *b1, uint32_t *c0,
                                               uint32_t *c1) {
  uint32_t first = front_bucket >> 3u;
  uint32_t first_digit = front_bucket & 7u;
  uint32_t second_digit = first & 7u;
  uint64_t alternate =
      (uint64_t)(first >> 3u) + (uint64_t)first_digit * (scale + 1u);
  assert(alternate <= UINT32_MAX);
  *b0 = first;
  *b1 = (uint32_t)alternate;
  *c0 = first_digit << 1u;
  *c1 = (second_digit << 1u) | 1u;
}

/* ============================================================================
 * Fingerprint decomposition
 *
 * The paper's h(x)=(f,m,r) is a mixed-radix fingerprint. Using a
 * ceil(log2(M))-bit field followed by `% M` introduces the large bias of
 * reducing a fixed-width field modulo published M=53 or M=36. Reducing the
 * finite whole 64-bit domain still leaves only negligible modulo imbalance.
 * At level zero use r=fp mod 2^R, m=(fp/2^R) mod M, and
 * f=(fp/2^R/M) mod N. Expanded filters preserve that canonical ordinal and
 * re-split it using their current remainder width.
 * ============================================================================
 */

uint32_t bcf_front_bucket(const bcf_config_t *cfg, uint64_t fingerprint) {
  if (cfg == NULL || cfg->num_front_buckets == 0 || cfg->minibuckets == 0 ||
      cfg->rem_bits >= 64) {
    return 0;
  }
  uint64_t q = fingerprint >> cfg->rem_bits;
  return (uint32_t)((q / cfg->minibuckets) % cfg->num_front_buckets);
}

uint32_t bcf_mini_bucket(const bcf_config_t *cfg, uint64_t fingerprint) {
  if (cfg == NULL || cfg->minibuckets == 0 || cfg->rem_bits >= 64) {
    return 0;
  }
  return (uint32_t)((fingerprint >> cfg->rem_bits) % cfg->minibuckets);
}

uint32_t bcf_remainder(const bcf_config_t *cfg, uint64_t fingerprint) {
  /* remainder = fingerprint & ((1 << rem_bits) - 1) */
  if (cfg == NULL || cfg->rem_bits >= 64)
    return 0;
  uint64_t rem_mask = (1ULL << cfg->rem_bits) - 1;
  return (uint32_t)(fingerprint & rem_mask);
}

static inline uint64_t bcf_canonical_fingerprint(const bcf_filter_t *bf,
                                                 uint64_t fingerprint) {
  uint64_t rem_mask = (UINT64_C(1) << bf->base_rem_bits) - 1u;
  uint64_t r = fingerprint & rem_mask;
  uint64_t q = fingerprint >> bf->base_rem_bits;
  uint64_t m = q % bf->cfg.minibuckets;
  uint64_t f = (q / bf->cfg.minibuckets) % bf->base_num_front_buckets;
  return (((f * bf->cfg.minibuckets) + m) << bf->base_rem_bits) | r;
}

static inline uint64_t bcf_current_quotient(const bcf_filter_t *bf,
                                            uint64_t fingerprint) {
  return bcf_canonical_fingerprint(bf, fingerprint) >> bf->cfg.rem_bits;
}

static inline uint32_t front_bucket_fast(const bcf_filter_t *bf,
                                         uint64_t fingerprint) {
  return (uint32_t)(bcf_current_quotient(bf, fingerprint) /
                    bf->cfg.minibuckets);
}

static inline uint32_t mini_bucket_fast(const bcf_filter_t *bf,
                                        uint64_t fingerprint) {
  return (uint32_t)(bcf_current_quotient(bf, fingerprint) %
                    bf->cfg.minibuckets);
}

static inline uint32_t remainder_fast(const bcf_filter_t *bf,
                                      uint64_t fingerprint) {
  uint64_t mask = (UINT64_C(1) << bf->cfg.rem_bits) - 1u;
  return (uint32_t)(bcf_canonical_fingerprint(bf, fingerprint) & mask);
}

static inline void bcf_decode_fast(const bcf_filter_t *bf,
                                   uint64_t fingerprint, uint32_t *front,
                                   uint32_t *mini, uint32_t *remainder) {
  const uint64_t canonical = bcf_canonical_fingerprint(bf, fingerprint);
  const uint64_t quotient = canonical >> bf->cfg.rem_bits;
  *front = (uint32_t)(quotient / bf->cfg.minibuckets);
  *mini = (uint32_t)(quotient % bf->cfg.minibuckets);
  *remainder = (uint32_t)(canonical &
                          ((UINT64_C(1) << bf->cfg.rem_bits) - 1u));
}

static inline bool bcf_encode_current_tuple(const bcf_filter_t *bf, uint64_t f,
                                            uint32_t m, uint32_t r,
                                            uint64_t *out) {
  if (out == NULL || f >= bf->num_front_buckets || m >= bf->cfg.minibuckets ||
      bf->cfg.rem_bits >= 32 || r >= (UINT32_C(1) << bf->cfg.rem_bits))
    return false;
  uint64_t prefix = f * (uint64_t)bf->cfg.minibuckets + m;
  if (prefix > (UINT64_MAX >> bf->cfg.rem_bits))
    return false;
  *out = (prefix << bf->cfg.rem_bits) | r;
  return true;
}

bool bcf_filter_decode_fingerprint(const bcf_filter_t *bf, uint64_t fingerprint,
                                   uint32_t *front, uint32_t *mini,
                                   uint32_t *remainder) {
  if (bf == NULL || front == NULL || mini == NULL || remainder == NULL)
    return false;
  bcf_decode_fast(bf, fingerprint, front, mini, remainder);
  return true;
}

bool bcf_filter_encode_fingerprint(const bcf_filter_t *bf, uint32_t front,
                                   uint32_t mini, uint32_t remainder,
                                   uint64_t *fingerprint) {
  return bf != NULL &&
         bcf_encode_current_tuple(bf, front, mini, remainder, fingerprint);
}

/* Layout detection helpers are defined in header for inline use. */

/* ============================================================================
 * Mini-filter metadata helpers
 *
 * Metadata layout: unary-encoded mini-bucket sizes.
 * For M mini-buckets and C capacity slots:
 *   - M+C bits total
 *   - Bits are read low-bit first
 *   - Mini-bucket k with count s_k is encoded as s_k one bits followed by
 *     one zero separator
 *   - The k-th zero gives the cumulative count of mini-buckets 0 through k
 *
 * The metadata is stored in the first (meta_bits + 7) / 8 bytes of the bucket.
 * ============================================================================
 */

static inline size_t meta_byte_width(uint32_t meta_bits) {
  /* Byte-exact width: ceil(meta_bits/8) bytes. */
  return (meta_bits + 7) / 8;
}

/* Ceiling-bits-to-bytes with size_t safety.
 * Returns false if bits > SIZE_MAX - 7 (would overflow after +7). */
static bool ceil_bits_to_bytes_size(size_t bits, size_t *out) {
  if (out == NULL)
    return false;
  if (bits > SIZE_MAX - 7)
    return false;
  *out = (bits + 7) / 8;
  return true;
}

/* ===========================================================================
 * bcf_config_storage_valid
 *
 * Validates that a config's bucket_bytes can hold metadata plus element
 * storage for both front-yard and backyard buckets. Also validates basic
 * parameter ranges.
 *
 * All arithmetic uses size_t throughout to prevent uint32_t truncation.
 * Multiplication and addition overflow are explicitly checked.
 *
 * Returns true if the config is valid, false otherwise.
 * ===========================================================================
 */
static bool bcf_config_storage_valid(const bcf_config_t *cfg) {
  if (cfg == NULL)
    return false;
  if (cfg->minibuckets == 0)
    return false;
  if (cfg->front_capacity == 0)
    return false;
  if (cfg->back_capacity == 0)
    return false;
  if (cfg->rem_bits == 0 || cfg->rem_bits >= 32)
    return false;
  if (cfg->crumb_bits == 0)
    return false;
  if (cfg->bucket_bytes == 0)
    return false;
  if (cfg->front_back_ratio == 0)
    return false;
  if ((cfg->front_back_ratio & (cfg->front_back_ratio - 1u)) != 0)
    return false;
  /* Algorithm 1 stores a C-ary digit plus one choice bit. */
  if (cfg->crumb_bits != bcf_config_log2_ratio(cfg) + 1u)
    return false;
  uint64_t combined_bits = (uint64_t)cfg->rem_bits + cfg->crumb_bits;
  if (combined_bits > 32)
    return false;
  /* The unary front metadata has exactly one bit per mini-bucket plus
   * one bit per physical element slot.  A merely byte-large-enough but
   * inconsistent value would move the element-region boundary and make
   * every operation decode a different layout. */
  uint64_t expected_front_meta = bcf_config_front_meta_bits(cfg);
  if (expected_front_meta > 256) {
    return false;
  }
  size_t front_meta_bytes = meta_byte_width((uint32_t)expected_front_meta);

  /* Overflow guard: front_capacity * rem_bits must not wrap. */
  if (cfg->front_capacity > SIZE_MAX / cfg->rem_bits)
    return false;
  size_t front_elem_bits = (size_t)cfg->front_capacity * cfg->rem_bits;

  size_t front_elem_bytes;
  if (!ceil_bits_to_bytes_size(front_elem_bits, &front_elem_bytes))
    return false;

  /* Addition overflow guard: front_meta_bytes + front_elem_bytes. */
  if (front_elem_bytes > SIZE_MAX - front_meta_bytes)
    return false;
  size_t front_required = front_meta_bytes + front_elem_bytes;
  if (front_required > cfg->bucket_bytes)
    return false;

  /* Backyard: validate metadata + element storage fits in bucket_bytes. */
  size_t back_meta_bits = (size_t)cfg->minibuckets + cfg->back_capacity;
  /* Guard before cast: back_meta_bits <= 256 fits in uint32_t. */
  if (back_meta_bits > 256)
    return false;

  /* Overflow guard: back_capacity * backyard element width must not wrap. */
  if (cfg->back_capacity > SIZE_MAX / (size_t)combined_bits)
    return false;
  size_t back_elem_bits = (size_t)cfg->back_capacity * (size_t)combined_bits;

  size_t back_meta_bytes = meta_byte_width(
      (uint32_t)back_meta_bits); /* safe: back_meta_bits <= 256 */

  size_t back_elem_bytes;
  if (!ceil_bits_to_bytes_size(back_elem_bits, &back_elem_bytes))
    return false;

  /* Addition overflow guard: back_meta_bytes + back_elem_bytes. */
  if (back_elem_bytes > SIZE_MAX - back_meta_bytes)
    return false;
  size_t back_required = back_meta_bytes + back_elem_bytes;
  if (back_required > cfg->bucket_bytes)
    return false;

  return true;
}

static inline uint8_t *bucket_meta(uint8_t *bucket, uint32_t meta_bits) {
  (void)meta_bits;
  return bucket;
}

static inline const uint8_t *bucket_meta_const(const uint8_t *bucket,
                                               uint32_t meta_bits) {
  (void)meta_bits;
  return bucket;
}

/* Remainder-region base pointer — no data_bit_offset adjustment.
 * Returns the byte-address immediately after the metadata block.
 * This is the canonical base for ALL element storage access.
 *
 * When a nonzero data-bit-offset is required by an experimental layout,
 * use it alongside this base via the bit-level read/write helpers:
 *   bit_offset = data_bit_offset + logical_slot_index * element_bits
 *
 * Byte-aligned memmove is ONLY safe when data_bit_offset % 8 == 0,
 * because advancing by ceil(offset/8) bytes discards low bits,
 * producing an incorrect element-region base. */
static inline uint8_t *remainder_region_base(uint8_t *bucket,
                                             uint32_t meta_bits) {
  return bucket + meta_byte_width(meta_bits);
}

static inline const uint8_t *remainder_region_base_const(const uint8_t *bucket,
                                                         uint32_t meta_bits) {
  return (const uint8_t *)(bucket + meta_byte_width(meta_bits));
}

/* Shift a fixed-profile remainder suffix without touching metadata or the
 * BCF52T padding lock. Generic and expanded layouts retain the portable
 * memmove path. */
static inline void bcf_shift_elements_right(uint8_t *elements,
                                            uint32_t element_bits,
                                            uint32_t capacity,
                                            uint32_t start, uint32_t count) {
  (void)capacity;
  if (count == 0)
    return;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) &&     \
    (defined(__x86_64__) || defined(__i386__))
  if (__builtin_expect(bcf_runtime_dispatch_get_selected_kernel() == 2, 0)) {
    if (element_bits == 8u && capacity == BCF53_FRONT_CAPACITY &&
        bcf_runtime_dispatch_has_avx512vbmi()) {
      bcf_shift_u8_right_avx512(elements, start, count);
      return;
    }
  }
#endif
  memmove(elements + (size_t)(start + 1u) * (element_bits / 8u),
          elements + (size_t)start * (element_bits / 8u),
          (size_t)count * (element_bits / 8u));
}

static inline void bcf_shift_elements_left(uint8_t *elements,
                                           uint32_t element_bits,
                                           uint32_t capacity,
                                           uint32_t start, uint32_t count) {
  (void)capacity;
  if (count == 0)
    return;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) &&     \
    (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 2) {
    if (element_bits == 8u && capacity == BCF53_FRONT_CAPACITY &&
        bcf_runtime_dispatch_has_avx512vbmi()) {
      bcf_shift_u8_left_avx512(elements, start, count);
      return;
    }
  }
#endif
  memmove(elements + (size_t)start * (element_bits / 8u),
          elements + (size_t)(start + 1u) * (element_bits / 8u),
          (size_t)count * (element_bits / 8u));
}

/* ============================================================================
 * Constants
 * ============================================================================
 */

/* ============================================================================
 * Safe bit-packed I/O helpers (memcpy-based, no aliasing/alignment issues)
 *
 * Reads/writes n bits at bit offset pos from a byte array.
 * max_bits is the total size of the array in bits.
 * Callers supply the exact runtime payload bound; common optimized buckets
 * occupy one 64-byte cache line, while expanded/custom layouts may be larger.
 * ============================================================================
 */

static inline uint64_t bcf_metadata_word_from_le(uint64_t word) {
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                              \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  return __builtin_bswap64(word);
#else
  return word;
#endif
}

static inline uint64_t bcf_load_metadata_le64(const uint8_t data[8]) {
  uint64_t word;
  memcpy(&word, data, sizeof(word));
  return bcf_metadata_word_from_le(word);
}

static inline uint32_t bcf_metadata_word32_from_le(uint32_t word) {
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                              \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  return __builtin_bswap32(word);
#else
  return word;
#endif
}

uint64_t bits_get(const uint8_t *src, uint32_t pos, uint32_t n,
                  uint32_t max_bits) {
  /* Clamp n so we never read past max_bits. */
  if (pos >= max_bits)
    return 0;
  uint32_t remaining = max_bits - pos;
  if (n > remaining)
    n = remaining;
  /*
   * The API returns uint64_t, so one call can represent at most 64 bits.
   * Wider requests are defined to read the first 64 bits beginning at pos.
   */
  if (n > 64u)
    n = 64u;
  if (n == 0)
    return 0;

  uint32_t byte_off = pos / 8;
  uint32_t shift = pos % 8;

  /* Two-word read only when the range actually crosses a 64-bit word
   * boundary — i.e. when n > available bits in the low word. */
  uint32_t bits_left_in_word = 64 - shift;
  if (n <= bits_left_in_word) {
    /* Fits in one 64-bit word */
    uint64_t val = 0;
    uint32_t max_bytes = (max_bits + 7) / 8;
    uint32_t ba = max_bytes - byte_off;
    if (ba > sizeof(uint64_t))
      ba = sizeof(uint64_t);
    memcpy(&val, src + byte_off, ba);
    val = bcf_metadata_word_from_le(val);
    val >>= shift;
    if (n < 64)
      val &= (1ULL << n) - 1;
    return val;
  }

  /* Two-word read: combine low word (bits [shift..63]) and high word
   * (bits [0..n-bits_left_in_word-1]). */
  uint64_t lo = 0, hi = 0;
  uint32_t max_bytes = (max_bits + 7) / 8;

  /* Low word: bytes [byte_off .. min(byte_off+7, max_bytes-1)] */
  {
    uint32_t ba = max_bytes - byte_off;
    if (ba > sizeof(uint64_t))
      ba = sizeof(uint64_t);
    memcpy(&lo, src + byte_off, ba);
    lo = bcf_metadata_word_from_le(lo);
  }
  /* High word: bytes [byte_off+8 .. min(byte_off+15, max_bytes-1)] */
  {
    uint32_t bo = byte_off + 8;
    if (bo >= max_bytes)
      return 0;
    uint32_t ba = max_bytes - bo;
    if (ba > sizeof(uint64_t))
      ba = sizeof(uint64_t);
    memcpy(&hi, src + bo, ba);
    hi = bcf_metadata_word_from_le(hi);
  }

  uint64_t result = lo >> shift;
  result |= hi << bits_left_in_word;
  if (n < 64)
    result &= (1ULL << n) - 1;
  return result;
}

void bits_set(uint8_t *dst, uint32_t pos, uint32_t n, uint64_t val,
              uint32_t max_bits) {
  /* Clamp n so we never write past max_bits. */
  if (pos >= max_bits)
    return;
  uint32_t remaining = max_bits - pos;
  if (n > remaining)
    n = remaining;
  /*
   * The input value is uint64_t, so one call can supply at most 64 bits.
   * Wider requests are defined to write the first 64 bits beginning at pos.
   */
  if (n > 64u)
    n = 64u;
  if (n == 0)
    return;

  uint32_t byte_off = pos / 8;
  uint32_t shift = pos % 8;

  /* Two-word read-modify-write only when the range crosses a 64-bit word
   * boundary. */
  uint32_t bits_left_in_word = 64 - shift;
  if (n <= bits_left_in_word) {
    /* Fits in one 64-bit word */
    uint64_t chunk = 0;
    uint32_t max_bytes = (max_bits + 7) / 8;
    uint32_t ba = max_bytes - byte_off;
    if (ba > sizeof(uint64_t))
      ba = sizeof(uint64_t);
    memcpy(&chunk, dst + byte_off, ba);
    chunk = bcf_metadata_word_from_le(chunk);

    uint64_t mask;
    if (n == 64)
      mask = ~0ULL;
    else
      mask = ((1ULL << n) - 1) << shift;

    chunk &= ~mask;
    if (n == 64)
      chunk |= val;
    else
      chunk |= (val & ((1ULL << n) - 1)) << shift;
    uint64_t stored = bcf_metadata_word_from_le(chunk);
    memcpy(dst + byte_off, &stored, ba);
    return;
  }

  /* Two-word read-modify-write. */
  uint64_t lo = 0, hi = 0;
  uint32_t max_bytes = (max_bits + 7) / 8;

  /* Low word */
  {
    uint32_t ba = max_bytes - byte_off;
    if (ba > sizeof(uint64_t))
      ba = sizeof(uint64_t);
    memcpy(&lo, dst + byte_off, ba);
    lo = bcf_metadata_word_from_le(lo);
  }
  /* High word */
  {
    uint32_t bo = byte_off + 8;
    if (bo >= max_bytes) {
      /* High word outside max_bits — nothing to write. */
      return;
    }
    uint32_t ba = max_bytes - bo;
    if (ba > sizeof(uint64_t))
      ba = sizeof(uint64_t);
    memcpy(&hi, dst + bo, ba);
    hi = bcf_metadata_word_from_le(hi);
  }

  /* Low word: bits [shift .. shift+lo_n-1] */
  uint32_t lo_n = bits_left_in_word;
  {
    uint64_t lo_mask;
    if (lo_n == 64)
      lo_mask = ~0ULL;
    else
      lo_mask = ((1ULL << lo_n) - 1) << shift;
    lo &= ~lo_mask;
    lo |= (val & ((1ULL << lo_n) - 1)) << shift;
  }

  /* High word: bits [0 .. n-bits_left_in_word-1] */
  {
    uint32_t hi_n = n - bits_left_in_word;
    uint64_t hi_mask = ((1ULL << hi_n) - 1);
    hi &= ~hi_mask;
    hi |= (val >> bits_left_in_word) & hi_mask;
  }

  /* Write back */
  {
    uint32_t ba = max_bytes - byte_off;
    if (ba > sizeof(uint64_t))
      ba = sizeof(uint64_t);
    uint64_t stored = bcf_metadata_word_from_le(lo);
    memcpy(dst + byte_off, &stored, ba);
  }
  {
    uint32_t bo = byte_off + 8;
    if (bo >= max_bytes)
      return;
    uint32_t ba = max_bytes - bo;
    if (ba > sizeof(uint64_t))
      ba = sizeof(uint64_t);
    uint64_t stored = bcf_metadata_word_from_le(hi);
    memcpy(dst + bo, &stored, ba);
  }
}

static inline uint64_t packed_chunk_get(const uint8_t *payload,
                                        uint32_t payload_bits, uint32_t bit,
                                        uint32_t width) {
  uint32_t byte = bit >> 3u;
  uint32_t shift = bit & 7u;
  if (width < 64u && byte + sizeof(uint64_t) <= (payload_bits >> 3u) &&
      shift + width <= 64u) {
    uint64_t word;
    memcpy(&word, payload + byte, sizeof(word));
    word = bcf_metadata_word_from_le(word);
    return (word >> shift) & ((UINT64_C(1) << width) - 1u);
  }
  return bits_get(payload, bit, width, payload_bits);
}

static inline void packed_chunk_set(uint8_t *payload, uint32_t payload_bits,
                                    uint32_t bit, uint32_t width,
                                    uint64_t value) {
  uint32_t byte = bit >> 3u;
  uint32_t shift = bit & 7u;
  if (width < 64u && byte + sizeof(uint64_t) <= (payload_bits >> 3u) &&
      shift + width <= 64u) {
    uint64_t word;
    memcpy(&word, payload + byte, sizeof(word));
    word = bcf_metadata_word_from_le(word);
    uint64_t value_mask = (UINT64_C(1) << width) - 1u;
    uint64_t mask = value_mask << shift;
    word = (word & ~mask) | ((value & value_mask) << shift);
    uint64_t stored = bcf_metadata_word_from_le(word);
    memcpy(payload + byte, &stored, sizeof(stored));
    return;
  }
  bits_set(payload, bit, width, value, payload_bits);
}

static inline void packed_shift_right(uint8_t *payload, uint32_t payload_bits,
                                      uint32_t first_bit,
                                      uint32_t used_bits, uint32_t distance) {
  assert(first_bit <= used_bits && used_bits + distance <= payload_bits);
  uint32_t remaining = used_bits - first_bit;
  while (remaining != 0) {
    /* At most 56 bits plus an arbitrary intra-byte shift fit in one word. */
    uint32_t width = remaining > 56u ? 56u : remaining;
    uint32_t source = first_bit + remaining - width;
    uint64_t chunk = packed_chunk_get(payload, payload_bits, source, width);
    packed_chunk_set(payload, payload_bits, source + distance, width, chunk);
    remaining -= width;
  }
}

static inline void packed_shift_left(uint8_t *payload, uint32_t payload_bits,
                                     uint32_t first_bit, uint32_t used_bits,
                                     uint32_t distance) {
  assert(distance <= first_bit && first_bit <= used_bits);
  uint32_t source = first_bit;
  while (source < used_bits) {
    uint32_t width = used_bits - source;
    if (width > 56u)
      width = 56u;
    uint64_t chunk = packed_chunk_get(payload, payload_bits, source, width);
    packed_chunk_set(payload, payload_bits, source - distance, width, chunk);
    source += width;
  }
  packed_chunk_set(payload, payload_bits, used_bits - distance, distance, 0);
}

#if BCF_USE_UINT128
static inline void packed_insert_chunked(uint8_t *payload,
                                         uint32_t payload_bits,
                                         uint32_t first_bit,
                                         uint32_t used_bits, uint32_t width,
                                         uint32_t value) {
  packed_shift_right(payload, payload_bits, first_bit, used_bits, width);
  bits_set(payload, first_bit, width, value, payload_bits);
}
#endif

#ifdef DRAUGR_BCF_TESTING
void bcf_test_packed_shift_right(uint8_t *payload, uint32_t payload_bits,
                                 uint32_t first_bit, uint32_t used_bits,
                                 uint32_t distance) {
  packed_shift_right(payload, payload_bits, first_bit, used_bits, distance);
}

void bcf_test_packed_shift_left(uint8_t *payload, uint32_t payload_bits,
                                uint32_t first_bit, uint32_t used_bits,
                                uint32_t distance) {
  packed_shift_left(payload, payload_bits, first_bit, used_bits, distance);
}
#endif

/* ============================================================================
 * Mini-filter metadata helpers (unified unary-encoded layout per paper)
 *
 * Metadata layout: (M+C)-bit unary-encoded size vector.
 * Each mini-bucket k has size s_k, encoded as s_k ones followed by a zero.
 * If the m-th zero is at bit position p, p-m is the cumulative count of
 * elements in mini-buckets 0..m-1; the m separator zeros occupy the other
 * preceding positions.
 *
 * This matches Section 3.4 / Figure 3 of the BCF paper.
 * ============================================================================
 */

/* Find the position of the k-th zero (0-indexed) in the metadata.
 * Returns meta_bits if not found (should not happen for valid k < M). */
/* ────────────────────────────────────────────────────────────────
 * Runtime-dispatched BMI2 acceleration for meta_find_zero.
 *
 * The paper's promised O(1) per-bucket operations rely on fast k-th
 * separator queries inside the unary mini-filter metadata. The BMI2
 * _pdep_u64 instruction isolates the k-th set bit efficiently when the
 * runtime-selected BMI2 implementation is available; the scalar fallback
 * remains portable.
 *
 * The helpers below are compiled with an explicit target("bmi2")
 * attribute (independent of command-line flags) and dispatched at
 * runtime via __builtin_cpu_supports, mirroring the AVX kernel
 * pattern. Escape hatch: -DBCF_NO_BMI2 restores portable-only code.
 * ──────────────────────────────────────────────────────────────── */
#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2)
#define BCF_BMI2_DISPATCH 1
#endif

#if defined(BCF_BMI2_DISPATCH)
#include <immintrin.h>
#include "bcf_fixed_select.h"

/* k-th zero within a single 64-bit inverted word. Caller pre-masks. */
static inline __attribute__((target("bmi2"))) uint32_t
bcf_pdep_find_zero64(uint64_t inv, uint32_t k) {
  uint64_t kth_bit = _pdep_u64(1ULL << k, inv);
  if (kth_bit == 0)
    return UINT32_MAX; /* not found */
  return (uint32_t)__builtin_ctzll(kth_bit);
}

/* Both requested ordinals must exist in this word. */
static inline __attribute__((target("bmi2"))) uint64_t
bcf_pdep_find_zero_pair64(uint64_t inv, uint32_t k) {
  const uint64_t pair = _pdep_u64(UINT64_C(3) << k, inv);
  const uint32_t first = (uint32_t)__builtin_ctzll(pair);
  const uint32_t second = (uint32_t)__builtin_ctzll(pair & (pair - 1u));
  return (uint64_t)first | ((uint64_t)second << 32u);
}

/* k-th zero across a ≤128-bit inverted pair of words. */
static inline __attribute__((target("bmi2"))) uint32_t
bcf_pdep_find_zero128(uint64_t inv0, uint64_t inv1, uint32_t k) {
  uint32_t zeros_in_w0 = (uint32_t)__builtin_popcountll(inv0);
  if (k < zeros_in_w0) {
    uint64_t kth_bit = _pdep_u64(1ULL << k, inv0);
    if (kth_bit == 0)
      return UINT32_MAX;
    return (uint32_t)__builtin_ctzll(kth_bit);
  }
  uint32_t k_rem = k - zeros_in_w0;
  uint64_t kth_bit = _pdep_u64(1ULL << k_rem, inv1);
  if (kth_bit == 0)
    return UINT32_MAX;
  return 64 + (uint32_t)__builtin_ctzll(kth_bit);
}

/* Positions of adjacent zero ordinals k and k + 1, packed low/high. */
static inline __attribute__((target("bmi2"))) uint64_t
bcf_pdep_find_zero_pair128(uint64_t inv0, uint64_t inv1, uint32_t k) {
  uint32_t zeros_in_w0 = (uint32_t)__builtin_popcountll(inv0);
  uint32_t first, second;
  if (k + 1u < zeros_in_w0) {
    uint64_t pair = _pdep_u64(UINT64_C(3) << k, inv0);
    first = (uint32_t)__builtin_ctzll(pair);
    second = (uint32_t)__builtin_ctzll(pair & (pair - 1u));
  } else if (k >= zeros_in_w0) {
    uint64_t pair = _pdep_u64(UINT64_C(3) << (k - zeros_in_w0), inv1);
    first = 64u + (uint32_t)__builtin_ctzll(pair);
    second = 64u + (uint32_t)__builtin_ctzll(pair & (pair - 1u));
  } else {
    uint64_t first_bit = _pdep_u64(UINT64_C(1) << k, inv0);
    first = (uint32_t)__builtin_ctzll(first_bit);
    second = 64u + (uint32_t)__builtin_ctzll(inv1);
  }
  return (uint64_t)first | ((uint64_t)second << 32u);
}

/* The constructor's acquire/release initialization protocol publishes this
 * immutable feature byte before any filter operation can reach this path. */
static bool bcf_cpu_has_bmi2(void) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  return g_dispatch_state.has_bmi2;
#else
  /* A no-dispatch build intentionally selects the portable implementation.
   * Feature probing here would otherwise put CPUID-style work in every
   * metadata rank/select operation. */
  return false;
#endif
}
#define BCF_HAVE_BMI2_RUNTIME() bcf_cpu_has_bmi2()
#else
#define BCF_HAVE_BMI2_RUNTIME() false
#endif /* BCF_BMI2_DISPATCH */

typedef struct {
  uint64_t lo;
  uint64_t hi;
  uint32_t bits;
} bcf_meta_view_t;

typedef struct {
  bcf_meta_view_t metadata;
  uint32_t count;
} bcf_bucket_view_t;

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && !defined(__CBMC__)
typedef uint32_t (*bcf52t_front_match_fn)(
    const bcf_filter_t *, uint32_t, uint32_t, uint32_t,
    const bcf_bucket_view_t *);
static uint32_t find_front_match_bcf52t_scalar(
    const bcf_filter_t *, uint32_t, uint32_t, uint32_t,
    const bcf_bucket_view_t *);
static bcf52t_front_match_fn g_bcf52t_front_match =
    find_front_match_bcf52t_scalar;
static __attribute__((target("avx2,bmi2"))) uint32_t
find_front_match_bcf52t_avx2(const bcf_filter_t *, uint32_t, uint32_t,
                           uint32_t, const bcf_bucket_view_t *);
#if defined(DRAUGR_BCF_AVX512)
static __attribute__((target("avx512f,avx512bw,bmi2"))) uint32_t
find_front_match_bcf52t_avx512(const bcf_filter_t *, uint32_t, uint32_t,
                             uint32_t, const bcf_bucket_view_t *);
#endif
#endif

static inline uint64_t bcf_low_mask64(uint32_t bits) {
  return bits >= 64 ? UINT64_MAX : (bits == 0 ? 0 : (UINT64_C(1) << bits) - 1);
}

#if BCF_USE_UINT128
/* Fixed backyard records occupy 12 or 20 bits. Work backwards in
 * 32-bit steps until the insertion and remaining suffix fit in one
 * word. Each step reads the old bits before overwriting them. The
 * destination ends on a byte or half-byte boundary, so the top 32
 * live bits always have at least 28 source bits below them. */
static inline void packed_insert_fixed_words(
    uint8_t *payload, uint32_t payload_bits, uint32_t first_bit,
    uint32_t used_bits, uint32_t width, uint32_t value) {
  assert((width == 12u || width == 20u) && first_bit <= used_bits &&
         used_bits + width <= payload_bits && payload_bits >= 64u &&
         (payload_bits & 7u) == 0u && (used_bits & 3u) == 0u &&
         value < (1u << width));
  const uint32_t last = payload_bits / 8u - 8u;
  const uint32_t offset = first_bit / 8u < last ? first_bit / 8u : last;
  uint32_t end = used_bits + width;
  while (end > offset * 8u + 64u) {
    const uint32_t base = (end + 7u) / 8u - 8u;
    const uint64_t word = bcf_load_metadata_le64(payload + base);
    const uint64_t mask = (uint64_t)UINT32_MAX << (end - base * 8u - 32u);
    const uint64_t next = (word & ~mask) | ((word << width) & mask);
    const uint64_t stored = bcf_metadata_word_from_le(next);
    memcpy(payload + base, &stored, sizeof(stored));
    end -= 32u;
  }
  const uint32_t shift = first_bit - offset * 8u;
  const uint64_t bits = bcf_load_metadata_le64(payload + offset);
  const uint64_t low = bcf_low_mask64(shift);
  const uint64_t high = bcf_low_mask64(end - offset * 8u);
  const uint64_t next = (bits & (low | ~high)) |
      (((bits & ~low) << width) & high) | ((uint64_t)value << shift);
  const uint64_t stored = bcf_metadata_word_from_le(next);
  memcpy(payload + offset, &stored, sizeof(stored));
}
#endif

/* A coherent logical metadata image. Padding, including BCF52T's lock bit,
 * is masked away, so population count is exactly bucket occupancy. */
static inline bcf_meta_view_t bcf_meta_view_load(const uint8_t *meta,
                                                 uint32_t meta_bits) {
  assert(meta_bits <= 128);
  /* The two non-concurrent published layouts have whole-byte metadata and
   * need no padding-bit synchronization.  Load their scalar words directly;
   * routing them through a temporary snapshot makes the compiler copy the
   * same bytes twice on every bucket operation. */
  if (meta_bits == BCF36_META_BITS) {
    bcf_meta_view_t view = {.lo = 0u, .hi = 0u, .bits = BCF36_META_BITS};
    memcpy(&view.lo, meta, sizeof(view.lo));
    view.lo = bcf_metadata_word_from_le(view.lo);
    return view;
  }
  if (meta_bits == BCF53_META_BITS) {
    bcf_meta_view_t view = {.lo = 0u, .hi = 0u, .bits = BCF53_META_BITS};
    memcpy(&view.lo, meta, sizeof(view.lo));
    memcpy(&view.hi, meta + sizeof(view.lo),
           BCF53_META_BITS / 8u - sizeof(view.lo));
    view.lo = bcf_metadata_word_from_le(view.lo);
    view.hi = bcf_metadata_word_from_le(view.hi);
    return view;
  }
  uint8_t snapshot[16] = {0};
  bcf_metadata_snapshot(snapshot, meta, meta_bits);
  bcf_meta_view_t view = {.lo = 0, .hi = 0, .bits = meta_bits};
  size_t lo_bytes = meta_bits < 64 ? (meta_bits + 7u) / 8u : 8u;
  memcpy(&view.lo, snapshot, lo_bytes);
  if (meta_bits > 64)
    memcpy(&view.hi, snapshot + 8, (meta_bits - 64u + 7u) / 8u);
  view.lo = bcf_metadata_word_from_le(view.lo);
  view.hi = bcf_metadata_word_from_le(view.hi);
  view.lo &= bcf_low_mask64(meta_bits);
  view.hi &= bcf_low_mask64(meta_bits > 64 ? meta_bits - 64u : 0u);
  return view;
}

static inline uint32_t bcf_meta_view_count(const bcf_meta_view_t *view) {
  return (uint32_t)(__builtin_popcountll(view->lo) +
                    __builtin_popcountll(view->hi));
}

static inline bcf_bucket_view_t bcf_bucket_view_load(const uint8_t *metadata,
                                                     uint32_t meta_bits) {
  bcf_bucket_view_t view;
  view.metadata = bcf_meta_view_load(metadata, meta_bits);
  view.count = bcf_meta_view_count(&view.metadata);
  return view;
}

static inline bool bcf_meta_view_bit(const bcf_meta_view_t *view,
                                     uint32_t pos) {
  return pos < 64 ? ((view->lo >> pos) & 1u) != 0
                  : ((view->hi >> (pos - 64u)) & 1u) != 0;
}

static inline bool bcf_meta_view_next_occupied(const bcf_meta_view_t *view,
                                               uint32_t *bit_pos,
                                               uint32_t *mini_bucket) {
  while (*bit_pos < view->bits) {
    bool occupied = bcf_meta_view_bit(view, *bit_pos);
    ++*bit_pos;
    if (occupied)
      return true;
    ++*mini_bucket;
  }
  return false;
}

#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_CONSUMER) && \
    defined(BCF_CBMC_SELECT64_INDUCTION)
#error "The concrete selector proof must not use the consumer summary"
#endif
#ifndef BCF_CBMC_SELECT64_RANK_LIMIT
#define BCF_CBMC_SELECT64_RANK_LIMIT 36u
#endif
static inline uint32_t bcf_select_set_portable(uint64_t word, uint32_t k) {
#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_CONSUMER)
  /* Earlier cbmc_bcf_select64_induction covers ranks 0--35; upper_entry,
   * upper_step and upper_exit establish 36--52. Only later consumers use
   * this summary; both concrete selector proofs execute the real loop. */
  extern uint32_t bcf_cbmc_select64_contract(uint64_t, uint32_t);
  return bcf_cbmc_select64_contract(word, k);
#else
#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_INDUCTION)
  const uint64_t initial_word = word;
  const uint32_t initial_rank = k;
  __CPROVER_assert(word != 0u && k < BCF_CBMC_SELECT64_RANK_LIMIT &&
                       k < (uint32_t)__builtin_popcountll(word),
                   "bcf_select64_precondition");
#endif
  /* A one-off AArch64 screen rejected the X-style 32 -> 16 -> 8 narrowing
   * selector (about 17% slower for public lookups): fixed BCF metadata often
   * selects middle ordinals. A 128-bit SVE2 BitPerm/BDEP screen was fast on
   * Cortex-A720 but 25--49% slower on Cortex-A520 (aggregate -12.1%), so it
   * is not a portable runtime leaf. Preserve this short direct loop. */
  while (k != 0)
#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_INDUCTION)
    /* goto-instrument emits base/preservation checks and uses the invariant
     * as the induction hypothesis on an arbitrary iteration. All generated
     * obligations pass together or through the documented exhaustive split
     * before the selector contract is qualified. Rank decreases to zero. */
    __CPROVER_assigns(word, k)
    __CPROVER_loop_invariant(k <= initial_rank && word != 0u &&
      (uint32_t)__builtin_popcountll(word) > k &&
      word == (initial_word & (UINT64_MAX << __builtin_ctzll(word))) &&
      (uint32_t)__builtin_popcountll(initial_word) ==
        (uint32_t)__builtin_popcountll(word) + (initial_rank - k))
    __CPROVER_decreases(k)
#endif
  {
#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_INDUCTION)
    const uint64_t before = word;
#endif
    word &= word - 1u;
#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_MUTATE_CLEAR)
    word &= word - 1u;
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_INDUCTION)
    __CPROVER_assert((uint32_t)__builtin_popcountll(before) ==
                       (uint32_t)__builtin_popcountll(word) + 1u,
                     "bcf_select64_transition_rank");
#endif
    --k;
  }
  return word == 0 ? UINT32_MAX : (uint32_t)__builtin_ctzll(word);
#endif
}

/* BCF36 metadata is exactly one word. Its hot fixed kernels can select
 * delimiters from that scalar directly, avoiding a padded generic view. */
static inline uint32_t bcf_meta64_find_zero(uint64_t metadata, uint32_t k) {
  uint64_t zeros = ~metadata;
#if defined(BCF_BMI2_DISPATCH)
  if (BCF_HAVE_BMI2_RUNTIME())
    return bcf_pdep_find_zero64(zeros, k);
#endif
  return bcf_select_set_portable(zeros, k);
}

/* On Cortex-A720, twenty fresh paired PMU trials of the native BCF36
 * consumers saved 17-23% partial-delete cycles and 12-18% complete-delete
 * cycles across NEON/scalar builds. Twenty fresh full-backyard-miss pairs
 * saved 19-20%; the hit screens saved 13-18%.
 * One rank walk leaves the next separator available after one bit clear.
 * The 58-bit adapter masks padding before selection. Single-separator,
 * insertion, BMI2 and the existing BCF36 front-lookup paths are unchanged.
 * New width/consumer proof bindings remain queued for the coordinated CBMC
 * campaign; native endpoint and complete-image oracles cover these callers. */
static inline __attribute__((unused)) bool
bcf_residual_pair64(uint64_t zeros, uint32_t rank,
                    uint32_t *previous, uint32_t *current) {
  if (rank >= 64u)
    return false;
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_METADATA_BINDING)
  extern uint64_t bcf_cbmc_arm_rank_suffix(uint64_t, uint32_t);
  zeros = bcf_cbmc_arm_rank_suffix(zeros, rank);
#else
  while (rank != 0u) {
    zeros &= zeros - 1u;
    --rank;
  }
#endif
  if (zeros == 0u)
    return false;
  const uint32_t first = (uint32_t)__builtin_ctzll(zeros);
  zeros &= zeros - 1u;
  if (zeros == 0u)
    return false;
  *previous = first;
  *current = (uint32_t)__builtin_ctzll(zeros);
  return true;
}

/* Callers select two real BCF36 separators (k + 1 < 36), so a one-word
 * deposit need not dispatch among the generic helper's cross-word cases. */
static inline void bcf_meta64_find_adjacent_zeros(uint64_t metadata, uint32_t k,
                                                  uint32_t *first,
                                                  uint32_t *second) {
  uint64_t zeros = ~metadata;
#if defined(BCF_BMI2_DISPATCH)
  if (BCF_HAVE_BMI2_RUNTIME()) {
    uint64_t positions = bcf_pdep_find_zero_pair64(zeros, k);
    *first = (uint32_t)positions;
    *second = (uint32_t)(positions >> 32u);
    return;
  }
#endif
  /* An AArch64 screen found no reproducible public-lookup gain from deriving
   * the successor after the first selection.  Keep two clear selections. */
  *first = bcf_select_set_portable(zeros, k);
#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_MUTATE_ADJACENT)
  *second = bcf_select_set_portable(zeros, k + 2u);
#else
  *second = bcf_select_set_portable(zeros, k + 1u);
#endif
}

/* Consume BCF36's scalar snapshot directly instead of re-entering generic
 * bucket views. Together with fixed-width promotion selection, paired AMD
 * 9600X PMU trials saved about 5% of dense-delete cycles and 8--9% of
 * instructions, with about 2% fewer cycles over complete deletion. Keep
 * local scalar outputs: an equivalent pointer-output inline helper changed
 * GCC's LTO allocation and regressed AVX-512 churn 4--6%. This private macro
 * preserves the measured code shape and shares it with the proof adapter. */
_Static_assert(BCF36_META_BITS == 64u,
               "BCF36 front selection requires one metadata word");
#if defined(__CBMC__) && defined(BCF_CBMC_SELECT64_MUTATE_RANGE)
#define BCF36_RANGE_MUTATION_OFFSET + 1u
#else
#define BCF36_RANGE_MUTATION_OFFSET
#endif
static inline void bcf36_delete_pair(uint64_t metadata, uint32_t rank,
                                    uint32_t *previous,
                                    uint32_t *current) {
#if defined(__aarch64__) && (!defined(__CBMC__) || \
                            defined(BCF_CBMC_ARM_METADATA_BINDING))
  if (bcf_residual_pair64(~metadata, rank, previous, current))
    return;
#endif
  bcf_meta64_find_adjacent_zeros(metadata, rank, previous, current);
}

#define BCF36_FRONT_RANGE64(metadata_, m_, start_, count_)                   \
  do {                                                                     \
    if ((m_) == 0u) {                                                      \
      (start_) = 0u;                                                       \
      (count_) = bcf_meta64_find_zero((metadata_), 0u);                     \
    } else {                                                               \
      uint32_t previous, current;                                          \
      bcf36_delete_pair((metadata_), (m_) - 1u, &previous, &current);         \
      (start_) = previous - ((m_) - 1u);                                   \
      (count_) = current - (m_) - (start_) BCF36_RANGE_MUTATION_OFFSET;      \
    }                                                                      \
  } while (0)

/* In a nonempty unary image, the highest occupied bit has count - 1
 * occupied predecessors. Its mini-bucket is therefore highest - count + 1,
 * and the next bit is that final run's separator. Full-front insertion can
 * reuse these facts instead of selecting its terminal separator again. */
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL64_MUTATE_ZERO)
#define BCF36_TERMINAL_MUTATION_OFFSET + 1u
#else
#define BCF36_TERMINAL_MUTATION_OFFSET
#endif
#define BCF36_FRONT_TERMINAL64(metadata_, count_, m_, start_, length_, zero_) \
  do {                                                                     \
    const uint32_t terminal_highest =                                       \
        63u - (uint32_t)__builtin_clzll((metadata_));                       \
    (m_) = terminal_highest - ((count_) - 1u);                             \
    (start_) = (m_) == 0u ? 0u                                             \
        : bcf_meta64_find_zero((metadata_), (m_) - 1u) - ((m_) - 1u);     \
    (length_) = (count_) - (start_);                                        \
    (zero_) = terminal_highest + 1u BCF36_TERMINAL_MUTATION_OFFSET;          \
  } while (0)

static inline uint32_t bcf_meta_view_find_zero(const bcf_meta_view_t *view,
                                               uint32_t k) {
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL104_CONSUMER)
#if defined(BCF_CBMC_SELECT64_CONSUMER) || \
    defined(BCF_CBMC_SELECT64_INDUCTION) || \
    defined(BCF_CBMC_TWO_WORD_MUTATE_HIGH_RANK)
#error "Terminal summary cannot replace the concrete selector binding proof"
#endif
  /* Only later terminal callers use this summary. The earlier binding proof
   * executes this helper and substitutes only the proved scalar selector.
   * The callback asserts actual word/width/ordinal binding and uses the
   * earlier predecessor contract; it never supplies terminal outputs. */
  extern uint32_t bcf_cbmc_zero104_contract(uint64_t, uint64_t, uint32_t,
                                            uint32_t);
  return bcf_cbmc_zero104_contract(view->lo, view->hi, view->bits, k);
#else
  uint64_t inv_lo = ~view->lo & bcf_low_mask64(view->bits);
  uint64_t inv_hi = ~view->hi &
                    bcf_low_mask64(view->bits > 64 ? view->bits - 64u : 0u);
#if defined(BCF_BMI2_DISPATCH)
  if (BCF_HAVE_BMI2_RUNTIME()) {
    uint32_t pos = view->bits <= 64
                       ? bcf_pdep_find_zero64(inv_lo, k)
                       : bcf_pdep_find_zero128(inv_lo, inv_hi, k);
    return pos == UINT32_MAX ? view->bits : pos;
  }
#endif
  uint32_t lo_zeros = (uint32_t)__builtin_popcountll(inv_lo);
  uint32_t pos = k < lo_zeros
                     ? bcf_select_set_portable(inv_lo, k)
                     : bcf_select_set_portable(inv_hi, k - lo_zeros
#if defined(__CBMC__) && defined(BCF_CBMC_TWO_WORD_MUTATE_HIGH_RANK)
                                              + 1u
#endif
                                              );
  if (pos == UINT32_MAX)
    return view->bits;
  return k < lo_zeros ? pos : 64u + pos;
#endif
}

static inline void
bcf_meta_view_find_adjacent_zeros(const bcf_meta_view_t *view, uint32_t k,
                                  uint32_t *first, uint32_t *second) {
#if defined(BCF_BMI2_DISPATCH)
  if (BCF_HAVE_BMI2_RUNTIME()) {
    uint64_t inv_lo = ~view->lo & bcf_low_mask64(view->bits);
    uint64_t inv_hi =
        ~view->hi &
        bcf_low_mask64(view->bits > 64u ? view->bits - 64u : 0u);
    uint64_t positions = bcf_pdep_find_zero_pair128(inv_lo, inv_hi, k);
    *first = (uint32_t)positions;
    *second = (uint32_t)(positions >> 32u);
    return;
  }
#endif
  *first = bcf_meta_view_find_zero(view, k);
  *second = bcf_meta_view_find_zero(view, k + 1u);
}

static inline uint32_t bcf_bucket_view_start(const bcf_bucket_view_t *view,
                                             uint32_t mini_bucket,
                                             uint32_t mini_buckets) {
  if (mini_bucket == 0)
    return 0;
  if (mini_bucket >= mini_buckets)
    return view->count;
  uint32_t separator =
      bcf_meta_view_find_zero(&view->metadata, mini_bucket - 1u);
  return separator - (mini_bucket - 1u);
}

/* Shared by the actual full-front kernel and its later proof consumer. */
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL104_MUTATE_ZERO)
#define BCF53_TERMINAL_MUTATION_OFFSET + 1u
#else
#define BCF53_TERMINAL_MUTATION_OFFSET
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL104_MUTATE_MINI)
#define BCF53_TERMINAL_MINI_MUTATION_OFFSET + 1u
#else
#define BCF53_TERMINAL_MINI_MUTATION_OFFSET
#endif
#define BCF53_FRONT_TERMINAL104(view_, count_, m_, start_, zero_)             \
  do {                                                                      \
    const uint32_t terminal_highest = (view_)->metadata.hi != 0u             \
        ? 127u - (uint32_t)__builtin_clzll((view_)->metadata.hi)             \
        : 63u - (uint32_t)__builtin_clzll((view_)->metadata.lo);             \
    (m_) = terminal_highest - ((count_) - 1u)                               \
        BCF53_TERMINAL_MINI_MUTATION_OFFSET;                                \
    (start_) = bcf_bucket_view_start((view_), (m_), BCF53_M);                \
    (zero_) = terminal_highest + 1u BCF53_TERMINAL_MUTATION_OFFSET;          \
  } while (0)

static inline void bcf_bucket_view_range(const bcf_bucket_view_t *view,
                                         uint32_t mini_bucket,
                                         uint32_t mini_buckets,
                                         uint32_t *start, uint32_t *count) {
  if (mini_bucket >= mini_buckets) {
    *start = view->count;
    *count = 0;
    return;
  }
#if defined(BCF_BMI2_DISPATCH)
  if (mini_bucket != 0u && mini_bucket + 1u < mini_buckets &&
      BCF_HAVE_BMI2_RUNTIME()) {
    uint32_t previous, current;
    bcf_meta_view_find_adjacent_zeros(&view->metadata, mini_bucket - 1u,
                                      &previous, &current);
    *start = previous - (mini_bucket - 1u);
    *count = (current - mini_bucket) - *start;
    return;
  }
#endif
  *start = bcf_bucket_view_start(view, mini_bucket, mini_buckets);
  uint32_t end = mini_bucket + 1u < mini_buckets
                     ? bcf_bucket_view_start(view, mini_bucket + 1u,
                                             mini_buckets)
                     : view->count;
  *count = end - *start;
}

/* Twenty fresh paired Cortex-A720 PMU trials at 8K fronts, 85% load and
 * 99/1 queries saved 22-30% BCF53 and 21-34% BCF52T level-zero static-point
 * lookup cycles across NEON/scalar builds. Batch 8-64 and present controls
 * also improved; expanded fronts are qualified separately below.
 * Same-word pairs need one rank walk; a crossing pair consumes the first
 * high-word zero. The existing logical snapshot supplies the exact width,
 * including BCF52T's exclusion of its atomic lock bit. Selected AArch64
 * front queries and BCF52T deletion reuse it; BMI2 selectors remain separate.
 * Independent bit oracles include malformed images and the held lock bit;
 * the new 103/104-bit CBMC bindings remain queued for the proof campaign.
 * Keep this inline as expanded/deletion callers are added: an outlined
 * control introduced metadata-view spills and regressed level-zero lookup
 * cycles by about 25-40%. A later paired ARM screen of x86-inspired word
 * selection rejected ternary and explicit-mask spellings: the mask reduced
 * branch misses by 12-13% but raised lookup cycles by 4-11%. Keep the explicit
 * word branch, which permits speculative rank work. */
#if defined(__aarch64__) || defined(DRAUGR_BCF_TESTING)
static inline __attribute__((always_inline)) void
bcf_front_range_two_word_residual(
    const bcf_bucket_view_t *view, uint32_t m, uint32_t minis,
    uint32_t *start, uint32_t *count) {
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_METADATA_IMPORT_RANGE)
#if !defined(BCF_CBMC_ARM_METADATA_ENTRY)
#error "Only a later production-entry proof may import the range contract"
#endif
  extern void bcf_cbmc_arm_metadata_range(uint64_t, uint64_t, uint32_t,
      uint32_t, uint32_t, uint32_t *, uint32_t *);
  bcf_cbmc_arm_metadata_range(view->metadata.lo, view->metadata.hi,
      view->metadata.bits, m, minis, start, count);
  return;
#endif
  if (m == 0u || m >= minis - 1u) {
    bcf_bucket_view_range(view, m, minis, start, count);
    return;
  }
  const uint64_t low = ~view->metadata.lo;
  const uint64_t high = ~view->metadata.hi &
      bcf_low_mask64(view->metadata.bits - 64u);
  const uint32_t low_count = (uint32_t)__builtin_popcountll(low);
  uint32_t rank = m - 1u;
  uint64_t zeros;
  uint32_t offset;
  if (rank < low_count) {
    zeros = low;
    offset = 0u;
  } else {
    zeros = high;
    offset = 64u;
    rank -= low_count;
  }
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_METADATA_BINDING)
  extern uint64_t bcf_cbmc_arm_rank_suffix(uint64_t, uint32_t);
  zeros = bcf_cbmc_arm_rank_suffix(zeros, rank);
#else
  while (rank != 0u) {
    zeros &= zeros - 1u;
    --rank;
  }
#endif
  if (zeros == 0u) {
    /* Neither separator exists. Do not fall back through BMI2's paired
     * selector, whose contract requires both ordinals to be present. */
    *start = view->metadata.bits - (m - 1u);
    *count = (view->metadata.bits - m) - *start;
    return;
  }
  const uint32_t previous = offset + (uint32_t)__builtin_ctzll(zeros);
  zeros &= zeros - 1u;
  if (zeros == 0u && offset == 0u) {
    zeros = high;
    offset = 64u;
  }
  if (zeros == 0u) {
    /* The predecessor exists, but the ending separator is the width
     * sentinel. Keep malformed-image behavior independent of host ISA. */
    *start = previous - (m - 1u);
    *count = (view->metadata.bits - m) - *start;
    return;
  }
  const uint32_t current = offset + (uint32_t)__builtin_ctzll(zeros);
  *start = previous - (m - 1u);
  *count = current - previous - 1u;
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_METADATA_MUTATE_OFFSET)
  ++*start;
#endif
}

#ifdef DRAUGR_BCF_TESTING
bool bcf_test_two_word_lookup_range(const uint8_t metadata[13], uint32_t bits,
                                   uint32_t m, uint32_t *start,
                                   uint32_t *count) {
  if (metadata == NULL || start == NULL || count == NULL ||
      (bits != BCF52T_META_BITS && bits != BCF53_META_BITS))
    return false;
  const bcf_bucket_view_t view = bcf_bucket_view_load(metadata, bits);
  const uint32_t minis = bits == BCF52T_META_BITS ? BCF52T_M : BCF53_M;
  bcf_front_range_two_word_residual(&view, m, minis, start, count);
  return true;
}
#endif
#endif

static inline void bcf36_back_range_residual(
    const bcf_bucket_view_t *view, uint32_t m, uint32_t minis,
    uint32_t *start, uint32_t *count) {
#if defined(__aarch64__) && (!defined(__CBMC__) || \
                            defined(BCF_CBMC_ARM_METADATA_BINDING))
  if (view->metadata.bits == 58u && m != 0u && m < minis - 1u) {
    uint32_t previous, current;
    const uint64_t zeros = ~view->metadata.lo & bcf_low_mask64(58u);
    if (bcf_residual_pair64(zeros, m - 1u, &previous, &current)) {
      *start = previous - (m - 1u);
      *count = current - previous - 1u;
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_METADATA_MUTATE_OFFSET)
      ++*start;
#endif
      return;
    }
  }
#endif
  bcf_bucket_view_range(view, m, minis, start, count);
}

/* One-off Cortex-A720 evaluation found that keeping the residual zero
 * word after one rank walk saved 20-22% of dense 8K-front BCF36 99/1 lookup
 * cycles across scalar, NEON and automatic SVE builds; batch 8-64 saved
 * 17-22%. These paired measurements include the latest packed-record reader
 * changes. This avoids the second rank walk rather than deriving a successor
 * mask from the first bit position (the earlier rejected alternative).
 * AArch64 BCF36 front lookup uses this helper; expanded fronts are qualified
 * separately below. Bucket contents, matching, frontier decisions and probe
 * order are unchanged. Edge minis
 * and missing separators retain the reference decoder's behavior.
 * Native tests check exact endpoints against that decoder; the residual
 * CBMC composition is documented in tests/bcf_fixed_metadata_proofs.md. */
#if defined(__CBMC__) && defined(BCF_CBMC_RESIDUAL_CONSUMER) && \
    defined(BCF_CBMC_RESIDUAL_INDUCTION)
#error "The concrete residual loop proof must not use its consumer summary"
#endif
static inline __attribute__((unused)) void
bcf36_front_range_residual(const bcf_bucket_view_t *view,
                           uint32_t mini_bucket, uint32_t *start,
                           uint32_t *count) {
  if (mini_bucket == 0u || mini_bucket >= BCF36_M - 1u) {
    bcf_bucket_view_range(view, mini_bucket, BCF36_M, start, count);
    return;
  }
  uint64_t zeros = ~view->metadata.lo;
  uint32_t rank = mini_bucket - 1u;
#if defined(__CBMC__) && defined(BCF_CBMC_RESIDUAL_CONSUMER)
  /* Strict earlier dependencies: residual entry/step prove the actual loop
   * invariant and decrease; first/successor identify its two lowest bits.
   * The later caller replaces only this loop, checks its input binding, and
   * executes the production tail below. It never assumes the range output. */
  extern uint64_t bcf_cbmc_residual_loop_contract(uint64_t, uint32_t);
  zeros = bcf_cbmc_residual_loop_contract(zeros, rank);
#else
#if defined(__CBMC__) && defined(BCF_CBMC_RESIDUAL_INDUCTION)
  const uint64_t initial_zeros = zeros;
  const uint32_t initial_rank = rank;
#endif
  while (rank != 0u)
#if defined(__CBMC__) && defined(BCF_CBMC_RESIDUAL_INDUCTION)
    /* Instrument the actual loop: these are checked entry/preservation
     * obligations, not an assumed summary of this helper's outputs. */
    __CPROVER_assigns(zeros, rank)
    __CPROVER_loop_invariant(rank <= initial_rank && zeros != 0u &&
      (uint32_t)__builtin_popcountll(zeros) > rank + 1u &&
      zeros == (initial_zeros & (UINT64_MAX << __builtin_ctzll(zeros))) &&
      (uint32_t)__builtin_popcountll(initial_zeros) ==
        (uint32_t)__builtin_popcountll(zeros) + (initial_rank - rank))
    __CPROVER_decreases(rank)
#endif
  {
    zeros &= zeros - 1u;
    --rank;
  }
#endif
  if (zeros == 0u) {
    bcf_bucket_view_range(view, mini_bucket, BCF36_M, start, count);
    return;
  }
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_RESIDUAL_SKIP)
  /* Expected-failure control for the actual residual-word selector. */
  zeros &= zeros - 1u;
#endif
  const uint32_t previous = (uint32_t)__builtin_ctzll(zeros);
  zeros &= zeros - 1u;
  if (zeros == 0u) {
    bcf_bucket_view_range(view, mini_bucket, BCF36_M, start, count);
    return;
  }
  const uint32_t current = (uint32_t)__builtin_ctzll(zeros);
  *start = previous - (mini_bucket - 1u);
  *count = current - previous - 1u;
}

static inline uint32_t
bcf_bucket_view_insert_position(const bcf_bucket_view_t *view,
                                uint32_t mini_bucket, uint32_t *zero_pos) {
  if (mini_bucket == 0u) {
    *zero_pos = bcf_meta_view_find_zero(&view->metadata, 0u);
    return 0u;
  }
  uint32_t previous_zero;
  bcf_meta_view_find_adjacent_zeros(&view->metadata, mini_bucket - 1u,
                                    &previous_zero, zero_pos);
  return previous_zero - (mini_bucket - 1u);
}

#if defined(__aarch64__) && !defined(__CBMC__)
/* Twenty fresh paired Cortex-A720 PMU trials at 8K fronts retained this
 * level-zero BCF52T run selection together with single-scan full-front
 * matching: partial deletion saved about 9% cycles, complete deletion 5-6%,
 * and churn 3-4% across scalar/NEON builds. The closing separator follows
 * directly from the same run, preserving duplicate order, inactive payload
 * bytes and the existing atomic metadata commit. BCF53's corresponding
 * partial-delete/churn screens saved only about 1-1.5%, so remain unchanged. */
static inline uint32_t bcf_front_delete_position_residual(
    const bcf_bucket_view_t *view, uint32_t m, uint32_t minis,
    uint32_t *zero_pos) {
  if (m != 0u && m < minis - 1u) {
    uint32_t start, length;
    bcf_front_range_two_word_residual(view, m, minis, &start, &length);
    *zero_pos = start + length + m;
    return start;
  }
  return bcf_bucket_view_insert_position(view, m, zero_pos);
}
#endif

static inline bool bcf_bucket_view_max_m(const bcf_bucket_view_t *view,
                                         uint32_t *max_m) {
  if (view->count == 0)
    return false;
  const bcf_meta_view_t *meta = &view->metadata;
  uint32_t highest_pos = meta->hi != 0
                             ? 127u - (uint32_t)__builtin_clzll(meta->hi)
                             : 63u - (uint32_t)__builtin_clzll(meta->lo);
  uint32_t ones_before =
      highest_pos >= 64
          ? (uint32_t)__builtin_popcountll(meta->lo) +
                (uint32_t)__builtin_popcountll(
                    meta->hi & bcf_low_mask64(highest_pos - 64u))
          : (uint32_t)__builtin_popcountll(
                meta->lo & bcf_low_mask64(highest_pos));
  /* Subtract preceding occupied bits from the last occupied unary position
   * to obtain its mini-bucket index. Using view->count - 1 is equivalent,
   * but an AArch64 screen found no reliable gain; keep the rank explicit. */
  *max_m = highest_pos - ones_before;
  return true;
}

static inline uint32_t meta_find_zero(const uint8_t *meta, uint32_t meta_bits,
                                      uint32_t k) {
  assert(k < meta_bits && "meta_find_zero: k must be < meta_bits");
  if (meta_bits <= 128) {
    bcf_meta_view_t view = bcf_meta_view_load(meta, meta_bits);
    return bcf_meta_view_find_zero(&view, k);
  }

  uint8_t snapshot[32] = {0};
  bcf_metadata_snapshot(snapshot, meta, meta_bits);
  uint32_t count = 0;
  for (uint32_t i = 0; i < meta_bits; i++) {
    if (bits_get(snapshot, i, 1, meta_bits) == 0 && count++ == k)
      return i;
  }
  return meta_bits;
}

/* ============================================================================
 * Unified unary-encoded metadata helpers
 *
 * The mini-filter uses a (M+C)-bit unary-encoded size vector where:
 *   s_k = number of elements in mini-bucket k,
 *   zero_k = position of the k-th zero (separator between mini-buckets),
 *   meta[z_k] = 0 is that separator.
 *
 * meta_insert_one: Insert a 1 at position pos-1 (incrementing s_k for
 *   the mini-bucket ending at pos). Bits [pos, meta_bits) shift right.
 * meta_remove_one: Remove the 1 at position pos-1 (decrementing s_k).
 *   Bits [pos, meta_bits) shift left.
 * ============================================================================
 */

/* ============================================================================
 * Scalar reference-quality bit-copy implementations.
 * Serves as the single correct algorithm for:
 *   - BCF_USE_UINT128 && meta_bits > 128
 *   - !BCF_USE_UINT128 (all widths)
 * Zero stale-bit risk: tmp is zero-initialized; every target bit is written.
 * ============================================================================
 */

#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
#if defined(BCF_CBMC_SCALAR_EDIT_CONSUMER)
#error "Scalar edit induction must not substitute its own postcondition"
#endif
#include "../tests/bcf_cbmc_scalar_model.h"
#define BCF_SCALAR_OBS_BIT(bytes, index) \
  (((uint32_t)(bytes)[(index) / 8u] >> ((index) % 8u)) & 1u)
extern uint32_t bcf_cbmc_scalar_observed(void);
extern void bcf_cbmc_scalar_bind(uint8_t *, uint8_t *, uint8_t *, uint32_t,
                                 uint32_t, bool);
extern uint64_t bcf_cbmc_scalar_get(const uint8_t *, uint32_t, uint32_t, uint32_t);
extern void bcf_cbmc_scalar_set(uint8_t *, uint32_t, uint32_t, uint64_t, uint32_t);
#define BCF_SCALAR_GET bcf_cbmc_scalar_get
#define BCF_SCALAR_SET bcf_cbmc_scalar_set
#else
#define BCF_SCALAR_GET bits_get
#define BCF_SCALAR_SET bits_set
#endif

/* meta_insert_one_scalar: Insert a 1 at position pos (shift [pos, meta_bits-2]
 * right by 1 into [pos+1, meta_bits-1]). Bit at meta_bits-1 falls off.
 *
 * Algorithm:
 *   1. tmp = {0}  (zero-init eliminates all stale tail bits)
 *   2. Copy old bits [0, pos-1] unchanged into tmp.
 *   3. Set tmp[pos] = 1.
 *   4. For each old i in [pos, meta_bits-2]: tmp[i+1] = old_bit(i).
 *   5. Bits [meta_bits, 255] in tmp remain 0 (zero-init guarantees this).
 */
static inline void meta_insert_one_scalar(uint8_t *meta, uint32_t meta_bits,
                                          uint32_t pos) {
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_EDIT_CONSUMER)
  /* Strict back-reference: cbmc_bcf_scalar_insert_{induction,minimal} proves
   * this relation; insert_summary_{little,big} checks its representation.
   * The callback asserts live-object, width, position and call-order binding. */
  extern void bcf_cbmc_scalar_edit(uint8_t *, uint32_t, uint32_t, bool);
  bcf_cbmc_scalar_edit(meta, meta_bits, pos, true);
#else
  uint8_t original[32] = {0};
  uint8_t tmp[32] = {0};
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
  const uint32_t observed = bcf_cbmc_scalar_observed();
  bcf_cbmc_scalar_bind(meta, original, tmp, meta_bits, pos, true);
#endif
  bcf_metadata_snapshot(original, meta, meta_bits);

  /* Copy old bits [0, pos-1] unchanged. */
  for (uint32_t i = 0; i < pos; i++)
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
    __CPROVER_assigns(i, __CPROVER_object_whole(tmp))
    __CPROVER_loop_invariant(i <= pos &&
      BCF_SCALAR_OBS_BIT(tmp, observed) ==
        (observed < i ? BCF_SCALAR_OBS_BIT(original, observed) : 0u))
    __CPROVER_decreases(pos - i)
#endif
  {
    uint64_t bit = BCF_SCALAR_GET(original, i, 1, meta_bits);
    BCF_SCALAR_SET(tmp, i, 1, bit, meta_bits);
  }

  /* Set new bit pos = 1. */
  BCF_SCALAR_SET(tmp, pos, 1, 1, meta_bits);

  /* Shift bits [pos, meta_bits-2] right by 1 into [pos+1, meta_bits-1].
   * Old bit at meta_bits-1 falls off (position meta_bits doesn't exist). */
  for (uint32_t i = pos; i < meta_bits - 1; i++)
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
    __CPROVER_assigns(i, __CPROVER_object_whole(tmp))
    __CPROVER_loop_invariant(i >= pos && i <= meta_bits - 1u &&
      BCF_SCALAR_OBS_BIT(tmp, observed) ==
        (observed < pos ? BCF_SCALAR_OBS_BIT(original, observed) :
         observed == pos ? 1u : observed <= i ?
         BCF_SCALAR_OBS_BIT(original, observed - 1u) : 0u))
    __CPROVER_decreases(meta_bits - 1u - i)
#endif
  {
    uint64_t bit = BCF_SCALAR_GET(original, i, 1, meta_bits);
#if !defined(__CBMC__) || !defined(BCF_CBMC_SCALAR_MUTATE_SHIFT)
    BCF_SCALAR_SET(tmp, i + 1, 1, bit, meta_bits);
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
    __CPROVER_assert(BCF_SCALAR_OBS_BIT(tmp, observed) ==
        (observed < pos ? BCF_SCALAR_OBS_BIT(original, observed) :
         observed == pos ? 1u : observed <= i + 1u ?
         BCF_SCALAR_OBS_BIT(original, observed - 1u) : 0u),
        "bcf_scalar_shift_transition");
#endif
  }

  bcf_metadata_commit(meta, tmp, meta_bits);
#endif
}

/* meta_remove_one_scalar: Remove the 1 at position pos-1 (shift [pos,
 * meta_bits-1] left by 1 into [pos-1, meta_bits-2]). Bit at meta_bits-1 falls
 * off.
 *
 * The inclusive source range preserves old bit meta_bits-1 by moving it to
 * meta_bits-2; zero-initialization leaves the new final bit clear.
 *
 * Algorithm:
 *   1. Assert old bit at pos-1 is 1.
 *   2. tmp = {0}  (zero-init guarantees new bit[meta_bits-1] = 0).
 *   3. Copy old bits [0, pos-2] unchanged into tmp.
 *   4. For each old i in [pos, meta_bits-1]: tmp[i-1] = old_bit(i).
 *   5. Position meta_bits-1 in tmp remains 0 (zero-init).
 */
static inline void meta_remove_one_scalar(uint8_t *meta, uint32_t meta_bits,
                                          uint32_t pos) {
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_EDIT_CONSUMER)
  /* Earlier cbmc_bcf_scalar_remove_{induction,minimal} proves this relation;
   * remove_summary_{little,big} checks it. No transfer result is assumed. */
  extern void bcf_cbmc_scalar_edit(uint8_t *, uint32_t, uint32_t, bool);
  bcf_cbmc_scalar_edit(meta, meta_bits, pos, false);
#else
  assert(pos > 0 && pos <= meta_bits && meta_bits <= 256);

  uint8_t original[32] = {0};
  bcf_metadata_snapshot(original, meta, meta_bits);

  /* Ensure the 1 before pos actually exists. */
  uint64_t one_bit = BCF_SCALAR_GET(original, pos - 1, 1, meta_bits);
  assert(one_bit == 1 && "meta_remove_one_scalar: bit at pos-1 must be 1");
  (void)one_bit;

  uint8_t tmp[32] = {0};
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
  const uint32_t observed = bcf_cbmc_scalar_observed();
  bcf_cbmc_scalar_bind(meta, original, tmp, meta_bits, pos, false);
#endif

  /* Copy old bits [0, pos-2] unchanged. */
  for (uint32_t i = 0; i < pos - 1; i++)
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
    __CPROVER_assigns(i, __CPROVER_object_whole(tmp))
    __CPROVER_loop_invariant(i <= pos - 1u &&
      BCF_SCALAR_OBS_BIT(tmp, observed) ==
        (observed < i ? BCF_SCALAR_OBS_BIT(original, observed) : 0u))
    __CPROVER_decreases(pos - 1u - i)
#endif
  {
    uint64_t bit = BCF_SCALAR_GET(original, i, 1, meta_bits);
    BCF_SCALAR_SET(tmp, i, 1, bit, meta_bits);
  }

  /* Shift bits [pos, meta_bits-1] left by 1 into [pos-1, meta_bits-2].
   * Old bit at meta_bits-1 falls off (position meta_bits-1 in tmp stays 0). */
  for (uint32_t i = pos; i < meta_bits
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_MUTATE_REMOVE_TAIL)
       - 1u
#endif
       ; i++)
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
    __CPROVER_assigns(i, __CPROVER_object_whole(tmp))
    __CPROVER_loop_invariant(i >= pos && i <= meta_bits &&
      BCF_SCALAR_OBS_BIT(tmp, observed) ==
        (observed < pos - 1u ? BCF_SCALAR_OBS_BIT(original, observed) :
         observed < i - 1u ? BCF_SCALAR_OBS_BIT(original, observed + 1u) : 0u))
    __CPROVER_decreases(meta_bits - i)
#endif
  {
    uint64_t bit = BCF_SCALAR_GET(original, i, 1, meta_bits);
    BCF_SCALAR_SET(tmp, i - 1, 1, bit, meta_bits);
  }

  bcf_metadata_commit(meta, tmp, meta_bits);
#endif
}
#undef BCF_SCALAR_GET
#undef BCF_SCALAR_SET
#if defined(__CBMC__) && defined(BCF_CBMC_SCALAR_LOOP_PROOF)
#undef BCF_SCALAR_OBS_BIT
#endif

#if defined(__CBMC__) && defined(DRAUGR_BCF_TESTING)
void bcf_test_scalar_edit(uint8_t *meta, uint32_t meta_bits, uint32_t pos,
                           bool insert) {
  if (insert) meta_insert_one_scalar(meta, meta_bits, pos);
  else meta_remove_one_scalar(meta, meta_bits, pos);
}
#endif

static inline uint16_t bcf_load_le16(const uint8_t *data) {
  uint16_t value;
  memcpy(&value, data, sizeof(value));
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                           \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  value = __builtin_bswap16(value);
#elif !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
  value = (uint16_t)data[0] | (uint16_t)((uint16_t)data[1] << 8u);
#endif
  return value;
}

static inline void bcf_store_metadata_le64(uint8_t data[8], uint64_t word) {
  word = bcf_metadata_word_from_le(word);
  memcpy(data, &word, sizeof(word));
}

static inline void bcf_store_le40(uint8_t *data, uint64_t value) {
  data[0] = (uint8_t)value;
  data[1] = (uint8_t)(value >> 8u);
  data[2] = (uint8_t)(value >> 16u);
  data[3] = (uint8_t)(value >> 24u);
  data[4] = (uint8_t)(value >> 32u);
}

static inline void meta_store_high39_locked(uint8_t *meta, uint64_t high) {
  uint32_t low32 = (uint32_t)high;
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                           \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  low32 = __builtin_bswap32(low32);
#elif !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
  meta[8] = (uint8_t)low32;
  meta[9] = (uint8_t)(low32 >> 8u);
  meta[10] = (uint8_t)(low32 >> 16u);
  meta[11] = (uint8_t)(low32 >> 24u);
  low32 = 0u;
#endif
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                               \
    (defined(__BYTE_ORDER__) &&                                                 \
     (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ ||                            \
      __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__))
  memcpy(meta + sizeof(uint64_t), &low32, sizeof(low32));
#endif
  uint8_t final = __atomic_load_n(meta + 12u, __ATOMIC_RELAXED);
  final = (uint8_t)((final & UINT8_C(0x80)) | ((high >> 32u) & UINT8_C(0x7f)));
  __atomic_store_n(meta + 12u, final, __ATOMIC_RELAXED);
}

#if BCF_USE_UINT128
/* Fast 128-bit implementation using __uint128_t. */

/* Generate a mask of n low bits set to 1.
 * Safe for n == 128 (avoids UB from shifting __uint128_t by 128). */
static inline __uint128_t mask128(uint32_t n) {
  return n >= 128 ? ~((__uint128_t)0) : (((__uint128_t)1 << n) - 1);
}

static inline __uint128_t bcf_load_le128_partial(const uint8_t *data,
                                                 uint32_t bytes) {
  assert(bytes <= sizeof(__uint128_t));
  if (bytes > sizeof(__uint128_t))
    return 0u;
  __uint128_t value = 0u;
  for (uint32_t i = 0u; i < bytes; ++i)
    value |= (__uint128_t)data[i] << (i * 8u);
  return value;
}

static inline void bcf_store_le128_partial(uint8_t *data, uint32_t bytes,
                                           __uint128_t value) {
  assert(bytes <= sizeof(__uint128_t));
  for (uint32_t i = 0u; i < bytes && i < sizeof(__uint128_t); ++i)
    data[i] = (uint8_t)(value >> (i * 8u));
}

/* BCF36 metadata is exactly one word and has no shared padding lock.  Keep
 * this common scalar case out of the wider snapshot/commit machinery. */
static inline void meta_insert_one64(uint8_t *meta, uint32_t pos) {
  assert(pos < 64u);
  uint64_t value = bcf_load_metadata_le64(meta);
  uint64_t lower = bcf_low_mask64(pos);
  value = (value & lower) | (UINT64_C(1) << pos) |
          ((value & ~lower) << 1u);
  bcf_store_metadata_le64(meta, value);
}

static inline void meta_remove_one64(uint8_t *meta, uint32_t pos) {
  assert(pos > 0u && pos <= 64u);
  uint64_t value = bcf_load_metadata_le64(meta);
  assert(((value >> (pos - 1u)) & 1u) != 0u);
  uint64_t lower = bcf_low_mask64(pos - 1u);
  uint64_t upper = pos == 64u ? 0u : (value >> pos) << (pos - 1u);
  value = (value & lower) | upper;
  bcf_store_metadata_le64(meta, value);
}

/* BCF36 backyard metadata occupies 58 low bits of one word.  This profile is
 * single-threaded, so its six padding bits are storage padding rather than a
 * synchronization field. Insertion accepts any position, including a one
 * inside a run; callers must establish the intended mini-bucket. */
static inline void meta_insert_one58(uint8_t *meta, uint32_t pos) {
  assert(pos < BCF36_M + BCF36_BACK_CAPACITY);
  uint64_t value = bcf_load_metadata_le64(meta);
  const uint64_t logical_mask =
      bcf_low_mask64(BCF36_M + BCF36_BACK_CAPACITY);
  const uint64_t padding = value & ~logical_mask;
  value &= logical_mask;
  uint64_t lower = bcf_low_mask64(pos);
  value = (value & lower) | (UINT64_C(1) << pos) |
          ((value & ~lower) << 1u);
  value = padding | (value & logical_mask);
  bcf_store_metadata_le64(meta, value);
}

static inline void meta_remove_one58(uint8_t *meta, uint32_t pos) {
  assert(pos > 0u && pos <= BCF36_M + BCF36_BACK_CAPACITY);
  uint64_t value = bcf_load_metadata_le64(meta);
  const uint64_t logical_mask =
      bcf_low_mask64(BCF36_M + BCF36_BACK_CAPACITY);
  const uint64_t padding = value & ~logical_mask;
  value &= logical_mask;
  assert(((value >> (pos - 1u)) & 1u) != 0u);
  uint64_t lower = bcf_low_mask64(pos - 1u);
  value = (value & lower) | ((value >> pos) << (pos - 1u));
  value |= padding;
  bcf_store_metadata_le64(meta, value);
}

/* BCF53 backyard metadata is an exact 64+24-bit field. Insertion accepts
 * any position, including a one inside a run, with the same caller contract. */
static inline uint32_t meta_load_high24(const uint8_t *meta) {
  return (uint32_t)meta[8] | ((uint32_t)meta[9] << 8u) |
         ((uint32_t)meta[10] << 16u);
}

static inline void meta_store_high24(uint8_t *meta, uint32_t high) {
  meta[8] = (uint8_t)high;
  meta[9] = (uint8_t)(high >> 8u);
  meta[10] = (uint8_t)(high >> 16u);
}

static inline void meta_insert_one88(uint8_t *meta, uint32_t pos) {
  assert(pos < BCF53_M + BCF53_BACK_CAPACITY);
  uint64_t low = bcf_load_metadata_le64(meta);
  uint32_t high = meta_load_high24(meta);
  if (pos < 64u) {
    uint64_t lower = bcf_low_mask64(pos);
    high = ((high << 1u) | (uint32_t)(low >> 63u)) & UINT32_C(0x00ffffff);
    low = (low & lower) | (UINT64_C(1) << pos) |
          ((low & ~lower) << 1u);
  } else {
    uint32_t high_pos = pos - 64u;
    uint32_t lower = (uint32_t)bcf_low_mask64(high_pos);
    high = (high & lower) | (UINT32_C(1) << high_pos) |
           ((high & ~lower) << 1u);
    high &= UINT32_C(0x00ffffff);
  }
  bcf_store_metadata_le64(meta, low);
  meta_store_high24(meta, high);
}

static inline void meta_remove_one88(uint8_t *meta, uint32_t pos) {
  assert(pos > 0u && pos <= BCF53_M + BCF53_BACK_CAPACITY);
  uint64_t low = bcf_load_metadata_le64(meta);
  uint32_t high = meta_load_high24(meta);
  if (pos <= 64u) {
    assert(((low >> (pos - 1u)) & 1u) != 0u);
    uint64_t lower = bcf_low_mask64(pos - 1u);
    uint64_t upper = pos == 64u ? 0u : (low >> pos) << (pos - 1u);
    low = (low & lower) | upper | ((uint64_t)(high & 1u) << 63u);
    high >>= 1u;
  } else {
    uint32_t high_pos = pos - 64u;
    assert(((high >> (high_pos - 1u)) & 1u) != 0u);
    uint32_t lower = (uint32_t)bcf_low_mask64(high_pos - 1u);
    uint32_t upper = high_pos == 24u ? 0u
                                     : (high >> high_pos) << (high_pos - 1u);
    high = (high & lower) | upper;
  }
  bcf_store_metadata_le64(meta, low);
  meta_store_high24(meta, high);
}

static inline uint64_t bcf_load_le40(const uint8_t *data) {
  return (uint64_t)data[0] | ((uint64_t)data[1] << 8u) |
         ((uint64_t)data[2] << 16u) | ((uint64_t)data[3] << 24u) |
         ((uint64_t)data[4] << 32u);
}

/* BCF53 metadata is exactly 104 logical bits and has no shared lock bit. */
static inline void meta_insert_one104(uint8_t *meta, uint32_t pos) {
  assert(pos < BCF53_META_BITS);
  uint64_t lo = bcf_load_metadata_le64(meta), hi;
  hi = bcf_load_le40(meta + sizeof(lo));
  if (pos < 64u) {
    uint64_t lower = bcf_low_mask64(pos);
    hi = ((hi << 1u) | (lo >> 63u)) & bcf_low_mask64(40u);
    lo = (lo & lower) | (UINT64_C(1) << pos) | ((lo & ~lower) << 1u);
  } else {
    uint32_t high_pos = pos - 64u;
    uint64_t lower = bcf_low_mask64(high_pos);
    hi = (hi & lower) | (UINT64_C(1) << high_pos) |
         ((hi & ~lower) << 1u);
    hi &= bcf_low_mask64(40u);
  }
  bcf_store_metadata_le64(meta, lo);
  bcf_store_le40(meta + sizeof(lo), hi);
}

#ifdef DRAUGR_BCF_TESTING
void bcf_test_metadata_insert_fixed(uint8_t metadata[16], uint32_t bits,
                                    uint32_t position) {
  if (bits == 58u)
    meta_insert_one58(metadata, position);
  else if (bits == 64u)
    meta_insert_one64(metadata, position);
  else if (bits == 88u)
    meta_insert_one88(metadata, position);
  else {
    assert(bits == 104u);
    meta_insert_one104(metadata, position);
  }
}
#endif

static inline void meta_remove_one104(uint8_t *meta, uint32_t pos) {
  assert(pos > 0u && pos <= BCF53_META_BITS);
  uint64_t lo = bcf_load_metadata_le64(meta), hi;
  hi = bcf_load_le40(meta + sizeof(lo));
  if (pos <= 64u) {
    assert(((lo >> (pos - 1u)) & 1u) != 0u);
    uint64_t lower = bcf_low_mask64(pos - 1u);
    uint64_t upper = pos == 64u ? 0u : (lo >> pos) << (pos - 1u);
    lo = (lo & lower) | upper | ((hi & UINT64_C(1)) << 63u);
    hi >>= 1u;
  } else {
    uint32_t high_pos = pos - 64u;
    assert(((hi >> (high_pos - 1u)) & 1u) != 0u);
    uint64_t lower = bcf_low_mask64(high_pos - 1u);
    uint64_t upper =
        high_pos == 40u ? 0u : (hi >> high_pos) << (high_pos - 1u);
    hi = (hi & lower) | upper;
  }
  bcf_store_metadata_le64(meta, lo);
  bcf_store_le40(meta + sizeof(lo), hi);
}

/* A full-front promotion transfers one unary count from an earlier group to
 * a later group. Composing remove-then-insert rotates the intervening bit
 * range left once. BCF36 performs that exact transform with one word
 * load/store; paired PMU runs retired 0.2% fewer total instructions and 0.7%
 * fewer branches. remove_pos and insert_pos are separator positions in the
 * original image. */
static inline void meta_transfer_one64(uint8_t *meta, uint32_t remove_pos,
                                       uint32_t insert_pos) {
  assert(remove_pos > 0u && remove_pos < insert_pos && insert_pos < 64u);
  const uint32_t first = remove_pos - 1u;
  const uint32_t last = insert_pos - 1u;
  uint64_t value = bcf_load_metadata_le64(meta);
  assert(((value >> first) & UINT64_C(1)) != 0u);
  assert(((value >> insert_pos) & UINT64_C(1)) == 0u);
  const uint64_t range =
      bcf_low_mask64(insert_pos) & ~bcf_low_mask64(first);
  value = (value & ~range) | ((value >> 1u) & range) |
          (UINT64_C(1) << last);
  bcf_store_metadata_le64(meta, value);
}

static inline void meta_transfer_one104_selected(uint8_t *meta,
                                                  uint32_t remove_pos,
                                                  uint32_t insert_pos) {
  assert(remove_pos > 0u && remove_pos < insert_pos &&
         insert_pos < BCF53_META_BITS);
  /* The analogous 104-bit one-store rotation added instructions without
   * reducing cycles. Keep the two specialized word operations for this
   * split-width representation. */
  meta_remove_one104(meta, remove_pos);
  meta_insert_one104(meta, insert_pos - 1u);
}

/* BCF52T's 103 logical metadata bits share their final byte with the paper's
 * in-line lock.  Specialize the logical shift while retaining the atomic
 * snapshot/commit of that shared byte. */
static inline void meta_insert_one103(uint8_t *meta, uint32_t pos) {
  assert(pos < BCF52T_META_BITS);
  uint8_t snapshot[16] = {0};
  bcf_metadata_snapshot(snapshot, meta, BCF52T_META_BITS);
  __uint128_t value = bcf_load_le128_partial(
      snapshot, (BCF52T_META_BITS + 7u) / 8u);
  value &= mask128(BCF52T_META_BITS);
  __uint128_t lower = mask128(pos);
  value = (value & lower) | ((__uint128_t)1u << pos) |
          ((value & ~lower) << 1u);
  value &= mask128(BCF52T_META_BITS);
  bcf_store_le128_partial(snapshot, (BCF52T_META_BITS + 7u) / 8u, value);
  bcf_metadata_commit(meta, snapshot, BCF52T_META_BITS);
}

static inline void meta_remove_one103(uint8_t *meta, uint32_t pos) {
  assert(pos > 0u && pos <= BCF52T_META_BITS);
  uint8_t snapshot[16] = {0};
  bcf_metadata_snapshot(snapshot, meta, BCF52T_META_BITS);
  __uint128_t value = bcf_load_le128_partial(
      snapshot, (BCF52T_META_BITS + 7u) / 8u);
  value &= mask128(BCF52T_META_BITS);
  assert(((value >> (pos - 1u)) & 1u) != 0u);
  __uint128_t lower = mask128(pos - 1u);
  __uint128_t upper =
      pos == BCF52T_META_BITS ? 0u : (value >> pos) << (pos - 1u);
  value = (value & lower) | upper;
  bcf_store_le128_partial(snapshot, (BCF52T_META_BITS + 7u) / 8u, value);
  bcf_metadata_commit(meta, snapshot, BCF52T_META_BITS);
}

/* Fixed BCF52T mutations call these only while holding the bucket's padding
 * lock.  Split the logical metadata into native 64- and 39-bit words, and
 * retain the lock bit through one atomic final-byte store.  The generic 103-
 * bit helpers above remain available where lock ownership is not established. */
static inline uint64_t meta_load_high39_locked(const uint8_t *meta) {
  uint32_t low32;
  memcpy(&low32, meta + sizeof(uint64_t), sizeof(low32));
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                           \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  low32 = __builtin_bswap32(low32);
#elif !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
  low32 = (uint32_t)meta[8] | ((uint32_t)meta[9] << 8u) |
          ((uint32_t)meta[10] << 16u) | ((uint32_t)meta[11] << 24u);
#endif
  uint64_t final = __atomic_load_n(meta + 12u, __ATOMIC_RELAXED) & UINT8_C(0x7f);
  return (uint64_t)low32 | (final << 32u);
}

static inline void meta_insert_one103_locked(uint8_t *meta, uint32_t pos) {
  assert(pos < BCF52T_META_BITS);
  uint64_t low = bcf_load_metadata_le64(meta);
  uint64_t high = meta_load_high39_locked(meta);
  if (pos < 64u) {
    high = ((high << 1u) |
#if defined(__CBMC__) && defined(BCF_CBMC_T_INSERT_MUTATE_CARRY)
            UINT64_C(0)
#else
            (low >> 63u)
#endif
            ) & bcf_low_mask64(39u);
#if defined(__CBMC__) && defined(BCF_CBMC_T_INSERT_DEPOSIT_MODEL)
    /* Strict back-reference: cbmc_bcf_fixed_insert_word proves this C edit.
     * Model only the ISA splice; native word/full-image tests bind PDEP.
     * The carry, atomic-byte frame and enclosing writer are asserted here,
     * not assumed. This is composition, not verification of the instruction. */
    low = bcf_test_fixed_insert_metadata_bit64(low, pos);
#elif defined(__BMI2__) && defined(BCF_BMI2_DISPATCH)
    /* Native-BMI2 builds saved about 1% T fill and 0.5% dense-insert cycles
     * in twenty paired AMD 9600X trials. Keep the carry and atomic byte;
     * a dispatched leaf added work, and a deposit in the 39-bit upper word
     * had mixed dense results. Other compilation baselines keep the C edit. */
    const uint64_t inserted = UINT64_C(1) << pos;
    low = _pdep_u64(low, ~inserted) | inserted;
#else
    uint64_t lower = bcf_low_mask64(pos);
    low = (low & lower) | (UINT64_C(1) << pos) |
          ((low & ~lower) << 1u);
#endif
  } else {
    uint32_t high_pos = pos - 64u;
    uint64_t lower = bcf_low_mask64(high_pos);
    high = (high & lower) | (UINT64_C(1) << high_pos) |
           ((high & ~lower) << 1u);
    high &= bcf_low_mask64(39u);
  }
  bcf_store_metadata_le64(meta, low);
  meta_store_high39_locked(meta, high);
}

static inline void meta_remove_one103_locked(uint8_t *meta, uint32_t pos) {
  assert(pos > 0u && pos <= BCF52T_META_BITS);
  uint64_t low = bcf_load_metadata_le64(meta);
  uint64_t high = meta_load_high39_locked(meta);
  if (pos <= 64u) {
    assert(((low >> (pos - 1u)) & 1u) != 0u);
    uint64_t lower = bcf_low_mask64(pos - 1u);
    uint64_t upper = pos == 64u ? 0u : (low >> pos) << (pos - 1u);
    low = (low & lower) | upper | ((high & UINT64_C(1)) << 63u);
    high >>= 1u;
  } else {
    uint32_t high_pos = pos - 64u;
    assert(((high >> (high_pos - 1u)) & 1u) != 0u);
    uint64_t lower = bcf_low_mask64(high_pos - 1u);
    uint64_t upper =
        high_pos == 39u ? 0u : (high >> high_pos) << (high_pos - 1u);
    high = (high & lower) | upper;
  }
  bcf_store_metadata_le64(meta, low);
  meta_store_high39_locked(meta, high);
}

/* Fast path for meta_bits <= 128: use __uint128_t */
/* Fallback path for meta_bits > 128: use shared scalar reference path */
static inline void meta_insert_one(uint8_t *meta, uint32_t meta_bits,
                                   uint32_t pos) {
  assert(pos < meta_bits && meta_bits <= 256);

  if (meta_bits <= 128) {
    uint8_t snapshot[16] = {0};
    bcf_metadata_snapshot(snapshot, meta, meta_bits);
    __uint128_t val =
        bcf_load_le128_partial(snapshot, (meta_bits + 7u) / 8u);

    /* Compact of bits [pos, meta_bits-1]: each bit i maps to compact bit
     * (i-pos). */
    uint32_t n = meta_bits - pos;
    __uint128_t compact = (val >> pos) & mask128(n);

    /* After insert: bit[pos] = 1, bit[pos+k] = old bit[pos+k-1] for k = 1..n.
     * compact_after = 1 | (compact << 1) masked to n bits.
     * compact bit n-1 (old bit meta_bits-1) falls off via the mask. */
    __uint128_t compact_after = 1 | ((compact << 1) & mask128(n));

    /* Clear bits [pos, meta_bits) and place compact_after. */
    val &= mask128(pos);
    val |= (compact_after << pos);

    bcf_store_le128_partial(snapshot, (meta_bits + 7u) / 8u, val);
    bcf_metadata_commit(meta, snapshot, meta_bits);
  } else {
    /* Fallback for meta_bits > 128: use shared scalar reference path. */
    meta_insert_one_scalar(meta, meta_bits, pos);
  }
}

static inline void meta_remove_one(uint8_t *meta, uint32_t meta_bits,
                                   uint32_t pos) {
  assert(pos > 0 && pos <= meta_bits && meta_bits <= 256);

  /* Ensure the 1 before pos actually exists. */
  uint8_t before[32] = {0};
  bcf_metadata_snapshot(before, meta, meta_bits);
  uint64_t one_bit = bits_get(before, pos - 1, 1, meta_bits);
  assert(one_bit == 1 && "meta_remove_one: bit at pos-1 must be 1");
  (void)one_bit;

  if (meta_bits <= 128) {
    __uint128_t val =
        bcf_load_le128_partial(before, (meta_bits + 7u) / 8u);

    /* Compact of bits [pos, meta_bits-1]. */
    uint32_t n = meta_bits - pos;
    __uint128_t compact = (val >> pos) & mask128(n);

    /* After remove: bits [pos-1, meta_bits-2] = old bits [pos, meta_bits-1].
     * Bit [meta_bits-1] = 0 (cleared by the AND mask). */
    val &= mask128(pos - 1);
    val |= (compact << (pos - 1));

    uint8_t encoded[16] = {0};
    bcf_store_le128_partial(encoded, (meta_bits + 7u) / 8u, val);
    bcf_metadata_commit(meta, encoded, meta_bits);
  } else {
    /* Fallback for meta_bits > 128: use shared scalar reference path. */
    meta_remove_one_scalar(meta, meta_bits, pos);
  }
}
#endif /* BCF_USE_UINT128 */

/* Fallback scalar implementations when __uint128_t is not available. */
#if !BCF_USE_UINT128
/* Dispatch to the shared scalar reference path. */
static inline void meta_insert_one(uint8_t *meta, uint32_t meta_bits,
                                   uint32_t pos) {
  meta_insert_one_scalar(meta, meta_bits, pos);
}

static inline void meta_remove_one(uint8_t *meta, uint32_t meta_bits,
                                   uint32_t pos) {
  meta_remove_one_scalar(meta, meta_bits, pos);
}

static inline void meta_insert_one64(uint8_t *meta, uint32_t pos) {
  meta_insert_one_scalar(meta, 64u, pos);
}

static inline void meta_remove_one64(uint8_t *meta, uint32_t pos) {
  meta_remove_one_scalar(meta, 64u, pos);
}

static inline void meta_transfer_one64(uint8_t *meta, uint32_t remove_pos,
                                       uint32_t insert_pos) {
  meta_remove_one_scalar(meta, 64u, remove_pos);
  meta_insert_one_scalar(meta, 64u, insert_pos - 1u);
}

static inline void meta_transfer_one104_selected(uint8_t *meta,
                                                  uint32_t remove_pos,
                                                  uint32_t insert_pos) {
  meta_remove_one_scalar(meta, BCF53_META_BITS, remove_pos);
  meta_insert_one_scalar(meta, BCF53_META_BITS, insert_pos
#if !defined(__CBMC__) || !defined(BCF_CBMC_SCALAR_MUTATE_ADJUST)
                        - 1u
#endif
                        );
}

static inline void meta_insert_one103_locked(uint8_t *meta, uint32_t pos) {
  meta_insert_one_scalar(meta, BCF52T_META_BITS, pos);
}

static inline void meta_remove_one103_locked(uint8_t *meta, uint32_t pos) {
  meta_remove_one_scalar(meta, BCF52T_META_BITS, pos);
}
#endif /* !BCF_USE_UINT128 */

#ifdef DRAUGR_BCF_TESTING
void bcf_test_metadata_insert_threaded(uint8_t metadata[16], uint32_t bits,
                                       uint32_t position) {
  assert(bits == 87u || bits == BCF52T_META_BITS);
  if (bits == BCF52T_META_BITS)
    meta_insert_one103_locked(metadata, position);
  else
    meta_insert_one(metadata, bits, position);
}
#endif

/* Both positions refer to the original image; the caller holds its lock. */
static inline void meta_transfer_one103_locked(uint8_t *meta,
                                               uint32_t remove_pos,
                                               uint32_t insert_pos) {
  assert(remove_pos > 0u && remove_pos < insert_pos &&
         insert_pos < BCF52T_META_BITS);
  meta_remove_one103_locked(meta, remove_pos);
  meta_insert_one103_locked(meta, insert_pos
#if !defined(__CBMC__) || !defined(BCF_CBMC_SCALAR_MUTATE_ADJUST)
                           - 1u
#endif
                           );
}

#if defined(__CBMC__) && defined(DRAUGR_BCF_TESTING)
void bcf_test_metadata_transfer_fixed(uint8_t metadata[16], uint32_t profile,
                                      uint32_t remove_pos, uint32_t insert_pos) {
  if (profile == 52u)
    meta_transfer_one103_locked(metadata, remove_pos, insert_pos);
  else
    meta_transfer_one104_selected(metadata, remove_pos, insert_pos);
}
#endif

static inline void meta_insert_one_mini(uint8_t *meta, uint32_t meta_bits,
                                        uint32_t pos) {
#if BCF_USE_UINT128
  if (meta_bits == 64u) {
    meta_insert_one64(meta, pos);
    return;
  }
  if (meta_bits == BCF53_META_BITS) {
    meta_insert_one104(meta, pos);
    return;
  }
  if (meta_bits == BCF52T_META_BITS) {
    meta_insert_one103(meta, pos);
    return;
  }
#endif
  meta_insert_one(meta, meta_bits, pos);
}

static inline void meta_remove_one_mini(uint8_t *meta, uint32_t meta_bits,
                                        uint32_t pos) {
#if BCF_USE_UINT128
  if (meta_bits == 64u) {
    meta_remove_one64(meta, pos);
    return;
  }
  if (meta_bits == BCF53_META_BITS) {
    meta_remove_one104(meta, pos);
    return;
  }
  if (meta_bits == BCF52T_META_BITS) {
    meta_remove_one103(meta, pos);
    return;
  }
#endif
  meta_remove_one(meta, meta_bits, pos);
}

/* Forward declarations for functions defined later in this file. */
static inline uint32_t front_mini_bucket_count(const uint8_t *bucket,
                                               uint32_t meta_bits, uint32_t k,
                                               uint32_t M,
                                               uint32_t total_count);
static inline uint32_t back_mini_bucket_start(const uint8_t *bucket,
                                              uint32_t meta_bits, uint32_t m,
                                              uint32_t M);
static inline uint32_t back_mini_bucket_count(const uint8_t *bucket,
                                              uint32_t meta_bits, uint32_t k,
                                              uint32_t M, uint32_t total_count);
static bcf_query_result_t query_back_bucket(const bcf_filter_t *bf, uint32_t b,
                                            uint32_t m, uint32_t combined_rem);
/* _with_offset variants for experimental nonzero element-region offsets. */
static bool front_max_pair_with_offset(const uint8_t *bucket,
                                       uint32_t meta_bits, uint32_t M,
                                       uint32_t element_bits,
                                       uint32_t data_bit_offset,
                                       uint32_t bucket_bytes, uint32_t *max_m,
                                       uint32_t *max_r);
/* Forward declarations for assert_meta_remove_valid callers.
 * These are also used by non-test code paths, so they must remain unguarded. */
static inline uint8_t *bucket_meta(uint8_t *bucket, uint32_t meta_bits);
static inline uint32_t bucket_count(const uint8_t *bucket, uint32_t meta_bits,
                                    uint32_t M);
static inline uint32_t front_mini_bucket_start(const uint8_t *bucket,
                                               uint32_t meta_bits, uint32_t m,
                                               uint32_t M);

#ifdef DRAUGR_BCF_TESTING
/* assert_meta_remove_valid: Verify metadata state before removing a bit.
 * Called under DRAUGR_BCF_TESTING to diagnose meta_remove_one assertion
 * failures. Prints operation, tier, bucket index, m, count, mini-bucket info,
 * zero_pos, preceding bit, and all metadata bytes in hex on failure, then
 * aborts. */
static void assert_meta_remove_valid(const char *operation, const char *tier,
                                     uint32_t bucket_index,
                                     const uint8_t *bucket, uint32_t meta_bits,
                                     uint32_t M, uint32_t m,
                                     uint32_t zero_pos) {
  /* Verify m < M */
  if (m >= M) {
    fprintf(stderr, "ASSERT FAIL: meta_remove_valid\n");
    fprintf(stderr, "  operation=%s tier=%s bucket=%u m=%u M=%u ZERO_POS=%u\n",
            operation, tier, bucket_index, m, M, zero_pos);
    abort();
  }

  /* Verify zero_pos > 0 */
  if (zero_pos == 0) {
    fprintf(stderr, "ASSERT FAIL: meta_remove_valid\n");
    fprintf(stderr, "  operation=%s tier=%s bucket=%u m=%u M=%u ZERO_POS=%u\n",
            operation, tier, bucket_index, m, M, zero_pos);
    abort();
  }

  /* Verify zero_pos <= meta_bits */
  if (zero_pos > meta_bits) {
    fprintf(stderr, "ASSERT FAIL: meta_remove_valid\n");
    fprintf(
        stderr,
        "  operation=%s tier=%s bucket=%u m=%u M=%u ZERO_POS=%u META_BITS=%u\n",
        operation, tier, bucket_index, m, M, zero_pos, meta_bits);
    abort();
  }

  /* Verify bit at zero_pos-1 is 1 */
  uint8_t snapshot[32] = {0};
  bcf_metadata_snapshot(snapshot, bucket, meta_bits);
  /* width==1 proves bits_get returns 0 or 1, so this narrowing is exact. */
  uint32_t preceding_bit =
      (uint32_t)bits_get(snapshot, zero_pos - 1u, 1u, meta_bits);
  if (preceding_bit != 1) {
    fprintf(stderr, "ASSERT FAIL: meta_remove_valid\n");
    fprintf(stderr, "  operation=%s tier=%s bucket=%u m=%u M=%u ZERO_POS=%u\n",
            operation, tier, bucket_index, m, M, zero_pos);
    fprintf(stderr, "  bits_get(bucket, %u, 1, %u) = %u (expected 1)\n",
            zero_pos - 1, meta_bits, preceding_bit);
    abort();
  }

  /* Verify mini-bucket m has count > 0 */
  uint32_t count = bucket_count(bucket, meta_bits, M);
  uint32_t m_start = front_mini_bucket_start(bucket, meta_bits, m, M);
  uint32_t m_count =
      front_mini_bucket_count(bucket, meta_bits, m, M, count);
  if (m_count == 0) {
    fprintf(stderr, "ASSERT FAIL: meta_remove_valid\n");
    fprintf(stderr, "  operation=%s tier=%s bucket=%u m=%u M=%u ZERO_POS=%u\n",
            operation, tier, bucket_index, m, M, zero_pos);
    fprintf(stderr, "  bucket_count=%u m_start=%u m_count=%u (must be >0)\n",
            count, m_start, m_count);
    /* Print all metadata bytes in hex */
    uint32_t meta_bytes = (meta_bits + 7) / 8;
    uint8_t *meta = (uint8_t *)bucket_meta((uint8_t *)bucket, meta_bits);
    fprintf(stderr, "  metadata (%u bytes): ", meta_bytes);
    for (uint32_t i = 0; i < meta_bytes && i < 64; i++) {
      fprintf(stderr, "%02x", meta[i]);
    }
    fprintf(stderr, "\n");
    abort();
  }
}

/* ============================================================================
 * Independent scalar specifications for meta_insert_one / meta_remove_one
 * Used by test_meta_insert_remove_differential to verify optimized paths.
 * ============================================================================
 */

/* meta_insert_one_reference: Insert a 1 at position pos using explicit per-bit
 * copies into a zeroed temporary buffer. Matches the scalar fallback path but
 * serves as an independent reference for verification.
 *
 * Correct semantics: bit[pos] becomes 1, old bits [pos, meta_bits-2] shift
 * right by 1 into [pos+1, meta_bits-1], old bit[meta_bits-1] falls off.
 * Bits [0, pos-1] are preserved unchanged. */
static void meta_insert_one_reference(uint8_t *meta, uint32_t meta_bits,
                                      uint32_t pos) {
  assert(pos < meta_bits && meta_bits <= 256);
  uint8_t tmp[32];
  memset(tmp, 0, sizeof(tmp));
  uint32_t tail_bits = meta_bits & 7u;
  uint8_t outside = tail_bits == 0u
                        ? 0u
                        : (uint8_t)(meta[meta_bits >> 3u] &
                                    (uint8_t)~((1u << tail_bits) - 1u));

  /* Preserve bits [0, pos-1] unchanged. */
  for (uint32_t i = 0; i < pos; i++) {
    uint64_t bit = bits_get(meta, i, 1, meta_bits);
    bits_set(tmp, i, 1, bit, meta_bits);
  }

  /* Shift bits [pos, meta_bits-2] right by 1 into [pos+1, meta_bits-1].
   * The bit at meta_bits-1 falls off (becomes 0). */
  for (uint32_t i = pos; i < meta_bits - 1; i++) {
    uint64_t bit = bits_get(meta, i, 1, meta_bits);
    bits_set(tmp, i + 1, 1, bit, meta_bits);
  }
  /* Set bit pos to 1. */
  bits_set(tmp, pos, 1, 1, meta_bits);
  if (tail_bits != 0u)
    tmp[meta_bits >> 3u] |= outside;

  memcpy(meta, tmp, (meta_bits + 7) / 8);
}

/* meta_remove_one_reference: Remove the 1 at position pos-1 using explicit
 * per-bit copies into a zeroed temporary buffer. Matches the scalar fallback
 * path but serves as an independent reference for verification.
 *
 * Correct semantics: bits [0, pos-2] unchanged, bit[pos-1] = old bit[pos],
 * old bits [pos, meta_bits-2] shift left by 1 into [pos-1, meta_bits-3],
 * old bit[meta_bits-1] falls off. */
static void meta_remove_one_reference(uint8_t *meta, uint32_t meta_bits,
                                      uint32_t pos) {
  assert(pos > 0 && pos <= meta_bits && meta_bits <= 256);
  uint64_t one_bit = bits_get(meta, pos - 1, 1, meta_bits);
  assert(one_bit == 1 && "meta_remove_one_reference: bit at pos-1 must be 1");
  (void)one_bit;

  uint8_t tmp[32];
  memset(tmp, 0, sizeof(tmp));
  uint32_t tail_bits = meta_bits & 7u;
  uint8_t outside = tail_bits == 0u
                        ? 0u
                        : (uint8_t)(meta[meta_bits >> 3u] &
                                    (uint8_t)~((1u << tail_bits) - 1u));

  /* Preserve bits [0, pos-2] unchanged. */
  for (uint32_t i = 0; i < pos - 1; i++) {
    uint64_t bit = bits_get(meta, i, 1, meta_bits);
    bits_set(tmp, i, 1, bit, meta_bits);
  }

  /* Shift bits [pos, meta_bits-2] left by 1 into [pos-1, meta_bits-3].
   * The bit at meta_bits-1 falls off (becomes 0). */
  for (uint32_t i = pos; i < meta_bits - 1; i++) {
    uint64_t bit = bits_get(meta, i, 1, meta_bits);
    bits_set(tmp, i - 1, 1, bit, meta_bits);
  }
  if (tail_bits != 0u)
    tmp[meta_bits >> 3u] |= outside;

  memcpy(meta, tmp, (meta_bits + 7) / 8);
}

/* generate_valid_unary_metadata: Given a count vector for M mini-buckets,
 * construct a valid unary-encoded metadata buffer.
 *
 * Unary encoding: for each mini-bucket m with count c_m, we place c_m ones
 * followed by one zero. The total metadata width is sum(c_m) + M bits.
 *
 * Returns false without modifying meta when the requested count vector cannot
 * be represented exactly. This is a differential-test fixture generator, so
 * silently changing the requested state would invalidate the comparison.
 */
static bool generate_valid_unary_metadata(uint8_t *meta, uint32_t meta_bits,
                                          uint32_t M, const uint32_t *counts) {
  if (meta == NULL || counts == NULL || M == 0 || M > 64 || M > meta_bits ||
      meta_bits > 256)
    return false;

  uint32_t total_elements = 0;
  for (uint32_t m = 0; m < M; m++) {
    if (counts[m] > meta_bits - M - total_elements)
      return false;
    total_elements += counts[m];
  }

  /* Build unary encoding: for each mini-bucket, write c_m ones then a zero */
  memset(meta, 0, (meta_bits + 7) / 8);
  uint32_t pos = 0;
  for (uint32_t m = 0; m < M; m++) {
    for (uint32_t j = 0; j < counts[m]; j++) {
      bits_set(meta, pos++, 1, 1, meta_bits);
    }
    bits_set(meta, pos++, 1, 0, meta_bits); /* separator zero */
  }
  return true;
}

#ifdef DRAUGR_BCF_TESTING
/* test_meta_insert_remove_differential: Representative metadata differential
 * test comparing optimized meta_insert_one/meta_remove_one against bit-by-bit
 * reference implementations over selected widths, occupancy patterns, and
 * randomized operation sequences.
 *
 * Also validates the uint128 insert mask computation:
 *   compact_after = 1 | ((compact << 1) & mask128(n - 1))
 * against the reference to determine if the mask should be n or n-1 bits. */
void test_meta_insert_remove_differential(void) {
  printf("\n=== test_meta_insert_remove_differential ===\n");

  /* An invalid fixture must be rejected atomically, not truncated into a
   * different valid state that could make the differential test vacuous. */
  {
    uint8_t unchanged = 0xa5;
    const uint32_t oversized_counts[2] = {7, 0};
    if (generate_valid_unary_metadata(&unchanged, 8, 2, oversized_counts) ||
        unchanged != 0xa5) {
      fprintf(stderr, "invalid metadata fixture was not rejected atomically\n");
      abort();
    }
  }

  /* Metadata widths to test. Includes odd/real-config widths
   * (44 = custom M=16, 53 = odd M, 64 = BCF36, 65 = odd-M custom,
   * 103 = BCF52T, 104 = BCF53) plus the __uint128_t boundary cases 128/129 and
   * the 256 ceiling.                                             */
  uint32_t widths[] = {44, 53, 64, 65, 103, 104, 128, 129, 200, 256};
  const size_t num_widths = sizeof(widths) / sizeof(widths[0]);

  /* Mini-bucket counts for different occupancies */
  /* Generate occupancy cases for various M values */
  uint32_t empty_counts[64] = {0};
  uint32_t one_elem_counts[64] = {1};
  uint32_t half_full_counts[64];
  uint32_t cap_minus_2_counts[64];
  uint32_t cap_minus_1_counts[64];
  uint32_t full_counts[64];

  /* Test each metadata width */
  for (size_t wi = 0; wi < num_widths; wi++) {
    uint32_t meta_bits = widths[wi];
    uint32_t meta_bytes = (meta_bits + 7) / 8;

    /* Determine max M for this width (need at least 1 bit per mini-bucket) */
    uint32_t max_M =
        meta_bits / 2; /* Each mini-bucket needs at least 1 one + 1 zero */
    if (max_M > 64)
      max_M = 64;
    if (max_M < 2)
      max_M = 2;

    /* Test M = 2, 4, 8, 16, min(max_M, 32) */
    uint32_t test_Ms[] = {2, 4, 8, 16, 32, 53, 36};
    size_t num_test_Ms = sizeof(test_Ms) / sizeof(test_Ms[0]);

    for (size_t mi = 0; mi < num_test_Ms; mi++) {
      uint32_t M = test_Ms[mi];
      if (M > max_M)
        continue;

      /* Generate occupancy patterns */
      /* Empty */
      memset(empty_counts, 0, sizeof(empty_counts));

      /* One element in first mini-bucket */
      memset(one_elem_counts, 0, sizeof(one_elem_counts));
      one_elem_counts[0] = 1;

      /* Half full: distribute evenly */
      uint32_t half_total = (meta_bits - M) / 2;
      for (uint32_t m = 0; m < M; m++) {
        half_full_counts[m] = (m < M - 1)
                                  ? half_total / M
                                  : half_total - half_total / M * (M - 1);
      }

      /* Capacity - 2: nearly full */
      uint32_t cap_total = meta_bits - M - 2;
      if (cap_total > 0) {
        for (uint32_t m = 0; m < M; m++) {
          cap_minus_2_counts[m] =
              (m < M - 1) ? cap_total / M : cap_total - cap_total / M * (M - 1);
        }
      } else {
        memset(cap_minus_2_counts, 0, sizeof(cap_minus_2_counts));
      }

      /* Capacity - 1: almost full */
      uint32_t cap1_total = meta_bits - M - 1;
      if (cap1_total > 0) {
        for (uint32_t m = 0; m < M; m++) {
          cap_minus_1_counts[m] = (m < M - 1)
                                      ? cap1_total / M
                                      : cap1_total - cap1_total / M * (M - 1);
        }
      } else {
        memset(cap_minus_1_counts, 0, sizeof(cap_minus_1_counts));
      }

      /* Full: max capacity */
      uint32_t full_total = meta_bits - M;
      for (uint32_t m = 0; m < M; m++) {
        full_counts[m] = (m < M - 1) ? full_total / M
                                     : full_total - full_total / M * (M - 1);
      }

      /* Process each occupancy case */
      uint32_t *case_counts[] = {empty_counts,       one_elem_counts,
                                 half_full_counts,   cap_minus_2_counts,
                                 cap_minus_1_counts, full_counts};
      const char *case_names[] = {"empty",       "one_elem",    "half_full",
                                  "cap_minus_2", "cap_minus_1", "full"};
      const size_t num_cases = 6;

      for (size_t ci = 0; ci < num_cases; ci++) {
        const char *name = case_names[ci];
        uint32_t *counts_ptr = case_counts[ci];

        /* Allocate buffers */
        uint8_t meta_opt[32];
        uint8_t meta_ref[32];
        memset(meta_opt, 0, sizeof(meta_opt));
        memset(meta_ref, 0, sizeof(meta_ref));

        /* Generate base metadata once per case */
        uint8_t meta_base[32];
        if (!generate_valid_unary_metadata(meta_base, meta_bits, M,
                                           counts_ptr)) {
          fprintf(stderr, "valid metadata fixture rejected: width=%u M=%u %s\n",
                  meta_bits, M, name);
          abort();
        }
        /* Treat the first padding bit as an adjacent synchronization bit.
         * Metadata shifts must preserve it, most importantly for BCF52T's
         * 103-bit front metadata and padding-bit lock geometry. */
        uint8_t padding_mask = (meta_bits & 7u) == 0u
                                   ? 0u
                                   : (uint8_t)(1u << (meta_bits & 7u));
        if (padding_mask != 0u)
          meta_base[meta_bits >> 3u] |= padding_mask;

        /* Test insert_one for every valid mini-bucket */
        for (uint32_t m = 0; m < M; m++) {
          /* Find zero_pos for mini-bucket m */
          uint32_t zero_pos = meta_find_zero(meta_base, meta_bits, m);
          if (zero_pos >= meta_bits)
            continue; /* No valid zero */

          /* Copy base to optimized and reference buffers */
          memcpy(meta_opt, meta_base, meta_bytes);
          memcpy(meta_ref, meta_base, meta_bytes);

          /* Run optimized insert */
          meta_insert_one(meta_opt, meta_bits, zero_pos);

          /* Run reference insert */
          meta_insert_one_reference(meta_ref, meta_bits, zero_pos);

          /* Compare */
          if (memcmp(meta_opt, meta_ref, meta_bytes) != 0) {
            fprintf(stderr, "MISMATCH: meta_insert_one\n");
            fprintf(stderr, "  width=%u M=%u case=%s m=%u zero_pos=%u\n",
                    meta_bits, M, name, m, zero_pos);
            fprintf(stderr, "  optimized: ");
            for (uint32_t i = 0; i < meta_bytes && i < 32; i++)
              fprintf(stderr, "%02x", meta_opt[i]);
            fprintf(stderr, "\n");
            fprintf(stderr, "  reference: ");
            for (uint32_t i = 0; i < meta_bytes && i < 32; i++)
              fprintf(stderr, "%02x", meta_ref[i]);
            fprintf(stderr, "\n");
            abort();
          }
          if (padding_mask != 0u &&
              (meta_opt[meta_bits >> 3u] & padding_mask) == 0u) {
            fprintf(stderr,
                    "padding bit cleared by meta_insert_one: width=%u M=%u\n",
                    meta_bits, M);
            abort();
          }
        }

        /* Test remove_one for every mini-bucket with count > 0 */
        for (uint32_t m = 0; m < M; m++) {
          uint32_t m_count =
              front_mini_bucket_count(meta_base, meta_bits, m, M,
                                      bucket_count(meta_base, meta_bits, M));
          if (m_count == 0)
            continue; /* Skip empty mini-buckets */

          /* Find zero_pos for mini-bucket m */
          uint32_t zero_pos = meta_find_zero(meta_base, meta_bits, m);
          if (zero_pos >= meta_bits || zero_pos == 0)
            continue;

          /* Copy base to optimized and reference buffers */
          memcpy(meta_opt, meta_base, meta_bytes);
          memcpy(meta_ref, meta_base, meta_bytes);

          /* Run optimized remove */
          meta_remove_one(meta_opt, meta_bits, zero_pos);

          /* Run reference remove */
          meta_remove_one_reference(meta_ref, meta_bits, zero_pos);

          /* Compare */
          if (memcmp(meta_opt, meta_ref, meta_bytes) != 0) {
            fprintf(stderr, "MISMATCH: meta_remove_one\n");
            fprintf(stderr, "  width=%u M=%u case=%s m=%u zero_pos=%u\n",
                    meta_bits, M, name, m, zero_pos);
            fprintf(stderr, "  optimized: ");
            for (uint32_t i = 0; i < meta_bytes && i < 32; i++)
              fprintf(stderr, "%02x", meta_opt[i]);
            fprintf(stderr, "\n");
            fprintf(stderr, "  reference: ");
            for (uint32_t i = 0; i < meta_bytes && i < 32; i++)
              fprintf(stderr, "%02x", meta_ref[i]);
            fprintf(stderr, "\n");
            abort();
          }
          if (padding_mask != 0u &&
              (meta_opt[meta_bits >> 3u] & padding_mask) == 0u) {
            fprintf(stderr,
                    "padding bit cleared by meta_remove_one: width=%u M=%u\n",
                    meta_bits, M);
            abort();
          }
        }

        /* Full-front promotion transfers a count between two groups without
         * changing total occupancy. Compare the combined profile primitive
         * with the independent remove-then-insert specification for every
         * ordered pair represented by the BCF36 and BCF53 fixtures. */
        if ((meta_bits == BCF36_META_BITS && M == BCF36_M) ||
            (meta_bits == BCF53_META_BITS && M == BCF53_M)) {
          for (uint32_t removed = 0u; removed + 1u < M; ++removed) {
            if (counts_ptr[removed] == 0u)
              continue;
            const uint32_t remove_pos =
                meta_find_zero(meta_base, meta_bits, removed);
            for (uint32_t promoted = removed + 1u; promoted < M;
                 ++promoted) {
              const uint32_t insert_pos =
                  meta_find_zero(meta_base, meta_bits, promoted);
              memcpy(meta_opt, meta_base, meta_bytes);
              memcpy(meta_ref, meta_base, meta_bytes);
              if (meta_bits == BCF36_META_BITS)
                meta_transfer_one64(meta_opt, remove_pos, insert_pos);
              else
                meta_transfer_one104_selected(meta_opt, remove_pos,
                                              insert_pos);
              meta_remove_one_reference(meta_ref, meta_bits, remove_pos);
              meta_insert_one_reference(meta_ref, meta_bits, insert_pos - 1u);
              if (memcmp(meta_opt, meta_ref, meta_bytes) != 0) {
                fprintf(stderr,
                        "MISMATCH: metadata transfer width=%u case=%s "
                        "removed=%u promoted=%u\n",
                        meta_bits, name, removed, promoted);
                abort();
              }
            }
          }
        }
      }
    }
  }

  /* Randomized sequence test: 100,000 operations */
  printf("  Running 100,000 random operations...\n");
  {
    uint32_t M = 36;
    uint32_t meta_bits = 128;
    uint32_t meta_bytes = (meta_bits + 7) / 8;
    uint32_t counts[64];
    uint8_t meta_opt[32];
    uint8_t meta_ref[32];
    uint32_t seed = 42;

    /* Initialize counts */
    for (uint32_t m = 0; m < M; m++)
      counts[m] = 0;

    for (uint32_t op = 0; op < 100000; op++) {
      /* Simple LCG random */
      seed = seed * 1103515245 + 12345;
      uint32_t r = (seed >> 16) & 0x7fff;

      uint32_t action = r % 5; /* 0..2=insert, 3..4=remove */
      uint32_t m = r % M;

      /* Regenerate metadata from counts */
      if (!generate_valid_unary_metadata(meta_opt, meta_bits, M, counts)) {
        fprintf(stderr, "valid randomized metadata state rejected\n");
        abort();
      }
      memcpy(meta_ref, meta_opt, meta_bytes);

      uint32_t zero_pos = meta_find_zero(meta_opt, meta_bits, m);
      uint32_t total_count = bucket_count(meta_opt, meta_bits, M);

      if (action < 3) {
        /* Inserting into full metadata would discard its last bit. */
        if (total_count < meta_bits - M && zero_pos < meta_bits) {
          meta_insert_one(meta_opt, meta_bits, zero_pos);
          meta_insert_one_reference(meta_ref, meta_bits, zero_pos);
          counts[m]++;
        }
      } else {
        /* Remove: only if mini-bucket has elements */
        uint32_t m_count =
            front_mini_bucket_count(meta_opt, meta_bits, m, M, total_count);
        if (m_count > 0 && zero_pos > 0) {
          meta_remove_one(meta_opt, meta_bits, zero_pos);
          meta_remove_one_reference(meta_ref, meta_bits, zero_pos);
          counts[m]--;
        }
      }

      /* Compare after each operation */
      if (memcmp(meta_opt, meta_ref, meta_bytes) != 0) {
        fprintf(stderr, "RANDOM MISMATCH at op %u\n", op);
        fprintf(stderr, "  action=%u m=%u\n", action, m);
        fprintf(stderr, "  counts: ");
        for (uint32_t i = 0; i < M; i++)
          fprintf(stderr, "%u ", counts[i]);
        fprintf(stderr, "\n");
        fprintf(stderr, "  optimized: ");
        for (uint32_t i = 0; i < meta_bytes && i < 32; i++)
          fprintf(stderr, "%02x", meta_opt[i]);
        fprintf(stderr, "\n");
        fprintf(stderr, "  reference: ");
        for (uint32_t i = 0; i < meta_bytes && i < 32; i++)
          fprintf(stderr, "%02x", meta_ref[i]);
        fprintf(stderr, "\n");
        abort();
      }
    }
    printf("  100,000 random operations: PASS\n");
  }

  printf("  All metadata differential tests: PASS\n");
}
#endif /* DRAUGR_BCF_TESTING -- test_meta_insert_remove_differential */
#endif /* DRAUGR_BCF_TESTING -- assert_meta_remove_valid */

/* ============================================================================
 * Mini-filter remainder storage (remainder only, per paper)
 *
 * Per the paper (Section 3.4), front elements store only the remainder (r
 * bits). The mini-bucket index is derived from the element's position within
 * the unified unary-encoded mini-bucket array, not stored in the element.
 *
 * BCF53: 8 bits/element (remainder only)
 * Paper BCF36: 16 bits/element (remainder only)
 * ============================================================================
 */

/* Read remainder from element slot i. Front elements store remainder only. */
static inline uint32_t front_read_element(const uint8_t *bucket,
                                          uint32_t meta_bits, uint32_t i,
                                          uint32_t element_bits,
                                          uint32_t data_bit_offset,
                                          uint32_t bucket_bytes) {
  assert(data_bit_offset + (i + 1) * element_bits <=
             (bucket_bytes - meta_byte_width(meta_bits)) * 8 &&
         "front_read_element: logical-slot I+1 exceeds element storage");
  const uint8_t *rem = remainder_region_base_const(bucket, meta_bits);
  uint32_t bit_off = data_bit_offset + i * element_bits;
  size_t elem_max_bits_size =
      ((size_t)bucket_bytes - meta_byte_width(meta_bits)) * 8u;
  assert(elem_max_bits_size <= UINT32_MAX);
  uint32_t elem_max_bits = (uint32_t)elem_max_bits_size;
  uint32_t byte = bit_off >> 3u;
  uint32_t shift = bit_off & 7u;
  if (shift == 0u) {
    if (element_bits == 8u)
      return rem[byte];
    if (element_bits == 16u)
      return (uint32_t)rem[byte] | ((uint32_t)rem[byte + 1u] << 8u);
  }
  if (byte + sizeof(uint32_t) <= (elem_max_bits >> 3u) &&
      shift + element_bits <= 32u) {
    uint32_t word;
    memcpy(&word, rem + byte, sizeof(word));
    word = bcf_metadata_word32_from_le(word);
    return (word >> shift) & (uint32_t)bcf_low_mask64(element_bits);
  }
  return (uint32_t)bits_get(rem, bit_off, element_bits, elem_max_bits);
}

/* Write remainder to element slot i. Front elements store remainder only.
 * */
static inline void front_write_element(uint8_t *bucket, uint32_t meta_bits,
                                       uint32_t i, uint32_t val,
                                       uint32_t element_bits,
                                       uint32_t data_bit_offset,
                                       uint32_t bucket_bytes) {
  assert(data_bit_offset + (i + 1) * element_bits <=
             (bucket_bytes - meta_byte_width(meta_bits)) * 8 &&
         "front_write_element: logical-slot I+1 exceeds element storage");
  uint8_t *rem = remainder_region_base(bucket, meta_bits);
  uint32_t bit_off = data_bit_offset + i * element_bits;
  size_t elem_max_bits_size =
      ((size_t)bucket_bytes - meta_byte_width(meta_bits)) * 8u;
  assert(elem_max_bits_size <= UINT32_MAX);
  uint32_t elem_max_bits = (uint32_t)elem_max_bits_size;
  uint32_t byte = bit_off >> 3u;
  uint32_t shift = bit_off & 7u;
  /* Every published front layout is byte aligned.  In particular, avoid a
   * read/modify/write and variable low-mask construction for BCF36's native
   * 16-bit remainder.  The packed fallback remains available to synthetic
   * test geometries. */
  if (shift == 0u) {
    if (element_bits == 8u) {
      rem[byte] = (uint8_t)val;
      return;
    }
    if (element_bits == 16u) {
      rem[byte] = (uint8_t)val;
      rem[byte + 1u] = (uint8_t)(val >> 8u);
      return;
    }
  }
  if (byte + sizeof(uint32_t) <= (elem_max_bits >> 3u) &&
      shift + element_bits <= 32u) {
    uint32_t word;
    memcpy(&word, rem + byte, sizeof(word));
    word = bcf_metadata_word32_from_le(word);
    uint32_t value_mask = (uint32_t)bcf_low_mask64(element_bits);
    uint32_t mask = value_mask << shift;
    word = (word & ~mask) | ((val & value_mask) << shift);
    uint32_t stored = bcf_metadata_word32_from_le(word);
    memcpy(rem + byte, &stored, sizeof(stored));
    return;
  }
  bits_set(rem, bit_off, element_bits, val, elem_max_bits);
}

/* ============================================================================
 * Element field extraction helpers
 *
 * Front elements: remainder only (r bits). m derived from position.
 * Back elements:  combined remainder only. m derived from position.
 * ============================================================================
 */

/* ============================================================================
 * Backyard element storage (combined remainder only, per paper)
 *
 * Each backyard element stores only the combined remainder
 * (crumb << rem_bits | remainder). The mini-bucket index is derived
 * from the element's position within the unified unary-encoded
 * mini-bucket array, not stored in the element.
 *
 * BCF53: 12 bits/element (combined remainder)
 * Paper BCF36: 20 bits/element (combined remainder)
 * ============================================================================
 */

/* Read combined remainder from backyard element slot i.
 * */
static inline uint32_t back_read_element(const uint8_t *bucket,
                                         uint32_t meta_bits, uint32_t i,
                                         uint32_t element_bits,
                                         uint32_t data_bit_offset,
                                         uint32_t bucket_bytes) {
  assert(data_bit_offset + (i + 1) * element_bits <=
             (bucket_bytes - meta_byte_width(meta_bits)) * 8 &&
         "back_read_element: logical-slot I+1 exceeds element storage");
  const uint8_t *rem = remainder_region_base_const(bucket, meta_bits);
  uint32_t bit_off = data_bit_offset + i * element_bits;
  size_t elem_max_bits_size =
      ((size_t)bucket_bytes - meta_byte_width(meta_bits)) * 8u;
  assert(elem_max_bits_size <= UINT32_MAX);
  uint32_t elem_max_bits = (uint32_t)elem_max_bits_size;
  return (uint32_t)bits_get(rem, bit_off, element_bits, elem_max_bits);
}

/* Write combined remainder to backyard element slot i.
 * */
static inline void back_write_element(uint8_t *bucket, uint32_t meta_bits,
                                      uint32_t i, uint32_t val,
                                      uint32_t element_bits,
                                      uint32_t data_bit_offset,
                                      uint32_t bucket_bytes) {
  assert(data_bit_offset + (i + 1) * element_bits <=
             (bucket_bytes - meta_byte_width(meta_bits)) * 8 &&
         "back_write_element: logical-slot I+1 exceeds element storage");
  uint8_t *rem = remainder_region_base(bucket, meta_bits);
  uint32_t bit_off = data_bit_offset + i * element_bits;
  size_t elem_max_bits_size =
      ((size_t)bucket_bytes - meta_byte_width(meta_bits)) * 8u;
  assert(elem_max_bits_size <= UINT32_MAX);
  uint32_t elem_max_bits = (uint32_t)elem_max_bits_size;
  bits_set(rem, bit_off, element_bits, val, elem_max_bits);
}

/* ─── Filter-aware backyard read/write wrappers ────────────────────
 *
 * These one-liners hard-code the three layout arguments
 *   meta_bits, element_bits, data_bit_offset, bucket_bytes
 * from bf→ fields so that every call-site needs only (bucket, index)
 * or (bucket, index, value).  This eliminates the most common source of
 * mis-ordered-argument bugs across insert / query / delete / promotion /
 * enumeration / validation paths.
 *
 * Production code MUST use these helpers instead of calling
 * back_read_element / back_write_element directly.  Raw unit-test
 * harnesses that manipulate arbitrary meta/element layouts remain free
 * to call the low-level primitives.
 */

static inline uint32_t back_read_for_filter(const bcf_filter_t *bf,
                                            const uint8_t *bucket,
                                            uint32_t index) {
  return back_read_element(bucket, bf->back_meta_bits, index,
                           bf->back_element_bits, bf->back_data_bit_offset,
                           bf->back_bucket_bytes);
}

static inline void back_write_for_filter(const bcf_filter_t *bf,
                                         uint8_t *bucket, uint32_t index,
                                         uint32_t value) {
  back_write_element(bucket, bf->back_meta_bits, index, value,
                     bf->back_element_bits, bf->back_data_bit_offset,
                     bf->back_bucket_bytes);
}

/* Metadata storage: two uint64_t words for up to 128 bits. */

/* Read/write metadata as bit arrays (lo=bits 0-63, hi=bits 64+). */
/* ============================================================================
 * Bucket occupancy helpers
 * ============================================================================
 */

/* Compute the number of elements in a bucket.
 * Per the unified unary-encoded layout: total elements = position of the
 * (M-1)-th zero minus (M-1). Each mini-bucket contributes one zero.
 * The (M-1)-th zero is the last zero (0-indexed: 0 .. M-1). */
static inline uint32_t bucket_count_bcf36_back(const uint8_t *bucket) {
  uint64_t metadata = 0u;
  memcpy(&metadata, bucket, 7u);
  uint32_t final =
      __atomic_load_n(bucket + 7u, __ATOMIC_RELAXED) & UINT32_C(3);
  return (uint32_t)__builtin_popcountll(metadata) +
         (uint32_t)__builtin_popcount(final);
}

typedef struct {
  uint64_t metadata;
  uint32_t count;
} bcf36_back_snapshot_t;

/* As for BCF53, full-front preflight has already read the destination's
 * metadata. Reusing the selected BCF36 image reduced complete-fill cycles by
 * about 3.2% in paired PMU trials; it also avoids a second partial-byte load. */
static inline bcf36_back_snapshot_t
bucket_snapshot_bcf36_back(const uint8_t *bucket) {
  bcf36_back_snapshot_t snapshot = {.metadata = 0u, .count = 0u};
  for (uint32_t i = 0u; i < 7u; ++i)
    snapshot.metadata |= (uint64_t)bucket[i] << (i * 8u);
  snapshot.metadata |=
      (uint64_t)(__atomic_load_n(bucket + 7u, __ATOMIC_RELAXED) & UINT8_C(3))
      << 56u;
  snapshot.count = (uint32_t)__builtin_popcountll(snapshot.metadata);
  return snapshot;
}

static inline uint32_t bucket_count_bcf53_back(const uint8_t *bucket) {
  uint64_t lo;
  memcpy(&lo, bucket, sizeof(lo));
  uint32_t hi = (uint32_t)bucket[8] | ((uint32_t)bucket[9] << 8u) |
                ((uint32_t)bucket[10] << 16u);
  return (uint32_t)(__builtin_popcountll(lo) + __builtin_popcount(hi));
}

typedef struct {
  uint64_t lo;
  uint32_t hi;
  uint32_t count;
} bcf53_back_snapshot_t;

/* Full-front insertion must inspect both backyard occupancies before it may
 * publish a front eviction. Carry the compact metadata image of the selected
 * destination into commit instead of loading it again. Twenty paired PMU
 * trials reduced complete-fill cycles by 3.3% (AVX2) and 3.9% (AVX-512),
 * without decoding the losing candidate beyond the required popcount. */
static inline bcf53_back_snapshot_t
bucket_snapshot_bcf53_back(const uint8_t *bucket) {
  bcf53_back_snapshot_t snapshot;
  memcpy(&snapshot.lo, bucket, sizeof(snapshot.lo));
  snapshot.lo = bcf_metadata_word_from_le(snapshot.lo);
  snapshot.hi = (uint32_t)bucket[8] | ((uint32_t)bucket[9] << 8u) |
                ((uint32_t)bucket[10] << 16u);
  snapshot.count =
      (uint32_t)(__builtin_popcountll(snapshot.lo) +
                 __builtin_popcount(snapshot.hi));
  return snapshot;
}

/* Consume only the chosen raw snapshot. Paired AMD 9600X PMU trials saved
 * about 1% of fill cycles and 3% in dense insertion by avoiding generic view
 * materialization/selector calls; losing-choice preflight remains popcount-only. */
#if BCF_USE_UINT128 || defined(DRAUGR_BCF_TESTING) || defined(__CBMC__)
static inline uint32_t bcf53_back_snapshot_zero(
    const bcf53_back_snapshot_t *snapshot, uint32_t k) {
#if defined(__CBMC__) && defined(BCF_CBMC_BACKYARD88_CONSUMER)
#if defined(BCF_CBMC_SELECT64_CONSUMER) || \
    defined(BCF_CBMC_SELECT64_INDUCTION) || \
    defined(BCF_CBMC_BACKYARD88_MUTATE_RANK) || \
    defined(BCF_CBMC_BACKYARD88_MUTATE_MASK)
#error "Backyard summary cannot replace the concrete snapshot binding proof"
#endif
  /* Earlier cbmc_bcf53_backyard_selector_binding proves this actual helper;
   * backyard88_facts supplies adjacent-prefix bounds. Only its later byte
   * caller uses the summary, asserting words, count, rank and frame. */
  extern uint32_t bcf_cbmc_zero88_contract(uint64_t, uint32_t, uint32_t,
                                          uint32_t);
  return bcf_cbmc_zero88_contract(snapshot->lo, snapshot->hi, snapshot->count, k);
#else
  const uint64_t low_zeros = ~snapshot->lo;
#if defined(__CBMC__) && defined(BCF_CBMC_BACKYARD88_MUTATE_MASK)
  const uint64_t high_zeros = ~snapshot->hi;
#else
  const uint64_t high_zeros = ~snapshot->hi & UINT64_C(0xffffff);
#endif
#if defined(BCF_BMI2_DISPATCH)
  if (BCF_HAVE_BMI2_RUNTIME())
    return bcf_pdep_find_zero128(low_zeros, high_zeros, k);
#endif
  const uint32_t low_count = (uint32_t)__builtin_popcountll(low_zeros);
  return k < low_count ? bcf_select_set_portable(low_zeros, k)
#if defined(__CBMC__) && defined(BCF_CBMC_BACKYARD88_MUTATE_RANK)
      : 64u + bcf_select_set_portable(high_zeros, k);
#else
      : 64u + bcf_select_set_portable(high_zeros, k - low_count);
#endif
#endif
}
#endif

static inline uint32_t bucket_count(const uint8_t *bucket, uint32_t meta_bits,
                                    uint32_t M) {
  /* Fixed backyard occupancy needs only popcount, not a complete metadata
   * view.  Read the published widths directly and retain an atomic load for
   * a partial final byte so this remains C-memory-model safe if reused by a
   * locked caller. */
  if (meta_bits == BCF36_M + BCF36_BACK_CAPACITY) {
    return bucket_count_bcf36_back(bucket);
  }
  if (meta_bits == BCF53_M + BCF53_BACK_CAPACITY) {
    return bucket_count_bcf53_back(bucket);
  }
  if (meta_bits <= 128) {
    (void)M;
    bcf_meta_view_t view =
        bcf_meta_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);
    return bcf_meta_view_count(&view);
  }
  uint32_t last_zero =
      meta_find_zero(bucket_meta_const(bucket, meta_bits), meta_bits, M - 1);
  return (last_zero >= (M - 1)) ? (last_zero - (M - 1)) : 0;
}

static inline uint32_t bucket_count_bcf52t_back(const uint8_t *bucket) {
  /* The caller holds the bucket lock and needs only occupancy. Avoid building
   * a generic metadata view, but keep the final co-located lock byte atomic.
   * Paired PMU trials reduced complete BCF52T fill instructions about 3.4%. */
  enum { META_BITS = BCF52T_M + BCF52T_BACK_CAPACITY };
  _Static_assert(META_BITS == 87u,
                 "BCF52T backyard count assumes 64+23 metadata bits");
  uint64_t lo;
  memcpy(&lo, bucket, sizeof(lo));
  lo = bcf_metadata_word_from_le(lo);
  const uint8_t final = __atomic_load_n(bucket + 10u, __ATOMIC_RELAXED);
  const uint32_t hi = (uint32_t)bucket[8] | ((uint32_t)bucket[9] << 8u) |
                      ((uint32_t)(final & UINT8_C(0x7f)) << 16u);
  return (uint32_t)(__builtin_popcountll(lo) + __builtin_popcount(hi));
}

size_t bcf_filter_count(const bcf_filter_t *bf) {
  if (bf == NULL)
    return 0;

  size_t total = 0;
  for (uint64_t f = 0; f < bf->num_front_buckets; f++) {
    const uint8_t *bucket =
        bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
    bcf_bucket_view_t bucket_view;
    bool have_view = bf->front_meta_bits <= 128;
    uint32_t count;
    if (have_view) {
      bucket_view = bcf_bucket_view_load(
          bucket_meta_const(bucket, bf->front_meta_bits), bf->front_meta_bits);
      count = bucket_view.count;
    } else {
      count = bucket_count(bucket, bf->front_meta_bits, bf->cfg.minibuckets);
    }
    if (total > SIZE_MAX - count)
      return SIZE_MAX;
    total += count;
  }
  for (uint64_t b = 0; b < bf->num_back_buckets; b++) {
    const uint8_t *bucket =
        bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
    uint32_t count =
        bucket_count(bucket, bf->back_meta_bits, bf->cfg.minibuckets);
    if (total > SIZE_MAX - count)
      return SIZE_MAX;
    total += count;
  }
  return total;
}

/* ─── Testing accessor for bucket_count ────────────────────────────
 * Exposed so benchmarks and tests never maintain their own parser.
 * Accepts void* for front or back buckets without casting at call-site. */
#ifdef DRAUGR_BCF_TESTING
uint32_t bcf_test_bucket_count(const void *addr, uint32_t meta_bits,
                               uint32_t M) {
  return bucket_count((const uint8_t *)addr, meta_bits, M);
}

bool bcf_test_metadata_view(const uint8_t *metadata, uint32_t meta_bits,
                            uint32_t zero_index, uint32_t *count,
                            uint32_t *zero_position) {
  if (metadata == NULL || count == NULL || zero_position == NULL ||
      meta_bits == 0 || meta_bits > 128 || zero_index >= meta_bits)
    return false;
  bcf_meta_view_t view = bcf_meta_view_load(metadata, meta_bits);
  *count = bcf_meta_view_count(&view);
  *zero_position = bcf_meta_view_find_zero(&view, zero_index);
  return *zero_position < meta_bits;
}

bool bcf_test_metadata_descriptor(const uint8_t *metadata, uint32_t meta_bits,
                                  uint32_t mini_buckets, uint32_t mini_bucket,
                                  uint32_t *count, uint32_t *start,
                                  uint32_t *length, uint32_t *max_m) {
  if (metadata == NULL || count == NULL || start == NULL || length == NULL ||
      max_m == NULL || meta_bits == 0 || meta_bits > 128 ||
      mini_buckets == 0 || mini_bucket >= mini_buckets)
    return false;
  bcf_bucket_view_t view = bcf_bucket_view_load(metadata, meta_bits);
  *count = view.count;
  bcf_bucket_view_range(&view, mini_bucket, mini_buckets, start, length);
  if (!bcf_bucket_view_max_m(&view, max_m))
    *max_m = UINT32_MAX;
  return true;
}

bool bcf_test_bcf36_residual_pair(const uint8_t metadata[8], uint32_t bits,
                                 uint32_t rank, uint32_t *previous,
                                 uint32_t *current) {
  if (metadata == NULL || previous == NULL || current == NULL ||
      (bits != 58u && bits != BCF36_META_BITS))
    return false;
  const uint64_t zeros =
      ~bcf_load_metadata_le64(metadata) & bcf_low_mask64(bits);
  return bcf_residual_pair64(zeros, rank, previous, current);
}

bool bcf_test_bcf36_metadata_selection(const uint8_t metadata[8], uint32_t m,
                                      uint32_t *zero, uint32_t *start,
                                      uint32_t *length) {
  if (metadata == NULL || zero == NULL || start == NULL || length == NULL ||
      m >= BCF36_M)
    return false;
  const uint64_t word = bcf_load_metadata_le64(metadata);
  *zero = bcf_meta64_find_zero(word, m);
  uint32_t local_start, local_length;
  BCF36_FRONT_RANGE64(word, m, local_start, local_length);
  *start = local_start;
  *length = local_length;
  return true;
}

bool bcf_test_bcf36_lookup_range(const uint8_t metadata[8], uint32_t m,
                                uint32_t *start, uint32_t *length) {
  if (metadata == NULL || start == NULL || length == NULL || m >= BCF36_M)
    return false;
  const bcf_bucket_view_t view =
      bcf_bucket_view_load(metadata, BCF36_META_BITS);
  if (view.count > BCF36_FRONT_CAPACITY)
    return false;
  bcf36_front_range_residual(&view, m, start, length);
  return true;
}

bool bcf_test_bcf36_metadata_terminal(const uint8_t metadata[8], uint32_t count,
                                     uint32_t *m, uint32_t *start,
                                     uint32_t *length, uint32_t *zero) {
  if (metadata == NULL || m == NULL || start == NULL || length == NULL ||
      zero == NULL || count == 0u || count > BCF36_FRONT_CAPACITY)
    return false;
  const uint64_t word = bcf_load_metadata_le64(metadata);
  if ((uint32_t)__builtin_popcountll(word) != count ||
      (word >> (BCF36_M + count - 1u)) != 0u)
    return false;
  uint32_t local_m, local_start, local_length, local_zero;
  BCF36_FRONT_TERMINAL64(word, count, local_m, local_start, local_length,
                       local_zero);
  *m = local_m;
  *start = local_start;
  *length = local_length;
  *zero = local_zero;
  return true;
}

bool bcf_test_bcf53_metadata_terminal(const uint8_t metadata[13],
                                     uint32_t *m, uint32_t *start,
                                     uint32_t *length, uint32_t *zero) {
  if (metadata == NULL || m == NULL || start == NULL || length == NULL ||
      zero == NULL)
    return false;
  const bcf_bucket_view_t view = bcf_bucket_view_load(metadata, BCF53_META_BITS);
  if (view.count != BCF53_FRONT_CAPACITY || (view.metadata.hi >> 39u) != 0u)
    return false;
  uint32_t local_m, local_start, local_zero;
  BCF53_FRONT_TERMINAL104(&view, view.count, local_m, local_start, local_zero);
  *m = local_m;
  *start = local_start;
  *length = view.count - local_start;
  *zero = local_zero;
  return true;
}

bool bcf_test_bcf53_back_metadata_selection(const uint8_t metadata[11],
                                            uint32_t m, uint32_t *zero,
                                            uint32_t *start) {
  if (metadata == NULL || zero == NULL || start == NULL || m >= BCF53_M)
    return false;
  const bcf53_back_snapshot_t snapshot = bucket_snapshot_bcf53_back(metadata);
  *start = m == 0u ? 0u
      : bcf53_back_snapshot_zero(&snapshot, m - 1u) - (m - 1u);
#if defined(__CBMC__) && defined(BCF_CBMC_BACKYARD88_MUTATE_START)
  if (m != 0u) ++*start;
#endif
  *zero = bcf53_back_snapshot_zero(&snapshot, m);
  return true;
}
#ifdef __CBMC__
uint32_t bcf_test_select_set_portable(uint64_t word, uint32_t rank) {
  return bcf_select_set_portable(word, rank);
}

bool bcf_test_metadata_zero104(uint64_t lo, uint64_t hi, uint32_t rank,
                                uint32_t *position) {
  const bcf_meta_view_t view = {.lo = lo, .hi = hi, .bits = 104u};
  *position = bcf_meta_view_find_zero(&view, rank);
  return view.lo == lo && view.hi == hi && view.bits == 104u;
}

bool bcf_test_metadata_zero103(uint64_t lo, uint64_t hi, uint32_t rank,
                                uint32_t *position) {
  const bcf_meta_view_t view = {.lo = lo, .hi = hi, .bits = 103u};
  *position = bcf_meta_view_find_zero(&view, rank);
  return view.lo == lo && view.hi == hi && view.bits == 103u;
}

bool bcf_test_metadata_zero88(uint64_t lo, uint32_t hi, uint32_t rank,
                               uint32_t *position) {
  const bcf53_back_snapshot_t snapshot = {
      .lo = lo, .hi = hi,
      .count = (uint32_t)(__builtin_popcountll(lo) + __builtin_popcount(hi))};
  *position = bcf53_back_snapshot_zero(&snapshot, rank);
  return snapshot.lo == lo && snapshot.hi == hi &&
      snapshot.count ==
          (uint32_t)(__builtin_popcountll(lo) + __builtin_popcount(hi));
}
#endif
#endif

/* ============================================================================
 * Filter creation and destruction
 * ============================================================================
 */

static void *bcf_aligned_zero_alloc(size_t payload, size_t *allocated) {
  const size_t alignment = 64u;
  if (allocated != NULL)
    *allocated = 0;
  if (payload > SIZE_MAX - (alignment - 1u))
    return NULL;
  size_t rounded = (payload + alignment - 1u) & ~(alignment - 1u);
  if (rounded == 0)
    rounded = alignment;
  void *ptr = aligned_alloc(alignment, rounded);
  if (ptr == NULL)
    return NULL;
  memset(ptr, 0, rounded);
  if (allocated != NULL)
    *allocated = rounded;
  return ptr;
}

bcf_err_t bcf_internal_configured_plan(const bcf_config_t *cfg,
                                       size_t capacity, bcf_filter_t *out) {
  if (out == NULL)
    return BCF_ERR_INVALID_PARAM;
  memset(out, 0, sizeof(*out));
  bcf_filter_t planned = {0};
  bcf_filter_t *bf = &planned;
  if (cfg == NULL || capacity == 0 || capacity > BCF_MAX_FRONT_BUCKETS) {
    return BCF_ERR_INVALID_PARAM;
  }

  /* Reject configs whose bucket_bytes cannot hold metadata + element storage.
   */
  if (!bcf_config_storage_valid(cfg)) {
    return BCF_ERR_INVALID_PARAM;
  }

  /* Copy configuration (set runtime fields) */
  bf->cfg = *cfg;
  /* Number of front buckets = capacity (as in the original API). */
  uint32_t nf = (uint32_t)capacity;
  /* Every canonical (f,m,r) tuple must fit in uint64_t so enumeration can
   * reconstruct it losslessly. */
  if ((uint64_t)nf > (UINT64_MAX >> cfg->rem_bits) / cfg->minibuckets) {
    return BCF_ERR_OVERFLOW;
  }
  bf->cfg.num_front_buckets = nf;
  bf->num_front_buckets = nf;
  bf->base_num_front_buckets = nf;
  uint8_t reciprocal_shift;
  bf->base_front_reciprocal =
      bcf_fixed_front_reciprocal_plan(cfg, nf, &reciprocal_shift);
#if defined(__x86_64__)
  bf->base_front_reciprocal_shift = reciprocal_shift;
#endif
  bf->base_rem_bits = cfg->rem_bits;
  bf->expansion_level = 0;
  /* Use Draugr's ceiling-padded extension, B = ceil(F / C), with Algorithm
   * 1's mapping scale. Allocate only through the greatest bucket index CRUMB
   * can produce. This trims unreachable trailing cache lines while retaining
   * direct indices for any unreachable holes below that bound. */
  bcf_crumb_geometry_t crumb_geometry;
  if (!bcf_crumb_geometry_for_front_count(cfg->front_back_ratio, nf,
                                           &crumb_geometry) ||
      crumb_geometry.nominal_back_buckets > UINT32_MAX ||
      crumb_geometry.allocated_back_buckets > UINT32_MAX ||
      crumb_geometry.back_scale > UINT32_MAX) {
    return BCF_ERR_OVERFLOW;
  }
  bf->nb = (uint32_t)crumb_geometry.nominal_back_buckets;
  bf->num_back_buckets = crumb_geometry.allocated_back_buckets;
  bf->cfg.num_back_buckets = (uint32_t)bf->num_back_buckets;
  /* Precompute runtime constants */
  /* Algorithm 1 mapping scale for Draugr's ceiling-padded group count. */
  bf->scale = (uint32_t)crumb_geometry.back_scale;
  bf->front_meta_bits = (uint32_t)bcf_config_front_meta_bits(cfg);
  bf->back_meta_bits = cfg->minibuckets + cfg->back_capacity;
  /* Per paper: front elements store remainder only; m derived from position. */
  bf->front_element_bits = cfg->rem_bits;
  /* Backyard elements store combined remainder only; m derived from position.
   */
  bf->back_element_bits = bcf_config_back_element_bits(cfg);

  /* ------------------------------------------------------------------
   * Step 2: Set element-region offsets.
   *
   * Every current paper layout starts element storage at bit zero of its
   * element region. BCF52T's bucket-local lock occupies the unused padding
   * bit after unary metadata, so it does not shift or consume an element.
   * ------------------------------------------------------------------ */
  /* Draugr realizes the paper's cache-line-local locking scheme by placing
   * the BCF52T bucket lock in the unused high bit of the final metadata byte.
   * Element storage is never shifted by a lock slot. */
  bf->front_data_bit_offset = 0;
  bf->back_data_bit_offset = 0;

  /* ------------------------------------------------------------------
   * Step 3: Compute bucket strides.
   *
     * For BCF52T: the stride MUST equal cfg.bucket_bytes (the published
   * fixed-size bucket).  Lock storage is absorbed inside this constant so
   * no silent enlargement occurs.
   *
   * For all other configs: compute minimum required from capacity,
   * then clamp upward if the result would be smaller than cfg.bucket_bytes
   * (handles explicit padding requests).
   * ------------------------------------------------------------------ */
  {
    size_t f_req, b_req;

    uint32_t front_phys = (uint32_t)cfg->front_capacity;
    uint32_t back_phys = (uint32_t)cfg->back_capacity;
    bcf_required_front_bytes_size(cfg, front_phys, &f_req);
    bcf_required_back_bytes_size(cfg, back_phys, &b_req);
    if ((size_t)cfg->bucket_bytes > f_req)
      f_req = (size_t)cfg->bucket_bytes;
    if ((size_t)cfg->bucket_bytes > b_req)
      b_req = (size_t)cfg->bucket_bytes;

    assert(f_req <= SIZE_MAX - 7 && b_req <= SIZE_MAX - 7 &&
           "bucket sizes exceed addressable range");
    bf->front_bucket_bytes = (uint32_t)f_req;
    bf->back_bucket_bytes = (uint32_t)b_req;

    /* Offsets reserved by a layout are part of the physical data range,
     * not additional capacity. Reject any geometry whose complete logical
     * slot range would run past the remainder region. This is a release-
     * build guard; the testing assertions below provide diagnostics. */
    size_t front_meta_bytes = ((size_t)bf->front_meta_bits + 7u) / 8u;
    size_t back_meta_bytes = ((size_t)bf->back_meta_bits + 7u) / 8u;
    if (f_req < front_meta_bytes || b_req < back_meta_bytes ||
        (size_t)bf->front_data_bit_offset +
                (size_t)cfg->front_capacity * bf->front_element_bits >
            (f_req - front_meta_bytes) * 8u ||
        (size_t)bf->back_data_bit_offset +
                (size_t)cfg->back_capacity * bf->back_element_bits >
            (b_req - back_meta_bytes) * 8u) {
      return BCF_ERR_INVALID_PARAM;
    }

    /* Sanity-checks derived-stride vs configuration (compile-time visible).
     * Variables survive NDEBUG via a volatile sink. */
    {
      uint32_t phys_f =
          bcf_physical_front_slots_that_fit(cfg, bf->front_bucket_bytes);
      uint32_t phys_b =
          bcf_physical_back_slots_that_fit(cfg, bf->back_bucket_bytes);
#if !defined(NDEBUG)
      assert(phys_f >= cfg->front_capacity &&
             "front stride too small for configured capacity");
      assert(phys_b >= cfg->back_capacity &&
             "back stride too small for configured capacity");
#endif
      (void)(phys_f >= cfg->front_capacity); /* avoid -Wunused-variable */
      (void)(phys_b >= cfg->back_capacity);
    }

#ifdef DRAUGR_BCF_TESTING
    bcf_assert_padding_lock_layout(
        bf); /* padding lock and dense element geometry valid in both tiers */
#endif
  }

  /* Bucket addressing is performed in size_t. Reject only genuine allocation
   * arithmetic overflow; large 64-bit filters must not inherit a 4 GiB limit
   * from their 32-bit bucket indices. */
  uint64_t front_region_wide, back_region_wide;
  if (!bcf_region_bytes_for_limit(nf, bf->front_bucket_bytes, SIZE_MAX,
                                  &front_region_wide) ||
      !bcf_region_bytes_for_limit(bf->num_back_buckets, bf->back_bucket_bytes,
                                  SIZE_MAX, &back_region_wide)) {
    return BCF_ERR_OVERFLOW;
  }
  size_t front_region = (size_t)front_region_wide;
  size_t back_region = (size_t)back_region_wide;
  if (front_region > SIZE_MAX - 63u || back_region > SIZE_MAX - 63u)
    return BCF_ERR_OVERFLOW;
  bf->front_allocation_bytes = (front_region + 63u) & ~(size_t)63u;
  bf->back_allocation_bytes = (back_region + 63u) & ~(size_t)63u;
  *out = planned;
  return BCF_OK;
}

static bcf_err_t bcf_allocate_into(const bcf_filter_t *planned,
                                  bcf_filter_t *bf, size_t *allocated_peak) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  bcf_runtime_dispatch_init();
#endif
  *bf = *planned;
  bcf_bind_generation_lookup(bf);

  /* Keep both regions cache-line aligned. The allocator rounds the region
   * size to the alignment required by aligned_alloc(). */
  bf->front_buckets =
      bcf_aligned_zero_alloc(planned->front_allocation_bytes,
                             &bf->front_allocation_bytes);
  if (bf->front_buckets == NULL) {
    memset(bf, 0, sizeof(*bf));
    return BCF_ERR_ALLOC;
  }
  if (allocated_peak != NULL)
    *allocated_peak += bf->front_allocation_bytes;

  bf->back_buckets =
      bcf_aligned_zero_alloc(planned->back_allocation_bytes,
                             &bf->back_allocation_bytes);
  if (bf->back_buckets == NULL) {
    free(bf->front_buckets);
    memset(bf, 0, sizeof(*bf));
    return BCF_ERR_ALLOC;
  }
  if (allocated_peak != NULL)
    *allocated_peak += bf->back_allocation_bytes;
  return BCF_OK;
}

static bcf_filter_t *bcf_allocate_planned(const bcf_filter_t *planned,
                                        bcf_err_t *err, size_t *peak_bytes) {
  if (peak_bytes != NULL)
    *peak_bytes = 0u;
  if (err != NULL)
    *err = BCF_ERR_ALLOC;
  bcf_filter_t *bf = malloc(sizeof(*bf));
  if (bf == NULL)
    return NULL;
  if (peak_bytes != NULL)
    *peak_bytes = sizeof(*bf);
  bcf_err_t error = bcf_allocate_into(planned, bf, peak_bytes);
  if (err != NULL)
    *err = error;
  if (error != BCF_OK) {
    free(bf);
    return NULL;
  }
  return bf;
}

bcf_filter_t *bcf_internal_configured_create(const bcf_config_t *cfg,
                                             size_t capacity) {
  bcf_filter_t planned;
  if (bcf_internal_configured_plan(cfg, capacity, &planned) != BCF_OK)
    return NULL;
  return bcf_allocate_planned(&planned, NULL, NULL);
}

bcf_err_t bcf_internal_target_plan(const bcf_config_t *base, size_t fronts,
                                 uint32_t level, bcf_filter_t *out) {
  if (out == NULL)
    return BCF_ERR_INVALID_PARAM;
  memset(out, 0, sizeof(*out));
  if (base == NULL || level >= base->rem_bits || level > UINT8_MAX)
    return BCF_ERR_INVALID_PARAM;
  bcf_filter_t lineage;
  bcf_err_t error = bcf_internal_configured_plan(base, fronts, &lineage);
  if (error != BCF_OK)
    return error;
  /* Guard before shifting, including analysis on narrower size_t targets. */
  if (level >= sizeof(size_t) * CHAR_BIT ||
      fronts > (size_t)BCF_MAX_FRONT_BUCKETS >> level)
    return BCF_ERR_OVERFLOW;
  bcf_config_t current = *base;
  current.rem_bits = (uint8_t)(base->rem_bits - level);
  bcf_filter_t planned;
  error = bcf_internal_configured_plan(&current, fronts << level, &planned);
  if (error != BCF_OK)
    return error;
  planned.base_num_front_buckets = lineage.base_num_front_buckets;
  planned.base_front_reciprocal = lineage.base_front_reciprocal;
#if defined(__x86_64__)
  planned.base_front_reciprocal_shift = lineage.base_front_reciprocal_shift;
#endif
  planned.base_rem_bits = lineage.base_rem_bits;
  planned.expansion_level = (uint8_t)level;
  *out = planned;
  return BCF_OK;
}

bcf_filter_t *bcf_internal_target_create(const bcf_config_t *base, size_t fronts,
                                       uint32_t level, bcf_err_t *err) {
  bcf_filter_t planned;
  bcf_err_t error = bcf_internal_target_plan(base, fronts, level, &planned);
  if (err != NULL)
    *err = error;
  if (error != BCF_OK)
    return NULL;
  return bcf_allocate_planned(&planned, err, NULL);
}

bcf_filter_t *bcf_internal_target_create_tracked(const bcf_config_t *base,
    size_t fronts, uint32_t level, bcf_err_t *err, size_t *peak_bytes) {
  if (peak_bytes != NULL)
    *peak_bytes = 0u;
  bcf_filter_t planned;
  bcf_err_t error = bcf_internal_target_plan(base, fronts, level, &planned);
  if (error == BCF_OK &&
      (planned.front_allocation_bytes > SIZE_MAX - sizeof(planned) ||
       planned.back_allocation_bytes >
         SIZE_MAX - sizeof(planned) - planned.front_allocation_bytes))
    error = BCF_ERR_OVERFLOW;
  if (err != NULL)
    *err = error;
  return error == BCF_OK ? bcf_allocate_planned(&planned, err, peak_bytes) : NULL;
}

bcf_err_t bcf_internal_generation_init(bcf_filter_t *out,
                                      const bcf_config_t *base, size_t fronts,
                                      uint32_t level) {
  if (out == NULL)
    return BCF_ERR_INVALID_PARAM;
  memset(out, 0, sizeof(*out));
  bcf_filter_t planned;
  bcf_err_t error = bcf_internal_target_plan(base, fronts, level, &planned);
  return error == BCF_OK ? bcf_allocate_into(&planned, out, NULL) : error;
}

void bcf_internal_generation_dispose(bcf_filter_t *bf) {
  if (bf == NULL)
    return;
  free(bf->front_buckets);
  free(bf->back_buckets);
  bf->front_buckets = NULL;
  bf->back_buckets = NULL;
  bf->front_allocation_bytes = 0u;
  bf->back_allocation_bytes = 0u;
}

void bcf_internal_generation_destroy(bcf_filter_t *bf) {
  bcf_internal_generation_dispose(bf);
  free(bf);
}

void bcf_internal_configured_destroy(bcf_filter_t *bf) {
  bcf_internal_generation_destroy(bf);
}

void bcf_internal_generation_adopt(bcf_filter_t *live, bcf_filter_t *candidate) {
  assert(live != NULL && candidate != NULL && live != candidate);
  /* Only plain generation state moves. Stable-handle policy, gate atomics,
   * and initialized synchronization objects are never copied. */
  bcf_internal_generation_dispose(live);
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_ADOPT_DROP_CANDIDATE)
  /* Sensitivity control for the ownership-transfer refinement proof. */
  free(candidate);
#else
  *live = *candidate;
  free(candidate);
#endif
}

bcf_err_t bcf_internal_configured_reset(bcf_filter_t *bf) {
  if (bf == NULL)
    return BCF_ERR_INVALID_PARAM;

  /* Zero out all buckets */
  memset(bf->front_buckets, 0,
         (size_t)bf->num_front_buckets * bf->front_bucket_bytes);
  memset(bf->back_buckets, 0,
         (size_t)bf->num_back_buckets * bf->back_bucket_bytes);
  return BCF_OK;
}

/* ============================================================================
 * Statistics
 * ============================================================================
 */

/* ---- Allocated bytes ---- */
size_t bcf_filter_allocated_bytes(const bcf_filter_t *bf) {
  if (bf == NULL)
    return 0;
  return sizeof(bcf_filter_t) + bf->front_allocation_bytes +
         bf->back_allocation_bytes;
}

/* ---- Logical bytes ---- */
size_t bcf_filter_logical_bytes(const bcf_filter_t *bf) {
  if (bf == NULL)
    return 0;
  return (size_t)bf->num_front_buckets * bf->front_bucket_bytes +
         (size_t)bf->num_back_buckets * bf->back_bucket_bytes;
}

/* ---- Bits per item — explicit item-count version ---- */
double bcf_filter_allocated_bits_per_item(const bcf_filter_t *bf,
                                          size_t item_count) {
  if (bf == NULL || item_count == 0)
    return 0.0;
  size_t alloc = bcf_filter_allocated_bytes(bf);
  return ((double)alloc * 8.0) / (double)item_count;
}

double bcf_filter_logical_bits_per_item(const bcf_filter_t *bf,
                                        size_t item_count) {
  if (bf == NULL || item_count == 0)
    return 0.0;
  size_t logical = bcf_filter_logical_bytes(bf);
  return ((double)logical * 8.0) / (double)item_count;
}

double bcf_filter_paper_space_efficiency(const bcf_filter_t *bf,
                                         size_t item_count,
                                         double false_positive_rate) {
  if (bf == NULL || item_count == 0u || !(false_positive_rate > 0.0) ||
      !(false_positive_rate < 1.0))
    return 0.0;
  size_t logical = bcf_filter_logical_bytes(bf);
  if (logical == 0u)
    return 0.0;
  return ((double)item_count * -log2(false_positive_rate)) /
         ((double)logical * 8.0);
}

/* ============================================================================
 * Unary-encoded mini-filter
 *
 * Metadata layout (M + C bits total): unified unary vector.
 *   - Mini-bucket k with s_k elements is encoded as s_k one-bits followed
 *     by one zero separator. Total one-bits = current element count.
 *   - Exactly M zero separators exist (one per mini-bucket).
 *   - Remaining (C - count) bits are zero padding.
 *   - Total bits = M (separators) + count (one-bits) + (C - count) (padding)
 *                = M + C.
 *
 * Elements are stored contiguously in mini-bucket order after the metadata.
 * The position of the (m-1)-th zero gives the cumulative count of elements
 * in mini-buckets 0..m-1, enabling O(1) mini-bucket start computation.
 * ============================================================================
 */

/* Like front_max_pair but with an explicit runtime element-region offset. */
static bool front_max_pair_from_view(const uint8_t *bucket,
                                     const bcf_bucket_view_t *view, uint32_t M,
                                     uint32_t element_bits,
                                     uint32_t data_bit_offset,
                                     uint32_t bucket_bytes, uint32_t *max_m,
                                     uint32_t *max_r) {
  if (view->count == 0) {
    *max_m = 0;
    if (max_r != NULL)
      *max_r = 0;
    return false;
  }

  const bcf_meta_view_t *meta = &view->metadata;
  bool has_max_m = bcf_bucket_view_max_m(view, max_m);
  assert(has_max_m);
  (void)has_max_m;
  assert(*max_m < M);

  uint32_t start = bcf_bucket_view_start(view, *max_m, M);
  if (max_r != NULL) {
    *max_r = 0;
    for (uint32_t i = start; i < view->count; ++i) {
      uint32_t value = front_read_element(bucket, meta->bits, i, element_bits,
                                          data_bit_offset, bucket_bytes);
      if (value > *max_r)
        *max_r = value;
    }
  }
  return true;
}

static bool front_max_pair_with_offset(const uint8_t *bucket,
                                       uint32_t meta_bits, uint32_t M,
                                       uint32_t element_bits,
                                       uint32_t data_bit_offset,
                                       uint32_t bucket_bytes, uint32_t *max_m,
                                       uint32_t *max_r) {
  if (meta_bits <= 128) {
    bcf_bucket_view_t bucket_view =
        bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);
    return front_max_pair_from_view(bucket, &bucket_view, M, element_bits,
                                    data_bit_offset, bucket_bytes, max_m,
                                    max_r);
  }
  uint32_t total = bucket_count(bucket, meta_bits, M);
  if (total == 0) {
    *max_m = 0;
    if (max_r != NULL)
      *max_r = 0;
    return false;
  }

  uint32_t m_start;
  uint32_t m_count;
  int m_val = -1;
  for (int k = (int)M - 1; k >= 0; k--) {
    if (front_mini_bucket_count(bucket, meta_bits, (uint32_t)k, M, total) !=
        0) {
      m_val = k;
      break;
    }
  }
  assert(m_val >= 0);
  *max_m = (uint32_t)m_val;
  m_start = front_mini_bucket_start(bucket, meta_bits, *max_m, M);
  m_count = front_mini_bucket_count(bucket, meta_bits, *max_m, M, total);
  if (max_r != NULL) {
    *max_r = 0;
    for (uint32_t i = m_start; i < m_start + m_count; i++) {
      uint32_t elem = front_read_element(bucket, meta_bits, i, element_bits,
                                         data_bit_offset, bucket_bytes);
      if (elem > *max_r) {
        *max_r = elem;
      }
    }
  }
  return true;
}

/* Return the slot index where mini-bucket m's elements start.
 * Per the unary-encoded metadata layout: the (m-1)-th zero in the separator
 * portion gives the cumulative count of elements in mini-buckets 0..m-1.
 * For m == 0, the start is 0 (no preceding mini-buckets).
 * For m >= M, the start is count (all elements belong to mini-buckets < M). */
static inline uint32_t front_mini_bucket_start(const uint8_t *bucket,
                                               uint32_t meta_bits, uint32_t m,
                                               uint32_t M) {
  if (m == 0)
    return 0;
  if (m >= M) {
    /* Beyond separator range — position is after all elements. */
    return bucket_count(bucket, meta_bits, M);
  }
  uint32_t pos =
      meta_find_zero(bucket_meta_const(bucket, meta_bits), meta_bits, m - 1);
  return pos - (m - 1);
}

/* Count elements in mini-bucket k. Since elements are stored in mini-bucket
 * order, count = start(k+1) - start(k). Accepts precomputed total_count
 * to avoid redundant bucket_count() when k+1 == M. */
static inline uint32_t front_mini_bucket_count(const uint8_t *bucket,
                                               uint32_t meta_bits, uint32_t k,
                                               uint32_t M,
                                               uint32_t total_count) {
  if (k >= M)
    return 0;
  uint32_t start = front_mini_bucket_start(bucket, meta_bits, k, M);
  uint32_t end = (k + 1 < M)
                     ? front_mini_bucket_start(bucket, meta_bits, k + 1, M)
                     : total_count;
  return end - start;
}

#ifdef DRAUGR_BCF_TESTING
uint32_t bcf_test_front_mini_bucket_count(const bcf_filter_t *bf,
                                          uint32_t f_idx, uint32_t m_idx) {
  if (bf == NULL || f_idx >= bf->num_front_buckets ||
      m_idx >= bf->cfg.minibuckets)
    return 0;
  const uint8_t *bucket =
      bf->front_buckets + (size_t)f_idx * bf->front_bucket_bytes;
  uint32_t total =
      bucket_count(bucket, bf->front_meta_bits, bf->cfg.minibuckets);
  return front_mini_bucket_count(bucket, bf->front_meta_bits, m_idx,
                                 bf->cfg.minibuckets, total);
}

uint32_t bcf_test_back_mini_bucket_count(const bcf_filter_t *bf, uint32_t b_idx,
                                         uint32_t m_idx) {
  if (bf == NULL || b_idx >= bf->num_back_buckets ||
      m_idx >= bf->cfg.minibuckets)
    return 0;
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b_idx * bf->back_bucket_bytes;
  uint32_t total =
      bucket_count(bucket, bf->back_meta_bits, bf->cfg.minibuckets);
  return back_mini_bucket_count(bucket, bf->back_meta_bits, m_idx,
                                bf->cfg.minibuckets, total);
}
#endif

/* Return the slot index where mini-bucket m's elements start (backyard).
 * Same logic as front_mini_bucket_start. */
static inline uint32_t back_mini_bucket_start(const uint8_t *bucket,
                                              uint32_t meta_bits, uint32_t m,
                                              uint32_t M) {
  if (m == 0)
    return 0;
  if (m >= M) {
    /* Beyond separator range — position is after all elements. */
    return bucket_count(bucket, meta_bits, M);
  }
  uint32_t pos =
      meta_find_zero(bucket_meta_const(bucket, meta_bits), meta_bits, m - 1);
  return pos - (m - 1);
}

/* Count elements in mini-bucket k from unified metadata (backyard).
 * count = start(k+1) - start(k). Accepts precomputed total_count
 * to avoid redundant bucket_count() when k+1 == M. */
static inline uint32_t back_mini_bucket_count(const uint8_t *bucket,
                                              uint32_t meta_bits, uint32_t k,
                                              uint32_t M,
                                              uint32_t total_count) {
  if (k >= M)
    return 0;
  uint32_t start = back_mini_bucket_start(bucket, meta_bits, k, M);
  uint32_t end = (k + 1 < M)
                     ? back_mini_bucket_start(bucket, meta_bits, k + 1, M)
                     : total_count;
  return end - start;
}
/* ============================================================================
 * BCF52T: Padding-bit bucket-local locking
 * ===========================================================================
 *
 * In the always-concurrent BCF52T variant:
 *   - The first padding bit after the unary metadata is the lock bit
 *   - Element storage remains dense and starts at offset zero
 *
 * BCF53 and BCF36 never call these synchronization primitives.
 * ===========================================================================
 */

static inline uint8_t *bcf52t_front_lock_byte(const bcf_filter_t *bf,
                                              uint32_t f) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  return bcf_metadata_lock_ptr(bucket, bf->front_meta_bits);
}

static inline uint8_t *bcf52t_back_lock_byte(const bcf_filter_t *bf,
                                             uint32_t b) {
  uint8_t *bucket = bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  return bcf_metadata_lock_ptr(bucket, bf->back_meta_bits);
}

static inline bool bcf52t_try_acquire_metadata_lock(uint8_t *lock,
                                                     uint8_t mask) {
  /* GCC's generic outlined helper selects LSE at runtime on an LSE host.
   * A720/A520 PMU screening found that forcing inline LSE reduced retired
   * instructions but raised BCF52TX two-thread retry counts and cycles. Keep
   * the generic acquire/release operation rather than add a lock leaf. */
  uint8_t old = __atomic_load_n(lock, __ATOMIC_RELAXED);
  if ((old & mask) != 0u)
    return false;
  uint8_t desired = (uint8_t)(old | mask);
  return __atomic_compare_exchange_n(lock, &old, desired, true,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

#ifdef DRAUGR_BCF_LOCK_BENCHMARK
static _Thread_local bcf_lock_benchmark_stats_t bcf_fixed_lock_benchmark_stats;

void bcf_fixed_lock_benchmark_reset(void) {
  bcf_fixed_lock_benchmark_stats = (bcf_lock_benchmark_stats_t){0};
}

void bcf_fixed_lock_benchmark_read(bcf_lock_benchmark_stats_t *out) {
  if (out != NULL)
    *out = bcf_fixed_lock_benchmark_stats;
}

static inline void bcf_fixed_lock_benchmark_record(unsigned failures) {
  bcf_fixed_lock_benchmark_stats.acquisitions++;
  bcf_fixed_lock_benchmark_stats.failed_acquisitions += failures;
  if (failures > bcf_fixed_lock_benchmark_stats.maximum_failures)
    bcf_fixed_lock_benchmark_stats.maximum_failures = failures;
}
#else
static inline void bcf_fixed_lock_benchmark_record(unsigned failures) {
  (void)failures;
}
#endif

/* One pause/yield per read-CAS failure is deliberate: pinned hot-front
 * measurements found no sufficiently broad tail-latency benefit from bounded
 * exponential backoff. */
static inline void bcf52t_lock_relax(void) {
#if defined(__CBMC__)
  /* PAUSE is only a processor scheduling hint. CBMC models the atomic lock
   * operations themselves, not microarchitectural spin-loop behaviour. */
#elif defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
  __asm__ __volatile__("yield" : : : "memory");
#else
  __asm__ __volatile__("" : : : "memory");
#endif
}

static inline int bcf52t_retry_increment(int retries) {
  /* A lock may stay busy indefinitely; retry accounting must not overflow. */
  return retries < INT_MAX ? retries + 1 : retries;
}

static inline int bcf52t_acquire_metadata_lock(uint8_t *lock, uint8_t mask) {
  int spin = 0;
  for (;;) {
    if (bcf52t_try_acquire_metadata_lock(lock, mask)) {
      bcf_fixed_lock_benchmark_record((unsigned)spin);
      return spin;
    }
    spin = bcf52t_retry_increment(spin);
    bcf52t_lock_relax();
  }
}

#ifdef DRAUGR_BCF_TESTING
int bcf_test_bcf52t_retry_increment(int retries) {
  return bcf52t_retry_increment(retries);
}

bool bcf_test_bcf52t_try_lock_byte(uint8_t *lock, uint8_t mask) {
  return bcf52t_try_acquire_metadata_lock(lock, mask);
}

void bcf_test_bcf52t_unlock_byte(uint8_t *lock, uint8_t mask) {
  (void)__atomic_fetch_and(lock, (uint8_t)~mask, __ATOMIC_RELEASE);
}
#endif

/* Acquire the front bucket's metadata-padding lock bit. */
void bcf52t_lock_front_bucket(bcf_filter_t *bf, uint32_t f) {
  if (f >= bf->num_front_buckets)
    return;
  uint8_t *slot = bcf52t_front_lock_byte(bf, f);
  (void)bcf52t_acquire_metadata_lock(
      slot, bcf_metadata_padding_mask(bf->front_meta_bits));
}

/* Release the front bucket's metadata-padding lock bit. */
void bcf52t_unlock_front_bucket(bcf_filter_t *bf, uint32_t f) {
  if (f >= bf->num_front_buckets)
    return;

  uint8_t *slot = bcf52t_front_lock_byte(bf, f);
  (void)__atomic_fetch_and(
      slot, (uint8_t)~bcf_metadata_padding_mask(bf->front_meta_bits),
      __ATOMIC_RELEASE);
}

/* Acquire the back bucket's metadata-padding lock bit.
 * Requires the BCF52T geometry. */
void bcf52t_lock_back_bucket(bcf_filter_t *bf, uint32_t b) {
  if (b >= bf->num_back_buckets)
    return;
  uint8_t *slot = bcf52t_back_lock_byte(bf, b);
  (void)bcf52t_acquire_metadata_lock(
      slot, bcf_metadata_padding_mask(bf->back_meta_bits));
}

/* Release the back bucket's metadata-padding lock bit. */
void bcf52t_unlock_back_bucket(bcf_filter_t *bf, uint32_t b) {
  if (b >= bf->num_back_buckets)
    return;

  uint8_t *slot = bcf52t_back_lock_byte(bf, b);
  (void)__atomic_fetch_and(
      slot, (uint8_t)~bcf_metadata_padding_mask(bf->back_meta_bits),
      __ATOMIC_RELEASE);
}

/* Only BCF52T has the in-bucket lock bit described by the paper. */
static inline void bcf52t_lock_front_for_operation(bcf_filter_t *bf,
                                                   uint32_t f) {
  /* Internal fixed-profile callers have already validated the bucket index.
   * Both published BCF52T metadata widths end at bit seven of their final
   * logical byte, so the following padding bit is bit seven in that byte. */
  _Static_assert((BCF52T_META_BITS & 7u) == 7u,
                 "BCF52T front lock must follow bit 102");
  uint8_t *slot = bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES +
                  (BCF52T_META_BITS >> 3u);
  (void)bcf52t_acquire_metadata_lock(slot, UINT8_C(0x80));
}

static inline void bcf52t_unlock_front_for_operation(bcf_filter_t *bf,
                                                     uint32_t f) {
  uint8_t *slot = bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES +
                  (BCF52T_META_BITS >> 3u);
  (void)__atomic_fetch_and(slot, UINT8_C(0x7f), __ATOMIC_RELEASE);
}

static inline void bcf52t_lock_back_for_operation(bcf_filter_t *bf,
                                                  uint32_t b) {
  enum { BCF52T_BACK_META_BITS = BCF52T_M + BCF52T_BACK_CAPACITY };
  _Static_assert((BCF52T_BACK_META_BITS & 7u) == 7u,
                 "BCF52T backyard lock must follow bit 86");
  uint8_t *slot = bf->back_buckets + (size_t)b * BCF52T_BUCKET_BYTES +
                  (BCF52T_BACK_META_BITS >> 3u);
  (void)bcf52t_acquire_metadata_lock(slot, UINT8_C(0x80));
}

static inline void bcf52t_unlock_back_for_operation(bcf_filter_t *bf,
                                                    uint32_t b) {
  enum { BCF52T_BACK_META_BITS = BCF52T_M + BCF52T_BACK_CAPACITY };
  uint8_t *slot = bf->back_buckets + (size_t)b * BCF52T_BUCKET_BYTES +
                  (BCF52T_BACK_META_BITS >> 3u);
  (void)__atomic_fetch_and(slot, UINT8_C(0x7f), __ATOMIC_RELEASE);
}
bcf_err_t bcf_internal_insert_unlocked(bcf_filter_t *bf, uint64_t fingerprint);
bool bcf_internal_lookup_unlocked(const bcf_filter_t *bf, uint64_t fingerprint);
bcf_err_t bcf_internal_delete_unlocked(bcf_filter_t *bf, uint64_t fingerprint);
static bcf_err_t bcf_internal_insert_bcf53_base(bcf_filter_t *bf, uint32_t f,
                                                uint32_t m, uint32_t r);
static bcf_err_t bcf_internal_insert_bcf36_base(bcf_filter_t *bf, uint32_t f,
                                                uint32_t m, uint32_t r);
static bcf_err_t bcf_internal_insert_bcf52t_base(bcf_filter_t *bf, uint32_t f,
                                                 uint32_t m, uint32_t r);
static bcf_err_t bcf_internal_insert_bcf52t_base_with_view(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    const bcf_bucket_view_t *precomputed_view);
bcf_err_t bcf_internal_insert_decoded(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                      uint32_t r);
bool bcf_internal_lookup_decoded(const bcf_filter_t *bf, uint32_t f,
                                 uint32_t m, uint32_t r);

/* Fixed front-prefix invariant (Draugr refinement):
 *
 * For a front bucket with n records mapping to it, the front stores the
 * lexicographically smallest min(n, front_capacity) (mini-bucket, remainder)
 * copies. Remaining copies reside in one of that front bucket's two CRUMB
 * backyards. Equal pairs are interchangeable copies.
 *
 * Consequently, for a full front: insertion retains an incoming pair iff it
 * is no greater than the current maximum pair; a lookup miss may reach a
 * backyard iff its pair is no smaller than that maximum; and deletion
 * promotes the least CRUMB-owned backyard pair. This deterministic refinement
 * realizes the paper's theoretical smallest-fingerprint prefix property more
 * precisely than its mini-bucket-only operational boundary.
 *
 * The equal-mini-bucket remainder comparison is intentional: a paired
 * ablation of that query gate alone confirmed that below-frontier misses take
 * the same absent result without the otherwise possible backyard probes.
 *
 * Generic and profile-specialized fixed front operations below preserve this
 * invariant. */
static mini_insert_result_t mini_filter_insert_with_view(
    uint8_t *bucket, uint32_t meta_bits, uint32_t M, uint32_t capacity,
    uint32_t element_bits, uint32_t rem_bits, uint32_t m, uint32_t remainder,
    uint32_t bucket_bytes, uint32_t precomputed_count,
    uint32_t data_bit_offset, const bcf_bucket_view_t *precomputed_view) {
  (void)element_bits;
  (void)rem_bits;
  uint8_t *meta = bucket_meta(bucket, meta_bits);
  bcf_bucket_view_t view;
  bool have_view = meta_bits <= 128;
  if (have_view)
    view = precomputed_view != NULL
               ? *precomputed_view
               : bcf_bucket_view_load(meta, meta_bits);

  /* Total element count = position of (M-1)-th zero minus (M-1).
   * Skip parsing if caller already computed it (precomputed_count !=
 * UINT32_MAX). UINT32_MAX is used as sentinel because count can never be that
 * large. */
  uint32_t count = precomputed_count != UINT32_MAX
                       ? precomputed_count
                       : (have_view ? view.count
                                    : bucket_count(bucket, meta_bits, M));
#ifdef DRAUGR_BCF_TESTING
  if (have_view)
    assert(count == view.count);
#endif

  if (count < capacity) {
    /* Bucket not full: insert element at position for mini-bucket m.
     * insert_pos = cumulative count through mini-buckets 0..m-1. */
    uint32_t insert_pos, zero_pos;
    if (have_view && m != 0u) {
      uint32_t previous_zero;
      bcf_meta_view_find_adjacent_zeros(&view.metadata, m - 1u,
                                        &previous_zero, &zero_pos);
      insert_pos = previous_zero - (m - 1u);
    } else if (have_view) {
      insert_pos = 0u;
      zero_pos = bcf_meta_view_find_zero(&view.metadata, 0u);
    } else {
      insert_pos = front_mini_bucket_start(bucket, meta_bits, m, M);
      zero_pos = meta_find_zero(meta, meta_bits, m);
    }

    /* Shift existing elements from insert_pos to count-1 right by one.
     * Byte-aligned records use memmove; packed records move in wide chunks. */
    {
      uint8_t *rem_base = remainder_region_base(bucket, meta_bits);
      assert((data_bit_offset & 7u) == 0 &&
             "element shifts require byte-aligned data_bit_offset");
      uint8_t *rem = (uint8_t *)(rem_base + (data_bit_offset >> 3));
      if (element_bits % 8 == 0) {
        /* Byte-aligned: use memmove for optimal block shift.
         * Element indices are absolute from offset-start. */
        bcf_shift_elements_right(rem, element_bits, capacity, insert_pos,
                                 count - insert_pos);
      } else {
        uint32_t payload_bits =
            (bucket_bytes - (uint32_t)meta_byte_width(meta_bits)) * 8u;
        packed_shift_right(rem_base, payload_bits,
                           data_bit_offset + insert_pos * element_bits,
                           data_bit_offset + count * element_bits,
                           element_bits);
      }
    }

    /* Write new element at insert_pos — store remainder only, per paper. */
    front_write_element(bucket, meta_bits, insert_pos, remainder, element_bits,
                        data_bit_offset, bucket_bytes);

    /* Update metadata: insert a 1 just before zero m to increase s_m by 1. */
    meta_insert_one_mini(meta, meta_bits, zero_pos);

    mini_insert_result_t res = {.evict_m = -1, .evict_r = 0};
    return res;
  }

  /* Apply the fixed front-prefix invariant. */
  uint32_t max_m, max_r;
  bool has_max = have_view
                     ? front_max_pair_from_view(
                           bucket, &view, M, element_bits, data_bit_offset,
                           bucket_bytes, &max_m, &max_r)
                     : front_max_pair_with_offset(
                           bucket, meta_bits, M, element_bits, data_bit_offset,
                           bucket_bytes, &max_m, &max_r);
  if (!has_max) {
    /* No valid max_m found — should not happen in practice */
    mini_insert_result_t res = {.evict_m = (int)m, .evict_r = remainder};
    return res;
  }

  /* Pair lies above the full-front frontier; leave it in the backyard. */
  if (m > max_m) {
    mini_insert_result_t res = {.evict_m = (int)m, .evict_r = remainder};
    return res;
  }

  /* Pair lies above the terminal-mini-bucket frontier. */
  if (m == max_m && remainder > max_r) {
    mini_insert_result_t res = {.evict_m = (int)m, .evict_r = remainder};
    return res;
  }

  /* Pair belongs in the front prefix; evict one maximum copy. */
  uint32_t max_start, max_count;
  if (have_view)
    bcf_bucket_view_range(&view, max_m, M, &max_start, &max_count);
  else {
    max_start = front_mini_bucket_start(bucket, meta_bits, max_m, M);
    max_count =
        front_mini_bucket_count(bucket, meta_bits, max_m, M, count);
  }

  /* Find the last occurrence of max_r within max_m. The choice is
   * deterministic and preserves duplicate multiplicity. */
  uint32_t evict_idx = max_start;
  for (uint32_t i = max_start; i < max_start + max_count; i++) {
    uint32_t elem = front_read_element(bucket, meta_bits, i, element_bits,
                                       data_bit_offset, bucket_bytes);
    if (elem == max_r) {
      evict_idx = i; // Keep updating to get last occurrence
    }
  }

  /* Remove the 1 just before zero max_m to decrease s_{max_m} by 1. */
  uint32_t zero_pos = have_view
                          ? bcf_meta_view_find_zero(&view.metadata, max_m)
                          : meta_find_zero(meta, meta_bits, max_m);
#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("generic_front_eviction", "front", 0, bucket,
                           meta_bits, M, max_m, zero_pos);
#endif
  meta_remove_one_mini(meta, meta_bits, zero_pos);

  /* Removing the lexicographic maximum and inserting an earlier prefix
   * element can be committed as one shift between the two positions. */
  if (have_view)
    view = bcf_bucket_view_load(meta, meta_bits);
  uint32_t insert_pos = have_view ? bcf_bucket_view_start(&view, m, M)
                                  : front_mini_bucket_start(bucket, meta_bits,
                                                            m, M);
  assert(insert_pos <= evict_idx);
  {
    uint8_t *rem_base = remainder_region_base(bucket, meta_bits);
    assert((data_bit_offset & 7u) == 0 &&
           "element shifts require byte-aligned data_bit_offset");
    uint8_t *rem = (uint8_t *)(rem_base + (data_bit_offset >> 3));
    if (element_bits % 8 == 0) {
      /* Removing the maximum and inserting an earlier prefix element has the
       * net effect of shifting only [insert_pos, evict_idx) right. */
      bcf_shift_elements_right(rem, element_bits, capacity, insert_pos,
                               evict_idx - insert_pos);
    } else {
      uint32_t payload_bits =
          (bucket_bytes - (uint32_t)meta_byte_width(meta_bits)) * 8u;
      packed_shift_right(rem_base, payload_bits,
                         data_bit_offset + insert_pos * element_bits,
                         data_bit_offset + evict_idx * element_bits,
                         element_bits);
    }
  }
  /* Write new element at insert_pos — store remainder only, per paper. */
  front_write_element(bucket, meta_bits, insert_pos, remainder, element_bits,
                      data_bit_offset, bucket_bytes);

  /* Update metadata: insert a 1 just before zero m to increase s_m by 1. */
  zero_pos = have_view ? bcf_meta_view_find_zero(&view.metadata, m)
                       : meta_find_zero(meta, meta_bits, m);
  meta_insert_one_mini(meta, meta_bits, zero_pos);

  mini_insert_result_t res = {.evict_m = (int)max_m, .evict_r = max_r};
  return res;
}

BCF_TEST_VISIBLE mini_insert_result_t
mini_filter_insert(uint8_t *bucket, uint32_t meta_bits, uint32_t M,
                   uint32_t capacity, uint32_t element_bits, uint32_t rem_bits,
                   uint32_t m, uint32_t remainder, uint32_t bucket_bytes,
                   uint32_t precomputed_count, uint32_t data_bit_offset) {
  return mini_filter_insert_with_view(
      bucket, meta_bits, M, capacity, element_bits, rem_bits, m, remainder,
      bucket_bytes, precomputed_count, data_bit_offset, NULL);
}

/* Query for a remainder in mini-bucket m.
 * Returns BCF_PRESENT, BCF_POTENTIAL_BACKYARD, or BCF_ABSENT.
 * Per paper: scan only slots belonging to mini-bucket m (range from
 * front_mini_bucket_start to start + count).
 *
 * A full-front miss is classified under the fixed front-prefix invariant. */
static bcf_query_result_t
mini_filter_query(const uint8_t *bucket, uint32_t meta_bits, uint32_t M,
                  uint32_t capacity, uint32_t element_bits, uint32_t rem_bits,
                  uint32_t m, uint32_t remainder, uint32_t bucket_bytes,
                  uint32_t data_bit_offset) {
  (void)element_bits;
  (void)rem_bits;
  bcf_bucket_view_t view;
  bool have_view = meta_bits <= 128;
  uint32_t count;
  if (have_view) {
    view = bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);
    count = view.count;
  } else {
    count = bucket_count(bucket, meta_bits, M);
  }

  /* Compute m_start and m_count once for both quick-rejection and scan.
   * */
  uint32_t m_start, m_count;
  if (have_view)
    bcf_bucket_view_range(&view, m, M, &m_start, &m_count);
  else {
    m_start = front_mini_bucket_start(bucket, meta_bits, m, M);
    m_count = front_mini_bucket_count(bucket, meta_bits, m, M, count);
  }

  /* Step 1: Scan the target mini-bucket range. If found, return PRESENT.
   * data_bit_offset must be passed through for all scan paths below.
   * Note: The AVX fast-path is safe only when data_bit_offset == 0,
   * because the bit-mask logic assumes slot-0 maps to physical
   * remainders-start. When data_bit_offset > 0, all accesses go through scalar
   * path only. */
  for (uint32_t i = m_start; i < m_start + m_count; i++) {
    uint32_t elem = front_read_element(bucket, meta_bits, i, element_bits,
                                       data_bit_offset, bucket_bytes);
    if (elem == remainder) {
      return BCF_PRESENT;
    }
  }

  /* Step 2: Not found in target mini-bucket. Apply prefix-pruning rules.
   * If the bucket is not full, no overflow is possible — return ABSENT. */
  if (count < capacity) {
    return BCF_ABSENT;
  }

  /* Metadata alone gives the maximum mini-bucket. Only an equal-m query
   * needs to scan that run for its remainder frontier.
   *
   * A one-off AArch64 screen at 75% normalized occupancy, using identical
   * insertion state for exact and coarse routing, avoided 725--2,777
   * distinct backyard accesses per million 50/50 lookups (1,501--5,630 for
   * all-negative mixes and none for all-positive mixes). Timings varied by
   * profile and working-set size, so this is routing evidence, not a
   * universal throughput claim. The raw F6 screen artifacts were kept in an
   * ignored local directory and are not retained in this checkout. */
  uint32_t max_m;
  bool has_max = have_view
                     ? bcf_bucket_view_max_m(&view, &max_m)
                     : front_max_pair_with_offset(
                           bucket, meta_bits, M, element_bits, data_bit_offset,
                           bucket_bytes, &max_m, NULL);
  if (!has_max) {
    /* Empty bucket — shouldn't reach here since count >= capacity, but
     * handle defensively. */
    return BCF_ABSENT;
  }

  /* Classify this full-front miss under the fixed front-prefix invariant. */
  if (m > max_m)
    return BCF_POTENTIAL_BACKYARD;
  if (m < max_m)
    return BCF_ABSENT;

  BCF_TEST_EVENT(query_max_r_scan);
  uint32_t max_r;
  has_max = have_view
                ? front_max_pair_from_view(bucket, &view, M, element_bits,
                                           data_bit_offset, bucket_bytes,
                                           &max_m, &max_r)
                : front_max_pair_with_offset(bucket, meta_bits, M,
                                             element_bits, data_bit_offset,
                                             bucket_bytes, &max_m, &max_r);
  return has_max && remainder >= max_r ? BCF_POTENTIAL_BACKYARD : BCF_ABSENT;
}

/* Delete a remainder from mini-bucket m, maintaining mini-bucket ordering.
 * Uses unified (M+C)-bit unary-encoded metadata layout.
 * Returns true if deleted, false if not found. */
static bool mini_filter_delete_with_view(
    uint8_t *bucket, uint32_t meta_bits, uint32_t M, uint32_t capacity,
    uint32_t element_bits, uint32_t rem_bits, uint32_t m,
    uint32_t remainder, uint32_t bucket_bytes, uint32_t data_bit_offset,
    const bcf_bucket_view_t *precomputed_view) {
  (void)capacity;
  (void)element_bits;
  (void)rem_bits;
  uint8_t *meta = bucket_meta(bucket, meta_bits);
  bcf_bucket_view_t view;
  bool have_view = meta_bits <= 128;
  uint32_t count;
  if (have_view) {
    view = precomputed_view != NULL
               ? *precomputed_view
               : bcf_bucket_view_load(meta, meta_bits);
    count = view.count;
  } else {
    count = bucket_count(bucket, meta_bits, M);
  }

  /* Find the start and count of mini-bucket m.
   * */
  uint32_t m_start, m_count;
  if (have_view)
    bcf_bucket_view_range(&view, m, M, &m_start, &m_count);
  else {
    m_start = front_mini_bucket_start(bucket, meta_bits, m, M);
    m_count = front_mini_bucket_count(bucket, meta_bits, m, M, count);
  }
  if (m_count == 0) {
    return false;
  }

  /* Scan within mini-bucket m's range for matching remainder.
   * read helper respects data_bit_offset via bits_get. */
  int found_idx = -1;
  for (uint32_t i = m_start; i < m_start + m_count; i++) {
    uint32_t elem = front_read_element(bucket, meta_bits, i, element_bits,
                                       data_bit_offset, bucket_bytes);
    if (elem == remainder) {
      found_idx = (int)i;
      break;
    }
  }
  if (found_idx < 0)
    return false;

  /* Shift elements from found_idx+1 to count-1 left by one. */
  {
    uint8_t *rem_base = remainder_region_base(bucket, meta_bits);
    assert((data_bit_offset & 7u) == 0 &&
           "element shifts require byte-aligned data_bit_offset");
    uint8_t *rem = (uint8_t *)(rem_base + (data_bit_offset >> 3));
    if (element_bits % 8 == 0) {
      /* Byte-aligned: use memmove for optimal block shift.
       * Element indices are absolute from offset-start. */
      bcf_shift_elements_left(rem, element_bits, capacity,
                              (uint32_t)found_idx,
                              count - 1u - (uint32_t)found_idx);
    } else {
      uint32_t payload_bits =
          (bucket_bytes - (uint32_t)meta_byte_width(meta_bits)) * 8u;
      packed_shift_left(rem_base, payload_bits,
                        data_bit_offset +
                            ((uint32_t)found_idx + 1u) * element_bits,
                        data_bit_offset + count * element_bits, element_bits);
    }
  }

  /* Update metadata: remove the 1 just before zero m to decrease s_m by 1. */
  uint32_t zero_pos = have_view
                          ? bcf_meta_view_find_zero(&view.metadata, m)
                          : meta_find_zero(meta, meta_bits, m);
#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("generic_front_delete", "front", 0, bucket,
                           meta_bits, M, m, zero_pos);
#endif
  meta_remove_one_mini(meta, meta_bits, zero_pos);

  return true;
}

BCF_TEST_VISIBLE bool mini_filter_delete(uint8_t *bucket, uint32_t meta_bits, uint32_t M,
                        uint32_t capacity, uint32_t element_bits,
                        uint32_t rem_bits, uint32_t m, uint32_t remainder,
                        uint32_t bucket_bytes, uint32_t data_bit_offset) {
  return mini_filter_delete_with_view(
      bucket, meta_bits, M, capacity, element_bits, rem_bits, m, remainder,
      bucket_bytes, data_bit_offset, NULL);
}

/* ============================================================================
 * BCF53-specialized front delete (scalar, no AVX)
 *
 * Hand-optimized for BCF53 layout:
 *   - M == 53, element_bits == 8, meta_bits == 104
 *   - Remainder array is byte-aligned (8 bits/element)
 *   - Uses one bounded cache-line move for the remainder shift
 *
 * Differential tests require the same observable result as the generic
 * mini_filter_delete().
 * ============================================================================
 */

static bool mini_filter_delete_bcf53_front_scalar_with_view(
    uint8_t *restrict bucket, uint32_t m, uint32_t remainder,
    uint32_t bucket_bytes, uint32_t data_bit_offset,
    const bcf_bucket_view_t *restrict precomputed_view) {
  const uint8_t *rem_base =
      remainder_region_base_const(bucket, BCF53_META_BITS);
  /* BCF53 constants */
  const uint32_t meta_bits = BCF53_META_BITS; /* 104 */

  (void)bucket_bytes; /* unused - BCF53 uses byte-aligned remainders */
  uint8_t *meta = bucket_meta(bucket, meta_bits);
  bcf_bucket_view_t loaded_view;
  if (precomputed_view == NULL) {
    loaded_view = bcf_bucket_view_load(meta, meta_bits);
    precomputed_view = &loaded_view;
  }
  uint32_t count = precomputed_view->count;

  /* Find the run and retain its closing delimiter for metadata removal.
   * */
  uint32_t zero_pos;
  uint32_t m_start = bcf_bucket_view_insert_position(
      precomputed_view, m, &zero_pos);
  uint32_t m_count = (zero_pos - m) - m_start;
  if (m_count == 0) {
    return false;
  }

  /* Scan byte remainders directly for matching value.
   * */
  assert((data_bit_offset & 7u) == 0 &&
         "BCF53 path requires byte-aligned data_bit_offset");
  { /* Scan phase: read-only access to byte remainders */
    const uint8_t *rem = rem_base + (data_bit_offset >> 3);
    int found_idx_local = -1;
    for (uint32_t i = m_start; i < m_start + m_count; i++) {
      if (rem[i] == (uint8_t)remainder) {
        found_idx_local = (int)i;
        break;
      }
    }
    if (found_idx_local < 0)
      return false;

    /* Shift elements from found_idx+1 to count-1 left by one using memmove.
     * Element is byte-aligned (8 bits), so one bounded memmove closes the
     * gap directly.
     * Element indices are absolute from offset-start. */
    uint8_t *rem_mut = (uint8_t *)(rem_base + (data_bit_offset >> 3));
    memmove(rem_mut + (uint32_t)found_idx_local,
            rem_mut + (uint32_t)found_idx_local + 1u,
            count - 1u - (uint32_t)found_idx_local);
  }

  /* Update metadata: remove the 1 just before zero m to decrease s_m by 1. */
#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("bcf53_front_delete", "front", 0, bucket, meta_bits,
                           BCF53_M, m, zero_pos);
#endif
  meta_remove_one_mini(meta, meta_bits, zero_pos);

  return true;
}

BCF_TEST_VISIBLE bool mini_filter_delete_bcf53_front_scalar(uint8_t *bucket, uint32_t m,
                                           uint32_t remainder,
                                           uint32_t bucket_bytes,
                                           uint32_t data_bit_offset) {
  return mini_filter_delete_bcf53_front_scalar_with_view(
      bucket, m, remainder, bucket_bytes, data_bit_offset, NULL);
}

/* BCF52T has the same byte-aligned front remainder representation as BCF53,
 * but its final metadata byte also contains the bucket lock.  Keep its direct
 * deletion kernel separate so the logical metadata shift continues through
 * the lock-preserving 103-bit commit. */
static bool mini_filter_delete_bcf52t_front_with_view(
    uint8_t *restrict bucket, uint32_t m, uint32_t remainder,
    const bcf_bucket_view_t *restrict precomputed_view) {
  uint8_t *meta = bucket_meta(bucket, BCF52T_META_BITS);
  bcf_bucket_view_t loaded_view;
  if (precomputed_view == NULL) {
    loaded_view = bcf_bucket_view_load(meta, BCF52T_META_BITS);
    precomputed_view = &loaded_view;
  }

  uint32_t zero_pos;
#if defined(__aarch64__) && !defined(__CBMC__)
  uint32_t start = bcf_front_delete_position_residual(
      precomputed_view, m, BCF52T_M, &zero_pos);
#else
  uint32_t start = bcf_bucket_view_insert_position(precomputed_view, m,
                                                   &zero_pos);
#endif
  uint32_t run_count = (zero_pos - m) - start;
  if (run_count == 0u)
    return false;

  uint8_t *payload = remainder_region_base(bucket, BCF52T_META_BITS);
  uint32_t found = start;
  while (found < start + run_count &&
         payload[found] != (uint8_t)remainder)
    ++found;
  if (found == start + run_count)
    return false;

  memmove(payload + found, payload + found + 1u,
          precomputed_view->count - found - 1u);
#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("bcf52t_front_delete", "front", 0, bucket,
                           BCF52T_META_BITS, BCF52T_M, m, zero_pos);
#endif
  meta_remove_one103_locked(meta, zero_pos);
  return true;
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH)
static __attribute__((target("avx512f,avx512bw,bmi2"))) bool
mini_filter_delete_bcf52t_front_payload_first(
    uint8_t *bucket, uint32_t m, uint32_t remainder,
    const bcf_bucket_view_t *view) {
  assert(view != NULL && view->count < BCF52T_FRONT_CAPACITY);
  /* Only the payload is vector-readable: byte 12 is accessed atomically by
   * lock waiters even while this operation owns the front lock. */
  uint8_t *payload = bucket + 13u;
  const __m512i image = _mm512_maskz_loadu_epi8(
      (__mmask64)bcf_low_mask64(51u), (const void *)payload);
  /* Paired AMD 9600X PMU trials of bounded-mask/compare scheduling and
   * protected-snapshot commit reuse did not improve complete deletion and
   * slightly worsened churn. Keep this mask and the atomic-byte writer. */
  /* A two-deposit first-candidate certificate passed held-lock image tests,
   * but 20 paired trials saved only 0.5% complete-delete cycles with an
   * interval crossing neutrality. Retain the clipped ascending traversal;
   * BCF53's measured certificate gain did not establish a T-path gain. */
  uint64_t matches = (uint64_t)_mm512_cmpeq_epi8_mask(
      image, _mm512_set1_epi8((char)remainder)) &
      bcf_low_mask64(view->count);
  const uint32_t low_count =
      (uint32_t)__builtin_popcountll(view->metadata.lo);
  while (matches != 0u) {
    const uint32_t index = (uint32_t)__builtin_ctzll(matches);
    const uint32_t position = index < low_count
        ? (uint32_t)__builtin_ctzll(
              _pdep_u64(UINT64_C(1) << index, view->metadata.lo))
        : 64u + (uint32_t)__builtin_ctzll(_pdep_u64(
              UINT64_C(1) << (index - low_count), view->metadata.hi));
    const uint32_t owner = position - index;
    if (owner == m) {
      /* Rotate the protected payload image across 128-bit lanes and blend
       * only [index,count-1). The fixed 51-byte store excludes the atomic
       * lock byte and preserves inactive values. Twenty paired AMD 9600X
       * trials saved 12--13% complete-delete and 1.7--1.8% churn cycles.
       * A variable store mask cost 1.4% churn; normalized run selection
       * cost 9--11% complete deletion. Retain this fixed store shape and
       * the payload-first search with its lock-preserving metadata writer. */
      const __m512i next_lane = _mm512_shuffle_i64x2(image, image, 0x39);
      const __m512i shifted = _mm512_alignr_epi8(next_lane, image, 1);
      const uint64_t moved = bcf_low_mask64(view->count - 1u) &
                             (UINT64_MAX << index);
      const __m512i updated = _mm512_mask_mov_epi8(image, (__mmask64)moved,
                                                 shifted);
      _mm512_mask_storeu_epi8(payload, (__mmask64)bcf_low_mask64(51u), updated);
      /* Any one in this unary run yields the same logical image. The
       * existing writer preserves the atomic lock bit and inactive payload. */
      meta_remove_one103_locked(bucket, position + 1u);
      return true;
    }
    if (owner > m)
      break;
    matches &= matches - UINT64_C(1);
  }
  return false;
}
#endif

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH)
static bool (*g_bcf52t_partial_delete)(
    uint8_t *, uint32_t, uint32_t, const bcf_bucket_view_t *);
#endif

#ifdef DRAUGR_BCF_TESTING
bool bcf_test_delete_two_word_front(uint8_t bucket[64], uint32_t minis,
                                    uint32_t m, uint32_t remainder) {
  if (minis == BCF53_M)
    return mini_filter_delete_bcf53_front_scalar_with_view(
        bucket, m, remainder, 64u, 0u, NULL);
  assert(minis == BCF52T_M);
  return mini_filter_delete_bcf52t_front_with_view(bucket, m, remainder, NULL);
}

bool bcf_test_delete_bcf52t_front_scalar(
    uint8_t bucket[BCF52T_BUCKET_BYTES], uint32_t m, uint32_t remainder) {
  return mini_filter_delete_bcf52t_front_with_view(bucket, m, remainder, NULL);
}

bool bcf_test_delete_bcf52t_front_selected(
    uint8_t bucket[BCF52T_BUCKET_BYTES], uint32_t m, uint32_t remainder) {
  const bcf_bucket_view_t view = bcf_bucket_view_load(bucket, BCF52T_META_BITS);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH)
  if (g_bcf52t_partial_delete != NULL)
    return g_bcf52t_partial_delete(bucket, m, remainder, &view);
#endif
  return mini_filter_delete_bcf52t_front_with_view(bucket, m, remainder, &view);
}
#endif

/* ============================================================================
 * BCF36-specialized front delete (scalar, no AVX)
 *
 * Hand-optimized for BCF36 layout:
 *   - M == 36, element_bits == 16, meta_bits == 64
 *   - Remainder array uses the paper's 16-bit elements
 *   - Uses overlap-safe byte moves for the aligned remainder array
 *
 * Differential tests require the same observable result as the generic
 * mini_filter_delete().
 * ============================================================================
 */

static bool mini_filter_delete_bcf36_front_scalar_with_view(
    uint8_t *bucket, uint32_t m, uint32_t remainder, uint32_t bucket_bytes,
    uint32_t data_bit_offset, const bcf_bucket_view_t *precomputed_view) {
  /* BCF36 constants */
  const uint32_t meta_bits = 64; /* BCF36_META_BITS */

  (void)bucket_bytes;
  uint8_t *meta = bucket_meta(bucket, meta_bits);
  uint64_t metadata;
  uint32_t count;
  if (precomputed_view == NULL) {
    metadata = bcf_load_metadata_le64(meta);
    count = (uint32_t)__builtin_popcountll(metadata);
  } else {
    metadata = precomputed_view->metadata.lo;
    count = precomputed_view->count;
  }

  /* Select the two adjacent delimiters together and retain m's delimiter for
   * the metadata deletion below. */
  uint32_t m_start, m_count, zero_pos;
  if (m == 0u) {
    m_start = 0u;
    zero_pos = bcf_meta64_find_zero(metadata, 0u);
    m_count = zero_pos;
  } else {
    uint32_t previous_zero;
    bcf36_delete_pair(metadata, m - 1u, &previous_zero, &zero_pos);
    m_start = previous_zero - (m - 1u);
    m_count = (zero_pos - m) - m_start;
  }
  if (m_count == 0) {
    return false;
  }

  /* Scan the byte-aligned little-endian 16-bit remainder array directly. */
  assert((data_bit_offset & 7u) == 0);
  uint8_t *rem = bucket + (meta_bits >> 3) + (data_bit_offset >> 3);
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_METADATA_ENTRY)
  bcf_cbmc_arm_metadata_run(bucket, rem, m, BCF36_M, meta_bits, BCF36_REM_BITS,
                            m_start, m_count);
  return false;
#endif
  int found_idx = -1;
  for (uint32_t i = m_start; i < m_start + m_count; i++) {
    uint32_t elem = bcf_load_le16(rem + (size_t)i * 2u);
    if (elem == remainder) {
      found_idx = (int)i;
      break;
    }
  }
  if (found_idx < 0)
    return false;

  /* Close the aligned uint16_t gap without touching metadata. */
  memmove(rem + (size_t)(uint32_t)found_idx * 2u,
          rem + (size_t)((uint32_t)found_idx + 1u) * 2u,
          (size_t)(count - 1u - (uint32_t)found_idx) * 2u);

  /* Update metadata: remove the 1 just before zero m to decrease s_m by 1. */
#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("bcf36_front_delete", "front", 0, bucket, meta_bits,
                           BCF36_M, m, zero_pos);
#endif
  meta_remove_one64(meta, zero_pos);

  return true;
}

BCF_TEST_VISIBLE bool mini_filter_delete_bcf36_front_scalar(uint8_t *bucket, uint32_t m,
                                           uint32_t remainder,
                                           uint32_t bucket_bytes,
                                           uint32_t data_bit_offset) {
  return mini_filter_delete_bcf36_front_scalar_with_view(
      bucket, m, remainder, bucket_bytes, data_bit_offset, NULL);
}

/* Insert a unary one at the run start. For a full front, shifting the
 * suffix moves the last one onto its following separator. Clear that
 * bit to evict the terminal copy in the same edit. A partial insertion
 * passes the metadata width as terminal_zero and drops no bit. */
static inline __attribute__((always_inline)) void front_insert_from_view(
    uint8_t *meta, const bcf_bucket_view_t *view, uint32_t bits,
    uint32_t insert, uint32_t terminal_zero) {
  assert(insert + 1u < terminal_zero && terminal_zero <= bits);
#if BCF_USE_UINT128
  uint64_t lo = view->metadata.lo, hi = view->metadata.hi;
  if (insert < 64u) {
    hi = (hi << 1u) | (lo >> 63u);
    const uint64_t lower = bcf_low_mask64(insert);
    lo = (lo & lower) | ((lo << 1u) & ~lower) | (UINT64_C(1) << insert);
  } else {
    const uint32_t pos = insert - 64u;
    const uint64_t lower = bcf_low_mask64(pos);
    hi = (hi & lower) | ((hi << 1u) & ~lower) | (UINT64_C(1) << pos);
  }
  if (terminal_zero < 64u)
    lo ^= UINT64_C(1) << terminal_zero;
  else if (terminal_zero < bits)
    hi ^= UINT64_C(1) << (terminal_zero - 64u);
  bcf_store_metadata_le64(meta, lo);
  if (bits == BCF52T_META_BITS)
    meta_store_high39_locked(meta, hi);
  else if (bits == BCF53_META_BITS)
    bcf_store_le40(meta + 8u, hi);
#else
  (void)view;
  if (terminal_zero < bits)
    meta_remove_one_scalar(meta, bits, terminal_zero);
  meta_insert_one_scalar(meta, bits, insert);
#endif
}

/* ============================================================================
 * BCF53-specialized front insert
 *
 * Hand-optimized for BCF53 layout:
 *   - M == 53, element_bits == 8, meta_bits == 104
 *   - Remainder array is byte-aligned (8 bits/element)
 *   - Uses one bounded cache-line move for the remainder shift
 *
 * Differential tests require the same observable result as the generic
 * mini_filter_insert().
 * ============================================================================
 */

static mini_insert_result_t mini_filter_insert_bcf53_front_scalar_with_view(
    uint8_t *restrict bucket, uint32_t m, uint32_t r, uint32_t front_count,
    uint32_t bucket_bytes, uint32_t data_bit_offset,
    const bcf_bucket_view_t *restrict precomputed_view) {
  /* BCF53 constants */
  const uint32_t capacity = BCF53_FRONT_CAPACITY; /* 51 */
  const uint32_t meta_bits = BCF53_META_BITS;     /* 104 */

  (void)bucket_bytes;
  uint8_t *meta = bucket_meta(bucket, meta_bits);
  bcf_bucket_view_t loaded_view;
  if (precomputed_view == NULL) {
    loaded_view = bcf_bucket_view_load(meta, meta_bits);
    precomputed_view = &loaded_view;
  }
  uint32_t count = front_count;
#ifdef DRAUGR_BCF_TESTING
  assert(count == precomputed_view->count);
#endif

  if (count < capacity) {
    /* Insert at correct position for mini-bucket m.
     * Elements are stored in mini-bucket order, with metadata entries.
     * */
    uint32_t zero_pos;
    uint32_t insert_pos =
        bcf_bucket_view_insert_position(precomputed_view, m, &zero_pos);

    /* Shift elements from count-1 down to insert_pos right by one using
     * memmove. Element is byte-aligned (8 bits), so one bounded move is
     * sufficient. */
    assert((data_bit_offset & 7u) == 0 &&
           "BCF53 insert requires byte-aligned data_bit_offset");
    {
      const uint8_t *rem_base = remainder_region_base_const(bucket, meta_bits);
      uint8_t *rem = (uint8_t *)(rem_base + (data_bit_offset >> 3));
      memmove(rem + insert_pos + 1u, rem + insert_pos, count - insert_pos);

      /* Write remainder at insert position. */
      rem[insert_pos] = (uint8_t)r;
    }

    /* Update metadata: insert a 1 just before zero m. */
    meta_insert_one_mini(meta, meta_bits, zero_pos);

    mini_insert_result_t res = {.evict_m = -1, .evict_r = 0};
    return res;
  }

  /* With 51 residents, the highest occupied unary bit determines both the
   * terminal mini-bucket and its following separator. Reusing it saved about
   * 4--5% of fill cycles and 8% in dense insertion in paired AMD 9600X PMU
   * trials. Select the maximum and its last physical occurrence together;
   * compute the insertion position from the original snapshot. Equal
   * copies retain the generic kernel's physical remove-and-prepend order. */
  assert(count == capacity);
  uint32_t max_m, max_start, terminal_zero;
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
  /* Conditional scan lemma: earlier terminal-prefix proofs supply the run
   * extent to later callers. This slice checks the actual loop below for
   * every legal extent, without assuming any maximum or chosen index. */
  max_m = terminal_zero = 0u;
  max_start = bcf_cbmc_scan_start();
#else
  BCF53_FRONT_TERMINAL104(precomputed_view, count, max_m, max_start,
                        terminal_zero);
#endif
  uint8_t *rem = remainder_region_base(bucket, meta_bits) + (data_bit_offset >> 3);
  uint32_t max_r = 0u;
  uint32_t evict_idx_local = max_start;
  for (uint32_t i = max_start; i < count; ++i)
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
    BCF_TERMINAL_SCAN_LOOP(rem, max_start, count, max_r, evict_idx_local)
#endif
  {
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN_MUTATE_TIE)
    if (rem[i] > max_r)
#else
    if (rem[i] >= max_r)
#endif
    {
      max_r = rem[i];
      evict_idx_local = i;
    }
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
    BCF_TERMINAL_SCAN_STEP(rem, max_start, max_r, evict_idx_local);
#endif
  }
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
  bcf_cbmc_scan_result(max_r, evict_idx_local);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
#endif

  if (m > max_m || (m == max_m && r > max_r))
    return (mini_insert_result_t){.evict_m = (int)m, .evict_r = r};

#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("bcf53_full_eviction", "front", 0, bucket,
                           BCF53_META_BITS, BCF53_M, max_m, terminal_zero);
#endif
  const uint32_t pos = m == max_m ? max_start :
      bcf_bucket_view_start(precomputed_view, m, BCF53_M);
  assert(pos <= evict_idx_local);
#if defined(DRAUGR_BCF_AVX512) && defined(BCF_BMI2_DISPATCH) && \
    defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  if (bcf_runtime_dispatch_has_avx512vbmi() &&
      data_bit_offset == 0u && bcf_runtime_dispatch_get_selected_kernel() == 2) {
    bcf53_replace_insert_avx512(bucket, pos, evict_idx_local, r);
  } else
#endif
  {
    uint8_t *dst = rem + pos;
    memmove(dst + 1u, dst, evict_idx_local - pos);
    dst[0] = (uint8_t)r;
  }
  if (m != max_m)
    front_insert_from_view(bucket, precomputed_view, BCF53_META_BITS,
                           pos + m, terminal_zero);
  return (mini_insert_result_t){.evict_m = (int)max_m, .evict_r = max_r};
}

BCF_TEST_VISIBLE mini_insert_result_t mini_filter_insert_bcf53_front_scalar(
    uint8_t *bucket, uint32_t m, uint32_t r, uint32_t front_count,
    uint32_t bucket_bytes, uint32_t data_bit_offset) {
  return mini_filter_insert_bcf53_front_scalar_with_view(
      bucket, m, r, front_count, bucket_bytes, data_bit_offset, NULL);
}

/* ============================================================================
 * BCF36-specialized front insert (scalar, no AVX)
 *
 * Hand-optimized for BCF36 layout:
 *   - M == 36, element_bits == 16, meta_bits == 64
 *   - Remainder array uses the paper's 16-bit elements
 *   - Uses memmove for the packed-element shift
 *
 * Differential tests require the same observable result as the generic
 * mini_filter_insert().
 * ============================================================================
 */
#ifdef DRAUGR_BCF_TESTING
BCF_TEST_VISIBLE mini_insert_result_t mini_filter_insert_bcf36_front_scalar(
    uint8_t *bucket, uint32_t m, uint32_t r, uint32_t front_count,
    uint32_t bucket_bytes, uint32_t data_bit_offset) {
  /* BCF36 constants */
  const uint32_t M = 36;
  const uint32_t capacity = BCF36_FRONT_CAPACITY;
  const uint32_t meta_bits = 64; /* BCF36_META_BITS */

  (void)front_count; /* unused in this implementation */
  uint8_t *meta = bucket_meta(bucket, meta_bits);
  uint32_t count = bucket_count(bucket, meta_bits, M);

  if (count < capacity) {
    /* Insert at correct position for mini-bucket m.
     * Elements are stored in mini-bucket order, with metadata entries.
     * */
    uint32_t insert_pos = front_mini_bucket_start(bucket, meta_bits, m, M);

    /* Paper BCF36 remainders are aligned uint16_t values. */
    assert((data_bit_offset & 7u) == 0);
    uint8_t *rem = bucket + (meta_bits >> 3) + (data_bit_offset >> 3);
    memmove(rem + (size_t)(insert_pos + 1u) * 2u,
            rem + (size_t)insert_pos * 2u,
            (size_t)(count - insert_pos) * 2u);

    /* Write combined remainder at insert position.
     * */
    front_write_element(bucket, meta_bits, insert_pos, r, BCF36_REM_BITS,
                        data_bit_offset, bucket_bytes);

    /* Update metadata: insert a 1 just before zero m. */
    uint32_t zero_pos = meta_find_zero(meta, meta_bits, m);
    meta_insert_one_mini(meta, meta_bits, zero_pos);

    mini_insert_result_t res = {.evict_m = -1, .evict_r = 0};
    return res;
  }

  /* Apply the fixed front-prefix invariant. */
  uint32_t max_m, max_r;
  if (!front_max_pair_with_offset(bucket, meta_bits, M, BCF36_REM_BITS,
                                  data_bit_offset, bucket_bytes, &max_m,
                                  &max_r)) {
    /* No valid max_m found — should not happen in practice.
     * Overflow to backyard without modifying front bucket. */
    mini_insert_result_t res = {.evict_m = (int)m, .evict_r = r};
    return res;
  }

  /* Pair lies above the full-front frontier; leave it in the backyard. */
  if (m > max_m) {
    mini_insert_result_t res = {.evict_m = (int)m, .evict_r = r};
    return res;
  }

  /* Pair lies above the terminal-mini-bucket frontier. */
  if (m == max_m && r > max_r) {
    mini_insert_result_t res = {.evict_m = (int)m, .evict_r = r};
    return res;
  }

  /* The pair belongs in the front prefix. The operation is two-step:
   *   1. Remove largest-remainder element from max_m (shift left, update
   * metadata)
   *   2. Insert new element at position m_start (shift right, update metadata)
   * This ensures the new element ends up in its correct mini-bucket's position.
   */
  {
    uint32_t max_start = front_mini_bucket_start(bucket, meta_bits, max_m, M);
    uint32_t max_count =
        front_mini_bucket_count(bucket, meta_bits, max_m, M, count);

    /* Find last occurrence of max_r within max_m range.
     * Since we already know max_r from front_max_pair, scan to find its
     * position. Match generic behavior: evict the last occurrence of max_r
     * (uses > not >=). */
    uint32_t evict_idx = max_start;
    for (uint32_t i = max_start; i < max_start + max_count; i++) {
      uint32_t elem = front_read_element(bucket, meta_bits, i, BCF36_REM_BITS,
                                         data_bit_offset, bucket_bytes);
      if (elem == max_r) {
        evict_idx = i; // Keep updating to get last occurrence
      }
    }

    assert((data_bit_offset & 7u) == 0);
    uint8_t *rem = bucket + (meta_bits >> 3) + (data_bit_offset >> 3);

    /* Update metadata: remove the 1 just before zero max_m to decrease
     * s_{max_m} by 1. */
    uint8_t *max_meta = bucket_meta(bucket, meta_bits);
    uint32_t zero_pos = meta_find_zero(max_meta, meta_bits, max_m);
#ifdef DRAUGR_BCF_TESTING
    assert_meta_remove_valid("bcf36_full_eviction", "front", 0, bucket,
                             meta_bits, M, max_m, zero_pos);
#endif
    meta_remove_one_mini(max_meta, meta_bits, zero_pos);

    /* The removal and earlier insertion reduce to one overlap-safe shift. */
    uint32_t insert_pos = front_mini_bucket_start(bucket, meta_bits, m, M);
    assert(insert_pos <= evict_idx);
    memmove(rem + (size_t)(insert_pos + 1u) * 2u,
            rem + (size_t)insert_pos * 2u,
            (size_t)(evict_idx - insert_pos) * 2u);

    /* Write new remainder at insert_pos.
     * */
    front_write_element(bucket, meta_bits, insert_pos, r, BCF36_REM_BITS,
                        data_bit_offset, bucket_bytes);

    /* Update metadata: insert a 1 just before zero m to increase s_m by 1. */
    zero_pos = meta_find_zero(meta, meta_bits, m);
    meta_insert_one_mini(meta, meta_bits, zero_pos);

    /* Return eviction signal: evict_m=max_m means element was evicted from
     * max_m to make room for the new element. Caller will try to insert evicted
     * element into backyard. */
    mini_insert_result_t res = {.evict_m = (int)max_m, .evict_r = max_r};
    return res;
  }
}
#endif

/* Fixed BCF36 front insertion: one metadata word and byte-aligned 16-bit
 * remainders.  Keeping this separate from the generic packed kernel removes
 * its runtime geometry dispatch and large spill frame from the public path.
 * A paired AMD 9600X PMU campaign found that scalar separator consumers and
 * reuse of the known terminal rank saved about 3% of dense-insert cycles and
 * 3--4% in sustained churn. The masked word permutation preserves the
 * same payload order as the bounded scalar shift. */
static mini_insert_result_t mini_filter_insert_bcf36_front_with_view(
    uint8_t *bucket, uint32_t m, uint32_t remainder, uint32_t count,
    const bcf_bucket_view_t *view) {
  uint8_t *meta = bucket_meta(bucket, BCF36_META_BITS);
  uint8_t *payload = remainder_region_base(bucket, BCF36_META_BITS);
  bcf_bucket_view_t loaded_view;
  if (view == NULL) {
    uint64_t metadata = bcf_load_metadata_le64(meta);
    loaded_view = (bcf_bucket_view_t){
        .metadata = {.lo = metadata, .hi = 0u, .bits = BCF36_META_BITS},
        .count = count,
    };
    view = &loaded_view;
  }
  uint32_t zero_pos;

  if (count < BCF36_FRONT_CAPACITY) {
    uint32_t insert_pos;
    if (m == 0u) {
      insert_pos = 0u;
      zero_pos = bcf_meta64_find_zero(view->metadata.lo, 0u);
    } else {
      uint32_t previous;
      bcf_meta64_find_adjacent_zeros(view->metadata.lo, m - 1u,
                                    &previous, &zero_pos);
      insert_pos = previous - (m - 1u);
    }
    memmove(payload + (size_t)(insert_pos + 1u) * 2u,
            payload + (size_t)insert_pos * 2u,
            (size_t)(count - insert_pos) * 2u);
    payload[(size_t)insert_pos * 2u] = (uint8_t)remainder;
    payload[(size_t)insert_pos * 2u + 1u] = (uint8_t)(remainder >> 8u);
    meta_insert_one64(meta, zero_pos);
    return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
  }

  uint32_t max_m, max_start, max_count, terminal_zero;
  BCF36_FRONT_TERMINAL64(view->metadata.lo, count, max_m, max_start,
                       max_count, terminal_zero);
  uint32_t max_r = 0u, evict_idx = max_start;
  for (uint32_t i = max_start; i < max_start + max_count; ++i) {
    uint32_t value = (uint32_t)payload[(size_t)i * 2u] |
                     ((uint32_t)payload[(size_t)i * 2u + 1u] << 8u);
    if (value >= max_r) {
      max_r = value;
      evict_idx = i;
    }
  }
  if (m > max_m || (m == max_m && remainder > max_r))
    return (mini_insert_result_t){.evict_m = (int)m, .evict_r = remainder};

#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("bcf36_full_eviction", "front", 0, bucket,
                           BCF36_META_BITS, BCF36_M, max_m, terminal_zero);
#endif
  const uint32_t pos = m == max_m ? max_start :
      (m ? bcf_meta64_find_zero(view->metadata.lo, m - 1u) + 1u - m : 0u);
  assert(pos <= evict_idx);
#if defined(DRAUGR_BCF_AVX512) && defined(BCF_BMI2_DISPATCH) && \
    defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  if (bcf_runtime_dispatch_get_selected_kernel() == 2) {
    bcf36_replace_insert_avx512(bucket, pos, evict_idx, remainder);
  } else
#endif
  {
    uint8_t *dst = payload + pos * 2u;
    memmove(dst + 2u, dst, (evict_idx - pos) * 2u);
    dst[0] = (uint8_t)remainder;
    dst[1] = (uint8_t)(remainder >> 8u);
  }
  if (m != max_m)
    front_insert_from_view(bucket, view, BCF36_META_BITS,
                           pos + m, terminal_zero);
  return (mini_insert_result_t){.evict_m = (int)max_m, .evict_r = max_r};
}

/* ============================================================================
 * Front-yard bucket operations
 * ============================================================================
 */

/* InsertFrontBucket: insert remainder into front-yard bucket.
 * Returns mini_insert_result_t with evict_m (overflow mini-bucket) and evict_r.
 */
static mini_insert_result_t insert_front_bucket(bcf_filter_t *bf, uint32_t f,
                                                uint32_t m, uint32_t r,
                                                uint32_t front_count) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  if (bcf_is_bcf53_front_layout(bf)) {
    return mini_filter_insert_bcf53_front_scalar(bucket, m, r, front_count,
                                                 bf->front_bucket_bytes,
                                                 bf->front_data_bit_offset);
  }
  /* Other layouts use the generic packed insertion kernel, including
   * expanded profiles and test-only geometries. */
  return mini_filter_insert(bucket, bf->front_meta_bits, bf->cfg.minibuckets,
                            bf->cfg.front_capacity, bf->front_element_bits,
                            bf->cfg.rem_bits, m, r, bf->front_bucket_bytes,
                            front_count, bf->front_data_bit_offset);
}

/* Fixed-profile front mutation entry points. Public level-zero operations
 * call these directly, so their hot path never has to rediscover the variant
 * from bf->cfg. Expanded filters continue to use insert_front_bucket(). */
static mini_insert_result_t
insert_front_bucket_bcf53_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                               uint32_t r, uint32_t front_count,
                               const bcf_bucket_view_t *view) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  return mini_filter_insert_bcf53_front_scalar_with_view(
      bucket, m, r, front_count, BCF53_BUCKET_BYTES, 0, view);
}

static inline mini_insert_result_t insert_front_bucket_bcf53_partial_selected(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, const bcf_bucket_view_t *view) {
  assert(view != NULL);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  return g_bcf53_partial_insert(bf, f, m, r, front_count, view->metadata.lo,
                                view->metadata.hi);
#else
  return bcf53_front_partial_insert_portable(
      bf, f, m, r, front_count, view->metadata.lo, view->metadata.hi);
#endif
}

static mini_insert_result_t
insert_front_bucket_bcf36_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                               uint32_t r, uint32_t front_count,
                               const bcf_bucket_view_t *view) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  return mini_filter_insert_bcf36_front_with_view(bucket, m, r, front_count,
                                                  view);
}

static inline mini_insert_result_t insert_front_bucket_bcf36_partial_selected(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, const bcf_bucket_view_t *view) {
  assert(view != NULL);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  return g_bcf36_partial_insert(bf, f, m, r, front_count, view->metadata.lo);
#else
  return bcf36_front_partial_insert_portable(bf, f, m, r, front_count,
                                              view->metadata.lo);
#endif
}

static inline mini_insert_result_t insert_front_bucket_bcf52t_partial(
    uint8_t *bucket, uint32_t m, uint32_t r, uint32_t front_count,
    const bcf_bucket_view_t *view) {
  assert(front_count < BCF52T_FRONT_CAPACITY);
  bcf_bucket_view_t loaded_view;
  if (view == NULL) {
    loaded_view = bcf_bucket_view_load(
        bucket_meta_const(bucket, BCF52T_META_BITS), BCF52T_META_BITS);
    view = &loaded_view;
  }
  const uint32_t insert_pos = bcf_bucket_view_start(view, m, BCF52T_M);
  uint8_t *payload = remainder_region_base(bucket, BCF52T_META_BITS);
  memmove(payload + insert_pos + 1u, payload + insert_pos,
          front_count - insert_pos);
  payload[insert_pos] = (uint8_t)r;
  /* Extending 1^count at either end gives identical unary metadata. Paired
   * AMD 9600X PMU trials favored removing the second selector in this path
   * and the backyard path. Keep prepended payload order and the atomic
   * lock-byte writer; unlike the non-threaded leaves, never load its shared
   * byte through an ordinary whole-line vector access. */
  front_insert_from_view(bucket, view, BCF52T_META_BITS, insert_pos + m,
                         BCF52T_META_BITS);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
}

static mini_insert_result_t
insert_front_bucket_bcf52t_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                uint32_t r, uint32_t front_count,
                                const bcf_bucket_view_t *view) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES;
  if (front_count < BCF52T_FRONT_CAPACITY)
    return insert_front_bucket_bcf52t_partial(bucket, m, r, front_count, view);
  /* The caller owns the front lock and has preflighted both backyards. Reuse
   * the known occupied rank to find the terminal delimiter, then collect the
   * maximum and its last equal occurrence in one pass. Paired AMD 9600X PMU
   * trials saved about 8% of full-fill cycles and 29--31% in dense insertion;
   * successful churn saved about 9--10%. The two-word snapshot excludes the
   * shared lock bit, and the locked metadata helpers preserve it atomically. */
  bcf_bucket_view_t loaded_view;
  if (view == NULL) {
    loaded_view = bcf_bucket_view_load(
        bucket_meta_const(bucket, BCF52T_META_BITS), BCF52T_META_BITS);
    view = &loaded_view;
  }
  assert(front_count == view->count);
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
  const uint32_t highest = 50u, max_m = 0u;
  const uint32_t max_start = bcf_cbmc_scan_start();
#else
  const uint32_t highest = view->metadata.hi != 0u
      ? 127u - (uint32_t)__builtin_clzll(view->metadata.hi)
      : 63u - (uint32_t)__builtin_clzll(view->metadata.lo);
  const uint32_t max_m = highest - (front_count - 1u);
  const uint32_t max_start = bcf_bucket_view_start(view, max_m, BCF52T_M);
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL52_BOUNDARY)
  /* This earlier terminal-prefix slice executes the actual load, lock mask,
   * highest/mini arithmetic and selector call above. It stops before the
   * independently qualified maximum scan and later mutation transaction;
   * it is not a proof of successful whole-operation insertion. */
  extern void bcf_cbmc_terminal52_boundary(uint32_t, uint32_t, uint32_t);
  bcf_cbmc_terminal52_boundary(highest, max_m, max_start);
  return (mini_insert_result_t){.evict_m = (int)m, .evict_r = r};
#endif
  uint8_t *payload = remainder_region_base(bucket, BCF52T_META_BITS);
  uint32_t max_r = 0u, evict_index = max_start;
  for (uint32_t i = max_start; i < front_count; ++i)
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
    BCF_TERMINAL_SCAN_LOOP(payload, max_start, front_count, max_r, evict_index)
#endif
  {
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN_MUTATE_TIE)
    if (payload[i] > max_r)
#else
    if (payload[i] >= max_r)
#endif
    {
      max_r = payload[i];
      evict_index = i;
    }
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
    BCF_TERMINAL_SCAN_STEP(payload, max_start, max_r, evict_index);
#endif
  }
#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
  bcf_cbmc_scan_result(max_r, evict_index);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
#endif
  if (m > max_m || (m == max_m && r > max_r))
    return (mini_insert_result_t){.evict_m = (int)m, .evict_r = r};

#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("bcf52t_full_eviction", "front", 0, bucket,
                           BCF52T_META_BITS, BCF52T_M, max_m, highest + 1u);
#endif
  const uint32_t pos = m == max_m ? max_start :
      bcf_bucket_view_start(view, m, BCF52T_M);
  assert(pos <= evict_index);
  {
    uint8_t *dst = payload + pos;
    memmove(dst + 1u, dst, evict_index - pos);
    dst[0] = (uint8_t)r;
  }
  if (m != max_m)
    front_insert_from_view(bucket, view, BCF52T_META_BITS,
                           pos + m, highest + 1u);
  return (mini_insert_result_t){.evict_m = (int)max_m, .evict_r = max_r};
}

#ifdef DRAUGR_BCF_TESTING
mini_insert_result_t bcf_test_insert_bcf52t_front_scalar(
    uint8_t bucket[BCF52T_BUCKET_BYTES], uint32_t m, uint32_t remainder,
    uint32_t count) {
#ifdef BCF_CBMC_INSERT_SCHEDULE
  return insert_front_bucket_bcf52t_partial(bucket, m, remainder, count, NULL);
#else
  bcf_filter_t filter = {0};
  filter.front_buckets = bucket;
  return insert_front_bucket_bcf52t_base(&filter, 0u, m, remainder, count,
                                         NULL);
#endif
}
#endif

#if defined(__CBMC__) && defined(BCF_CBMC_TERMINAL_SCAN)
void bcf_test_terminal_scan(uint8_t bucket[64], bool threaded) {
  bcf_bucket_view_t view = {0};
  view.count = 51u;
  if (threaded) {
    view.metadata.bits = 103u;
    bcf_filter_t filter = {0};
    filter.front_buckets = bucket;
    (void)insert_front_bucket_bcf52t_base(&filter, 0u, 0u, 0u, 51u, &view);
  } else {
    view.metadata.bits = 104u;
    (void)mini_filter_insert_bcf53_front_scalar_with_view(
        bucket, 0u, 0u, 51u, 64u, 0u, &view);
  }
}
#endif

/* ===========================================================================
 * BCF53-specialized front query (scalar, no AVX)
 *
 * Hand-optimized for BCF53 layout:
 *   - M == 53, element_bits == 8, meta_bits == 104
 *   - Remainder array is byte-aligned (8 bits/element)
 *   - No bit-packing overhead in the scan loop
 *
 * It is semantically equivalent to the generic mini_filter_query() for the
 * BCF53 front layout.
 * ===========================================================================
 */

static bcf_query_result_t front_result_after_scan_from_view(
    const uint8_t *bucket, uint32_t m, uint32_t remainder, uint32_t M,
    uint32_t capacity, uint32_t element_bits, uint32_t bucket_bytes,
    uint32_t data_bit_offset, const bcf_bucket_view_t *view, bool found) {
  if (found)
    return BCF_PRESENT;
  if (view->count < capacity)
    return BCF_ABSENT;
  uint32_t max_m;
  if (!bcf_bucket_view_max_m(view, &max_m))
    return BCF_ABSENT;
  if (m > max_m)
    return BCF_POTENTIAL_BACKYARD;
  if (m < max_m)
    return BCF_ABSENT;

  /* Only an equal mini-bucket needs its remainder frontier. */
  BCF_TEST_EVENT(query_max_r_scan);
  /* A one-off A720/A520 PMU screen tried reusing max_m to compute only this
   * terminal maximum, and an SVE equality+maximum fused scan. Both reduced
   * terminal misses, but neither met the cross-workload retention threshold;
   * early fusion also regressed ordinary BCF36 A720 hits by about 5%. Keep
   * this shared frontier helper until a change improves the whole query mix.
   * A later endpoint-reuse screen saved 1.8% NEON / 2.6% scalar level-zero
   * BCF53 public lookup cycles in twenty paired A720 trials, but the native
   * binary regressed expanded NEON backyard queries by 4.6--8.7% in twenty
   * fresh pairs. Outlining did not resolve the regression; reject that path
   * too and retain the independent tri-state verdict tests. */
  uint32_t max_r;
  bool has_pair = front_max_pair_from_view(bucket, view, M, element_bits,
                                           data_bit_offset, bucket_bytes,
                                           &max_m, &max_r);
  assert(has_pair);
  if (!has_pair)
    return BCF_ABSENT;
  return remainder >= max_r ? BCF_POTENTIAL_BACKYARD : BCF_ABSENT;
}

static bcf_query_result_t
bcf53_front_result_after_scan(const uint8_t *bucket, uint32_t m,
                              uint32_t remainder, uint32_t bucket_bytes,
                              uint32_t data_bit_offset,
                              const bcf_bucket_view_t *view, bool found) {
#if defined(__aarch64__) && !defined(__CBMC__)
  /* Keep the ordinary hit/underfull verdict visible even when the compiler
   * outlines the shared full-front continuation after selector reuse. */
  if (found)
    return BCF_PRESENT;
  if (view->count < BCF53_FRONT_CAPACITY)
    return BCF_ABSENT;
#endif
  return front_result_after_scan_from_view(
      bucket, m, remainder, BCF53_M, BCF53_FRONT_CAPACITY, BCF53_REM_BITS,
      bucket_bytes, data_bit_offset, view, found);
}

BCF_TEST_VISIBLE bcf_query_result_t
mini_filter_query_bcf53_front_scalar(const uint8_t *bucket, uint32_t m,
                                     uint32_t remainder, uint32_t bucket_bytes,
                                     uint32_t data_bit_offset) {
  /* BCF53 constants */
  const uint32_t M = 53;
  const uint32_t meta_bits = BCF53_META_BITS;     /* 104 */

  bcf_bucket_view_t view =
      bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);

  /* Compute m_start and m_count.
   * */
  uint32_t m_start, m_count;
#if defined(__aarch64__) && (!defined(__CBMC__) || \
                            defined(BCF_CBMC_ARM_METADATA_BINDING))
  bcf_front_range_two_word_residual(&view, m, M, &m_start, &m_count);
#else
  bcf_bucket_view_range(&view, m, M, &m_start, &m_count);
#endif

  /* Step 1: Scan byte remainders directly from the bucket.
   * */
  assert((data_bit_offset & 7u) == 0 &&
         "BCF53 query requires byte-aligned data_bit_offset");
  {
    const uint8_t *rem_base = remainder_region_base_const(bucket, meta_bits);
    const uint8_t *rem = rem_base + (data_bit_offset >> 3);
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_METADATA_ENTRY)
    bcf_cbmc_arm_metadata_run(bucket, rem, m, M, meta_bits, BCF53_REM_BITS,
                              m_start, m_count);
    return BCF_ABSENT;
#endif
    for (uint32_t i = m_start; i < m_start + m_count; i++) {
      if (rem[i] == (uint8_t)remainder) {
        return bcf53_front_result_after_scan(
            bucket, m, remainder, bucket_bytes, data_bit_offset, &view, true);
      }
    }
  }

  return bcf53_front_result_after_scan(bucket, m, remainder, bucket_bytes,
                                       data_bit_offset, &view, false);
}

/* BCF52T retains BCF53's 51 byte remainders but uses one fewer unary
 * separator so bit 103 of the final metadata byte can be the in-line lock.
 * Keep its metadata interpretation distinct while sharing the byte-scan
 * geometry. The caller holds the bucket lock for the entire query. */
static bcf_query_result_t
bcf52t_front_result_after_scan(const uint8_t *bucket, uint32_t m,
                               uint32_t remainder, uint32_t bucket_bytes,
                               const bcf_bucket_view_t *view, bool found) {
  if (found)
    return BCF_PRESENT;
  if (view->count < BCF52T_FRONT_CAPACITY)
    return BCF_ABSENT;

  return front_result_after_scan_from_view(
      bucket, m, remainder, BCF52T_M, BCF52T_FRONT_CAPACITY,
      BCF52T_REM_BITS, bucket_bytes, 0u, view, false);
}

/* A production aarch64 build takes the NEON path below.  Keep the scalar
 * helper available to testing builds, whose direct kernel checks exercise it.
 */
#if !defined(BCF_AARCH64_LE_NEON) || defined(DRAUGR_BCF_TESTING)
static bcf_query_result_t mini_filter_query_bcf52t_front_scalar_with_view(
    const uint8_t *bucket, uint32_t m, uint32_t remainder,
    uint32_t bucket_bytes, const bcf_bucket_view_t *view, uint32_t start,
    uint32_t length) {
  const uint8_t *remainders =
      remainder_region_base_const(bucket, BCF52T_META_BITS);
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_METADATA_ENTRY)
  bcf_cbmc_arm_metadata_run(bucket, remainders, m, BCF52T_M, BCF52T_META_BITS,
                            BCF52T_REM_BITS, start, length);
  return BCF_ABSENT;
#endif
  bool found = false;
  for (uint32_t i = start; i < start + length; ++i) {
    if (remainders[i] == (uint8_t)remainder) {
      found = true;
      break;
    }
  }
  return bcf52t_front_result_after_scan(bucket, m, remainder, bucket_bytes,
                                        view, found);
}
#endif

#ifdef DRAUGR_BCF_TESTING
bcf_query_result_t
mini_filter_query_bcf52t_front_scalar(const uint8_t *bucket, uint32_t m,
                                      uint32_t remainder,
                                      uint32_t bucket_bytes) {
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF52T_META_BITS), BCF52T_META_BITS);
  uint32_t start, length;
#if defined(__aarch64__) && (!defined(__CBMC__) || \
                            defined(BCF_CBMC_ARM_METADATA_BINDING))
  bcf_front_range_two_word_residual(&view, m, BCF52T_M, &start, &length);
#else
  bcf_bucket_view_range(&view, m, BCF52T_M, &start, &length);
#endif
  return mini_filter_query_bcf52t_front_scalar_with_view(
      bucket, m, remainder, bucket_bytes, &view, start, length);
}
#endif

/* Test-only kernel state lets differential tests verify runtime dispatch. */
#ifdef DRAUGR_BCF_TESTING
bcf36_query_kernel_t g_bcf36_last_kernel = BCF36_QUERY_SCALAR_SPECIALIZED;

static inline void record_bcf36_scalar(void) {
  __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_SCALAR_SPECIALIZED,
                   __ATOMIC_RELAXED);
}

static inline void record_bcf36_present(void) {
  __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_SCALAR_SPECIALIZED,
                   __ATOMIC_RELAXED);
}
#endif

/* Classify a completed BCF36 remainder scan using the lexicographic frontier.
 * Scalar and SIMD scans share this step and refine mini_filter_query(). */
static bcf_query_result_t
bcf36_front_result_after_scan(const uint8_t *bucket, uint32_t m,
                              uint32_t remainder, uint32_t bucket_bytes,
                              uint32_t data_bit_offset,
                              const bcf_bucket_view_t *view, bool found) {
  if (found)
    return BCF_PRESENT;
  if (view->count < BCF36_FRONT_CAPACITY)
    return BCF_ABSENT;

  return front_result_after_scan_from_view(
      bucket, m, remainder, BCF36_M, BCF36_FRONT_CAPACITY, BCF36_REM_BITS,
      bucket_bytes, data_bit_offset, view, false);
}

BCF_TEST_VISIBLE bcf_query_result_t
mini_filter_query_bcf36_front_scalar(const uint8_t *bucket, uint32_t m,
                                     uint32_t remainder, uint32_t bucket_bytes,
                                     uint32_t data_bit_offset) {
  /* BCF36 constants */
  const uint32_t meta_bits = 64; /* BCF36_META_BITS */

  bcf_bucket_view_t view =
      bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);

  /* Compute m_start and m_count.
   * */
  uint32_t m_start, m_count;
#if defined(__aarch64__) && !defined(__CBMC__)
  bcf36_front_range_residual(&view, m, &m_start, &m_count);
#else
  bcf_bucket_view_range(&view, m, BCF36_M, &m_start, &m_count);
#endif

  bool found = false;
  for (uint32_t i = m_start; i < m_start + m_count; i++) {
    uint32_t elem = front_read_element(bucket, meta_bits, i, BCF36_REM_BITS,
                                       data_bit_offset, bucket_bytes);
    if (elem == remainder) {
      found = true;
      break;
    }
  }
#ifdef DRAUGR_BCF_TESTING
  if (found)
    record_bcf36_present();
  else
    record_bcf36_scalar();
#endif
  return bcf36_front_result_after_scan(bucket, m, remainder, bucket_bytes,
                                       data_bit_offset, &view, found);
}

#if defined(BCF_AARCH64_LE_NEON)
static bcf_query_result_t
mini_filter_query_bcf53_front_neon(const uint8_t *bucket, uint32_t m,
                                   uint32_t remainder, uint32_t bucket_bytes,
                                   uint32_t data_bit_offset) {
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF53_META_BITS), BCF53_META_BITS);
  uint32_t start, length;
#if defined(__aarch64__) && !defined(__CBMC__)
  bcf_front_range_two_word_residual(&view, m, BCF53_M, &start, &length);
#else
  bcf_bucket_view_range(&view, m, BCF53_M, &start, &length);
#endif
  bool found = false;
  if (data_bit_offset == 0) {
#if defined(BCF_AARCH64_SVE_DISPATCH)
    if (bcf_aarch64_sve_selected) {
      found = bcf53_scan_sve_trusted(
          bcf_remainder_region_base_const(bucket, BCF53_META_BITS) + start,
          length, (uint8_t)remainder);
    } else {
      found = bcf53_scan_neon(
          bcf_remainder_region_base_const(bucket, BCF53_META_BITS),
          BCF53_FRONT_CAPACITY, BCF53_FRONT_CAPACITY, start, length,
          remainder);
    }
#else
    found = bcf53_scan_neon(
        bcf_remainder_region_base_const(bucket, BCF53_META_BITS),
        BCF53_FRONT_CAPACITY, BCF53_FRONT_CAPACITY, start, length, remainder);
#endif
  } else {
    return mini_filter_query_bcf53_front_scalar(
        bucket, m, remainder, bucket_bytes, data_bit_offset);
  }
  return bcf53_front_result_after_scan(bucket, m, remainder, bucket_bytes,
                                       data_bit_offset, &view, found);
}

BCF_TEST_VISIBLE bcf_query_result_t
mini_filter_query_bcf36_front_neon(const uint8_t *bucket, uint32_t m,
                                   uint32_t remainder, uint32_t bucket_bytes,
                                   uint32_t data_bit_offset) {
#ifdef DRAUGR_BCF_TESTING
  __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_NEON, __ATOMIC_RELAXED);
#endif
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF36_META_BITS), BCF36_META_BITS);
  uint32_t m_start, m_count;
#if defined(__aarch64__) && !defined(__CBMC__)
  bcf36_front_range_residual(&view, m, &m_start, &m_count);
#else
  bcf_bucket_view_range(&view, m, BCF36_M, &m_start, &m_count);
#endif
  bool found = false;
  if (data_bit_offset == 0) {
    const uint8_t *remainders =
        bcf_remainder_region_base_const(bucket, BCF36_META_BITS);
#if defined(BCF_AARCH64_SVE_DISPATCH)
    if (bcf_aarch64_sve_selected) {
      found = bcf36_scan_sve_trusted((const uint16_t *)(const void *)(
                                         remainders +
                                         m_start * sizeof(uint16_t)),
                                     m_count, (uint16_t)remainder);
    } else {
      found = bcf36_scan_neon(
          remainders, BCF36_FRONT_CAPACITY * (BCF36_REM_BITS / 8u),
          BCF36_FRONT_CAPACITY, m_start, m_count, remainder);
    }
#else
    found = bcf36_scan_neon(remainders,
                            BCF36_FRONT_CAPACITY * (BCF36_REM_BITS / 8u),
                            BCF36_FRONT_CAPACITY, m_start, m_count, remainder);
#endif
  } else {
    for (uint32_t i = m_start; i < m_start + m_count; i++) {
      if (front_read_element(bucket, BCF36_META_BITS, i, BCF36_REM_BITS,
                             data_bit_offset, bucket_bytes) == remainder) {
        found = true;
        break;
      }
    }
  }
  return bcf36_front_result_after_scan(bucket, m, remainder, bucket_bytes,
                                       data_bit_offset, &view, found);
}
#endif

/* ===========================================================================
 * mini_filter_query_bcf36_front_avx2
 *
 * Dispatch wrapper: called by query_front_bucket() when the AVX2 gate matches.
 * Performs the same prefix-pruning / backyard logic as the scalar variant,
 * but delegates the element scan to the dedicated AVX2 kernel
 * (bcf36_scan_avx2(), defined above with an AVX2 target attribute).
 *
 * Returns BCF_PRESENT / ABSENT / POTENTIAL_BACKYARD.
 *
 * Guards:
 *   - DRAUGR_BCF_AVX2 enables this wrapper; the AVX2 leaf is target-attributed
 *     and does not require a translation-unit-wide __AVX2__ definition.
 *   - Runtime rejects non-BCF36 layouts and non-zero data_bit_offset.
 *   - Never used for BCF52T bucket-local-lock modes.
 * ===========================================================================
 */
#if defined(DRAUGR_BCF_AVX2) &&                                                \
    (!defined(DRAUGR_BCF_RUNTIME_DISPATCH) || defined(DRAUGR_BCF_TESTING))

static inline bool
avx2_element_in_range_default(const uint8_t *bucket, uint32_t meta_bits,
                              uint32_t m_start, uint32_t m_count,
                              uint32_t target_r, uint32_t element_bits,
                              uint32_t data_bit_offset, uint32_t bucket_bytes) {
  for (uint32_t i = m_start; i < m_start + m_count; i++) {
    uint32_t elem = front_read_element(bucket, meta_bits, i, element_bits,
                                       data_bit_offset, bucket_bytes);
    if (elem == target_r)
      return true;
  }
  return false;
}

static inline bool avx2_element_in_range_with_avx2(
    const uint8_t *bucket, uint32_t meta_bits, uint32_t m_start,
    uint32_t m_count, uint32_t target_r, uint32_t element_bits,
    uint32_t data_bit_offset, uint32_t bucket_bytes) {
  if (data_bit_offset != 0 || element_bits != BCF36_REM_BITS) {
    return avx2_element_in_range_default(bucket, meta_bits, m_start, m_count,
                                         target_r, element_bits,
                                         data_bit_offset, bucket_bytes);
  }
  const uint8_t *rem_base = bcf_remainder_region_base_const(bucket, meta_bits);
  (void)rem_base;
  return bcf36_scan_avx2_whole(bucket, m_start, m_count, target_r);
}

BCF_TEST_VISIBLE bcf_query_result_t
mini_filter_query_bcf36_front_avx2(const uint8_t *bucket, uint32_t m,
                                   uint32_t remainder, uint32_t bucket_bytes,
                                   uint32_t data_bit_offset) {
  /* BCF36 constants */
  const uint32_t M = 36;
  const uint32_t meta_bits = 64; /* BCF36_META_BITS */

  bcf_bucket_view_t view =
      bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);
  uint32_t m_start, m_count;
  bcf_bucket_view_range(&view, m, M, &m_start, &m_count);

  bool found;
  if (data_bit_offset != 0) {
    /* Experimental shifted layouts cannot use the fixed whole-line mask. */
    found = avx2_element_in_range_default(bucket, meta_bits, m_start, m_count,
                                          remainder, BCF36_REM_BITS,
                                          data_bit_offset, bucket_bytes);
  } else {
    /* Direct AVX2 helper retained for scalar/SIMD differential tests. */
    found = avx2_element_in_range_with_avx2(bucket, meta_bits, m_start, m_count,
                                            remainder, BCF36_REM_BITS,
                                            data_bit_offset, bucket_bytes);
#ifdef DRAUGR_BCF_TESTING
    __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_AVX2, __ATOMIC_RELAXED);
#endif
  }
  return bcf36_front_result_after_scan(bucket, m, remainder, bucket_bytes,
                                       data_bit_offset, &view, found);
}

#endif /* direct AVX2 scalar-dispatch helper */

/* ── BCF36 front-yard dispatch (separately compiled SIMD kernels) ──
 * The full AVX2 kernel is inlined in this TU (target attribute avx2).
 * Declared here so query_front_bucket() can call it through
 * the #if DRAUGR_BCF_AVX2 block below.
 */

/* QueryFrontBucket: query front-yard bucket. Published layouts use the best
 * available ISA kernel and otherwise their canonical scalar implementation. */
/* Core front-bucket query — optionally suppresses ALL dispatch instrumentation
 * when track_dispatch==false.
 *
 * All three compilation paths are supported. Every counter update is gated by
 * track_dispatch so that bench-introspection calls produce zero side effects.
 */
#ifdef DRAUGR_BCF_TESTING
#define BCF_TRACK_BCF36_GENERIC(bf_, track_)                                   \
  do {                                                                         \
    if ((track_) && (bf_)->cfg.minibuckets == BCF36_M)                         \
      __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_GENERIC,              \
                       __ATOMIC_RELAXED);                                      \
  } while (0)
#else
#define BCF_TRACK_BCF36_GENERIC(bf_, track_) ((void)(bf_), (void)(track_))
#endif

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&       \
    (defined(__x86_64__) || defined(__i386__))
static bcf_query_result_t bcf_query_front_x86_whole_line(
    const bcf_filter_t *bf, const uint8_t *bucket, uint32_t m, uint32_t r,
    int kernel) {
  if (bcf_is_bcf53_front_layout(bf)) {
    bcf_bucket_view_t view = bcf_bucket_view_load(
        bucket_meta_const(bucket, BCF53_META_BITS), BCF53_META_BITS);
    uint32_t start, length;
    bcf_bucket_view_range(&view, m, BCF53_M, &start, &length);
    bool found = kernel == 2
                     ? bcf53_scan_avx512_whole(bucket, start, length, r)
                     : bcf53_scan_avx2_whole(bucket, start, length, r);
    return bcf53_front_result_after_scan(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset, &view,
        found);
  }

  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF36_META_BITS), BCF36_META_BITS);
  uint32_t start, length;
  bcf_bucket_view_range(&view, m, BCF36_M, &start, &length);
  bool found = kernel == 2
                   ? bcf36_scan_avx512_whole(bucket, start, length, r)
                   : bcf36_scan_avx2_whole(bucket, start, length, r);
  return bcf36_front_result_after_scan(
      bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset, &view,
      found);
}
#endif

static bcf_query_result_t query_front_bucket_core(const bcf_filter_t *bf,
                                                  uint32_t f, uint32_t m,
                                                  uint32_t r,
                                                  bool track_dispatch) {
  const uint8_t *bucket =
      bf->front_buckets + (size_t)f * bf->front_bucket_bytes;

  /* Expansion reduces the stored remainder width, so an expanded bucket
   * cannot match any level-zero SIMD/specialized layout.  Enter its canonical
   * scalar kernel directly instead of probing CPU dispatch and rediscovering
   * that fact through every fixed-layout predicate. */
  if (bf->expansion_level != 0u) {
    BCF_TRACK_BCF36_GENERIC(bf, track_dispatch);
    return mini_filter_query(bucket, bf->front_meta_bits, bf->cfg.minibuckets,
                             bf->cfg.front_capacity, bf->front_element_bits,
                             bf->cfg.rem_bits, m, r, bf->front_bucket_bytes,
                             bf->front_data_bit_offset);
  }

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  /* Runtime CPU feature dispatch. */
  {
    int sel = bcf_runtime_dispatch_get_selected_kernel();
    bool is_paper_x86_layout =
        bf->front_data_bit_offset == 0 &&
        (bcf_is_bcf53_front_layout(bf) || bcf_is_bcf36_front_layout(bf));

    if (is_paper_x86_layout && sel >= 1) {
#ifdef DRAUGR_BCF_TESTING
      if (track_dispatch && bcf_is_bcf36_front_layout(bf))
        __atomic_store_n(&g_bcf36_last_kernel,
                         sel == 2 ? BCF36_QUERY_AVX512 : BCF36_QUERY_AVX2,
                         __ATOMIC_RELAXED);
#endif
      (void)track_dispatch;
#if defined(DRAUGR_BCF_AVX2) &&                                               \
    (defined(__x86_64__) || defined(__i386__))
      return bcf_query_front_x86_whole_line(bf, bucket, m, r, sel);
#else
      (void)track_dispatch;
      /* AVX2 TU not compiled in — fall through to scalar */
#endif /* DRAUGR_BCF_AVX2 */
    }
  }
  /* Scalar fallback */
#if defined(BCF_AARCH64_LE_NEON)
  if (bcf_is_bcf53_front_layout(bf)) {
    return mini_filter_query_bcf53_front_neon(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
  if (bcf_is_bcf36_front_layout(bf)) {
    return mini_filter_query_bcf36_front_neon(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
#endif
  if (bcf_is_bcf53_front_layout(bf)) {
    return mini_filter_query_bcf53_front_scalar(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
  if (bcf_is_bcf36_front_layout(bf)) {
    return mini_filter_query_bcf36_front_scalar(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
  BCF_TRACK_BCF36_GENERIC(bf, track_dispatch);
  return mini_filter_query(bucket, bf->front_meta_bits, bf->cfg.minibuckets,
                           bf->cfg.front_capacity, bf->front_element_bits,
                           bf->cfg.rem_bits, m, r, bf->front_bucket_bytes,
                           bf->front_data_bit_offset);

#else
  /* Normal optimized build */
#if defined(DRAUGR_BCF_AVX2)
  if (bcf_is_bcf36_front_layout(bf) && bf->front_data_bit_offset == 0 &&
      bcf_host_has_avx2()) {
#ifdef DRAUGR_BCF_TESTING
    if (track_dispatch)
      __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_AVX2,
                       __ATOMIC_RELAXED);
#endif
    (void)track_dispatch;
    return mini_filter_query_bcf36_front_avx2(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
#endif
  /* Scalar specialized fallbacks */
#if defined(BCF_AARCH64_LE_NEON)
  if (bcf_is_bcf53_front_layout(bf)) {
    (void)track_dispatch;
    return mini_filter_query_bcf53_front_neon(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
  if (bcf_is_bcf36_front_layout(bf)) {
    (void)track_dispatch;
    return mini_filter_query_bcf36_front_neon(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
#endif
  if (bcf_is_bcf53_front_layout(bf)) {
    (void)track_dispatch;
    return mini_filter_query_bcf53_front_scalar(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
  if (bcf_is_bcf36_front_layout(bf)) {
    (void)track_dispatch;
    return mini_filter_query_bcf36_front_scalar(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
  /* Generic fallback */
  BCF_TRACK_BCF36_GENERIC(bf, track_dispatch);
  return mini_filter_query(bucket, bf->front_meta_bits, bf->cfg.minibuckets,
                           bf->cfg.front_capacity, bf->front_element_bits,
                           bf->cfg.rem_bits, m, r, bf->front_bucket_bytes,
                           bf->front_data_bit_offset);
#endif
}

/* Expanded paper-profile front buckets retain their profile's fixed unary
 * geometry, capacity, and 64-byte allocation.  Only the packed remainder
 * width changes.  Keeping those invariants visible here avoids the defensive
 * generic reader (including its <=128-bit metadata and bounded-copy branches)
 * on every lookup.  Expanded widths leave enough tail room for this unaligned
 * 32-bit load even at the final logical slot. */
static inline uint32_t
bcf_read_expanded_front(const uint8_t *remainders, uint32_t slot,
                        uint32_t element_bits) {
  uint32_t bit = slot * element_bits;
  uint32_t word;
  memcpy(&word, remainders + (bit >> 3u), sizeof(word));
  word = bcf_metadata_word32_from_le(word);
  return (word >> (bit & 7u)) & (uint32_t)bcf_low_mask64(element_bits);
}

#if defined(__aarch64__) && !defined(__CBMC__)
/* Expanded fixed fronts keep their level-zero unary geometry. Twenty fresh
 * paired Cortex-A720 PMU trials (8K fronts, level 3, 85% load, 99/1 keys)
 * saved about 27% BCF53, 17-19% BCF36 and 25-27% BCF52T public point-lookup
 * cycles across scalar/NEON builds by reusing the residual separator word.
 * Packed reads,
 * frontier comparisons, probe order and admission/lock scope are unchanged;
 * BCF52T still consumes its existing atomic-byte-safe metadata view. */
static inline void bcf_expanded_front_range(
    const bcf_bucket_view_t *view, uint32_t m, uint32_t minis,
    uint32_t *start, uint32_t *length) {
  if (minis == BCF36_M)
    bcf36_front_range_residual(view, m, start, length);
  else
    bcf_front_range_two_word_residual(view, m, minis, start, length);
}
#define BCF_EXPANDED_FRONT_RANGE bcf_expanded_front_range
#else
#define BCF_EXPANDED_FRONT_RANGE bcf_bucket_view_range
#endif

#define DEFINE_EXPANDED_FRONT_QUERY(name_, meta_bits_, minibuckets_,          \
                                    capacity_)                                \
  static bcf_query_result_t name_(const uint8_t *bucket, uint32_t m,          \
                                  uint32_t remainder,                         \
                                  uint32_t element_bits) {                    \
    bcf_bucket_view_t view =                                                  \
        bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits_),           \
                             meta_bits_);                                     \
    uint32_t start, length;                                                   \
    BCF_EXPANDED_FRONT_RANGE(&view, m, minibuckets_, &start, &length);        \
    const uint8_t *remainders =                                               \
        remainder_region_base_const(bucket, meta_bits_);                      \
    for (uint32_t i = start, end = start + length; i < end; ++i) {            \
      if (bcf_read_expanded_front(remainders, i, element_bits) == remainder)  \
        return BCF_PRESENT;                                                   \
    }                                                                         \
    if (view.count < capacity_)                                               \
      return BCF_ABSENT;                                                      \
    uint32_t max_m;                                                           \
    if (!bcf_bucket_view_max_m(&view, &max_m))                                \
      return BCF_ABSENT;                                                      \
    if (m > max_m)                                                            \
      return BCF_POTENTIAL_BACKYARD;                                          \
    if (m < max_m)                                                            \
      return BCF_ABSENT;                                                      \
    uint32_t max_start =                                                      \
        bcf_bucket_view_start(&view, max_m, minibuckets_);                    \
    uint32_t max_r = 0u;                                                      \
    for (uint32_t i = max_start; i < view.count; ++i) {                       \
      uint32_t value =                                                        \
          bcf_read_expanded_front(remainders, i, element_bits);              \
      if (value > max_r)                                                      \
        max_r = value;                                                        \
    }                                                                         \
    return remainder >= max_r ? BCF_POTENTIAL_BACKYARD : BCF_ABSENT;         \
  }

#if defined(__x86_64__)
/* After an equality miss, end < capacity excludes the backyard: the fixed
 * front is underfull or has a later mini. At end == capacity, a nonempty run
 * is terminal and an empty run is beyond it. Any greater remainder certifies
 * absence; remainders within a run need not be sorted.
 * This avoids maximum-mini reconstruction and another separator selection.
 * Twenty paired Zen 5 trials at L3/85% load saved about 14% BCF53 and 9%
 * BCF52T static negative-query cycles. X uses a different threshold/predicate.
 * BCF53 drops occupancy construction; keep T's atomic-safe view, since its
 * count-free alternative regressed present queries. Wider-load alternatives
 * exceeded the code-size budget. LTO also changed untouched X mutation
 * lowering; the measured collateral interaction is retained, not an X gain. */
#define DEFINE_EXPANDED_FRONT_QUERY_RUN_END(name_, meta_bits_, minibuckets_,   \
                                            capacity_)                         \
  static bcf_query_result_t name_(const uint8_t *bucket, uint32_t m,           \
                                  uint32_t remainder, uint32_t element_bits) { \
    uint32_t start, end;                                                       \
    if ((minibuckets_) == BCF53_M) {                                           \
      const bcf_meta_view_t metadata = bcf_meta_view_load(                     \
          bucket_meta_const(bucket, meta_bits_), meta_bits_);                  \
      if (m == 0u) {                                                           \
        start = 0u;                                                            \
        end = bcf_meta_view_find_zero(&metadata, 0u);                          \
      } else {                                                                 \
        uint32_t preceding, ending;                                            \
        bcf_meta_view_find_adjacent_zeros(&metadata, m - 1u, &preceding,       \
                                          &ending);                            \
        start = preceding - (m - 1u);                                          \
        end = ending - m;                                                      \
      }                                                                        \
    } else {                                                                   \
      const bcf_bucket_view_t view = bcf_bucket_view_load(                     \
          bucket_meta_const(bucket, meta_bits_), meta_bits_);                  \
      uint32_t length;                                                         \
      BCF_EXPANDED_FRONT_RANGE(&view, m, minibuckets_, &start, &length);       \
      end = start + length;                                                    \
    }                                                                          \
    const uint8_t *remainders =                                                \
        remainder_region_base_const(bucket, meta_bits_);                       \
    for (uint32_t i = start; i < end; ++i)                                     \
      if (bcf_read_expanded_front(remainders, i, element_bits) == remainder)   \
        return BCF_PRESENT;                                                    \
    if (end < capacity_)                                                       \
      return BCF_ABSENT;                                                       \
    for (uint32_t i = start; i < end; ++i)                                     \
      if (bcf_read_expanded_front(remainders, i, element_bits) > remainder)    \
        return BCF_ABSENT;                                                     \
    return BCF_POTENTIAL_BACKYARD;                                             \
  }
#else
#define DEFINE_EXPANDED_FRONT_QUERY_RUN_END DEFINE_EXPANDED_FRONT_QUERY
#endif
DEFINE_EXPANDED_FRONT_QUERY_RUN_END(query_front_bucket_bcf53_expanded,
                                    BCF53_META_BITS, BCF53_M,
                                    BCF53_FRONT_CAPACITY)
DEFINE_EXPANDED_FRONT_QUERY(query_front_bucket_bcf36_expanded,
                            BCF36_META_BITS, BCF36_M, BCF36_FRONT_CAPACITY)
DEFINE_EXPANDED_FRONT_QUERY_RUN_END(query_front_bucket_bcf52t_expanded,
                                    BCF52T_META_BITS, BCF52T_M,
                                    BCF52T_FRONT_CAPACITY)
#undef DEFINE_EXPANDED_FRONT_QUERY
#undef DEFINE_EXPANDED_FRONT_QUERY_RUN_END
#undef BCF_EXPANDED_FRONT_RANGE

#ifdef DRAUGR_BCF_TESTING
bcf_query_result_t bcf_test_query_fixed_expanded(const bcf_filter_t *bf,
                                                uint32_t m, uint32_t r) {
  assert(bf != NULL && bf->expansion_level != 0u &&
         m < bf->cfg.minibuckets);
  if (bf->cfg.minibuckets == BCF53_M)
    return query_front_bucket_bcf53_expanded(bf->front_buckets, m, r,
                                             bf->front_element_bits);
  if (bf->cfg.minibuckets == BCF36_M)
    return query_front_bucket_bcf36_expanded(bf->front_buckets, m, r,
                                             bf->front_element_bits);
  assert(bf->cfg.minibuckets == BCF52T_M);
  return query_front_bucket_bcf52t_expanded(bf->front_buckets, m, r,
                                            bf->front_element_bits);
}
#endif

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH)
#include "bcf_query_x86.h"

/* A separator at position p and ordinal k ends its run at payload offset
 * p-k. Keep that offset as a one-hot bit, so upper-lower is the run mask.
 * These leaves only receive valid level-zero fixed buckets. Padding is
 * excluded before selection, and all payload offsets are at most 51. */
static inline __attribute__((target("bmi2"), always_inline)) uint64_t
bcf_query_separator_low(uint64_t zeros, uint32_t ordinal) {
  return _pdep_u64(UINT64_C(1) << ordinal, zeros) >> ordinal;
}

static inline __attribute__((target("bmi2"), always_inline)) uint64_t
bcf_query_separator_high(uint64_t zeros, uint32_t low_zeros,
                         uint32_t ordinal) {
  uint64_t bit = _pdep_u64(UINT64_C(1) << (ordinal - low_zeros), zeros);
  /* Split the shift to avoid shifting by 64 even for an invalid empty low
   * word at ordinal zero. Legal 51-slot high-word ordinals are at least 13. */
  return (bit << (63u - ordinal)) << 1u;
}

typedef bcf_fixed_run_mask_t bcf_query_run_mask_t;

/* Same-word query endpoints, with a virtual leading separator. Subtract in
 * metadata coordinates before rotating the run into payload coordinates;
 * mini zero and cross-word pairs stay with the caller. Mutations retain the
 * shared paired selector. Twenty paired AMD 9600X trials saved 5--7% of
 * level-zero BCF53 AVX2/AVX-512 point-query cycles across present, absent and
 * mixed schedules, with less linked text; batch gains were smaller/noisier. */
static inline __attribute__((target("bmi2"), always_inline))
bcf_query_run_mask_t bcf_query_same_word_run(
    uint64_t zeros_lo, uint64_t zeros_hi, uint32_t low_zeros, uint32_t m) {
  assert(m != 0u && m < 53u && m != low_zeros);
  const bool high = m > low_zeros;
  const uint64_t word = high ? zeros_hi : zeros_lo;
  const uint32_t local = m - (high ? low_zeros : 0u);
  const uint64_t source = UINT64_C(1) << local;
  const uint64_t ending = _pdep_u64(source, word);
  const uint64_t preceding = _pdep_u64(source, (word << 1u) | UINT64_C(1));
  const uint64_t span = ending - preceding;
  const uint64_t mask = (span >> m) | (span << (64u - m));
  const uint64_t upper = (ending >> m) | (ending << (64u - m));
  return (bcf_query_run_mask_t){mask, upper};
}

static inline __attribute__((target("bmi2"), always_inline))
bcf_query_run_mask_t bcf_query_run_mask(uint64_t lo, uint64_t hi,
                                        uint32_t m, uint64_t high_mask,
                                        bool paired_select) {
  /* Keep mini zero and crossing separators explicit. The query-local
   * same-word primitive removes low/high routing and aligns the span once;
   * it does not change the exact run or frontier test. One-word callers
   * retain independent selections; BCF36's fused classifiers use their
   * physical-word virtual endpoints. */
  uint64_t lower, upper;
  if (high_mask != 0u) {
    const uint64_t zeros_lo = ~lo;
    const uint64_t zeros_hi = ~hi & high_mask;
    const uint32_t low_zeros = (uint32_t)__builtin_popcountll(zeros_lo);
    if (paired_select && m != 0u && m != low_zeros) {
      return bcf_query_same_word_run(zeros_lo, zeros_hi, low_zeros, m);
    }
    /* Adjacent separators cannot independently cross the 64-bit metadata
     * boundary. Classify the pair once: both are low, both are high, or the
     * lower/upper pair straddles the boundary. A paired PMU screen retired
     * 4--5% fewer BCF53/BCF52T branches without a cycle regression. */
    if (m < low_zeros) {
      if (m == 0u) {
        upper = bcf_query_separator_low(zeros_lo, m);
        lower = UINT64_C(1);
      } else if (paired_select) {
        const uint64_t pair =
            _pdep_u64(UINT64_C(3) << (m - 1u), zeros_lo);
        const uint64_t lower_raw = pair & (UINT64_C(0) - pair);
        lower = lower_raw >> (m - 1u);
        upper = (pair ^ lower_raw) >> m;
      } else {
        upper = bcf_query_separator_low(zeros_lo, m);
        lower = bcf_query_separator_low(zeros_lo, m - 1u);
      }
    } else if (m > low_zeros) {
      /* Both separators are in the high metadata word. Express their local
       * ordinals and common payload alignment directly. This avoids keeping
       * m-1 live across the two PDEP operations on the front-only hot path.
       * Twenty paired PMU trials removed 6.5--7.3% of BCF53 lookup
       * instructions and 1.7--2.9% of present-query cycles; BCF52T also
       * retired about 1% fewer instructions without a measured cycle loss. */
      const uint32_t local = m - low_zeros;
      const uint32_t align = 64u - m;
      if (paired_select) {
        const uint64_t pair =
            _pdep_u64(UINT64_C(3) << (local - 1u), zeros_hi);
        const uint64_t lower_raw = pair & (UINT64_C(0) - pair);
        lower = lower_raw << (align + 1u);
        upper = (pair ^ lower_raw) << align;
      } else {
        upper = _pdep_u64(UINT64_C(1) << local, zeros_hi) << align;
        lower = _pdep_u64(UINT64_C(1) << (local - 1u), zeros_hi)
                << (align + 1u);
      }
    } else {
      upper = bcf_query_separator_high(zeros_hi, low_zeros, m);
      lower = m == 0u ? UINT64_C(1)
                      : bcf_query_separator_low(zeros_lo, m - 1u);
    }
  } else {
    if (m == 0u) {
      upper = _pdep_u64(UINT64_C(1), ~lo);
      lower = UINT64_C(1);
    } else if (paired_select) {
      const uint64_t pair =
          _pdep_u64(UINT64_C(3) << (m - 1u), ~lo);
      const uint64_t lower_raw = pair & (UINT64_C(0) - pair);
      lower = lower_raw >> (m - 1u);
      upper = (pair ^ lower_raw) >> m;
    } else {
      /* A paired PDEP followed by subtraction saved one selection but added
       * a dependent isolate/scale/subtract chain. An AMD 9600X PMU
       * screen found no query gain; scheduling comparison first increased
       * register pressure and cost about 7% on absent queries. */
      upper = _pdep_u64(UINT64_C(1) << m, ~lo) >> m;
      lower =
          _pdep_u64(UINT64_C(1) << (m - 1u), ~lo) >> (m - 1u);
    }
  }
  return (bcf_query_run_mask_t){upper - lower, upper};
}

/* Outlining the terminal refinement let GCC 15 fold BCF36 equality loads
 * and retire 3--5% fewer query instructions, but twenty paired AMD 9600X
 * trials did not establish a general cycle gain, even with scalar-tail and
 * AVX-512 operand-fold rescues. Keep the loaded image for rare refinement. */
/* Fuse hits and misses: after a full-front miss, a run ending before count
 * is below the frontier; an empty run ending at count is above it. Only a
 * nonempty terminal run needs a remainder comparison, using the same loaded
 * vectors. In particular, this never assumes a run's remainders are sorted.
 * The one-hot run end is also an occupancy certificate: a valid underfull
 * bucket cannot end a run at capacity, so no separate population count is
 * needed after a miss. Never re-decode on a miss.
 * A one-time AMD 9600X paired PMU screen measured 3.5--10.6% fewer retired
 * lookup instructions; absent-query cycles improved 5.5--8.4% across the
 * fixed BCF53/36 AVX2 and AVX-512 leaves, with no present-query regression.
 *
 * One-time AMD 9600X PMU qualification (-O3/LTO, ten paired seeds, sparse,
 * medium and dense level-zero present/absent lookups) measured 32-39% lower
 * geometric-mean cycles/lookup than the previous BCF53/36 kernels across
 * their four profile/ISA pairs, with no median workload regression.
 * Unlike the rejected hit-only separator
 * shortcut, this retains the run and loaded vectors for frontier misses. */
/* A lazy ending-separator test followed by highest-prefix-match ownership
 * saved absent-query branches, but its best one-hot rescue cost 15% dense
 * BCF36 present-query cycles in twenty paired AMD 9600X trials. Rank-based
 * ownership and an outlined consumer did not rescue it. Keep the exact run. */
/* Combining BCF36's hit and below-capacity predicates reduced absent branches
 * but cost 8--11% present-query cycles in AMD 9600X PMU screens, including a
 * state-first rescue. Keep the direct hit return on the common path. */
/* A two-word unary-carry membership trial for BCF53 added dependencies and
 * register saves. Low-word-only carry and endpoint reuse did not rescue it:
 * complete lookup screens cost 45--67% more cycles. Keep this run-mask join;
 * BCF36's independently qualified one-word carry is not a direct transfer. */
#define BCF_FUSED_FRONT_QUERY(name_, isa_, cap_, meta_, paired_, family_,   \
                              kernel_,                                      \
                              line_type_, load_, equal_, greater_, range_, \
                              record_)                                    \
  static inline __attribute__((target(isa_), always_inline))                 \
  bcf_query_result_t name_(                                                  \
      const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {          \
    const uint8_t *bucket = bf->front_buckets + (size_t)f * 64u;             \
    BCF_TEST_QUERY_KERNEL(family_, kernel_);                               \
    record_;                                                               \
    /* Issue the independent line load before scalar metadata selection.     \
     * Paired PMU runs retired about 3% fewer BCF53 instructions with no      \
     * representative cycle regression; BCF36 code generation is unchanged. */ \
    const line_type_ line = load_;                                         \
    uint64_t lo, hi = 0u;                                                   \
    memcpy(&lo, bucket, sizeof(lo));                                        \
    if ((meta_) == 103u) {                                                 \
      uint32_t middle;                                                     \
      memcpy(&middle, bucket + 8u, sizeof(middle));                         \
      hi = middle | ((uint64_t)(__atomic_load_n(bucket + 12u,               \
                         __ATOMIC_RELAXED) & 0x7fu) << 32u);               \
    } else if ((cap_) == 51u) {                                            \
      memcpy(&hi, bucket + 8u, sizeof(hi));                                  \
      hi &= UINT64_C(0xffffffffff);                                         \
    }                                                                      \
    const bcf_query_run_mask_t run =                                       \
        bcf_query_run_mask(lo, hi, m,                                      \
            (meta_) == 103u                                               \
                ? UINT64_C(0x7fffffffff)                                   \
                : (cap_) == 51u ? UINT64_C(0xffffffffff) : 0u,              \
            paired_);                                                       \
    const uint64_t range = (range_);                                       \
    if (equal_(line, r) & range)                                           \
      return BCF_PRESENT;                                                  \
    if (run.upper < (UINT64_C(1) << (cap_)))                                \
      return BCF_ABSENT;                                                    \
    if (run.mask == 0u)                                                     \
      return BCF_POTENTIAL_BACKYARD;                                        \
    BCF_TEST_EVENT(query_max_r_scan);                                       \
    return (greater_(line, r) & range) ? BCF_ABSENT                         \
                                        : BCF_POTENTIAL_BACKYARD;          \
  }

#ifdef DRAUGR_BCF_TESTING
#define BCF_FUSED_RECORD36(kernel_) \
  __atomic_store_n(&g_bcf36_last_kernel, kernel_, __ATOMIC_RELAXED)
#else
#define BCF_FUSED_RECORD36(kernel_) ((void)0)
#endif

BCF_FUSED_FRONT_QUERY(
    query_front_bucket_bcf53_fused_avx2, "avx2,bmi2", 51u, 104u, true,
    BCF_TEST_QUERY_FAMILY_53, BCF_TEST_QUERY_KERNEL_AVX2, bcf_query_avx2_line_t,
    bcf_query_avx2_load(bucket), bcf_query_avx2_equal8, bcf_query_avx2_greater8,
    run.mask << 13u, (void)0)
static inline __attribute__((target("avx2,bmi2"), always_inline))
bcf_query_result_t query_front_bucket_bcf36_fused_avx2(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36, BCF_TEST_QUERY_KERNEL_AVX2);
  BCF_FUSED_RECORD36(BCF36_QUERY_AVX2);
  const bcf_query_avx2_line_t line = bcf_query_avx2_load(bucket);
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  /* The same unary carry used by the wide classifier avoids constructing a
   * lower endpoint here. Twenty paired AMD 9600X trials saved about 1% present
   * and 3% absent cycles, with 6--7% fewer instructions. AVX2 still prepares
   * its compact predicate independently; the terminal comparison stays lazy.
   * A vector-only eligibility/VPTEST alternative and its preweighted rescue
   * passed membership checks but added 5--7% instructions and query cycles. */
  /* End-anchored 8-word SIMD and 4-word scalar windows, including a fused
   * whole-key rescue, lost paired AMD 9600X trials: endpoint-dependent loads
   * and routing outweighed narrower comparisons. Explicit equality-first
   * scheduling also failed to improve complete queries. Keep this parallel
   * whole-line predicate and selector rather than a run-length heuristic. */
  const uint64_t ending = _pdep_u64(UINT64_C(1) << m, ~metadata);
  /* Searching one eligible half before its residual passed independent
   * front-result checks, but GCC 15 added register saves and 39% selected-leaf
   * text even after blend/lifetime rescues. It failed the size/frame gate
   * before timing; retain the parallel whole-line comparison. */
  /* Empty whole-line equality needs neither mask compaction nor the unary
   * carry, but still needs the exact miss/frontier continuation below.
   * Twenty paired AMD 9600X PMU trials (-O3/LTO) saved about 8% absent-query
   * and 4% mixed-query cycles; present queries remained effectively neutral.
   * Nonzero equality may belong to metadata, inactive slots or another run:
   * only the compact predicate and carry establish an owned live match. */
  const __m256i needle = _mm256_set1_epi16((short)r);
  const __m256i lo_equal = _mm256_cmpeq_epi16(line.lo, needle);
  const __m256i hi_equal = _mm256_cmpeq_epi16(line.hi, needle);
  const __m256i any = _mm256_or_si256(lo_equal, hi_equal);
  /* Reusing PACKS for this zero test reduced present-query instructions but
   * did not confirm a cycle gain in twenty paired AMD 9600X trials. A compact
   * integer-zero gate also failed to improve complete queries and added miss
   * compaction work; keep the cheaper empty-vector gate. */
  if (!_mm256_testz_si256(any, any)) {
    const uint64_t equal = bcf_query_avx2_compact16(lo_equal, hi_equal) >> 4u;
    if (bcf36_unary_run_any(metadata, equal, ending))
      return BCF_PRESENT;
  }
  if ((ending >> m) < (UINT64_C(1) << BCF36_FRONT_CAPACITY))
    return BCF_ABSENT;
  BCF_TEST_EVENT(query_max_r_scan);
  const uint64_t greater = bcf_query_avx2_greater16_compact(line, r) >> 4u;
  return bcf36_unary_run_any(metadata, greater, ending)
             ? BCF_ABSENT : BCF_POTENTIAL_BACKYARD;
}
/* Keeping early equality in native mask registers avoided a scalar spill
 * frame, but cost about 1.6% ordinary absent-query cycles in twenty paired
 * AMD 9600X trials. Early needle preparation with delayed masked equality
 * was neutral; retain this exact-run masked comparison. */
BCF_FUSED_FRONT_QUERY(
    query_front_bucket_bcf53_fused_avx512, "avx512f,avx512bw,bmi2", 51u,
    104u, true,
    BCF_TEST_QUERY_FAMILY_53, BCF_TEST_QUERY_KERNEL_AVX512, __m512i,
    _mm512_loadu_si512((const void *)bucket), bcf_query_avx512_equal8,
    bcf_query_avx512_greater8, run.mask << 13u, (void)0)
/* A global-equality-zero/suffix shortcut covered 83% of dense absent queries
 * in a one-time AMD 9600X campaign, but neither compact rescue improved
 * complete query cycles; the final shortcut raised branch misses about 2.8x.
 * Sharing a speculative endpoint did not rescue present queries. Keep the
 * parallel exact-run selectors rather than repeating that shortcut alone. */
static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline))
bcf_query_result_t bcf36_classify_front_image_avx512(
    __m512i line, uint64_t metadata, uint32_t m, uint32_t r) {
  /* A segmented carry replaces the lower-endpoint/run-mask chain without
   * changing membership or the exact frontier. Twenty paired AMD 9600X
   * trials saved about 5% present and 7% absent complete-query cycles, with
   * 8% fewer instructions. Endpoint-dependent narrow loads and raw-coordinate
   * run intersections had failed earlier trials; keep whole-line predicates. */
  const uint64_t ending = _pdep_u64(UINT64_C(1) << m, ~metadata);
  const uint64_t equal = bcf_query_avx512_equal16(line, r) >> 4u;
  /* Skip only the empty predicate's deposit/add, not frontier inspection.
   * Twenty paired AMD 9600X PMU trials saved about 6% absent-query and 5%
   * mixed-query cycles, without an established present-query change.
   * Certifying that all equalities belong to this run before the carry saved
   * about 2% instructions but no convincing complete-query cycles in a later
   * twenty-pair trial. Preparing the ending lazily also penalized misses. */
  if (equal != 0u && bcf36_unary_run_any(metadata, equal, ending))
    return BCF_PRESENT;
  if ((ending >> m) < (UINT64_C(1) << BCF36_FRONT_CAPACITY))
    return BCF_ABSENT;
  BCF_TEST_EVENT(query_max_r_scan);
  const uint64_t greater = bcf_query_avx512_greater16(line, r) >> 4u;
  return bcf36_unary_run_any(metadata, greater, ending)
             ? BCF_ABSENT : BCF_POTENTIAL_BACKYARD;
}

static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline))
bcf_query_result_t query_front_bucket_bcf36_fused_avx512(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36, BCF_TEST_QUERY_KERNEL_AVX512);
  BCF_FUSED_RECORD36(BCF36_QUERY_AVX512);
  const __m512i line = _mm512_loadu_si512((const void *)bucket);
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  return bcf36_classify_front_image_avx512(line, metadata, m, r);
}

/* The caller holds the front lock, but waiters still touch byte 12 atomically.
 * Metadata uses a separate atomic byte load; vectors read only payload.
 * One-time AMD 9600X PMU qualification (-O3/LTO, five paired seeds) measured
 * 23-25% lower geometric-mean cycles/lookup for these level-zero kernels:
 * sparse/medium/dense static queries and dense public point, batch-64 and
 * four-thread queries, each present/absent. Every workload median improved;
 * admission and bucket locking were unchanged. A later query-local endpoint
 * transfer saved about 9% more static-core cycles in twenty paired trials;
 * managed point medians ranged from 0.5% faster to 0.7% slower. It is a static
 * simplification with a small managed tradeoff, not a general admission win. */
BCF_FUSED_FRONT_QUERY(
    query_front_bucket_bcf52t_fused_avx2, "avx2,bmi2", 51u, 103u, true,
    BCF_TEST_QUERY_FAMILY_52T, BCF_TEST_QUERY_KERNEL_AVX2, bcf_query_avx2_line_t,
    bcf_query_avx2_load52t(bucket), bcf_query_avx2_equal52t,
    bcf_query_avx2_greater52t, run.mask, (void)0)
BCF_FUSED_FRONT_QUERY(
    query_front_bucket_bcf52t_fused_avx512, "avx512f,avx512bw,bmi2", 51u,
    103u, true,
    BCF_TEST_QUERY_FAMILY_52T, BCF_TEST_QUERY_KERNEL_AVX512, __m512i,
    _mm512_maskz_loadu_epi8((UINT64_C(1) << 51u) - 1u, bucket + 13u),
    bcf_query_avx512_equal8, bcf_query_avx512_greater8, run.mask, (void)0)

#undef BCF_FUSED_RECORD36
#undef BCF_FUSED_FRONT_QUERY
#endif

/* The public fixed-profile APIs know their geometry already.  Keep that
 * knowledge through both the level-zero and expanded scalar lookup paths
 * instead of rediscovering it from the runtime configuration on every query. */
static bcf_query_result_t
query_front_bucket_bcf53_base_scalar(const bcf_filter_t *bf, uint32_t f,
                                     uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
#if defined(BCF_AARCH64_LE_NEON)
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_53,
                        BCF_TEST_QUERY_KERNEL_NEON);
  return mini_filter_query_bcf53_front_neon(bucket, m, r, BCF53_BUCKET_BYTES,
                                            0);
#else
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_53,
                        BCF_TEST_QUERY_KERNEL_SCALAR);
  return mini_filter_query_bcf53_front_scalar(bucket, m, r,
                                              BCF53_BUCKET_BYTES, 0);
#endif
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&        \
    (defined(__x86_64__) || defined(__i386__))
static bcf_query_result_t
query_front_bucket_bcf53_base_avx2(const bcf_filter_t *bf, uint32_t f,
                                   uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_53, BCF_TEST_QUERY_KERNEL_AVX2);
  /* A native-BMI2 direct-separator screen helped sparse front hits but
   * regressed dense absent lookups; keep one decoded view for both outcomes. */
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF53_META_BITS), BCF53_META_BITS);
  uint32_t start, length;
  bcf_bucket_view_range(&view, m, BCF53_M, &start, &length);
  bool found = bcf53_scan_avx2_whole(bucket, start, length, r);
  return bcf53_front_result_after_scan(bucket, m, r, BCF53_BUCKET_BYTES, 0,
                                       &view, found);
}

static bcf_query_result_t
query_front_bucket_bcf53_base_avx512(const bcf_filter_t *bf, uint32_t f,
                                     uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_53,
                        BCF_TEST_QUERY_KERNEL_AVX512);
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF53_META_BITS), BCF53_META_BITS);
  uint32_t start, length;
  bcf_bucket_view_range(&view, m, BCF53_M, &start, &length);
  bool found = bcf53_scan_avx512_whole(bucket, start, length, r);
  return bcf53_front_result_after_scan(bucket, m, r, BCF53_BUCKET_BYTES, 0,
                                       &view, found);
}
#endif

static bcf_query_result_t
query_front_bucket_bcf36_base_scalar(const bcf_filter_t *bf, uint32_t f,
                                     uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
#if defined(BCF_AARCH64_LE_NEON)
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36,
                        BCF_TEST_QUERY_KERNEL_NEON);
  return mini_filter_query_bcf36_front_neon(bucket, m, r, BCF36_BUCKET_BYTES,
                                            0);
#else
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36,
                        BCF_TEST_QUERY_KERNEL_SCALAR);
  return mini_filter_query_bcf36_front_scalar(bucket, m, r,
                                              BCF36_BUCKET_BYTES, 0);
#endif
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&        \
    (defined(__x86_64__) || defined(__i386__))
static bcf_query_result_t
query_front_bucket_bcf36_base_avx2(const bcf_filter_t *bf, uint32_t f,
                                   uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36, BCF_TEST_QUERY_KERNEL_AVX2);
#ifdef DRAUGR_BCF_TESTING
  __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_AVX2, __ATOMIC_RELAXED);
#endif
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF36_META_BITS), BCF36_META_BITS);
  uint32_t start, length;
  bcf_bucket_view_range(&view, m, BCF36_M, &start, &length);
  bool found = bcf36_scan_avx2_whole(bucket, start, length, r);
  return bcf36_front_result_after_scan(bucket, m, r, BCF36_BUCKET_BYTES, 0,
                                       &view, found);
}

static bcf_query_result_t
query_front_bucket_bcf36_base_avx512(const bcf_filter_t *bf, uint32_t f,
                                     uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36,
                        BCF_TEST_QUERY_KERNEL_AVX512);
#ifdef DRAUGR_BCF_TESTING
  __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_AVX512,
                   __ATOMIC_RELAXED);
#endif
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF36_META_BITS), BCF36_META_BITS);
  uint32_t start, length;
  bcf_bucket_view_range(&view, m, BCF36_M, &start, &length);
  bool found = bcf36_scan_avx512_whole(bucket, start, length, r);
  return bcf36_front_result_after_scan(bucket, m, r, BCF36_BUCKET_BYTES, 0,
                                       &view, found);
}
#endif

static bcf_query_result_t
query_front_bucket_bcf52t_base_scalar(const bcf_filter_t *bf, uint32_t f,
                                      uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES;
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF52T_META_BITS), BCF52T_META_BITS);
  uint32_t start, length;
#if defined(__aarch64__) && (!defined(__CBMC__) || \
                            defined(BCF_CBMC_ARM_METADATA_BINDING))
  bcf_front_range_two_word_residual(&view, m, BCF52T_M, &start, &length);
#else
  bcf_bucket_view_range(&view, m, BCF52T_M, &start, &length);
#endif
#if defined(BCF_AARCH64_LE_NEON)
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_52T,
                        BCF_TEST_QUERY_KERNEL_NEON);
#if defined(BCF_AARCH64_SVE_DISPATCH)
  bool found;
  if (bcf_aarch64_sve_selected) {
    found = bcf53_scan_sve_trusted(
        bcf_remainder_region_base_const(bucket, BCF52T_META_BITS) + start,
        length, (uint8_t)r);
  } else {
    found = bcf53_scan_neon(
        bcf_remainder_region_base_const(bucket, BCF52T_META_BITS),
        BCF52T_FRONT_CAPACITY, BCF52T_FRONT_CAPACITY, start, length, r);
  }
#else
  bool found = bcf53_scan_neon(
      bcf_remainder_region_base_const(bucket, BCF52T_META_BITS),
      BCF52T_FRONT_CAPACITY, BCF52T_FRONT_CAPACITY, start, length, r);
#endif
  return bcf52t_front_result_after_scan(bucket, m, r, BCF52T_BUCKET_BYTES,
                                        &view, found);
#else
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_52T,
                        BCF_TEST_QUERY_KERNEL_SCALAR);
  return mini_filter_query_bcf52t_front_scalar_with_view(
      bucket, m, r, BCF52T_BUCKET_BYTES, &view, start, length);
#endif
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&        \
    (defined(__x86_64__) || defined(__i386__))
static bcf_query_result_t
query_front_bucket_bcf52t_base_avx2(const bcf_filter_t *bf, uint32_t f,
                                    uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES;
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF52T_META_BITS), BCF52T_META_BITS);
  uint32_t start, length;
  bcf_bucket_view_range(&view, m, BCF52T_M, &start, &length);
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_52T,
                        BCF_TEST_QUERY_KERNEL_AVX2);
  bool found = bcf52t_scan_avx2_remainders(bucket, start, length, r);
  return bcf52t_front_result_after_scan(bucket, m, r, BCF52T_BUCKET_BYTES,
                                        &view, found);
}

static bcf_query_result_t
query_front_bucket_bcf52t_base_avx512(const bcf_filter_t *bf, uint32_t f,
                                      uint32_t m, uint32_t r) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES;
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF52T_META_BITS), BCF52T_META_BITS);
  uint32_t start, length;
  bcf_bucket_view_range(&view, m, BCF52T_M, &start, &length);
  BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_52T,
                        BCF_TEST_QUERY_KERNEL_AVX512);
  bool found = bcf52t_scan_avx512_remainders(bucket, start, length, r);
  return bcf52t_front_result_after_scan(bucket, m, r, BCF52T_BUCKET_BYTES,
                                        &view, found);
}
#endif

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
/* Candidate arrays are profile-local. Index 0 is the portable leaf;
 * unavailable vector entries deliberately fall back to it. */
static bcf_base_front_query_fn const g_bcf53_base_query_candidates[3] = {
    query_front_bucket_bcf53_base_scalar,
#if defined(DRAUGR_BCF_AVX2) && (defined(__x86_64__) || defined(__i386__))
    query_front_bucket_bcf53_base_avx2,
    query_front_bucket_bcf53_base_avx512,
#else
    query_front_bucket_bcf53_base_scalar,
    query_front_bucket_bcf53_base_scalar,
#endif
};

static bcf_base_front_query_fn const g_bcf36_base_query_candidates[3] = {
    query_front_bucket_bcf36_base_scalar,
#if defined(DRAUGR_BCF_AVX2) && (defined(__x86_64__) || defined(__i386__))
    query_front_bucket_bcf36_base_avx2,
    query_front_bucket_bcf36_base_avx512,
#else
    query_front_bucket_bcf36_base_scalar,
    query_front_bucket_bcf36_base_scalar,
#endif
};

static bcf_base_front_query_fn const g_bcf52t_base_query_candidates[3] = {
    query_front_bucket_bcf52t_base_scalar,
#if defined(DRAUGR_BCF_AVX2) && (defined(__x86_64__) || defined(__i386__))
    query_front_bucket_bcf52t_base_avx2,
    query_front_bucket_bcf52t_base_avx512,
#else
    query_front_bucket_bcf52t_base_scalar,
    query_front_bucket_bcf52t_base_scalar,
#endif
};

static void bcf_bind_base_query_dispatch(const bcf_cpu_features_t *features) {
  unsigned kernel = features->has_avx512bw ? 2u
                    : features->has_avx2   ? 1u
                                            : 0u;
  g_bcf53_base_query = g_bcf53_base_query_candidates[kernel];
  g_bcf36_base_query = g_bcf36_base_query_candidates[kernel];
  g_bcf52t_base_query = g_bcf52t_base_query_candidates[kernel];
  g_bcf53_base_lookup = bcf53_lookup_base_selected;
  g_bcf36_base_lookup = bcf36_lookup_base_selected;
  g_bcf52t_base_back_query = query_back_bucket_bcf52t_base_scalar;
#if defined(DRAUGR_BCF_AVX2) && defined(BCF_BMI2_DISPATCH) && !defined(__CBMC__)
  g_bcf52t_front_match = find_front_match_bcf52t_scalar;
  if (features->has_bmi2 && features->has_avx2)
    g_bcf52t_front_match = find_front_match_bcf52t_avx2;
#if defined(DRAUGR_BCF_AVX512)
  if (features->has_bmi2 && features->has_avx512bw)
    g_bcf52t_front_match = find_front_match_bcf52t_avx512;
#endif
#endif
  g_bcf_fixed_vector_promotion = false;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH) && BCF_USE_UINT128
  g_bcf_fixed_vector_promotion = features->has_avx512bw && features->has_bmi2;
#endif
#if defined(DRAUGR_BCF_AVX512) && defined(BCF_BMI2_DISPATCH)
  g_bcf52t_partial_delete = NULL;
  if (features->has_avx512bw && features->has_bmi2)
    g_bcf52t_partial_delete = mini_filter_delete_bcf52t_front_payload_first;
#endif
#if !defined(__CBMC__)
  g_bcf53_partial_insert = bcf53_front_partial_insert_portable;
  g_bcf36_partial_insert = bcf36_front_partial_insert_portable;
  g_bcf36_partial_delete = bcf36_front_partial_delete_portable;
  g_bcf53_base_insert_key = bcf53_base_insert_key_portable;
  g_bcf36_base_insert_key = bcf36_base_insert_key_portable;
  g_bcf36_base_delete_key = bcf36_base_delete_key_portable;
  g_bcf53_base_delete_key = bcf53_base_delete_key_portable;
#if defined(BCF_BMI2_DISPATCH)
  if (features->has_bmi2) {
    g_bcf53_partial_insert = bcf53_front_partial_insert_bmi2;
    g_bcf36_partial_insert = bcf36_front_partial_insert_bmi2;
    g_bcf36_partial_delete = bcf36_front_partial_delete_bmi2;
    g_bcf53_base_insert_key = bcf53_base_insert_key_bmi2;
    g_bcf36_base_insert_key = bcf36_base_insert_key_bmi2;
    g_bcf36_base_delete_key = bcf36_base_delete_key_bmi2;
    g_bcf53_base_delete_key = bcf53_base_delete_key_bmi2;
#if defined(DRAUGR_BCF_AVX2)
    if (features->has_avx2) {
      g_bcf53_base_insert_key = bcf53_base_insert_key_avx2;
      g_bcf36_base_insert_key = bcf36_base_insert_key_avx2;
      g_bcf53_base_delete_key = bcf53_base_delete_key_avx2;
      g_bcf36_base_delete_key = bcf36_base_delete_key_avx2;
    }
#endif
#if defined(DRAUGR_BCF_AVX512)
    if (features->has_avx512bw) {
      bcf_fixed_hot_prepare_avx512();
      g_bcf36_base_insert_key = bcf36_base_insert_key_avx512;
      g_bcf36_base_delete_key = bcf36_base_delete_key_avx512;
    }
    if (features->has_avx512bw && features->has_avx512vbmi) {
      g_bcf53_base_insert_key = bcf53_base_insert_key_avx512;
      g_bcf53_base_delete_key = bcf53_base_delete_key_avx512;
    }
#endif
  }
#endif
#endif
#if defined(DRAUGR_BCF_AVX2) && defined(BCF_BMI2_DISPATCH)
  if (features->has_bmi2) {
    g_bcf52t_base_back_query = query_back_bucket_bcf52t_base_bmi2;
    if (kernel == 1u) {
      g_bcf53_base_query = query_front_bucket_bcf53_fused_avx2;
      g_bcf36_base_query = query_front_bucket_bcf36_fused_avx2;
      g_bcf52t_base_query = query_front_bucket_bcf52t_fused_avx2;
      g_bcf53_base_lookup = bcf53_lookup_base_fused_avx2;
      g_bcf36_base_lookup = bcf36_lookup_base_fused_avx2;
    } else if (kernel == 2u) {
      g_bcf53_base_query = query_front_bucket_bcf53_fused_avx512;
      g_bcf36_base_query = query_front_bucket_bcf36_fused_avx512;
      g_bcf52t_base_query = query_front_bucket_bcf52t_fused_avx512;
      g_bcf53_base_lookup = bcf53_lookup_base_fused_avx512;
      g_bcf36_base_lookup = bcf36_lookup_base_fused_avx512;
#if defined(DRAUGR_BCF_AVX512)
      if (features->has_avx512vbmi)
        g_bcf36_base_lookup = bcf36_lookup_base_fused_vbmi;
#endif
    }
  }
#endif
}
#endif

static inline bcf_query_result_t
query_front_bucket_bcf53_base(const bcf_filter_t *bf, uint32_t f, uint32_t m,
                              uint32_t r) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  return g_bcf53_base_query(bf, f, m, r);
#else
  return query_front_bucket_bcf53_base_scalar(bf, f, m, r);
#endif
}

static inline bcf_query_result_t
query_front_bucket_bcf36_base(const bcf_filter_t *bf, uint32_t f, uint32_t m,
                              uint32_t r) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  return g_bcf36_base_query(bf, f, m, r);
#else
  return query_front_bucket_bcf36_base_scalar(bf, f, m, r);
#endif
}

static inline bcf_query_result_t
query_front_bucket_bcf52t_base(const bcf_filter_t *bf, uint32_t f, uint32_t m,
                               uint32_t r) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  return g_bcf52t_base_query(bf, f, m, r);
#else
  return query_front_bucket_bcf52t_base_scalar(bf, f, m, r);
#endif
}

#ifdef DRAUGR_BCF_TESTING
bcf_query_result_t bcf_test_query_fixed_base(const bcf_filter_t *bf,
                                             uint32_t m, uint32_t r) {
  assert(bf != NULL && bf->expansion_level == 0u);
  assert(m < bf->cfg.minibuckets);
  if (bf->cfg.minibuckets == BCF53_M)
    return query_front_bucket_bcf53_base(bf, 0u, m, r);
  if (bf->cfg.minibuckets == BCF52T_M)
    return query_front_bucket_bcf52t_base(bf, 0u, m, r);
  assert(bf->cfg.minibuckets == BCF36_M);
  return query_front_bucket_bcf36_base(bf, 0u, m, r);
}
#endif

#undef BCF_TRACK_BCF36_GENERIC

/* ============================================================================
 * BCF53-specialized backyard query (scalar)
 *
 * Hand-optimized for BCF53 back layout:
 *   - M == 53, element_bits == combined_rem_bits (12 bits)
 *   - Uses bit-packed access for combined remainders
 *   - Returns BCF_PRESENT/ABSENT only (no POTENTIAL_BACKYARD for back buckets)
 * ===========================================================================
 */

static inline uint32_t bcf_read_packed12(const uint8_t *payload,
                                         uint32_t index) {
  /* Read the two bytes containing the record, with shift 0/4. Slot 34's
   * window ends at payload byte 52, so no terminal guard is needed. Paired
   * AMD 9600X PMU trials saved about 1--2% of BCF53 lookup cycles. */
  const size_t offset = (size_t)index + (size_t)(index >> 1u);
  return (bcf_load_le16(payload + offset) >> ((index & 1u) * 4u)) &
         UINT32_C(0x0fff);
}

static inline uint32_t bcf_read_packed20(const uint8_t *payload,
                                         uint32_t index) {
  /* These callers use canonical 64-byte BCF36 buckets with 56 payload bytes.
   * Slot 21 reads bytes 52..55; the mask discards the final padding byte.
   * Paired AMD 9600X trials saved about 1% of AVX-512 churn cycles and 1--2%
   * of present lookup cycles when the promotion scan remained inlined. */
  const size_t offset = (size_t)index * 2u + (size_t)(index >> 1u);
  uint32_t word;
  memcpy(&word, payload + offset, sizeof(word));
  word = bcf_metadata_word32_from_le(word);
  return (word >> ((index & 1u) * 4u)) & UINT32_C(0xfffff);
}

BCF_TEST_VISIBLE bcf_query_result_t
mini_filter_query_bcf53_back_scalar(const uint8_t *bucket, uint32_t m,
                                    uint32_t combined_remainder,
                                    uint32_t back_bucket_bytes) {
  const uint32_t M = 53;
  const uint32_t meta_bits = BCF53_M + BCF53_BACK_CAPACITY;        /* 88 */
  (void)back_bucket_bytes;

  bcf_bucket_view_t view =
      bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);
  uint32_t m_start, m_count;
  /* A paired Cortex-A720 residual-selector screen saved about 9% on BCF53
   * backyard misses, but only 0.7-1.4% on natural 8K-front/85% lookup mixes;
   * BCF52T aggregate controls were neutral. Keep these backyard selectors. */
  bcf_bucket_view_range(&view, m, M, &m_start, &m_count);

  const uint8_t *payload = remainder_region_base_const(bucket, meta_bits);
  for (uint32_t i = m_start; i < m_start + m_count; i++) {
    if (bcf_read_packed12(payload, i) == combined_remainder) {
      return BCF_PRESENT;
    }
  }

  /* Backyard buckets are terminal — never return POTENTIAL_BACKYARD.
   * Only front queries perform prefix-pruned potential-backyard logic. */
  return BCF_ABSENT;
}

/* ============================================================================
 * BCF36-specialized backyard query (scalar)
 *
 * Hand-optimized for BCF36 back layout:
 *   - M == 36, element_bits == combined_rem_bits (20 bits)
 *   - Uses bit-packed access for combined remainders
 *   - Returns BCF_PRESENT/ABSENT only (no POTENTIAL_BACKYARD for back buckets)
 * ===========================================================================
 */
BCF_TEST_VISIBLE bcf_query_result_t
mini_filter_query_bcf36_back_scalar(const uint8_t *bucket, uint32_t m,
                                    uint32_t combined_remainder,
                                    uint32_t back_bucket_bytes) {
  const uint32_t M = 36;
  const uint32_t meta_bits = BCF36_M + BCF36_BACK_CAPACITY; /* 58 */
  (void)back_bucket_bytes;

  /* The 58-bit metadata is one fixed scalar view. A one-time AMD 9600X PMU
   * comparison (twenty paired seeds, certified high-load state) found that
   * selecting this run from one view instead of three generic metadata scans
   * reduced BCF36 present/absent lookup cycles by 19--26% and retired
   * instructions by 18--22% for both AVX2 and AVX-512 front kernels. */
  const bcf_bucket_view_t view =
      bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);
  uint32_t m_start, m_count;
  bcf36_back_range_residual(&view, m, M, &m_start, &m_count);

  if (m_count == 0)
    return BCF_ABSENT;

  const uint8_t *payload = remainder_region_base_const(bucket, meta_bits);
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_METADATA_ENTRY)
  bcf_cbmc_arm_metadata_run(bucket, payload, m, M, meta_bits, 20u,
                            m_start, m_count);
  return BCF_ABSENT;
#endif
  /* Unroll by four while retaining bounded containing-record reads. */
  uint32_t i = m_start;
  while (i + 4u <= m_start + m_count) {
    if (bcf_read_packed20(payload, i + 0u) == combined_remainder)
      return BCF_PRESENT;
    if (bcf_read_packed20(payload, i + 1u) == combined_remainder)
      return BCF_PRESENT;
    if (bcf_read_packed20(payload, i + 2u) == combined_remainder)
      return BCF_PRESENT;
    if (bcf_read_packed20(payload, i + 3u) == combined_remainder)
      return BCF_PRESENT;
    i += 4u;
  }
  while (i < m_start + m_count) {
    if (bcf_read_packed20(payload, i) == combined_remainder)
      return BCF_PRESENT;
    i++;
  }

  /* Backyard buckets are terminal — never return POTENTIAL_BACKYARD.
   * Only front queries perform prefix-pruned potential-backyard logic. */
  return BCF_ABSENT;
}

/* ============================================================================
 * Test-only accessors — expose hardcoded widths used by specialized back query
 * helpers. Benchmarks use these to verify the specialized paths match the
 * actual storage layout (combined_rem_bits only, no mini-bucket bits).
 * ===========================================================================
 */
uint32_t bcf_bcf53_back_query_element_bits(void) {
  /* Mirrors the hardcoded element_bits in mini_filter_query_bcf53_back_scalar
   */
  return BCF53_REM_BITS + BCF53_CRUMB_BITS; /* 12 bits */
}

uint32_t bcf_bcf36_back_query_element_bits(void) {
  /* Mirrors the hardcoded element_bits in mini_filter_query_bcf36_back_scalar
   */
  return BCF36_COMBINED_REM_BITS;
}

/* RemoveFrontBucket: remove remainder from front-yard bucket.
 * Returns true if deleted, false if not found. Fixed paper layouts select
 * their specialized representation path; expanded layouts use the generic
 * packed path. */
static bool remove_front_bucket(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                uint32_t r) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  if (bcf_is_bcf53_front_layout(bf)) {
    return mini_filter_delete_bcf53_front_scalar(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
  if (bcf_is_bcf36_front_layout(bf)) {
    return mini_filter_delete_bcf36_front_scalar(
        bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset);
  }
  /* Unknown layout: fall back to generic */
  return mini_filter_delete(bucket, bf->front_meta_bits, bf->cfg.minibuckets,
                            bf->cfg.front_capacity, bf->front_element_bits,
                            bf->cfg.rem_bits, m, r, bf->front_bucket_bytes,
                            bf->front_data_bit_offset);
}

static inline void meta_remove_one104_selected(uint8_t *meta, uint32_t pos) {
#if BCF_USE_UINT128
  meta_remove_one104(meta, pos);
#else
  meta_remove_one_scalar(meta, BCF53_META_BITS, pos);
#endif
}

static inline __attribute__((always_inline, unused)) bool
remove_front_bucket_bcf53_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                               uint32_t r,
                               const bcf_bucket_view_t *view) {
  /* Keep the fixed base-layout commit in the caller.  A one-time AMD 9600X
   * PMU comparison over complete fill/empty traces found 15--16% fewer
   * deletion cycles and about 9% fewer branches than re-entering the general
   * specialized wrapper.  The analogous BCF36 rewrite was cycle-neutral and
   * retired about 10% more instructions, so it deliberately remains below. */
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint32_t zero_pos;
  const uint32_t start =
      bcf_bucket_view_insert_position(view, m, &zero_pos);
  const uint32_t length = (zero_pos - m) - start;
  uint8_t *payload = remainder_region_base(bucket, BCF53_META_BITS);
  uint32_t found = start;
  while (found < start + length && payload[found] != (uint8_t)r)
    ++found;
  if (found == start + length)
    return false;
  memmove(payload + found, payload + found + 1u,
          view->count - found - 1u);
#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("bcf53_front_delete_base", "front", f, bucket,
                           BCF53_META_BITS, BCF53_M, m, zero_pos);
#endif
  meta_remove_one104_selected(bucket_meta(bucket, BCF53_META_BITS), zero_pos);
  return true;
}

static __attribute__((unused)) bool
remove_front_bucket_bcf36_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                               uint32_t r,
                               const bcf_bucket_view_t *view) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  return mini_filter_delete_bcf36_front_scalar_with_view(
      bucket, m, r, bf->front_bucket_bytes, bf->front_data_bit_offset, view);
}

static inline bool remove_front_bucket_bcf36_partial_selected(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    const bcf_bucket_view_t *view) {
  assert(view != NULL);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  return g_bcf36_partial_delete(bf, f, m, r, view->count,
                                view->metadata.lo);
#else
  return bcf36_front_partial_delete_portable(
      bf, f, m, r, view->count, view->metadata.lo);
#endif
}

static bool remove_front_bucket_bcf52t_base(bcf_filter_t *bf, uint32_t f,
                                            uint32_t m, uint32_t r,
                                            const bcf_bucket_view_t *view) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES;
  return mini_filter_delete_bcf52t_front_with_view(bucket, m, r, view);
}

/* Full-front deletion is transactional: it locates the requested front
 * record and all possible promotions before changing either tier.  Return the
 * exact front position so commit does not repeat the same run scan. Internal
 * bounds are already established, so the x86 leaves omit the public scan
 * guards and use the compact BCF36 mask. Twenty paired PMU runs reduced
 * complete-delete cycles about 0.7--1.3% across both profiles and ISAs. A
 * scalar fast path for one- and two-record runs instead regressed cycles by
 * 2--12%; retain the whole-line SIMD search for every nonportable leaf. */
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&       \
    (defined(__x86_64__) || defined(__i386__))
#include "bcf_query_x86.h"
#if defined(__AVX2__)
#define BCF_FIXED_FIND_AVX2_ATTR                                             \
  __attribute__((target("avx2"), always_inline))
#else
#define BCF_FIXED_FIND_AVX2_ATTR __attribute__((target("avx2")))
#endif
#if defined(__AVX512F__) && defined(__AVX512BW__)
#define BCF_FIXED_FIND_AVX512_ATTR                                           \
  __attribute__((target("avx512f,avx512bw"), always_inline))
#else
#define BCF_FIXED_FIND_AVX512_ATTR                                           \
  __attribute__((target("avx512f,avx512bw")))
#endif
#define DEFINE_FIXED_FRONT_FIND(name_, attr_, line_type_, load_, equal_,     \
                                payload_offset_)                             \
  static inline attr_ uint32_t name_(                                       \
      const uint8_t *bucket, uint32_t start, uint32_t count,                 \
      uint32_t target) {                                                     \
    /* BCF53's empty terminal run starts at bit 64. Its zero mask makes      \
     * wrapping that otherwise-invalid shift to zero exact and branch-free. */ \
    const uint64_t matches =                                                 \
        equal_(load_(bucket), target) &                                      \
        (bcf_low_mask64(count) << (((payload_offset_) + start) & 63u));      \
    return matches == 0u                                                     \
               ? UINT32_MAX                                                  \
               : (uint32_t)__builtin_ctzll(matches) - (payload_offset_);     \
  }

DEFINE_FIXED_FRONT_FIND(bcf53_find_avx2_unchecked, BCF_FIXED_FIND_AVX2_ATTR, \
                        bcf_query_avx2_line_t, bcf_query_avx2_load,          \
                        bcf_query_avx2_equal8, 13u)
DEFINE_FIXED_FRONT_FIND(bcf36_find_avx2_unchecked, BCF_FIXED_FIND_AVX2_ATTR, \
                        bcf_query_avx2_line_t, bcf_query_avx2_load,          \
                        bcf_query_avx2_equal16_compact, 4u)
DEFINE_FIXED_FRONT_FIND(bcf53_find_avx512_unchecked,                         \
                        BCF_FIXED_FIND_AVX512_ATTR, __m512i,                \
                        _mm512_loadu_si512, bcf_query_avx512_equal8, 13u)
DEFINE_FIXED_FRONT_FIND(bcf36_find_avx512_unchecked,                         \
                        BCF_FIXED_FIND_AVX512_ATTR, __m512i,                \
                        _mm512_loadu_si512, bcf_query_avx512_equal16, 4u)
#undef DEFINE_FIXED_FRONT_FIND
#undef BCF_FIXED_FIND_AVX512_ATTR
#undef BCF_FIXED_FIND_AVX2_ATTR
#endif

static uint32_t find_front_match_bcf53_base(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    const bcf_bucket_view_t *view) {
  const uint8_t *bucket =
      bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint32_t start, count;
  /* Constant 104-bit match/promotion selectors saved instructions but
   * regressed dense-delete cycles about 1% in paired AMD 9600X trials. */
  bcf_bucket_view_range(view, m, BCF53_M, &start, &count);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&       \
    (defined(__x86_64__) || defined(__i386__))
  const int kernel = bcf_runtime_dispatch_get_selected_kernel();
  if (kernel == 2)
    return bcf53_find_avx512_unchecked(bucket, start, count, r);
  if (kernel == 1)
    return bcf53_find_avx2_unchecked(bucket, start, count, r);
#endif
  const uint8_t *payload =
      remainder_region_base_const(bucket, BCF53_META_BITS);
  for (uint32_t i = start; i < start + count; ++i) {
    if (payload[i] == (uint8_t)r)
      return i;
  }
  return UINT32_MAX;
}

static uint32_t find_front_match_bcf36_base(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    const bcf_bucket_view_t *view) {
  const uint8_t *bucket =
      bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint32_t start, count;
  BCF36_FRONT_RANGE64(view->metadata.lo, m, start, count);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&       \
    (defined(__x86_64__) || defined(__i386__))
  const int kernel = bcf_runtime_dispatch_get_selected_kernel();
  if (kernel == 2)
    return bcf36_find_avx512_unchecked(bucket, start, count, r);
  if (kernel == 1)
    return bcf36_find_avx2_unchecked(bucket, start, count, r);
#endif
  const uint8_t *payload =
      remainder_region_base_const(bucket, BCF36_META_BITS);
  for (uint32_t i = start; i < start + count; ++i) {
    if (bcf_load_le16(payload + (size_t)i * 2u) == r)
      return i;
  }
  return UINT32_MAX;
}

#undef BCF36_FRONT_RANGE64
#undef BCF36_RANGE_MUTATION_OFFSET
#undef BCF36_FRONT_TERMINAL64
#undef BCF36_TERMINAL_MUTATION_OFFSET
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && !defined(__CBMC__)
/* Return the first owned payload index using the already held metadata view;
 * a preliminary membership query followed by a scalar scan repeats this work.
 * All ordinary vector reads exclude the atomic lock byte. An always-valid
 * binding avoids a nullable-dispatch branch: twenty paired AMD 9600X trials
 * saved about 4% wide complete-deletion and 3% churn cycles. Narrow/scalar
 * complete-deletion controls were neutral, not separate speedup claims.
 * One combined LTO build changed an unrelated X decoder and cost 2.5% on
 * BCF36X churn. Retain this locator's measured gain; that build-specific
 * compiler interaction is not a portable cost of the locator algorithm. */
static uint32_t find_front_match_bcf52t_scalar(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    const bcf_bucket_view_t *view) {
  const uint8_t *payload = bf->front_buckets + (size_t)f * 64u + 13u;
  uint32_t start, count;
  bcf_bucket_view_range(view, m, BCF52T_M, &start, &count);
  for (uint32_t i = start; i < start + count; ++i)
    if (payload[i] == (uint8_t)r)
      return i;
  return UINT32_MAX;
}

static __attribute__((target("avx2,bmi2"))) uint32_t
find_front_match_bcf52t_avx2(const bcf_filter_t *bf, uint32_t f,
                            uint32_t m, uint32_t r,
                            const bcf_bucket_view_t *view) {
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES;
  const uint64_t equal = bcf_query_avx2_equal52t(
      bcf_query_avx2_load52t(bucket), r);
  if (equal == 0u)
    return UINT32_MAX;
  const bcf_query_run_mask_t run = bcf_query_run_mask(
      view->metadata.lo, view->metadata.hi, m, UINT64_C(0x7fffffffff), true);
  const uint64_t owned = equal & run.mask;
  return owned ? (uint32_t)__builtin_ctzll(owned) : UINT32_MAX;
}
#if defined(DRAUGR_BCF_AVX512)
static __attribute__((target("avx512f,avx512bw,bmi2"))) uint32_t
find_front_match_bcf52t_avx512(const bcf_filter_t *bf, uint32_t f,
                              uint32_t m, uint32_t r,
                              const bcf_bucket_view_t *view) {
  const uint8_t *payload =
      bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES + 13u;
  const uint64_t mask = (UINT64_C(1) << BCF52T_FRONT_CAPACITY) - 1u;
  const __m512i line = _mm512_maskz_loadu_epi8(mask, payload);
  const uint64_t equal = (uint64_t)_mm512_mask_cmpeq_epi8_mask(
      mask, line, _mm512_set1_epi8((char)r));
  if (equal == 0u)
    return UINT32_MAX;
  const bcf_query_run_mask_t run = bcf_query_run_mask(
      view->metadata.lo, view->metadata.hi, m, UINT64_C(0x7fffffffff), true);
  const uint64_t owned = equal & run.mask;
  return owned ? (uint32_t)__builtin_ctzll(owned) : UINT32_MAX;
}
#endif
#endif
static uint32_t find_front_match_bcf52t_base(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    const bcf_bucket_view_t *view) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && !defined(__CBMC__)
  return g_bcf52t_front_match(bf, f, m, r, view);
#else
#if !defined(__aarch64__) || defined(__CBMC__)
  if (query_front_bucket_bcf52t_base(bf, f, m, r) != BCF_PRESENT)
    return UINT32_MAX;
#endif
  /* The AArch64 full-front preflight already owns the front and has its
   * logical metadata view. Return the first matching index from one scan,
   * without querying the same front again merely to establish membership.
   * Promotion selection and publication retain their original ordering. */
  const uint8_t *bucket =
      bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES;
  const uint8_t *payload =
      remainder_region_base_const(bucket, BCF52T_META_BITS);
  uint32_t start, count;
#if defined(__aarch64__) && !defined(__CBMC__)
  bcf_front_range_two_word_residual(view, m, BCF52T_M, &start, &count);
#else
  bcf_bucket_view_range(view, m, BCF52T_M, &start, &count);
#endif
  for (uint32_t i = start; i < start + count; ++i) {
    if (payload[i] == (uint8_t)r)
      return i;
  }
  return UINT32_MAX;
#endif
}

#ifdef DRAUGR_BCF_TESTING
uint32_t bcf_test_find_bcf52t_front_match(const uint8_t bucket[64], uint32_t m,
                                         uint32_t remainder) {
  bcf_filter_t bf = {0};
  bf.cfg = bcf52t_config;
  bf.num_front_buckets = 1u;
  bf.front_bucket_bytes = BCF52T_BUCKET_BYTES;
  bf.front_meta_bits = BCF52T_META_BITS;
  bf.front_element_bits = BCF52T_REM_BITS;
  bf.base_rem_bits = BCF52T_REM_BITS;
  bf.front_buckets = (uint8_t *)bucket;
  const bcf_bucket_view_t view = bcf_bucket_view_load(bucket, BCF52T_META_BITS);
  return find_front_match_bcf52t_base(&bf, 0u, m, remainder, &view);
}
#endif

#define DEFINE_FIXED_SELECTED_FRONT_REMOVE(name_, META_BITS_, M_,            \
                                           ELEMENT_BYTES_, meta_remove_)      \
  static bool name_(bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,   \
                    uint32_t index, const bcf_bucket_view_t *view) {         \
    (void)r;                                                                 \
    if (index >= view->count)                                                \
      return false;                                                          \
    uint8_t *bucket = bf->front_buckets + (size_t)f * 64u;                  \
    uint8_t *payload = remainder_region_base(bucket, (META_BITS_));          \
    assert((ELEMENT_BYTES_) == 1u                                            \
               ? payload[index] == (uint8_t)r                               \
               : bcf_load_le16(payload + (size_t)index * 2u) == r);         \
    memmove(payload + (size_t)index * (ELEMENT_BYTES_),                      \
            payload + (size_t)(index + 1u) * (ELEMENT_BYTES_),              \
            (size_t)(view->count - index - 1u) * (ELEMENT_BYTES_));          \
    const uint32_t zero_pos =                                                \
        bcf_meta_view_find_zero(&view->metadata, m);                         \
    meta_remove_(bucket_meta(bucket, (META_BITS_)), zero_pos);               \
    return true;                                                             \
  }

DEFINE_FIXED_SELECTED_FRONT_REMOVE(remove_selected_front_bcf53_base,
                                   BCF53_META_BITS, BCF53_M, 1u,
                                   meta_remove_one104_selected)
DEFINE_FIXED_SELECTED_FRONT_REMOVE(remove_selected_front_bcf36_base,
                                   BCF36_META_BITS, BCF36_M, 2u,
                                   meta_remove_one64)
DEFINE_FIXED_SELECTED_FRONT_REMOVE(remove_selected_front_bcf52t_base,
                                   BCF52T_META_BITS, BCF52T_M, 1u,
                                   meta_remove_one103_locked)
#undef DEFINE_FIXED_SELECTED_FRONT_REMOVE

static inline void bcf_store_front8(uint8_t *payload, uint32_t index,
                                    uint32_t value) {
  payload[index] = (uint8_t)value;
}

static inline void bcf_store_front16(uint8_t *payload, uint32_t index,
                                     uint32_t value) {
  payload[(size_t)index * 2u] = (uint8_t)value;
  payload[(size_t)index * 2u + 1u] = (uint8_t)(value >> 8u);
}

/* Replacing a deleted prefix record with the smallest owned backyard record
 * keeps the front full. The promoted pair is no smaller than the old maximum,
 * but remainders within a mini-bucket need not be physically sorted. Preserve
 * insertion at the start of its run, with one payload shift and unary count
 * transfer; ordinary remove then insert would reconstruct the same state. */
#define DEFINE_FIXED_PROMOTION_FRONT_REPLACE(                                \
    name_, META_BITS_, M_, CAPACITY_, ELEMENT_BYTES_, store_,                \
    meta_transfer_)                                                          \
  static bool name_(bcf_filter_t *bf, uint32_t f, uint32_t removed_m,       \
                    uint32_t removed_r, uint32_t removed_index,              \
                    uint32_t promoted_m, uint32_t promoted_r,                \
                    const bcf_bucket_view_t *view) {                         \
    if (view->count != (CAPACITY_) || removed_index >= view->count)          \
      return false;                                                          \
    (void)removed_r;                                                         \
    uint8_t *bucket = bf->front_buckets + (size_t)f * 64u;                  \
    uint8_t *payload = remainder_region_base(bucket, (META_BITS_));          \
    assert(((ELEMENT_BYTES_) == 1u                                           \
                ? payload[removed_index]                                    \
                : bcf_load_le16(payload + (size_t)removed_index * 2u)) ==   \
           removed_r);                                                       \
    uint32_t old_max_m;                                                      \
    assert(bcf_bucket_view_max_m(view, &old_max_m) &&                        \
           promoted_m >= old_max_m);                                        \
    (void)old_max_m;                                                         \
    uint32_t insert_index =                                                  \
        bcf_bucket_view_start(view, promoted_m, (M_));                       \
    if (removed_m < promoted_m)                                             \
      --insert_index;                                                        \
    assert(insert_index < (CAPACITY_));                                      \
    if (insert_index < removed_index) {                                      \
      memmove(payload + (size_t)(insert_index + 1u) * (ELEMENT_BYTES_),     \
              payload + (size_t)insert_index * (ELEMENT_BYTES_),            \
              (size_t)(removed_index - insert_index) *                      \
                  (ELEMENT_BYTES_));                                        \
    } else if (insert_index > removed_index) {                               \
      memmove(payload + (size_t)removed_index * (ELEMENT_BYTES_),           \
              payload + (size_t)(removed_index + 1u) * (ELEMENT_BYTES_),    \
              (size_t)(insert_index - removed_index) *                      \
                  (ELEMENT_BYTES_));                                        \
    }                                                                        \
    store_(payload, insert_index, promoted_r);                              \
    if (removed_m != promoted_m) {                                           \
      const uint32_t remove_zero =                                          \
          bcf_meta_view_find_zero(&view->metadata, removed_m);              \
      const uint32_t original_insert_zero =                                 \
          (CAPACITY_) + promoted_m;                                          \
      meta_transfer_(bucket_meta(bucket, (META_BITS_)), remove_zero,         \
                     original_insert_zero);                                 \
    }                                                                        \
    return true;                                                             \
  }

static bool replace_promoted_front_bcf53_base(
    bcf_filter_t *bf, uint32_t f, uint32_t removed_m, uint32_t removed_r,
    uint32_t removed_index, uint32_t promoted_m, uint32_t promoted_r,
    const bcf_bucket_view_t *view) {
  if (view->count != BCF53_FRONT_CAPACITY ||
      removed_index >= view->count)
    return false;
  uint8_t *bucket =
      bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint8_t *payload = remainder_region_base(bucket, BCF53_META_BITS);
  assert(payload[removed_index] == (uint8_t)removed_r);
  (void)payload;
  (void)removed_r;
  uint32_t old_max_m;
  assert(bcf_bucket_view_max_m(view, &old_max_m) &&
         promoted_m >= old_max_m);
  (void)old_max_m;
  uint32_t insert_index =
      bcf_bucket_view_start(view, promoted_m, BCF53_M);
  if (removed_m < promoted_m)
    --insert_index;
  assert(insert_index < BCF53_FRONT_CAPACITY);

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) &&     \
    !defined(BCF_NO_BMI2) && (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 2 &&
      bcf_runtime_dispatch_has_avx512vbmi()) {
    bcf53_front_replace_payload_avx512(bf, f, removed_index, insert_index,
                                        promoted_r);
  } else
#endif
  {
    if (insert_index < removed_index) {
      memmove(payload + insert_index + 1u, payload + insert_index,
              removed_index - insert_index);
    } else if (insert_index > removed_index) {
      memmove(payload + removed_index, payload + removed_index + 1u,
              insert_index - removed_index);
    }
    bcf_store_front8(payload, insert_index, promoted_r);
  }
  if (removed_m != promoted_m) {
    const uint32_t remove_zero =
        bcf_meta_view_find_zero(&view->metadata, removed_m);
    /* Promotion is at or beyond the old maximum mini-bucket: every resident
     * precedes this separator in the original full-front image. Using its
     * known position retired about 3% fewer dense-delete instructions in
     * paired AMD 9600X PMU trials; payload insertion order is unchanged. */
    const uint32_t original_insert_zero = BCF53_FRONT_CAPACITY + promoted_m;
    meta_transfer_one104_selected(bucket_meta(bucket, BCF53_META_BITS),
                                  remove_zero, original_insert_zero);
  }
  return true;
}

static bool replace_promoted_front_bcf36_base(
    bcf_filter_t *bf, uint32_t f, uint32_t removed_m, uint32_t removed_r,
    uint32_t removed_index, uint32_t promoted_m, uint32_t promoted_r,
    const bcf_bucket_view_t *view) {
  if (view->count != BCF36_FRONT_CAPACITY ||
      removed_index >= view->count)
    return false;
  uint8_t *bucket =
      bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint8_t *payload = remainder_region_base(bucket, BCF36_META_BITS);
  assert(bcf_load_le16(payload + (size_t)removed_index * 2u) == removed_r);
  (void)payload;
  /* Appending a promotion at the tail removes one wide permutation, but
   * twenty paired AMD 9600X trials did not establish a complete-delete cycle
   * gain. Keep the existing placement rather than favoring a different packing. */
  (void)removed_r;
  uint32_t old_max_m;
  assert(bcf_bucket_view_max_m(view, &old_max_m) &&
         promoted_m >= old_max_m);
  (void)old_max_m;
  uint32_t insert_index =
      promoted_m == 0u
          ? 0u
          : bcf_meta64_find_zero(view->metadata.lo, promoted_m - 1u) -
                (promoted_m - 1u);
  if (removed_m < promoted_m)
    --insert_index;
  assert(insert_index < BCF36_FRONT_CAPACITY);

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) &&     \
    !defined(BCF_NO_BMI2) && (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 2) {
    bcf36_front_replace_payload_avx512(bf, f, removed_index, insert_index,
                                       promoted_r);
  } else
#endif
  {
    if (insert_index < removed_index) {
      memmove(payload + (size_t)(insert_index + 1u) * 2u,
              payload + (size_t)insert_index * 2u,
              (size_t)(removed_index - insert_index) * 2u);
    } else if (insert_index > removed_index) {
      memmove(payload + (size_t)removed_index * 2u,
              payload + (size_t)(removed_index + 1u) * 2u,
              (size_t)(insert_index - removed_index) * 2u);
    }
    bcf_store_front16(payload, insert_index, promoted_r);
  }
  if (removed_m != promoted_m) {
    const uint32_t remove_zero =
        bcf_meta64_find_zero(view->metadata.lo, removed_m);
    /* Reusing the original removed separator and deriving the promoted
     * separator as capacity + promoted_m saved instructions in AMD 9600X
     * trials, but only about 1% of complete-delete cycles. A bounded-zero
     * predecessor also failed to improve cycles; retain the existing selects. */
    const uint32_t original_insert_zero =
        bcf_meta64_find_zero(view->metadata.lo, promoted_m);
    meta_transfer_one64(bucket_meta(bucket, BCF36_META_BITS), remove_zero,
                        original_insert_zero);
  }
  return true;
}

/* Combine payload replacement and reuse the full-front separator position,
 * but keep atomic access to the shared lock byte in both metadata edits.
 * Paired AMD 9600X PMU trials saved about 4--6% of dense-delete cycles versus
 * separate removal, post-removal view reconstruction and promotion insertion. */
DEFINE_FIXED_PROMOTION_FRONT_REPLACE(
    replace_promoted_front_bcf52t_base, BCF52T_META_BITS, BCF52T_M,
    BCF52T_FRONT_CAPACITY, 1u, bcf_store_front8, meta_transfer_one103_locked)
#undef DEFINE_FIXED_PROMOTION_FRONT_REPLACE

/* ============================================================================
 * Backyard bucket operations
 *
 * Backyard buckets store combined remainders (crumb << rem_bits | remainder)
 * instead of just the remainder. We use back_write/read_remainder for
 * combined_rem_bits width.
 * ============================================================================
 */

/* Backyard insert: stores combined remainder only, maintaining mini-bucket
 * ordering. Uses the unified (M+C)-bit unary-encoded metadata layout. */
static mini_insert_result_t insert_back_bucket(bcf_filter_t *bf, uint32_t b,
                                               uint32_t m,
                                               uint32_t combined_rem) {
  uint8_t *bucket = bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, bf->back_meta_bits), bf->back_meta_bits);
  uint32_t count = view.count;
  uint32_t capacity = bf->cfg.back_capacity;
  uint32_t M = bf->cfg.minibuckets;

  if (count < capacity) {
    /* Insert at correct position for mini-bucket m.
     * Elements are stored in mini-bucket order, with metadata entries. */
    uint32_t insert_pos = bcf_bucket_view_start(&view, m, M);
    if (bf->back_data_bit_offset == 0) {
      uint8_t *payload = remainder_region_base(bucket, bf->back_meta_bits);
      uint32_t payload_bits =
          (bf->back_bucket_bytes - (uint32_t)meta_byte_width(
                                       bf->back_meta_bits)) *
          8u;
      packed_shift_right(payload, payload_bits,
                         insert_pos * bf->back_element_bits,
                         count * bf->back_element_bits,
                         bf->back_element_bits);
    } else {
      for (uint32_t i = count; i > insert_pos; i--) {
        uint32_t elem = back_read_for_filter(bf, bucket, i - 1);
        back_write_for_filter(bf, bucket, i, elem);
      }
    }
    /* Write the combined remainder only; the mini-bucket is positional. */
    back_write_for_filter(bf, bucket, insert_pos, combined_rem);
    /* The payload start already identifies this unary run. Extending it
     * at the start gives the same image as selecting its trailing zero,
     * including for the 87-bit threaded writer's atomic lock-byte commit. */
    const uint32_t zero_pos = insert_pos + m;
#if BCF_USE_UINT128
    if (bcf_is_bcf53_back_layout(bf))
      meta_insert_one88(bucket_meta(bucket, bf->back_meta_bits), zero_pos);
    else if (bcf_is_bcf36_back_layout(bf))
      meta_insert_one58(bucket_meta(bucket, bf->back_meta_bits), zero_pos);
    else
#endif
      meta_insert_one(bucket_meta(bucket, bf->back_meta_bits),
                      bf->back_meta_bits, zero_pos);

    return (mini_insert_result_t){.evict_m = -1, .evict_r = 0};
  }

  /* Bucket full: backyard does not evict per the paper.
   * Return evict_m=0 to signal failure to the caller. */
  mini_insert_result_t res = {.evict_m = 0, .evict_r = 0};
  return res;
}

#define DEFINE_FIXED_BACK_INSERT(name_, META_BITS_, M_, CAPACITY_,            \
                                 ELEMENT_BITS_, packed_insert_, meta_insert_) \
  static mini_insert_result_t name_(bcf_filter_t *bf, uint32_t b,            \
                                    uint32_t m, uint32_t combined_rem) {      \
    uint8_t *bucket = bf->back_buckets + (size_t)b * 64u;                    \
    bcf_bucket_view_t view = bcf_bucket_view_load(                           \
        bucket_meta_const(bucket, (META_BITS_)), (META_BITS_));              \
    uint32_t count = view.count;                                              \
    if (count >= (CAPACITY_))                                                 \
      return (mini_insert_result_t){.evict_m = 0, .evict_r = 0};            \
    uint32_t insert_pos = bcf_bucket_view_start(&view, m, (M_));             \
    uint8_t *payload = remainder_region_base(bucket, (META_BITS_));          \
    uint32_t payload_bits =                                                  \
        (64u - (uint32_t)meta_byte_width((META_BITS_))) * 8u;                \
    packed_insert_(payload, payload_bits, insert_pos * (ELEMENT_BITS_),      \
                   count * (ELEMENT_BITS_), (ELEMENT_BITS_), combined_rem);  \
    uint32_t zero_pos = bcf_meta_view_find_zero(&view.metadata, m);          \
    meta_insert_(bucket_meta(bucket, (META_BITS_)), zero_pos);               \
    return (mini_insert_result_t){.evict_m = -1, .evict_r = 0};             \
  }

#if BCF_USE_UINT128
static inline __attribute__((unused)) mini_insert_result_t
insert_back_bucket_bcf53_base_from_view(
    bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined_rem,
    const bcf_bucket_view_t *view) {
  if (view->count >= BCF53_BACK_CAPACITY)
    return (mini_insert_result_t){.evict_m = 0, .evict_r = 0};
  uint8_t *bucket = bf->back_buckets + (size_t)b * BCF53_BUCKET_BYTES;
  const uint32_t insert_pos = bcf_bucket_view_start(view, m, BCF53_M);
  uint8_t *payload =
      remainder_region_base(bucket, BCF53_M + BCF53_BACK_CAPACITY);
  const uint32_t payload_bits =
      (BCF53_BUCKET_BYTES -
       (uint32_t)meta_byte_width(BCF53_M + BCF53_BACK_CAPACITY)) *
      8u;
  packed_insert_chunked(payload, payload_bits,
                        insert_pos * (BCF53_REM_BITS + BCF53_CRUMB_BITS),
                        view->count * (BCF53_REM_BITS + BCF53_CRUMB_BITS),
                        BCF53_REM_BITS + BCF53_CRUMB_BITS, combined_rem);
  const uint32_t zero_pos =
      bcf_meta_view_find_zero(&view->metadata, m);
  meta_insert_one88(
      bucket_meta(bucket, BCF53_M + BCF53_BACK_CAPACITY), zero_pos);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0};
}

static inline mini_insert_result_t insert_back_bucket_bcf52t_base(
    bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined_rem) {
  uint8_t *bucket = bf->back_buckets + (size_t)b * BCF52T_BUCKET_BYTES;
  enum { bits = BCF52T_M + BCF52T_BACK_CAPACITY };
  const bcf_bucket_view_t view = bcf_bucket_view_load(bucket, bits);
  if (view.count >= BCF52T_BACK_CAPACITY)
    return (mini_insert_result_t){.evict_m = 0, .evict_r = 0};
  uint32_t pos = bcf_bucket_view_start(&view, m, BCF52T_M);
  packed_insert_fixed_words(bucket + 11u, 53u * 8u, pos * 12u,
                            view.count * 12u, 12u, combined_rem);
  meta_insert_one(bucket, bits, pos + m);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0};
}

static inline mini_insert_result_t insert_back_bucket_bcf53_base_snapshot(
    bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined_rem,
    const bcf53_back_snapshot_t *snapshot) {
  if (snapshot->count >= BCF53_BACK_CAPACITY)
    return (mini_insert_result_t){.evict_m = 0, .evict_r = 0};
  const uint32_t insert_pos = m == 0u ? 0u
      : bcf53_back_snapshot_zero(snapshot, m - 1u) - (m - 1u);
  uint8_t *bucket = bf->back_buckets + (size_t)b * BCF53_BUCKET_BYTES;
  uint8_t *payload = remainder_region_base(bucket, 88u);
  packed_insert_fixed_words(payload, 53u * 8u, insert_pos * 12u,
                            snapshot->count * 12u, 12u, combined_rem);
  /* Extend the unary run at its start: identical metadata without another
   * separator select. Payload placement and duplicate order stay unchanged. */
  const uint32_t insert_bit_pos = insert_pos + m;
  meta_insert_one88(bucket_meta(bucket, 88u), insert_bit_pos);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0};
}

/* The masked snapshot contains all 36 separators in one word; no generic
 * view is needed. Select only the preceding separator, then extend the run
 * at start+m. A paired-selector helper added call setup, and a local
 * packed-pair trial had only a small AVX2 gain with neutral AVX-512 cycles
 * on AMD 9600X. */
static inline mini_insert_result_t insert_back_bucket_bcf36_base_snapshot(
    bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined_rem,
    const bcf36_back_snapshot_t *snapshot) {
  if (snapshot->count >= BCF36_BACK_CAPACITY)
    return (mini_insert_result_t){.evict_m = 0, .evict_r = 0};
  uint8_t *bucket = bf->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  const uint32_t insert_pos =
      m == 0u ? 0u : bcf_meta64_find_zero(snapshot->metadata, m - 1u) -
                          (m - 1u);
  uint8_t *payload =
      remainder_region_base(bucket, BCF36_M + BCF36_BACK_CAPACITY);
  const uint32_t payload_bits =
      (BCF36_BUCKET_BYTES -
       (uint32_t)meta_byte_width(BCF36_M + BCF36_BACK_CAPACITY)) *
      8u;
  packed_insert_fixed_words(payload, payload_bits,
                            insert_pos * BCF36_COMBINED_REM_BITS,
                            snapshot->count * BCF36_COMBINED_REM_BITS,
                            BCF36_COMBINED_REM_BITS, combined_rem);
  const uint32_t insert_bit_pos = insert_pos + m;
  meta_insert_one58(
      bucket_meta(bucket, BCF36_M + BCF36_BACK_CAPACITY), insert_bit_pos);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0};
}
#else
#define insert_back_bucket_bcf52t_base insert_back_bucket
#define insert_back_bucket_bcf53_base insert_back_bucket
#define insert_back_bucket_bcf36_base insert_back_bucket
static inline mini_insert_result_t insert_back_bucket_bcf53_base_snapshot(
    bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined_rem,
    const bcf53_back_snapshot_t *snapshot) {
  (void)snapshot;
  return insert_back_bucket(bf, b, m, combined_rem);
}
static inline mini_insert_result_t insert_back_bucket_bcf36_base_snapshot(
    bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined_rem,
    const bcf36_back_snapshot_t *snapshot) {
  (void)snapshot;
  return insert_back_bucket(bf, b, m, combined_rem);
}
#endif
#undef DEFINE_FIXED_BACK_INSERT

/* QueryBackBucket: query backyard bucket for combined remainder.
 * Uses unified (M+C)-bit unary-encoded metadata layout.
 * Returns BCF_PRESENT, BCF_POTENTIAL_BACKYARD, or BCF_ABSENT. */
static bcf_query_result_t query_back_bucket(const bcf_filter_t *bf, uint32_t b,
                                            uint32_t m, uint32_t combined_rem) {
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * bf->back_bucket_bytes;

  if (bcf_is_bcf53_back_layout(bf)) {
    return mini_filter_query_bcf53_back_scalar(bucket, m, combined_rem,
                                               bf->back_bucket_bytes);
  }
  if (bcf_is_bcf36_back_layout(bf)) {
    return mini_filter_query_bcf36_back_scalar(bucket, m, combined_rem,
                                               bf->back_bucket_bytes);
  }

  /* Generic fallback */
  uint32_t M = bf->cfg.minibuckets;
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, bf->back_meta_bits), bf->back_meta_bits);

  /* Scan slots belonging to mini-bucket m. */
  uint32_t m_start, m_count;
  bcf_bucket_view_range(&view, m, M, &m_start, &m_count);
  for (uint32_t i = m_start; i < m_start + m_count; i++) {
    uint32_t elem = back_read_for_filter(bf, bucket, i);
    if (elem == combined_rem) {
      return BCF_PRESENT;
    }
  }

  /* Backyard buckets are terminal — never return POTENTIAL_BACKYARD.
   * Only front queries perform prefix-pruned potential-backyard logic. */
  return BCF_ABSENT;
}

/* An expanded BCF52T front can have two CRUMB choices in one physical
 * backyard. Counter experiments on hot second-choice hits showed that
 * scanning that locked packed run once reduces both cycles and instructions.
 * The level-zero scalar kernel did not benefit, so its specialised probes are
 * retained. Check the first CRUMB before accepting the second to preserve the
 * logical probe order. */
__attribute__((noinline)) static uint32_t
bcf52t_query_back_bucket_aliased(const bcf_filter_t *bf, uint32_t b,
                                 uint32_t m, uint32_t first,
                                 uint32_t second) {
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  const bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, bf->back_meta_bits), bf->back_meta_bits);
  uint32_t start, count;
  bcf_bucket_view_range(&view, m, bf->cfg.minibuckets, &start, &count);
  bool second_found = false;
  for (uint32_t i = start; i < start + count; ++i) {
    const uint32_t value = back_read_for_filter(bf, bucket, i);
    if (value == first)
      return 0u;
    if (value == second)
      second_found = true;
  }
  return second_found ? 1u : 2u;
}

static bcf_query_result_t query_back_bucket_bcf53_base(const bcf_filter_t *bf,
                                                       uint32_t b, uint32_t m,
                                                       uint32_t combined) {
  const uint8_t *bucket = bf->back_buckets + (size_t)b * BCF53_BUCKET_BYTES;
  return mini_filter_query_bcf53_back_scalar(bucket, m, combined,
                                              BCF53_BUCKET_BYTES);
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(BCF_BMI2_DISPATCH) &&                                           \
    (defined(__x86_64__) || defined(__i386__))
/* Compare the complete remainder and CRUMB before selecting the run.
 * Each pair spans three or five bytes. The two shuffles align those bytes
 * across vector lanes. If no whole-byte fragments match, no nibble tests
 * are needed. Only the caller may decide membership,
 * since unused slots can also match. These are nonconcurrent buckets. */
static inline __attribute__((target("avx2,bmi2"), always_inline)) uint64_t
bcf_avx2_back_matches(const uint8_t bucket[64], uint32_t value, bool wide) {
  static const uint8_t phase12[64] = BCF_PACKED12_PHASE_BYTES;
  static const uint8_t phase20[64] = BCF_PACKED20_PHASE_BYTES;
  const uint32_t width = wide ? 20u : 12u;
  const uint64_t pair = value | ((uint64_t)value << width);
  const __m256i needle = _mm256_set1_epi64x((long long)pair);
  const bcf_query_avx2_line_t phase =
      bcf_query_avx2_load(wide ? phase20 : phase12);
  const bcf_query_avx2_line_t line = bcf_query_avx2_load(bucket);
  const __m256i a = _mm256_xor_si256(
      line.lo, _mm256_shuffle_epi8(needle, phase.lo));
  const __m256i b = _mm256_xor_si256(
      line.hi, _mm256_shuffle_epi8(needle, phase.hi));
  const __m256i zero = _mm256_setzero_si256();
  const uint64_t whole = bcf_query_avx2_mask(
      _mm256_cmpeq_epi8(a, zero), _mm256_cmpeq_epi8(b, zero));
  const uint64_t bytes = wide ? whole & (whole >> 1u) : whole;
  const uint64_t even = bytes &
      (wide ? BCF_PACKED20_EVEN_STARTS : BCF_PACKED12_EVEN_STARTS);
  const uint64_t odd = (bytes >> 1u) &
      (wide ? BCF_PACKED20_ODD_STARTS : BCF_PACKED12_ODD_STARTS);
  if ((even | odd) == 0u)
    return 0u;
  const __m256i mask = _mm256_set1_epi8(15);
  const uint64_t low = bcf_query_avx2_mask(
      _mm256_cmpeq_epi8(_mm256_and_si256(a, mask), zero),
      _mm256_cmpeq_epi8(_mm256_and_si256(b, mask), zero));
  const uint64_t high = bcf_query_avx2_mask(
      _mm256_cmpeq_epi8(_mm256_andnot_si256(mask, a), zero),
      _mm256_cmpeq_epi8(_mm256_andnot_si256(mask, b), zero));
  const uint64_t physical = (even & (low >> (width / 8u))) | (odd & high);
  return _pext_u64(physical, wide ? BCF_PACKED20_STARTS : BCF_PACKED12_STARTS);
}

static inline __attribute__((target("avx2,bmi2"), always_inline)) bcf_query_result_t
query_back_bucket_bcf53_base_bmi2(const bcf_filter_t *bf, uint32_t b,
                                  uint32_t m, uint32_t combined) {
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * BCF53_BUCKET_BYTES;
  uint64_t lo;
  uint32_t hi32;
  memcpy(&lo, bucket, sizeof(lo));
  memcpy(&hi32, bucket + 8u, sizeof(hi32));
  lo = bcf_metadata_word_from_le(lo);
  const uint64_t hi = bcf_metadata_word32_from_le(hi32) & UINT64_C(0xffffff);
  /* A single occupied mini-bucket starts at its own index. Avoid
   * comparing every payload for an empty run or a repeated first hit. */
  const uint64_t starts = lo & ~(lo << 1u);
  /* Carry bit 63 into the upper word so a crossing run starts once. */
  if (__builtin_expect((starts & (starts - 1u)) == 0u, 0) &&
      (hi & ~((hi << 1u) | (lo >> 63u))) == 0u) {
    if (starts != (UINT64_C(1) << m))
      return BCF_ABSENT;
    if (bcf_read_packed12(bucket + 11u, 0u) == combined)
      return BCF_PRESENT;
  }
  const uint64_t matches = bcf_avx2_back_matches(bucket, combined, false);
  if (matches == 0u)
    return BCF_ABSENT;
  const bcf_query_run_mask_t run =
      bcf_query_run_mask(lo, hi, m, UINT64_C(0xffffff), false);
  return (matches & run.mask) != 0u ? BCF_PRESENT : BCF_ABSENT;
}
#endif

static bcf_query_result_t query_back_bucket_bcf36_base(const bcf_filter_t *bf,
                                                       uint32_t b, uint32_t m,
                                                       uint32_t combined) {
  const uint8_t *bucket = bf->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  return mini_filter_query_bcf36_back_scalar(bucket, m, combined,
                                              BCF36_BUCKET_BYTES);
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(BCF_BMI2_DISPATCH) &&                                           \
    (defined(__x86_64__) || defined(__i386__))
static inline __attribute__((target("avx2,bmi2"), always_inline)) bcf_query_result_t
query_back_bucket_bcf36_base_bmi2(const bcf_filter_t *bf, uint32_t b,
                                  uint32_t m, uint32_t combined) {
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = bcf_metadata_word_from_le(metadata) &
             UINT64_C(0x03ffffffffffffff);
  /* A single occupied mini-bucket starts at its own index. Avoid
   * comparing every payload for an empty run or a repeated first hit. */
  const uint64_t starts = metadata & ~(metadata << 1u);
  if (__builtin_expect((starts & (starts - 1u)) == 0u, 0)) {
    if (starts != (UINT64_C(1) << m))
      return BCF_ABSENT;
    if (bcf_read_packed20(bucket + 8u, 0u) == combined)
      return BCF_PRESENT;
  }
  const uint64_t matches = bcf_avx2_back_matches(bucket, combined, true);
  if (matches == 0u)
    return BCF_ABSENT;
  const uint64_t ending = _pdep_u64(UINT64_C(1) << m, ~metadata);
  return bcf36_unary_run_any(metadata, matches, ending)
             ? BCF_PRESENT : BCF_ABSENT;
}
#endif

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(DRAUGR_BCF_AVX512) && defined(BCF_BMI2_DISPATCH) && \
    (defined(__x86_64__) || defined(__i386__))
static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline))
bcf_query_result_t query_back_bucket_bcf53_base_avx512(
    const bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined) {
  _Static_assert(BCF53_BUCKET_BYTES == 64u && BCF53_BACK_CAPACITY == 35u &&
                     BCF53_REM_BITS == 8u && BCF53_CRUMB_BITS == 4u &&
                     BCF53_M + BCF53_BACK_CAPACITY == 88u,
                 "exact predicate requires BCF53 packed12 layout");
  const uint8_t *bucket = bf->back_buckets + (size_t)b * BCF53_BUCKET_BYTES;
  const __mmask64 physical = bcf_query_avx512_equal_packed12(bucket, combined);
  if (_kortestz_mask64_u8(physical, physical))
    return BCF_ABSENT;
  const uint64_t matches =
      _pext_u64((uint64_t)physical, BCF_PACKED12_STARTS);
  uint64_t lo;
  uint32_t hi32;
  memcpy(&lo, bucket, sizeof(lo));
  memcpy(&hi32, bucket + 8u, sizeof(hi32));
  lo = bcf_metadata_word_from_le(lo);
  const uint64_t hi = bcf_metadata_word32_from_le(hi32) & UINT64_C(0xffffff);
  const bcf_query_run_mask_t run =
      bcf_query_run_mask(lo, hi, m, UINT64_C(0xffffff), false);
  return (matches & run.mask) != 0u ? BCF_PRESENT : BCF_ABSENT;
}

static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline))
bcf_query_result_t query_back_bucket_bcf36_base_avx512(
    const bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined) {
  _Static_assert(BCF36_BUCKET_BYTES == 64u && BCF36_BACK_CAPACITY == 22u &&
                     BCF36_REM_BITS == 16u && BCF36_CRUMB_BITS == 4u &&
                     BCF36_M + BCF36_BACK_CAPACITY == 58u,
                 "exact predicate requires BCF36 packed20 layout");
  const uint8_t *bucket = bf->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  /* Even records require matching low16 remainder bits; odd records require
   * matching high12 remainder bits and the CRUMB. Resolving singleton coarse
   * candidates with a scalar packed20 read and unary ownership saved 1--2%
   * present-query cycles, but cost about 2% on a 95%-negative mix in twenty
   * paired AMD 9600X trials and follow-up. Outlining that resolver added call
   * overhead; retain the exact vector continuation for every nonzero mask.
   * A zero coarse mask proves absence before nibble completion.
   * Twenty paired AMD 9600X trials
   * saved about 3--4% of dense L0 negative-query cycles. Keep this decision here:
   * a helper-level early return left a redundant consumer test. */
  static const uint8_t phase[64] = BCF_PACKED20_PHASE_BYTES;
  const uint64_t pair = (uint64_t)combined | ((uint64_t)combined << 20u);
  const __m512i needle = _mm512_shuffle_epi8(
      _mm512_set1_epi64((long long)pair),
      _mm512_loadu_si512((const void *)phase));
  const __m512i difference = _mm512_xor_si512(
      _mm512_loadu_si512((const void *)bucket), needle);
  const __m512i zero = _mm512_setzero_si512();
  const __mmask64 whole = _mm512_cmpeq_epi8_mask(difference, zero);
  const __mmask64 adjacent = _kand_mask64(whole, _kshiftri_mask64(whole, 1));
  const __mmask64 even = _kand_mask64(adjacent, BCF_PACKED20_EVEN_STARTS);
  const __mmask64 odd = _kand_mask64(_kshiftri_mask64(adjacent, 1),
                                    BCF_PACKED20_ODD_STARTS);
  const __mmask64 coarse = _kor_mask64(even, odd);
  if (_kortestz_mask64_u8(coarse, coarse))
    return BCF_ABSENT;
  const __mmask64 low = _mm512_cmpeq_epi8_mask(
      _mm512_and_si512(difference, _mm512_set1_epi8(15)), zero);
  const __mmask64 high = _mm512_cmpeq_epi8_mask(
      _mm512_and_si512(difference, _mm512_set1_epi8((char)0xf0)), zero);
  const __mmask64 physical = _kor_mask64(
      _kand_mask64(even, _kshiftri_mask64(low, 2)), _kand_mask64(odd, high));
  if (_kortestz_mask64_u8(physical, physical))
    return BCF_ABSENT;
  const uint64_t matches =
      _pext_u64((uint64_t)physical, BCF_PACKED20_STARTS);
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = bcf_metadata_word_from_le(metadata) &
             UINT64_C(0x03ffffffffffffff);
  /* Deposited unary carries saved instructions here, but twenty paired AMD
   * 9600X trials found neutral complete present-query cycles. Unlike the
   * front's retained carry consumer, this cold consumer keeps its run mask.
   * A compact VBMI predicate saved instructions, but selecting it through a
   * per-backyard callback was neutral in two twenty-seed cohorts. The separate
   * whole-query binding below avoids that callback without changing the front. */
  const bcf_query_run_mask_t run =
      bcf_query_run_mask(metadata, 0u, m, 0u, false);
  return (matches & run.mask) != 0u ? BCF_PRESENT : BCF_ABSENT;
}

/* Gather each packed20 record's byte pair and complementary nibble into one
 * word predicate. Binding the whole query, rather than an indirect backyard
 * callback, saved about 2% dense L0 point/batch cycles in twenty paired AMD
 * 9600X PMU trials. Front-only work is unchanged; retain BW when VBMI is absent.
 * The sparse and mixed controls do not establish a separate speedup. */
static inline __attribute__((target("avx512f,avx512bw,avx512vbmi,bmi2"), always_inline))
bcf_query_result_t query_back_bucket_bcf36_base_vbmi(
    const bcf_filter_t *bf, uint32_t b, uint32_t m, uint32_t combined) {
  _Static_assert(BCF36_BUCKET_BYTES == 64u && BCF36_BACK_CAPACITY == 22u &&
                     BCF36_REM_BITS == 16u && BCF36_CRUMB_BITS == 4u &&
                     BCF36_M + BCF36_BACK_CAPACITY == 58u,
                 "exact predicate requires BCF36 packed20 layout");
  const uint8_t *bucket = bf->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  /* Even records require matching low16 remainder bits; odd records require
   * matching high12 remainder bits and the CRUMB. Resolving singleton coarse
   * candidates with a scalar packed20 read and unary ownership saved 1--2%
   * present-query cycles, but cost about 2% on a 95%-negative mix in twenty
   * paired AMD 9600X trials and follow-up. Outlining that resolver added call
   * overhead; retain the exact vector continuation for every nonzero mask.
   * A zero coarse mask proves absence before nibble completion.
   * Twenty paired AMD 9600X trials
   * saved about 3--4% of dense L0 negative-query cycles. Keep this decision here:
   * a helper-level early return left a redundant consumer test. */
  static const uint8_t phase[64] = BCF_PACKED20_PHASE_BYTES;
  const uint64_t pair = (uint64_t)combined | ((uint64_t)combined << 20u);
  const __m512i needle = _mm512_shuffle_epi8(
      _mm512_set1_epi64((long long)pair),
      _mm512_loadu_si512((const void *)phase));
  const __m512i difference = _mm512_xor_si512(
      _mm512_loadu_si512((const void *)bucket), needle);
  const __m512i zero = _mm512_setzero_si512();
  static const uint8_t pair_index[64] = {
      8, 9, 11, 12, 13, 14, 16, 17, 18, 19, 21, 22, 23, 24, 26, 27,
      28, 29, 31, 32, 33, 34, 36, 37, 38, 39, 41, 42, 43, 44, 46, 47,
      48, 49, 51, 52, 53, 54, 56, 57, 58, 59, 61, 62};
  static const uint8_t nibble_index[64] = {
      10, 0, 10, 0, 15, 0, 15, 0, 20, 0, 20, 0, 25, 0, 25, 0,
      30, 0, 30, 0, 35, 0, 35, 0, 40, 0, 40, 0, 45, 0, 45, 0,
      50, 0, 50, 0, 55, 0, 55, 0, 60, 0, 60, 0};
  static const uint16_t nibble_mask[32] = {
      15, 240, 15, 240, 15, 240, 15, 240, 15, 240, 15, 240,
      15, 240, 15, 240, 15, 240, 15, 240, 15, 240};
  const __m512i pairs = _mm512_permutexvar_epi8(
      _mm512_loadu_si512((const void *)pair_index), difference);
  const __mmask32 compact_coarse = _mm512_mask_cmpeq_epi16_mask(
      UINT32_C(0x3fffff), pairs, zero);
  if (compact_coarse == 0u)
    return BCF_ABSENT;
  const __m512i nibbles = _mm512_maskz_permutexvar_epi8(
      UINT64_C(0x55555555555),
      _mm512_loadu_si512((const void *)nibble_index), difference);
  const __mmask32 compact_exact = compact_coarse & _mm512_testn_epi16_mask(
      nibbles, _mm512_loadu_si512((const void *)nibble_mask));
  if (compact_exact == 0u)
    return BCF_ABSENT;
  const uint64_t matches = compact_exact;

  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = bcf_metadata_word_from_le(metadata) &
             UINT64_C(0x03ffffffffffffff);
  /* Deposited unary carries saved instructions here, but twenty paired AMD
   * 9600X trials found neutral complete present-query cycles. Unlike the
   * front's retained carry consumer, this cold consumer keeps its run mask. */
  const bcf_query_run_mask_t run =
      bcf_query_run_mask(metadata, 0u, m, 0u, false);
  return (matches & run.mask) != 0u ? BCF_PRESENT : BCF_ABSENT;
}

#ifdef DRAUGR_BCF_TESTING
static __attribute__((target("avx512f,avx512bw,avx512vbmi,bmi2"), noinline))
bcf_query_result_t bcf_test_fixed_backyard_query_vbmi(
    const bcf_filter_t *image, uint32_t m, uint32_t value) {
  return query_back_bucket_bcf36_base_vbmi(image, 0u, m, value);
}

static __attribute__((target("avx512f,avx512bw,bmi2"))) uint64_t
bcf_test_fixed_backyard_matches_selected(const uint8_t *bucket, bool wide,
                                           uint32_t value) {
  return wide
      ? _pext_u64((uint64_t)bcf_query_avx512_equal_packed20(bucket, value),
                  BCF_PACKED20_STARTS)
      : _pext_u64((uint64_t)bcf_query_avx512_equal_packed12(bucket, value),
                  BCF_PACKED12_STARTS);
}

static __attribute__((target("avx512f,avx512bw,bmi2"))) bcf_query_result_t
bcf_test_fixed_backyard_query_selected(const uint8_t *bucket, bool wide,
                                       uint32_t m, uint32_t value) {
  /* GCC can vectorize this fixture's zero initialization with aligned ZMM
   * stores. Explicit alignment also keeps ASan's fake-stack placement valid;
   * the bucket itself remains deliberately unaligned in the predicate tests. */
  _Alignas(64) const bcf_filter_t image = {
      .back_buckets = (uint8_t *)(uintptr_t)bucket};
  if (wide) {
    if (bcf_runtime_dispatch_has_avx512vbmi())
      return bcf_test_fixed_backyard_query_vbmi(&image, m, value);
    return query_back_bucket_bcf36_base_avx512(&image, 0u, m, value);
  }
  return query_back_bucket_bcf53_base_avx512(&image, 0u, m, value);
}
#endif
#endif

#ifdef DRAUGR_BCF_TESTING
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && \
    (defined(__x86_64__) || defined(__i386__))
static __attribute__((target("avx2,bmi2"))) uint64_t
bcf_test_avx2_back_matches(const uint8_t *bucket, bool wide, uint32_t value) {
  return bcf_avx2_back_matches(bucket, value, wide);
}

static __attribute__((target("avx2,bmi2"))) bcf_query_result_t
bcf_test_avx2_back_query(const uint8_t *bucket, bool wide, uint32_t m,
                         uint32_t value) {
  _Alignas(64) const bcf_filter_t image = {
      .back_buckets = (uint8_t *)(uintptr_t)bucket};
  return wide ? query_back_bucket_bcf36_base_bmi2(&image, 0u, m, value)
              : query_back_bucket_bcf53_base_bmi2(&image, 0u, m, value);
}
#endif

bool bcf_test_fixed_backyard_matches(const uint8_t bucket[64], bool wide,
                                     uint32_t value, uint64_t *slots) {
  if (bucket == NULL || slots == NULL ||
      value > (wide ? UINT32_C(0xfffff) : UINT32_C(0xfff)))
    return false;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && \
    (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 1 &&
      bcf_runtime_dispatch_has_bmi2()) {
    *slots = bcf_test_avx2_back_matches(bucket, wide, value);
    return true;
  }
#endif
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(DRAUGR_BCF_AVX512) && defined(BCF_BMI2_DISPATCH) && \
    (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 2 &&
      bcf_runtime_dispatch_has_bmi2()) {
    *slots = bcf_test_fixed_backyard_matches_selected(bucket, wide, value);
    return true;
  }
#else
  (void)wide;
#endif
  return false;
}

bool bcf_test_fixed_backyard_query(const uint8_t bucket[64], bool wide,
                                  uint32_t m, uint32_t value,
                                  bcf_query_result_t *result) {
  if (bucket == NULL || result == NULL || m >= (wide ? BCF36_M : BCF53_M) ||
      value > (wide ? UINT32_C(0xfffff) : UINT32_C(0xfff)))
    return false;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && \
    (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 1 &&
      bcf_runtime_dispatch_has_bmi2()) {
    *result = bcf_test_avx2_back_query(bucket, wide, m, value);
    return true;
  }
#endif
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(DRAUGR_BCF_AVX512) && defined(BCF_BMI2_DISPATCH) && \
    (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 2 &&
      bcf_runtime_dispatch_has_bmi2()) {
    *result = bcf_test_fixed_backyard_query_selected(bucket, wide, m, value);
    return true;
  }
#else
  (void)wide;
#endif
  return false;
}
#endif

static bcf_query_result_t
mini_filter_query_bcf52t_back_scalar_impl(const uint8_t *bucket, uint32_t m,
                                          uint32_t combined_remainder) {
  const uint32_t meta_bits = BCF52T_M + BCF52T_BACK_CAPACITY;
  bcf_bucket_view_t view =
      bcf_bucket_view_load(bucket_meta_const(bucket, meta_bits), meta_bits);
  uint32_t start, count;
  bcf_bucket_view_range(&view, m, BCF52T_M, &start, &count);
  const uint8_t *payload = remainder_region_base_const(bucket, meta_bits);
  for (uint32_t i = start; i < start + count; i++)
    if (bcf_read_packed12(payload, i) == combined_remainder)
      return BCF_PRESENT;
  return BCF_ABSENT;
}

#ifdef DRAUGR_BCF_TESTING
bcf_query_result_t
mini_filter_query_bcf52t_back_scalar(const uint8_t *bucket, uint32_t m,
                                     uint32_t combined_remainder,
                                     uint32_t back_bucket_bytes) {
  (void)back_bucket_bytes;
  return mini_filter_query_bcf52t_back_scalar_impl(bucket, m,
                                                   combined_remainder);
}
#endif

static bcf_query_result_t
query_back_bucket_bcf52t_base_scalar(const bcf_filter_t *bf, uint32_t b,
                                     uint32_t m, uint32_t combined) {
  const uint8_t *bucket = bf->back_buckets + (size_t)b * BCF52T_BUCKET_BYTES;
  return mini_filter_query_bcf52t_back_scalar_impl(bucket, m, combined);
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(BCF_BMI2_DISPATCH) &&                                           \
    (defined(__x86_64__) || defined(__i386__))
/* BCF52T holds this bucket's lock before entry, so the same direct unary
 * selection is safe without changing synchronization. A one-time AMD 9600X
 * paired PMU experiment reduced level-zero lookup instructions by 1.3--1.6%,
 * branches by 1.6--1.7%, and median cycles by about 1%; level-three controls
 * retired identical work. */
static __attribute__((target("bmi2"), noinline)) bcf_query_result_t
query_back_bucket_bcf52t_base_bmi2(const bcf_filter_t *bf, uint32_t b,
                                    uint32_t m, uint32_t combined) {
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * BCF52T_BUCKET_BYTES;
  uint64_t lo;
  memcpy(&lo, bucket, sizeof(lo));
  lo = bcf_metadata_word_from_le(lo);
  /* Metadata bits 80..86 share byte 10 with the atomic lock at bit 87.
   * A wider non-atomic load races with contenders even while this thread owns
   * the lock. Load only the two complete bytes normally and the shared byte
   * atomically, then discard its lock bit. */
  const uint8_t final = __atomic_load_n(bucket + 10u, __ATOMIC_RELAXED);
  const uint64_t hi = (uint64_t)bucket[8] | ((uint64_t)bucket[9] << 8u) |
                      ((uint64_t)(final & UINT8_C(0x7f)) << 16u);
  const bcf_query_run_mask_t run =
      bcf_query_run_mask(lo, hi, m, UINT64_C(0x7fffff), false);
  if (run.mask == 0u)
    return BCF_ABSENT;
  const uint32_t start =
      (uint32_t)__builtin_ctzll(run.upper - run.mask);
  const uint32_t end = (uint32_t)__builtin_ctzll(run.upper);
  const uint8_t *payload = bucket + 11u;
  for (uint32_t i = start; i < end; ++i)
    if (bcf_read_packed12(payload, i) == combined)
      return BCF_PRESENT;
  return BCF_ABSENT;
}
#endif

static inline bcf_query_result_t
query_back_bucket_bcf52t_base(const bcf_filter_t *bf, uint32_t b, uint32_t m,
                              uint32_t combined) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  return g_bcf52t_base_back_query(bf, b, m, combined);
#else
  return query_back_bucket_bcf52t_base_scalar(bf, b, m, combined);
#endif
}

/* RemoveBackBucket: remove element with matching combined remainder,
 * maintaining mini-bucket ordering. Uses unified (M+C)-bit unary-encoded
 * metadata layout. Returns true if deleted, false if not found.
 * Dispatches based on compile-time macros. */
static bool remove_back_bucket(bcf_filter_t *bf, uint32_t b, uint32_t m,
                               uint32_t combined_rem) {
  uint8_t *bucket = bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  uint8_t *meta = bucket_meta(bucket, bf->back_meta_bits);
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(bucket, bf->back_meta_bits), bf->back_meta_bits);
  uint32_t count = view.count;
  uint32_t M = bf->cfg.minibuckets;

  int found_idx = -1;

  /* Scan mini-bucket m. */
  uint32_t m_start, m_count;
  bcf36_back_range_residual(&view, m, M, &m_start, &m_count);
  for (uint32_t i = m_start; i < m_start + m_count; i++) {
    uint32_t elem = back_read_for_filter(bf, bucket, i);
    if (elem == combined_rem) {
      found_idx = (int)i;
      break;
    }
  }
  if (found_idx < 0)
    return false;

  /* Shift elements from found_idx+1 to count-1 left by one,
   * and update metadata to remove the 1 just before zero m. */
  if (bf->back_data_bit_offset == 0) {
    uint8_t *payload = remainder_region_base(bucket, bf->back_meta_bits);
    uint32_t payload_bits =
        (bf->back_bucket_bytes -
         (uint32_t)meta_byte_width(bf->back_meta_bits)) *
        8u;
    packed_shift_left(payload, payload_bits,
                      ((uint32_t)found_idx + 1u) * bf->back_element_bits,
                      count * bf->back_element_bits, bf->back_element_bits);
  } else {
    for (uint32_t i = (uint32_t)found_idx; i < count - 1; i++) {
      uint32_t elem = back_read_for_filter(bf, bucket, i + 1);
      back_write_for_filter(bf, bucket, i, elem);
    }
  }
  /* Update metadata: remove the 1 just before zero m. */
  /* The range already identified this run's ending separator. In unary
   * 1^count 0 metadata its position is payload_end + separator_rank, so do
   * not select the same zero again on the successful mutation path. A
   * one-time paired PMU screen removed 3.5--4.8% of the isolated path's
   * instructions; complete-delete cycles remained neutral. */
  uint32_t zero_pos = m_start + m_count + m;
#ifdef DRAUGR_BCF_TESTING
  assert_meta_remove_valid("backyard_delete", "backyard", b, bucket,
                           bf->back_meta_bits, M, m, zero_pos);
#endif
#if BCF_USE_UINT128
  if (bcf_is_bcf53_back_layout(bf))
    meta_remove_one88(meta, zero_pos);
  else if (bcf_is_bcf36_back_layout(bf))
    meta_remove_one58(meta, zero_pos);
  else
#endif
    meta_remove_one(meta, bf->back_meta_bits, zero_pos);

  return true;
}

/* Fusing BCF36's ordinary search, vector suffix shift and unary commit saved
 * instructions but not representative delete/churn cycles in paired AMD 9600X
 * trials, even with a delayed image load and narrow reader. Promotion's
 * already-selected vector commit remains a separate, useful fast path. */
#define DEFINE_FIXED_BACK_REMOVE(name_, META_BITS_, M_, ELEMENT_BITS_,        \
                                 read_element_, meta_remove_)                 \
  static bool name_(bcf_filter_t *bf, uint32_t b, uint32_t m,                \
                    uint32_t combined_rem) {                                  \
    uint8_t *bucket = bf->back_buckets + (size_t)b * 64u;                    \
    bcf_bucket_view_t view = bcf_bucket_view_load(                           \
        bucket_meta_const(bucket, (META_BITS_)), (META_BITS_));              \
    uint32_t start, length;                                                   \
    bcf36_back_range_residual(&view, m, (M_), &start, &length);                  \
    uint8_t *payload = remainder_region_base(bucket, (META_BITS_));          \
    uint32_t payload_bits =                                                  \
        (64u - (uint32_t)meta_byte_width((META_BITS_))) * 8u;                \
    uint32_t found = UINT32_MAX;                                              \
    for (uint32_t i = start; i < start + length; ++i) {                      \
      if (read_element_(payload, i) == combined_rem) {                       \
        found = i;                                                            \
        break;                                                                \
      }                                                                       \
    }                                                                         \
    if (found == UINT32_MAX)                                                  \
      return false;                                                           \
    packed_shift_left(payload, payload_bits,                                 \
                      (found + 1u) * (ELEMENT_BITS_),                        \
                      view.count * (ELEMENT_BITS_), (ELEMENT_BITS_));         \
    /* Reuse the ending separator derived by the range selection above. */   \
    uint32_t zero_pos = start + length + m;                                 \
    meta_remove_(bucket_meta(bucket, (META_BITS_)), zero_pos);               \
    return true;                                                              \
  }

#if BCF_USE_UINT128
DEFINE_FIXED_BACK_REMOVE(remove_back_bucket_bcf53_base,
                         BCF53_M + BCF53_BACK_CAPACITY, BCF53_M,
                         BCF53_REM_BITS + BCF53_CRUMB_BITS,
                         bcf_read_packed12, meta_remove_one88)
DEFINE_FIXED_BACK_REMOVE(remove_back_bucket_bcf36_base,
                         BCF36_M + BCF36_BACK_CAPACITY, BCF36_M,
                         BCF36_COMBINED_REM_BITS, bcf_read_packed20,
                         meta_remove_one58)
#else
#define remove_back_bucket_bcf53_base remove_back_bucket
#define remove_back_bucket_bcf36_base remove_back_bucket
#endif
#undef DEFINE_FIXED_BACK_REMOVE

/* Promotion candidate: result of searching a backyard bucket for a crumb
 * match. Used during delete promotion to select the smallest (m, r)
 * candidate. */
typedef struct {
  bool found;
  uint32_t m;
  uint32_t r;
  uint32_t combined;
  uint32_t bucket;
  uint32_t index;
  uint32_t count;
  uint32_t zero_pos;
} bcf_promotion_candidate_t;

/* Find the promotion candidate with the smallest (m, r) from a backyard bucket
 * whose crumb matches crumb_prefix. Elements are stored in mini-bucket order;
 * remainders within a mini-bucket need not be sorted, so the scan compares
 * every matching candidate.
 *
 * Sets *candidate with the best match and returns true if found. */
static bool find_promotion_candidate(const bcf_filter_t *bf, uint32_t b,
                                     uint32_t crumb_prefix,
                                     bcf_promotion_candidate_t *candidate) {
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  bcf_bucket_view_t bucket_view;
  bool have_compact_view = bf->back_meta_bits <= 128u;
  uint32_t count;
  if (have_compact_view) {
    bucket_view = bcf_bucket_view_load(bucket, bf->back_meta_bits);
    count = bucket_view.count;
  } else {
    count = bucket_count(bucket, bf->back_meta_bits, bf->cfg.minibuckets);
  }
  if (count == 0) {
    candidate->found = false;
    return false;
  }

  uint32_t M = bf->cfg.minibuckets;
  uint32_t rem_bits = bf->cfg.rem_bits;
  uint32_t rem_mask = (1u << rem_bits) - 1;

  candidate->found = false;

  /* Select the least CRUMB-owned pair to restore the fixed front prefix.
   * Published layouts fit in the scalar metadata view, so walk its unary
   * stream alongside the records and consume each delimiter once rather than
   * selecting two delimiters again for every empty minibucket. */
  if (have_compact_view) {
    uint32_t bit_pos = 0u;
    uint32_t minibucket = 0u;
    uint32_t best_m = UINT32_MAX;
    uint32_t best_r = UINT32_MAX;
    uint32_t best_index = UINT32_MAX;
    for (uint32_t i = 0u; i < count; ++i) {
      if (!bcf_meta_view_next_occupied(&bucket_view.metadata, &bit_pos,
                                       &minibucket))
        return false;
      if (best_m != UINT32_MAX && minibucket != best_m)
        break;
      uint32_t elem = back_read_for_filter(bf, bucket, i);
      if ((elem >> rem_bits) == crumb_prefix) {
        uint32_t r_cand = elem & rem_mask;
        if (best_m == UINT32_MAX || r_cand < best_r) {
          best_m = minibucket;
          best_r = r_cand;
          best_index = i;
        }
      }
    }
    if (best_m != UINT32_MAX) {
      candidate->found = true;
      candidate->m = best_m;
      candidate->r = best_r;
      candidate->combined = ((uint32_t)crumb_prefix << rem_bits) | best_r;
      candidate->bucket = b;
      candidate->index = best_index;
      candidate->count = count;
      candidate->zero_pos =
          bcf_meta_view_find_zero(&bucket_view.metadata, best_m);
      return true;
    }
    return false;
  }

  /* Select the least CRUMB-owned pair to restore the fixed front prefix.
   * Elements are grouped by mini-bucket in ascending m, but within a
   * mini-bucket they are ordered by insertion recency rather than remainder.
   * A naive first match would therefore violate the invariant on remainder
   * ties. Scan with incrementally tracked boundaries, take min-r from the
   * first matching mini-bucket, and stop when that group ends. This fallback
   * preserves custom geometries whose metadata is wider than the published
   * scalar layouts. */
  uint32_t k = 0;
  uint32_t remain =
      back_mini_bucket_count(bucket, bf->back_meta_bits, 0, M, count);
  bool have_best = false;
  uint32_t best_r = UINT32_MAX;
  for (uint32_t i = 0; i < count; i++) {
    while (remain == 0 && k + 1 < M) {
      /* Mini-bucket k exhausted: if it held a match we are done —
       * no later mini-bucket can beat it on m.                   */
      if (have_best) {
        candidate->found = true;
        candidate->m = k;
        candidate->r = best_r;
        candidate->combined = ((uint32_t)crumb_prefix << rem_bits) | best_r;
        candidate->bucket = b;
        return true;
      }
      k++;
      remain = back_mini_bucket_count(bucket, bf->back_meta_bits, k, M, count);
    }
    if (remain == 0)
      break; /* last mini-bucket exhausted */

    uint32_t elem = back_read_for_filter(bf, bucket, i);
    if ((elem >> rem_bits) == crumb_prefix) {
      uint32_t r_cand = elem & rem_mask;
      if (!have_best || r_cand < best_r) {
        have_best = true;
        best_r = r_cand;
      }
    }

    if (remain > 0)
      remain--;

    /* End of scan: finalize if the last mini-bucket held a match. */
    if (i + 1 == count && have_best) {
      candidate->found = true;
      candidate->m = k;
      candidate->r = best_r;
      candidate->combined = ((uint32_t)crumb_prefix << rem_bits) | best_r;
      candidate->bucket = b;
      return true;
    }
  }

  return candidate->found;
}

/* Published fixed layouts keep all promotion geometry constant. Walk set
 * unary bits directly instead of visiting intervening separators. */
static inline uint64_t
bcf_fixed_back_high_metadata(const uint8_t *bucket) {
  return (uint64_t)bucket[8] | ((uint64_t)bucket[9] << 8u) |
         ((uint64_t)bucket[10] << 16u);
}

#define DEFINE_FIXED_PROMOTION_FIND(name_, META_BITS_, M_, REM_BITS_,        \
                                    read_element_)                           \
  static bool name_(const bcf_filter_t *bf, uint32_t b,                     \
                    uint32_t crumb_prefix,                                  \
                    bcf_promotion_candidate_t *candidate) {                 \
    const uint8_t *bucket = bf->back_buckets + (size_t)b * 64u;             \
    uint64_t occupied_lo = 0u;                                               \
    uint64_t occupied_hi = 0u;                                               \
    memcpy(&occupied_lo, bucket, sizeof(occupied_lo));                      \
    occupied_lo = bcf_metadata_word_from_le(occupied_lo);                   \
    if ((META_BITS_) > 64u) {                                                \
      occupied_hi = bcf_fixed_back_high_metadata(bucket);                   \
      occupied_hi &= bcf_low_mask64((META_BITS_) - 64u);                    \
    } else {                                                                 \
      occupied_lo &= bcf_low_mask64((META_BITS_));                          \
    }                                                                        \
    const uint32_t count =                                                   \
        (uint32_t)(__builtin_popcountll(occupied_lo) +                       \
                   __builtin_popcountll(occupied_hi));                      \
    candidate->found = false;                                                \
    const uint8_t *payload =                                                 \
        remainder_region_base_const(bucket, (META_BITS_));                  \
    const uint32_t remainder_mask =                                         \
        (UINT32_C(1) << (REM_BITS_)) - UINT32_C(1);                         \
    for (uint32_t i = 0u; i < count; ++i) {                                 \
      uint32_t position;                                                     \
      if ((META_BITS_) <= 64u) {                                             \
        assert(occupied_lo != 0u);                                           \
        position = (uint32_t)__builtin_ctzll(occupied_lo);                  \
        occupied_lo &= occupied_lo - UINT64_C(1);                           \
      } else if (occupied_lo != 0u) {                                        \
        position = (uint32_t)__builtin_ctzll(occupied_lo);                  \
        occupied_lo &= occupied_lo - UINT64_C(1);                           \
      } else if (occupied_hi != 0u) {                                        \
        position = 64u + (uint32_t)__builtin_ctzll(occupied_hi);            \
        occupied_hi &= occupied_hi - UINT64_C(1);                           \
      } else {                                                               \
        return false;                                                        \
      }                                                                      \
      const uint32_t minibucket = position - i;                             \
      if (candidate->found && minibucket != candidate->m)                   \
        break;                                                               \
      if (candidate->found)                                                  \
        candidate->zero_pos = i + minibucket + 1u;                          \
      const uint32_t element = read_element_(payload, i);                   \
      if ((element >> (REM_BITS_)) != crumb_prefix)                         \
        continue;                                                            \
      const uint32_t remainder = element & remainder_mask;                  \
      if (!candidate->found || remainder < candidate->r) {                  \
        candidate->found = true;                                             \
        candidate->m = minibucket;                                           \
        candidate->r = remainder;                                            \
        candidate->combined = element;                                       \
        candidate->bucket = b;                                               \
        candidate->index = i;                                                \
        candidate->count = count;                                            \
        candidate->zero_pos = i + minibucket + 1u;                          \
      }                                                                      \
    }                                                                        \
    return candidate->found;                                                 \
  }

/* Compact pair candidates with one decoded winner, also tried with a BMI2
 * scan and lexicographically packed comparison key, saved under 1% of retired
 * work but no reliable delete/churn cycles in twenty paired AMD 9600X trials.
 * Keep the direct candidate fields rather than another packed protocol. */
static bool find_promotion_candidate_bcf53_base(
    const bcf_filter_t *bf, uint32_t b, uint32_t crumb_prefix,
    bcf_promotion_candidate_t *candidate, uint32_t upper_m) {
  /* An eager bound needs another two-word delimiter selection. A later
   * owner-discovery cutoff reduced branch misses but raised instructions
   * about 4--5%, with no paired dense-delete cycle gain on AMD 9600X.
   * A later AVX-512 live-owner bitmap reused discovery through minimization
   * and screened faster, but its two-candidate binding added 795 text bytes
   * after rescue, exceeding that campaign's 512-byte incremental budget.
   * Sharing construction cut added text to 385 bytes and complete AVX-512
   * delete cycles by 7.3% in twenty paired AMD 9600X trials, but dense AVX2
   * windows narrowly exceeded the 2% regression guard. Keep scalar discovery
   * free of bitmap-selection state rather than repeat that shared-path cost. */
  (void)upper_m;
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * BCF53_BUCKET_BYTES;
  uint64_t occupied_lo;
  memcpy(&occupied_lo, bucket, sizeof(occupied_lo));
  occupied_lo = bcf_metadata_word_from_le(occupied_lo);
  const uint64_t occupied_hi =
      bcf_fixed_back_high_metadata(bucket) &
      bcf_low_mask64(BCF53_M + BCF53_BACK_CAPACITY - 64u);
  const uint32_t low_count = (uint32_t)__builtin_popcountll(occupied_lo);
  const uint32_t count =
      low_count + (uint32_t)__builtin_popcountll(occupied_hi);
  candidate->found = false;
  const uint8_t *payload = remainder_region_base_const(
      bucket, BCF53_M + BCF53_BACK_CAPACITY);

  /* Find the first record owned by this CRUMB from packed values alone. Once
   * its physical index is known, two unary selections recover its mini-bucket
   * and the end of that run; preceding records do not need one ctz each.
   * Paired PMU trials reduced complete-delete cycles about 2.7%, instructions
   * 4.8--5.6%, and branches 8.7--11.4%. A later next-zero alternative saved
   * a few instructions but no cycles on either fixed layout; retain selects. */
  uint32_t first_index = UINT32_MAX;
  uint32_t first_element = 0u;
  for (uint32_t i = 0u; i < count; i += 2u) {
    const uint8_t *pair = payload + (size_t)(i >> 1u) * 3u;
    if (((uint32_t)pair[1] & UINT32_C(0x0f)) == crumb_prefix) {
      first_index = i;
      first_element = (crumb_prefix << BCF53_REM_BITS) | (uint32_t)pair[0];
      break;
    }
    if (i + 1u < count && ((uint32_t)pair[2] >> 4u) == crumb_prefix) {
      first_index = i + 1u;
      first_element = (crumb_prefix << BCF53_REM_BITS) |
                      ((uint32_t)pair[1] >> 4u) |
                      (((uint32_t)pair[2] & UINT32_C(0x0f)) << 4u);
      break;
    }
  }
  if (first_index == UINT32_MAX)
    return false;

  uint32_t one_position;
#if defined(BCF_BMI2_DISPATCH)
  if (BCF_HAVE_BMI2_RUNTIME()) {
    one_position = first_index < low_count
                       ? bcf_pdep_find_zero64(occupied_lo, first_index)
                       : 64u + bcf_pdep_find_zero64(
                                   occupied_hi, first_index - low_count);
  } else
#endif
  {
    one_position = first_index < low_count
                       ? bcf_select_set_portable(occupied_lo, first_index)
                       : 64u + bcf_select_set_portable(
                                   occupied_hi, first_index - low_count);
  }
  const uint32_t minibucket = one_position - first_index;
  const bcf_meta_view_t metadata = {
      .lo = occupied_lo,
      .hi = occupied_hi,
      .bits = BCF53_M + BCF53_BACK_CAPACITY,
  };
  const uint32_t zero_pos =
      bcf_meta_view_find_zero(&metadata, minibucket);
  const uint32_t end = zero_pos - minibucket;
  uint32_t best_index = first_index;
  uint32_t best_remainder = first_element & UINT32_C(0xff);
  /* Owner-relative range testing helped AVX-512 deletion, but its linked
   * composition cost 1--2% on AVX2 lookups in paired AMD 9600X trials.
   * Keep the explicit ownership and remainder checks. */
  for (uint32_t i = first_index + 1u; i < end; ++i) {
    const uint32_t element = bcf_read_packed12(payload, i);
    if ((element >> BCF53_REM_BITS) == crumb_prefix &&
        (element & UINT32_C(0xff)) < best_remainder) {
      best_index = i;
      best_remainder = element & UINT32_C(0xff);
    }
  }
  candidate->found = true;
  candidate->m = minibucket;
  candidate->r = best_remainder;
  candidate->combined = (crumb_prefix << BCF53_REM_BITS) | best_remainder;
  candidate->bucket = b;
  candidate->index = best_index;
  candidate->count = count;
  candidate->zero_pos = zero_pos;
  return true;
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH) && BCF_USE_UINT128
/* Nonconcurrent BCF53 packed12 only: each CRUMB is an alternating low/high
 * nibble. Twenty paired AMD 9600X PMU trials saved 7.2% of complete AVX-512
 * deletion cycles. Sharing bitmap state inside the scalar finder had hurt
 * dense AVX2 deletion, so keep the ISA-specific search separate. The caller
 * masks inactive slots and retains the first equal minimum in its run.
 * This whole-line load is not a BCF52T shortcut: its lock byte must be read
 * atomically. X's variable-width records also need a different projection. */
static inline __attribute__((target("avx512f,avx512bw,bmi2"))) uint64_t
bcf53_owned_slots_avx512(const uint8_t *bucket, uint32_t crumb) {
  _Static_assert(BCF53_BUCKET_BYTES == 64u && BCF53_REM_BITS == 8u &&
                     BCF53_BACK_CAPACITY == 35u &&
                     BCF53_M + BCF53_BACK_CAPACITY == 88u,
                 "ownership projection requires BCF53 packed12 layout");
  const __m512i image = _mm512_loadu_si512((const void *)bucket);
  const __m512i nibble = _mm512_set1_epi8(15);
  const __m512i wanted = _mm512_set1_epi8((char)crumb);
  const uint64_t even = _mm512_mask_cmpeq_epi8_mask(
      UINT64_C(0x9249249249249000), _mm512_and_si512(image, nibble), wanted);
  const uint64_t odd = _mm512_mask_cmpeq_epi8_mask(
      UINT64_C(0x2492492492492000),
      _mm512_and_si512(_mm512_srli_epi16(image, 4), nibble), wanted);
  return _pext_u64(even | odd, UINT64_C(0xb6db6db6db6db000));
}

static __attribute__((target("avx512f,avx512bw,bmi2"), noinline)) void
find_promotion_candidate_bcf53_avx512(
    const bcf_filter_t *bf, uint32_t b, uint32_t crumb,
    bcf_promotion_candidate_t *candidate) {
  const uint8_t *bucket = bf->back_buckets + (size_t)b * BCF53_BUCKET_BYTES;
  candidate->found = false;
  uint64_t owned = bcf53_owned_slots_avx512(bucket, crumb);
  if (owned == 0u)
    return;
  uint64_t lo;
  memcpy(&lo, bucket, sizeof(lo));
  lo = bcf_metadata_word_from_le(lo);
  const uint64_t hi = bcf_fixed_back_high_metadata(bucket) & UINT64_C(0xffffff);
  const uint32_t low_count = (uint32_t)__builtin_popcountll(lo);
  const uint32_t count = low_count + (uint32_t)__builtin_popcountll(hi);
  /* Legal fixed metadata has at most 35 records; both shifts remain below 64.
   * Unlike a generic mask helper, this need not handle an arbitrary width. */
  assert(count <= BCF53_BACK_CAPACITY);
  owned &= (UINT64_C(1) << count) - UINT64_C(1);
  if (owned == 0u)
    return;
  const uint32_t first = (uint32_t)__builtin_ctzll(owned);
  const uint32_t one_pos = first < low_count
      ? (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1) << first, lo))
      : 64u + (uint32_t)__builtin_ctzll(
          _pdep_u64(UINT64_C(1) << (first - low_count), hi));
  const uint32_t m = one_pos - first;
  const uint32_t low_zeros = 64u - low_count;
  const uint32_t zero_pos = m < low_zeros
      ? (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1) << m, ~lo))
      : 64u + (uint32_t)__builtin_ctzll(
          _pdep_u64(UINT64_C(1) << (m - low_zeros), ~hi));
  const uint32_t end = zero_pos - m;
  assert(first < end && end <= count);
  owned &= (UINT64_C(1) << end) - UINT64_C(1);
  uint32_t best = first;
  uint32_t remainder = bcf_read_packed12(bucket + 11u, first) & UINT32_C(0xff);
  owned &= owned - UINT64_C(1);
  while (owned != 0u) {
    const uint32_t i = (uint32_t)__builtin_ctzll(owned);
    owned &= owned - UINT64_C(1);
    const uint32_t r = bcf_read_packed12(bucket + 11u, i) & UINT32_C(0xff);
    if (r < remainder) {
      remainder = r;
      best = i;
    }
  }
  candidate->found = true;
  candidate->m = m;
  candidate->r = remainder;
  candidate->combined = (crumb << BCF53_REM_BITS) | remainder;
  candidate->bucket = b;
  candidate->index = best;
  candidate->count = count;
  candidate->zero_pos = zero_pos;
}
#endif

/* A joint wide planner retained both discoveries and skipped structurally
 * losing runs, but twenty paired AMD 9600X trials found no complete-delete
 * gain. Retained-state spills and an outlined-refinement rescue also cost
 * work. Keep the separate finders; BCF36 already bounds its second mini.
 * Select only on the cold promotion path; leave the scalar discovery/minimum
 * body and the shared deletion transaction free of bitmap-selection state. */
static inline void find_promotion_candidate_bcf53_selected(
    const bcf_filter_t *bf, uint32_t b, uint32_t crumb,
    bcf_promotion_candidate_t *candidate, uint32_t upper_m) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH) && BCF_USE_UINT128
  if (g_bcf_fixed_vector_promotion) {
    find_promotion_candidate_bcf53_avx512(bf, b, crumb, candidate);
    return;
  }
#endif
  (void)find_promotion_candidate_bcf53_base(bf, b, crumb, candidate, upper_m);
}

#ifdef DRAUGR_BCF_TESTING
bool bcf_test_bcf53_owned_slots(const uint8_t bucket[64], uint32_t crumb,
                               uint32_t count, uint64_t *slots) {
  if (bucket == NULL || slots == NULL || crumb > 15u ||
      count > BCF53_BACK_CAPACITY)
    return false;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH) && BCF_USE_UINT128
  if (bcf_runtime_dispatch_get_selected_kernel() == 2 &&
      bcf_runtime_dispatch_has_bmi2()) {
    *slots = bcf53_owned_slots_avx512(bucket, crumb) & bcf_low_mask64(count);
    return true;
  }
#endif
  return false;
}
#endif

/* The narrower packed reader crossed GCC's inlining threshold and added
 * calls during promotion. Keep the previously inlined full-delete scan;
 * paired PMU trials recovered the reader's mutation benefit. */
#if defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline bool find_promotion_candidate_bcf36_base(
    const bcf_filter_t *bf, uint32_t b, uint32_t crumb_prefix,
    bcf_promotion_candidate_t *candidate, uint32_t upper_m) {
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  uint64_t occupied;
  memcpy(&occupied, bucket, sizeof(occupied));
  occupied = bcf_metadata_word_from_le(occupied) &
             bcf_low_mask64(BCF36_M + BCF36_BACK_CAPACITY);
  const uint32_t count = (uint32_t)__builtin_popcountll(occupied);
  candidate->found = false;
  const uint8_t *payload = remainder_region_base_const(
      bucket, BCF36_M + BCF36_BACK_CAPACITY);

  /* A first-choice candidate bounds the second scan, including its complete
   * mini-bucket: equal pairs can still win via remainder or choice tie-break.
   * Keep the actual count for removal. One-time paired AMD 9600X PMU trials
   * saved about 3--4% of dense-delete cycles and 5% of instructions. Computing
   * the bound once avoids a predicate per record; BCF53's two-word version
   * instead added work without improving cycles. */
  const uint32_t scan_count =
      upper_m + 1u < BCF36_M
          ? bcf_meta64_find_zero(occupied, upper_m) - upper_m
          : count;

  uint32_t first_index = UINT32_MAX;
  uint32_t first_element = 0u;
  /* BCF36 uses the same payload-first mapping. Combining each pair's two
   * CRUMB predicates into one exit branch traded a few instructions for fewer
   * misses and the best paired cycle result on this wider record layout. */
  for (uint32_t i = 0u; i < scan_count; i += 2u) {
    const uint8_t *pair = payload + (size_t)(i >> 1u) * 5u;
    const bool have_second = i + 1u < scan_count;
    const uint32_t matches =
        (uint32_t)(((uint32_t)pair[2] & UINT32_C(0x0f)) == crumb_prefix) |
        ((uint32_t)(have_second && ((uint32_t)pair[4] >> 4u) == crumb_prefix)
         << 1u);
    if (matches != 0u) {
      const uint32_t offset = (uint32_t)__builtin_ctz(matches);
      first_index = i + offset;
      if (offset == 0u) {
        first_element =
            (crumb_prefix << BCF36_REM_BITS) | (uint32_t)pair[0] |
            ((uint32_t)pair[1] << 8u);
      } else {
        first_element =
            (crumb_prefix << BCF36_REM_BITS) | ((uint32_t)pair[2] >> 4u) |
            ((uint32_t)pair[3] << 4u) |
            (((uint32_t)pair[4] & UINT32_C(0x0f)) << 12u);
      }
      break;
    }
  }
  if (first_index == UINT32_MAX)
    return false;

  uint32_t one_position;
#if defined(BCF_BMI2_DISPATCH)
  if (BCF_HAVE_BMI2_RUNTIME())
    one_position = bcf_pdep_find_zero64(occupied, first_index);
  else
#endif
    one_position = bcf_select_set_portable(occupied, first_index);
  const uint32_t minibucket = one_position - first_index;
  const uint32_t zero_pos = bcf_meta64_find_zero(occupied, minibucket);
  const uint32_t end = zero_pos - minibucket;
  uint32_t best_index = first_index;
  uint32_t best_remainder = first_element & UINT32_C(0xffff);
  /* An owner-relative predicate raised this inlined consumer's retired
   * work, with no confirmed delete/churn cycle gain on AMD 9600X. Testing
   * CRUMBs before payload decoding, also with paired tags, saved little
   * retired work and established no whole-operation gain in later screens. */
  for (uint32_t i = first_index + 1u; i < end; ++i) {
    const uint32_t element = bcf_read_packed20(payload, i);
    if ((element >> BCF36_REM_BITS) == crumb_prefix &&
        (element & UINT32_C(0xffff)) < best_remainder) {
      best_index = i;
      best_remainder = element & UINT32_C(0xffff);
    }
  }
  candidate->found = true;
  candidate->m = minibucket;
  candidate->r = best_remainder;
  candidate->combined = (crumb_prefix << BCF36_REM_BITS) | best_remainder;
  candidate->bucket = b;
  candidate->index = best_index;
  candidate->count = count;
  candidate->zero_pos = zero_pos;
  return true;
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH) && BCF_USE_UINT128
/* Packed20 ownership projection replaces discovery, then reuses the live
 * bitmap through minimum selection. Twenty paired AMD 9600X PMU trials saved
 * 3.9% complete AVX-512 delete cycles and 14.5% in a dense 18K-delete window.
 * The scalar finder stays separate; whole-line loads do not transfer to T's
 * shared atomic lock byte or X's variable-width coordinates. */
static __attribute__((target("avx512f,avx512bw,bmi2"), noinline)) void
find_promotion_candidate_bcf36_avx512(
    const bcf_filter_t *bf, uint32_t b, uint32_t crumb,
    bcf_promotion_candidate_t *candidate, uint32_t upper_m) {
  const uint8_t *bucket = bf->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  candidate->found = false;
  const __m512i image = _mm512_loadu_si512((const void *)bucket);
  const __m512i nibble = _mm512_set1_epi8(15);
  const __m512i wanted = _mm512_set1_epi8((char)crumb);
  const uint64_t even = _mm512_mask_cmpeq_epi8_mask(
      UINT64_C(0x1084210842108400), _mm512_and_si512(image, nibble), wanted);
  const uint64_t odd = _mm512_mask_cmpeq_epi8_mask(
      UINT64_C(0x4210842108421000),
      _mm512_and_si512(_mm512_srli_epi16(image, 4), nibble), wanted);
  uint64_t owned = _pext_u64(even | odd, UINT64_C(0x5294a5294a529400));
  if (owned == 0u)
    return;
  uint64_t occupied;
  memcpy(&occupied, bucket, sizeof(occupied));
  occupied = bcf_metadata_word_from_le(occupied) & UINT64_C(0x03ffffffffffffff);
  const uint32_t count = (uint32_t)__builtin_popcountll(occupied);
  assert(count <= BCF36_BACK_CAPACITY);
  owned &= (UINT64_C(1) << count) - UINT64_C(1);
  if (owned == 0u)
    return;
  const uint32_t first = (uint32_t)__builtin_ctzll(owned);
  const uint32_t m =
      (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1) << first, occupied)) - first;
  if (m > upper_m)
    return;
  const uint32_t zero_pos =
      (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1) << m, ~occupied));
  const uint32_t end = zero_pos - m;
  assert(first < end && end <= count);
  owned &= (UINT64_C(1) << end) - UINT64_C(1);
  uint32_t best = first;
  uint32_t remainder = bcf_read_packed20(bucket + 8u, first) & UINT32_C(0xffff);
  owned &= owned - UINT64_C(1);
  while (owned != 0u) {
    const uint32_t i = (uint32_t)__builtin_ctzll(owned);
    owned &= owned - UINT64_C(1);
    const uint32_t r = bcf_read_packed20(bucket + 8u, i) & UINT32_C(0xffff);
    if (r < remainder) {
      remainder = r;
      best = i;
    }
  }
  candidate->found = true;
  candidate->m = m;
  candidate->r = remainder;
  candidate->combined = (crumb << BCF36_REM_BITS) | remainder;
  candidate->bucket = b;
  candidate->index = best;
  candidate->count = count;
  candidate->zero_pos = zero_pos;
}
#endif

static inline void find_promotion_candidate_bcf36_selected(
    const bcf_filter_t *bf, uint32_t b, uint32_t crumb,
    bcf_promotion_candidate_t *candidate, uint32_t upper_m) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH) && BCF_USE_UINT128
  if (g_bcf_fixed_vector_promotion) {
    find_promotion_candidate_bcf36_avx512(bf, b, crumb, candidate, upper_m);
    return;
  }
#endif
  (void)find_promotion_candidate_bcf36_base(bf, b, crumb, candidate, upper_m);
}

#undef DEFINE_FIXED_PROMOTION_FIND

static bool find_promotion_candidate_bcf52t_base(
    const bcf_filter_t *bf, uint32_t b, uint32_t crumb,
    bcf_promotion_candidate_t *candidate, uint32_t upper_m) {
  /* The packed T scan already stops after its first eligible run. A paired
   * AMD 9600X trial of the BCF36 cross-choice bound saved branches but no
   * cycles on complete or dense-window deletes; keep its existing stop. */
  (void)upper_m;
  const uint64_t packed =
      bcf52t_base_promotion_candidate_packed(bf, b, crumb);
  candidate->found = packed != UINT64_MAX;
  if (!candidate->found)
    return false;
  candidate->m = (uint32_t)packed & UINT32_C(0x3f);
  candidate->r = (uint32_t)(packed >> 6u) & UINT32_C(0xff);
  candidate->combined = (crumb << BCF52T_REM_BITS) | candidate->r;
  candidate->bucket = b;
  candidate->index = (uint32_t)(packed >> 14u) & UINT32_C(0x3f);
  candidate->count = (uint32_t)(packed >> 20u) & UINT32_C(0x3f);
  candidate->zero_pos = (uint32_t)(packed >> 26u) & UINT32_C(0x7f);
  return true;
}

/* An aliased physical backyard can contain records for both CRUMB choices.
 * Its mini-buckets are ordered, so one pass finds the least eligible pair for
 * each choice. Keep the established per-choice scan for wide test-only
 * metadata layouts. A paired counter experiment found this avoids redundant
 * metadata and record reads on promotion-heavy alias deletes without changing
 * the non-alias path. */
static bool find_promotion_candidates_aliased(
    const bcf_filter_t *bf, uint32_t b, uint32_t first_crumb,
    uint32_t second_crumb, bcf_promotion_candidate_t *first,
    bcf_promotion_candidate_t *second) {
  if (bf->back_meta_bits > 128u)
    return false;
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  const bcf_bucket_view_t view =
      bcf_bucket_view_load(bucket, bf->back_meta_bits);
  const uint32_t rem_bits = bf->cfg.rem_bits;
  const uint32_t rem_mask = (UINT32_C(1) << rem_bits) - UINT32_C(1);
  *first = (bcf_promotion_candidate_t){.bucket = b,
                                       .m = UINT32_MAX,
                                       .r = UINT32_MAX,
                                       .index = UINT32_MAX,
                                       .count = view.count,
                                       .zero_pos = UINT32_MAX};
  *second = (bcf_promotion_candidate_t){.bucket = b,
                                        .m = UINT32_MAX,
                                        .r = UINT32_MAX,
                                        .index = UINT32_MAX,
                                        .count = view.count,
                                        .zero_pos = UINT32_MAX};
  uint32_t bit_pos = 0u, minibucket = 0u;
  for (uint32_t i = 0u; i < view.count; ++i) {
    if (!bcf_meta_view_next_occupied(&view.metadata, &bit_pos, &minibucket))
      return false;
    if (first->found && second->found && minibucket != first->m &&
        minibucket != second->m)
      break;
    const uint32_t element = back_read_for_filter(bf, bucket, i);
    bcf_promotion_candidate_t *candidate = NULL;
    const uint32_t crumb = element >> rem_bits;
    if (crumb == first_crumb && (!first->found || minibucket == first->m))
      candidate = first;
    else if (crumb == second_crumb &&
             (!second->found || minibucket == second->m))
      candidate = second;
    if (candidate == NULL)
      continue;
    const uint32_t remainder = element & rem_mask;
    if (!candidate->found || remainder < candidate->r) {
      candidate->found = true;
      candidate->m = minibucket;
      candidate->r = remainder;
      candidate->combined = element;
      candidate->index = i;
    }
  }
  if (first->found)
    first->zero_pos =
        bcf_meta_view_find_zero(&view.metadata, first->m);
  if (second->found)
    second->zero_pos =
        bcf_meta_view_find_zero(&view.metadata, second->m);
  return true;
}

static bool remove_selected_back_exact(
    bcf_filter_t *bf, const bcf_promotion_candidate_t *candidate) {
  return remove_back_bucket(bf, candidate->bucket, candidate->m,
                            candidate->combined);
}

/* A successful promotion preflight already selected an exact physical record
 * under exclusive access. Fixed level-zero deletion can therefore commit the
 * packed shift and metadata update directly instead of decoding and searching
 * the same backyard again. Expanded and test-only geometries retain the exact
 * search helper above. */
#define DEFINE_FIXED_SELECTED_BACK_REMOVE(name_, META_BITS_, ELEMENT_BITS_,  \
                                          read_element_, meta_remove_)       \
  static bool name_(bcf_filter_t *bf,                                      \
                    const bcf_promotion_candidate_t *candidate) {           \
    if (!candidate->found || candidate->index >= candidate->count ||        \
        candidate->zero_pos == UINT32_MAX)                                  \
      return false;                                                         \
    uint8_t *bucket =                                                       \
        bf->back_buckets + (size_t)candidate->bucket * 64u;                 \
    uint8_t *payload = remainder_region_base(bucket, (META_BITS_));          \
    const uint32_t payload_bits =                                           \
        (64u - (uint32_t)meta_byte_width((META_BITS_))) * 8u;               \
    assert(read_element_(payload, candidate->index) ==                      \
           candidate->combined);                                            \
    packed_shift_left(payload, payload_bits,                                \
                      (candidate->index + 1u) * (ELEMENT_BITS_),            \
                      candidate->count * (ELEMENT_BITS_),                   \
                      (ELEMENT_BITS_));                                     \
    meta_remove_(bucket_meta(bucket, (META_BITS_)), candidate->zero_pos);   \
    return true;                                                            \
  }

#if BCF_USE_UINT128
DEFINE_FIXED_SELECTED_BACK_REMOVE(
    remove_selected_back_bcf53_base_scalar, BCF53_M + BCF53_BACK_CAPACITY,
    BCF53_REM_BITS + BCF53_CRUMB_BITS, bcf_read_packed12, meta_remove_one88)
/* A scalar crossover for an empty suffix won the isolated mover test, but
 * its extra dispatch decision gave neutral complete-delete cycles and more
 * instructions for both fixed profiles on AMD 9600X. Keep the vector policy;
 * a shorter suffix alone is not evidence of a faster whole operation. */
static bool remove_selected_back_bcf53_base(
    bcf_filter_t *bf, const bcf_promotion_candidate_t *candidate) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) &&     \
    !defined(BCF_NO_BMI2) && (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 2) {
    if (!candidate->found || candidate->index >= candidate->count ||
        candidate->zero_pos == UINT32_MAX)
      return false;
    uint8_t *bucket =
        bf->back_buckets + (size_t)candidate->bucket * BCF53_BUCKET_BYTES;
    const uint8_t *payload =
        remainder_region_base_const(bucket,
                                    BCF53_M + BCF53_BACK_CAPACITY);
    assert(bcf_read_packed12(payload, candidate->index) ==
           candidate->combined);
    (void)payload;
    bcf53_back_remove_payload_avx512(bf, candidate->bucket,
                                     candidate->index);
    meta_remove_one88(bucket_meta(bucket,
                                  BCF53_M + BCF53_BACK_CAPACITY),
                      candidate->zero_pos);
    return true;
  }
#endif
  return remove_selected_back_bcf53_base_scalar(bf, candidate);
}
DEFINE_FIXED_SELECTED_BACK_REMOVE(
    remove_selected_back_bcf36_base_scalar, BCF36_M + BCF36_BACK_CAPACITY,
    BCF36_COMBINED_REM_BITS, bcf_read_packed20, meta_remove_one58)
static bool remove_selected_back_bcf36_base(
    bcf_filter_t *bf, const bcf_promotion_candidate_t *candidate) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) &&     \
    !defined(BCF_NO_BMI2) && (defined(__x86_64__) || defined(__i386__))
  if (bcf_runtime_dispatch_get_selected_kernel() == 2) {
    if (!candidate->found || candidate->index >= candidate->count ||
        candidate->zero_pos == UINT32_MAX)
      return false;
    uint8_t *bucket =
        bf->back_buckets + (size_t)candidate->bucket * BCF36_BUCKET_BYTES;
    const uint8_t *payload =
        remainder_region_base_const(bucket,
                                    BCF36_M + BCF36_BACK_CAPACITY);
    assert(bcf_read_packed20(payload, candidate->index) ==
           candidate->combined);
    (void)payload;
    bcf36_back_remove_payload_avx512(bf, candidate->bucket,
                                     candidate->index);
    meta_remove_one58(bucket_meta(bucket,
                                  BCF36_M + BCF36_BACK_CAPACITY),
                      candidate->zero_pos);
    return true;
  }
#endif
  return remove_selected_back_bcf36_base_scalar(bf, candidate);
}
#else
#define remove_selected_back_bcf53_base remove_selected_back_exact
#define remove_selected_back_bcf36_base remove_selected_back_exact
#endif
#undef DEFINE_FIXED_SELECTED_BACK_REMOVE

/* ============================================================================
 * Global operations
 * ============================================================================
 */

/* Control flow based on Breadcrumb Filters Algorithm 3, with Draugr's
 * documented lexicographic (mini-bucket, remainder) front-prefix refinement
 * for PotentialBackyard classification:
 * 1. Compute (f, m, r) from fingerprint.
 * 2. Query front bucket.
 * 3. If Present → true.
 * 4. If PotentialBackyard and bucket is full:
 *    - Compute ((b0,b1), (c0,c1)).
 *    - Form rc0, rc1.
 *    - Query both back buckets; if either contains matching rc in mini-bucket
 * m, return true.
 * 5. Otherwise false. */

bool bcf_internal_lookup_unlocked(const bcf_filter_t *bf,
                                  uint64_t fingerprint) {
  if (bf == NULL)
    return false;

  /* Compute fingerprint components */
  uint32_t f = front_bucket_fast(bf, fingerprint);
  uint32_t m = mini_bucket_fast(bf, fingerprint);
  uint32_t r = remainder_fast(bf, fingerprint);

  /* Query front-yard bucket */
  bcf_query_result_t result = query_front_bucket(bf, f, m, r);

  if (result == BCF_PRESENT) {
    BCF_TEST_EVENT(query_front_hit);
    return true;
  }

  if (result == BCF_POTENTIAL_BACKYARD) {
    BCF_TEST_EVENT(query_back_probe);
    /* Compute backyard mapping */
    uint32_t b0, b1, c0, c1;
    bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);

    /* Form combined remainders */
    uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;
    uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;

    /* Query both backyard buckets */
    BCF_TEST_EVENT(query_back_probe_b0);
    bcf_query_result_t back_result = query_back_bucket(bf, b0, m, rc0);
    if (back_result == BCF_PRESENT) {
      BCF_TEST_EVENT(query_back_hit);
      BCF_TEST_EVENT(query_back_hit_b0);
      return true;
    }

    BCF_TEST_EVENT(query_back_probe_b1);
    back_result = query_back_bucket(bf, b1, m, rc1);
    if (back_result == BCF_PRESENT) {
      BCF_TEST_EVENT(query_back_hit);
      BCF_TEST_EVENT(query_back_hit_b1);
      return true;
    }
    BCF_TEST_EVENT(query_back_miss);
    return false;
  }

  BCF_TEST_EVENT(query_pruned_absent);
  return false;
}

bcf_lookup_trace_t bcf_internal_trace_lookup(const bcf_filter_t *bf,
                                             uint64_t fingerprint) {
  bcf_lookup_trace_t trace = {0};
  if (bf == NULL)
    return trace;
  uint32_t f, m, r;
  bcf_decode_fast(bf, fingerprint, &f, &m, &r);
  trace.front_bucket_probes = 1;
  bcf_query_result_t front;
  if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF53_M)
    front = query_front_bucket_bcf53_base(bf, f, m, r);
  else if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF36_M)
    front = query_front_bucket_bcf36_base(bf, f, m, r);
  else if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF52T_M)
    front = query_front_bucket_bcf52t_base(bf, f, m, r);
  else
    front = query_front_bucket_core(bf, f, m, r, false);
  if (front == BCF_PRESENT) {
    trace.found = true;
    return trace;
  }
  if (front != BCF_POTENTIAL_BACKYARD)
    return trace;

  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);
  uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;
  uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;
  /* Count physical backyard buckets when they are actually probed.  A hit in
   * b0 never touches b1, even when the CRUMB mapping produced two candidates. */
  trace.distinct_backyard_buckets = 1u;
  trace.backyard_queries = 1;
  bcf_query_result_t first;
  if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF53_M)
    first = query_back_bucket_bcf53_base(bf, b0, m, rc0);
  else if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF36_M)
    first = query_back_bucket_bcf36_base(bf, b0, m, rc0);
  else if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF52T_M)
    first = query_back_bucket_bcf52t_base(bf, b0, m, rc0);
  else
    first = query_back_bucket(bf, b0, m, rc0);
  if (first == BCF_PRESENT) {
    trace.found = true;
    return trace;
  }
  trace.backyard_queries = 2;
  if (b1 != b0)
    trace.distinct_backyard_buckets = 2u;
  if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF53_M)
    trace.found = query_back_bucket_bcf53_base(bf, b1, m, rc1) == BCF_PRESENT;
  else if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF36_M)
    trace.found = query_back_bucket_bcf36_base(bf, b1, m, rc1) == BCF_PRESENT;
  else if (bf->expansion_level == 0 && bf->cfg.minibuckets == BCF52T_M)
    trace.found =
        query_back_bucket_bcf52t_base(bf, b1, m, rc1) == BCF_PRESENT;
  else
    trace.found = query_back_bucket(bf, b1, m, rc1) == BCF_PRESENT;
  return trace;
}

bool bcf_internal_lookup_decoded(const bcf_filter_t *bf, uint32_t f,
                                 uint32_t m, uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= bf->cfg.minibuckets)
    return false;

  bcf_query_result_t result = query_front_bucket(bf, f, m, r);
  if (result == BCF_PRESENT) {
    BCF_TEST_EVENT(query_front_hit);
    return true;
  }
  if (result != BCF_POTENTIAL_BACKYARD) {
    BCF_TEST_EVENT(query_pruned_absent);
    return false;
  }

  BCF_TEST_EVENT(query_back_probe);
  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);
  uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;
  uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;
  BCF_TEST_EVENT(query_back_probe_b0);
  if (query_back_bucket(bf, b0, m, rc0) == BCF_PRESENT) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b0);
    return true;
  }
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_LOOKUP_SKIP_B1)
  /* Sensitivity mutation for the whole-filter lookup refinement proof. A
   * record placed exclusively through CRUMB choice 1 must remain reachable. */
  return false;
#endif
  BCF_TEST_EVENT(query_back_probe_b1);
  if (query_back_bucket(bf, b1, m, rc1) == BCF_PRESENT) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b1);
    return true;
  }
  BCF_TEST_EVENT(query_back_miss);
  return false;
}

/* Keep BCF53/BCF36 alias choices as their two specialised probes. A paired
 * generic one-pass decoder increased retired instructions and did not deliver
 * a consistent cycle win; BCF52T's separate locked alias helper is not a
 * suitable scalar replacement. */
/* Earlier BCF53-only backyard outlining did not confirm an absent-lookup
 * cycle gain in twenty pairs. The shared x86 verdict/frame split below is
 * a distinct, separately qualified control-flow change. */
/* On x86, resolve front verdicts before setting up CRUMB mapping outputs.
 * Twenty paired AMD 9600X O3/LTO trials at L3 and 85% load saved 3.3% BCF36
 * cycles on a 95%-absent-key mix; pure present/absent results were near neutral.
 * The native linked image grew 792 bytes, accepted for this measured benefit.
 * Keep the unresolved body shared and preserve choice order and probe events. */
#if defined(__x86_64__)
static __attribute__((noinline)) bool bcf_lookup_backyards(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {
#else
static bool bcf_lookup_after_front(const bcf_filter_t *bf, uint32_t f,
                                   uint32_t m, uint32_t r,
                                   bcf_query_result_t result) {
  if (result == BCF_PRESENT) {
    BCF_TEST_EVENT(query_front_hit);
    return true;
  }
  if (result != BCF_POTENTIAL_BACKYARD) {
    BCF_TEST_EVENT(query_pruned_absent);
    return false;
  }
#endif

  BCF_TEST_EVENT(query_back_probe);
  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);
  uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;
  uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;
  BCF_TEST_EVENT(query_back_probe_b0);
  if (query_back_bucket(bf, b0, m, rc0) == BCF_PRESENT) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b0);
    return true;
  }
  BCF_TEST_EVENT(query_back_probe_b1);
  if (query_back_bucket(bf, b1, m, rc1) == BCF_PRESENT) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b1);
    return true;
  }
  BCF_TEST_EVENT(query_back_miss);
  return false;
}

#if defined(__x86_64__)
static __attribute__((noinline)) bool bcf_lookup_after_front(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    bcf_query_result_t result) {
  if (result == BCF_PRESENT) {
    BCF_TEST_EVENT(query_front_hit);
    return true;
  }
  if (result != BCF_POTENTIAL_BACKYARD) {
    BCF_TEST_EVENT(query_pruned_absent);
    return false;
  }
  return bcf_lookup_backyards(bf, f, m, r);
}
#endif

/* Keep the expanded BCF36 front decision small by outlining only its
 * unchanged backyard continuation. Cortex-A720 isolated twenty-pair 8K-front,
 * L3, 85%-load final-source confirmation saved 1.2--1.4% scalar/NEON cycles
 * for 99/1 lookup and 1.2--1.8% for positives. Choice order, alias CRUMBs and
 * probe accounting are unchanged. Some LTO controls regressed 0.9--3.1%;
 * non-LTO confirmation separates that compiler-dependent tradeoff from the
 * continuation itself. Base-level and other-profile helpers stay as-is. */
#if defined(__aarch64__) && !defined(__CBMC__)
static __attribute__((noinline, cold)) bool bcf36_lookup_backyards_aarch64(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {
  BCF_TEST_EVENT(query_back_probe);
  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);
  uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;
  uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;
  BCF_TEST_EVENT(query_back_probe_b0);
  if (query_back_bucket(bf, b0, m, rc0) == BCF_PRESENT) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b0);
    return true;
  }
  BCF_TEST_EVENT(query_back_probe_b1);
  if (query_back_bucket(bf, b1, m, rc1) == BCF_PRESENT) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b1);
    return true;
  }
  BCF_TEST_EVENT(query_back_miss);
  return false;
}

static inline __attribute__((always_inline)) bool bcf36_lookup_after_front(
    const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    bcf_query_result_t result) {
  if (result == BCF_PRESENT) {
    BCF_TEST_EVENT(query_front_hit);
    return true;
  }
  if (result != BCF_POTENTIAL_BACKYARD) {
    BCF_TEST_EVENT(query_pruned_absent);
    return false;
  }
  return bcf36_lookup_backyards_aarch64(bf, f, m, r);
}
#else
#define bcf36_lookup_after_front bcf_lookup_after_front
#endif

#define DEFINE_FIXED_LOOKUP_AFTER_FRONT(name_, query_back_)                   \
  static bool name_(const bcf_filter_t *bf, uint32_t f, uint32_t m,           \
                    uint32_t r, bcf_query_result_t result) {                  \
    if (result == BCF_PRESENT) {                                               \
      BCF_TEST_EVENT(query_front_hit);                                         \
      return true;                                                             \
    }                                                                          \
    if (result != BCF_POTENTIAL_BACKYARD) {                                   \
      BCF_TEST_EVENT(query_pruned_absent);                                     \
      return false;                                                            \
    }                                                                          \
    BCF_TEST_EVENT(query_back_probe);                                          \
    uint32_t b0, b1, c0, c1;                                                  \
    bcf_fixed_c8_front_to_back(f, bf->scale, &b0, &b1, &c0, &c1);            \
    uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;                              \
    uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;                              \
    BCF_TEST_EVENT(query_back_probe_b0);                                      \
    if (query_back_(bf, b0, m, rc0) == BCF_PRESENT) {                         \
      BCF_TEST_EVENT(query_back_hit);                                          \
      BCF_TEST_EVENT(query_back_hit_b0);                                       \
      return true;                                                             \
    }                                                                          \
    BCF_TEST_EVENT(query_back_probe_b1);                                      \
    if (query_back_(bf, b1, m, rc1) == BCF_PRESENT) {                         \
      BCF_TEST_EVENT(query_back_hit);                                          \
      BCF_TEST_EVENT(query_back_hit_b1);                                       \
      return true;                                                             \
    }                                                                          \
    BCF_TEST_EVENT(query_back_miss);                                           \
    return false;                                                              \
  }

DEFINE_FIXED_LOOKUP_AFTER_FRONT(bcf53_lookup_after_front_base,
                                query_back_bucket_bcf53_base)
DEFINE_FIXED_LOOKUP_AFTER_FRONT(bcf36_lookup_after_front_base,
                                query_back_bucket_bcf36_base)
#undef DEFINE_FIXED_LOOKUP_AFTER_FRONT

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
/* Bind a complete scalar/vector-selected fallback as well as the fused BMI2
 * leaves. This keeps the dispatch cells callable on every supported host, so
 * level-zero lookups need no per-operation null branch. A one-time AMD 9600X
 * PMU comparison retired 2.5--3.3% fewer instructions and 6--9% fewer
 * branches without a representative cycle regression. */
static bool bcf53_lookup_base_selected(const bcf_filter_t *bf, uint32_t f,
                                       uint32_t m, uint32_t r) {
  return bcf53_lookup_after_front_base(
      bf, f, m, r, g_bcf53_base_query(bf, f, m, r));
}

static bool bcf36_lookup_base_selected(const bcf_filter_t *bf, uint32_t f,
                                       uint32_t m, uint32_t r) {
  return bcf36_lookup_after_front_base(
      bf, f, m, r, g_bcf36_base_query(bf, f, m, r));
}
#endif

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(BCF_BMI2_DISPATCH) &&                                           \
    (defined(__x86_64__) || defined(__i386__))
/* Keep uncommon packed-backyard calls out of the selected SIMD leaf, so
 * front-only paths need not preserve their live state across a call. A
 * one-time AMD 9600X paired PMU experiment at the certified high-load state
 * reduced median present/absent cycles for both profiles and vector leaves;
 * the BCF53 gain was smaller but directionally consistent in every cell.
 * Targeting this cold continuation for BMI2 lets the compact unary selectors
 * inline without growing the hot front leaf. A second paired experiment cut
 * another 2--6% from representative BCF36 cells and retired fewer
 * instructions and branches in every fixed-profile cell.
 * Eager preparation of both BCF36 backyard runs saved 0.7% dense absent-query
 * instructions but no cycles in twenty paired AMD 9600X trials. Keep the
 * second preparation conditional on a first-choice miss.
 * A BCF36 AVX-512 byte-projection certificate saved 15% absent-query cycles
 * in twenty paired AMD 9600X trials, but its present-query upper slowdown
 * bound exceeded the 2% guard even after two rescues. Keep exact run lookup;
 * the certificate was not admitted as a general point-operation replacement. */
/* Constant remainder widths and lazy second-choice geometry removed setup
 * here but did not improve complete-query cycles in paired AMD 9600X trials.
 * Keep the existing continuation rather than adding more live context. */
#define DEFINE_FIXED_BASE_BACKYARDS(name_, query_back_, isa_)               \
  static __attribute__((target(isa_), noinline)) bool name_(                \
      const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {          \
    BCF_TEST_EVENT(query_back_probe);                                        \
    uint32_t b0, b1, c0, c1;                                                \
    bcf_fixed_c8_front_to_back(f, bf->scale, &b0, &b1, &c0, &c1);          \
    const uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;                      \
    const uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;                      \
    BCF_TEST_EVENT(query_back_probe_b0);                                     \
    if (query_back_(bf, b0, m, rc0) == BCF_PRESENT) {                       \
      BCF_TEST_EVENT(query_back_hit);                                        \
      BCF_TEST_EVENT(query_back_hit_b0);                                     \
      return true;                                                          \
    }                                                                        \
    BCF_TEST_EVENT(query_back_probe_b1);                                     \
    if (query_back_(bf, b1, m, rc1) == BCF_PRESENT) {                       \
      BCF_TEST_EVENT(query_back_hit);                                        \
      BCF_TEST_EVENT(query_back_hit_b1);                                     \
      return true;                                                          \
    }                                                                        \
    BCF_TEST_EVENT(query_back_miss);                                         \
    return false;                                                           \
  }
DEFINE_FIXED_BASE_BACKYARDS(bcf53_lookup_backyards_base,
                            query_back_bucket_bcf53_base_bmi2, "avx2,bmi2")
DEFINE_FIXED_BASE_BACKYARDS(bcf36_lookup_backyards_base,
                            query_back_bucket_bcf36_base_bmi2, "avx2,bmi2")
#if defined(DRAUGR_BCF_AVX512)
DEFINE_FIXED_BASE_BACKYARDS(bcf53_lookup_backyards_base_avx512,
                            query_back_bucket_bcf53_base_avx512,
                            "avx512f,avx512bw,bmi2")
DEFINE_FIXED_BASE_BACKYARDS(bcf36_lookup_backyards_base_avx512,
                            query_back_bucket_bcf36_base_avx512,
                            "avx512f,avx512bw,bmi2")
DEFINE_FIXED_BASE_BACKYARDS(bcf36_lookup_backyards_base_vbmi,
                            query_back_bucket_bcf36_base_vbmi,
                            "avx512f,avx512bw,avx512vbmi,bmi2")
#define BCF36_SELECTED_AVX512_BACKYARDS bcf36_lookup_backyards_base_avx512
#define BCF53_SELECTED_AVX512_BACKYARDS bcf53_lookup_backyards_base_avx512
#else
#define BCF36_SELECTED_AVX512_BACKYARDS bcf36_lookup_backyards_base
#define BCF53_SELECTED_AVX512_BACKYARDS bcf53_lookup_backyards_base
#endif
#undef DEFINE_FIXED_BASE_BACKYARDS

/* Keep the selected front kernel and its backyard continuation in one ISA
 * leaf. A one-time AMD 9600X PMU comparison (twenty paired seeds at the
 * certified high-load state) measured 10--38% fewer cycles, 19--23% fewer
 * instructions, and 35--43% fewer branches than returning the front result
 * through the generic fixed lookup body. */
#define DEFINE_FUSED_COLD_BACKYARD_LOOKUP(name_, isa_, front_, backyards_)   \
  static inline __attribute__((target(isa_), always_inline)) bool            \
  name_##_body(                                                             \
      const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {          \
    const bcf_query_result_t front = front_(bf, f, m, r);                    \
    if (front == BCF_PRESENT) {                                              \
      BCF_TEST_EVENT(query_front_hit);                                       \
      return true;                                                          \
    }                                                                        \
    if (front != BCF_POTENTIAL_BACKYARD) {                                  \
      BCF_TEST_EVENT(query_pruned_absent);                                   \
      return false;                                                         \
    }                                                                        \
    return backyards_(bf, f, m, r);                                         \
  }                                                                          \
  static __attribute__((target(isa_))) bool name_(                           \
      const bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r) {          \
    return name_##_body(bf, f, m, r);                                        \
  }
DEFINE_FUSED_COLD_BACKYARD_LOOKUP(
    bcf53_lookup_base_fused_avx2, "avx2,bmi2",
    query_front_bucket_bcf53_fused_avx2, bcf53_lookup_backyards_base)
DEFINE_FUSED_COLD_BACKYARD_LOOKUP(
    bcf36_lookup_base_fused_avx2, "avx2,bmi2",
    query_front_bucket_bcf36_fused_avx2, bcf36_lookup_backyards_base)
DEFINE_FUSED_COLD_BACKYARD_LOOKUP(
    bcf53_lookup_base_fused_avx512, "avx512f,avx512bw,bmi2",
    query_front_bucket_bcf53_fused_avx512, BCF53_SELECTED_AVX512_BACKYARDS)
DEFINE_FUSED_COLD_BACKYARD_LOOKUP(
    bcf36_lookup_base_fused_avx512, "avx512f,avx512bw,bmi2",
    query_front_bucket_bcf36_fused_avx512, BCF36_SELECTED_AVX512_BACKYARDS)
#if defined(DRAUGR_BCF_AVX512)
DEFINE_FUSED_COLD_BACKYARD_LOOKUP(
    bcf36_lookup_base_fused_vbmi, "avx512f,avx512bw,bmi2",
    query_front_bucket_bcf36_fused_avx512, bcf36_lookup_backyards_base_vbmi)
#endif
#undef BCF36_SELECTED_AVX512_BACKYARDS
#undef BCF53_SELECTED_AVX512_BACKYARDS
#undef DEFINE_FUSED_COLD_BACKYARD_LOOKUP
#endif

static bool bcf_internal_lookup_bcf53_decoded(const bcf_filter_t *bf,
                                              uint32_t f, uint32_t m,
                                              uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= BCF53_M)
    return false;
  bcf_query_result_t front =
      bf->expansion_level == 0
          ? query_front_bucket_bcf53_base(bf, f, m, r)
          : (BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_53,
                                   BCF_TEST_QUERY_KERNEL_SCALAR),
             query_front_bucket_bcf53_expanded(
                 bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES, m, r,
                 bf->front_element_bits));
  return bf->expansion_level == 0
             ? bcf53_lookup_after_front_base(bf, f, m, r, front)
             : bcf_lookup_after_front(bf, f, m, r, front);
}

static bool bcf_internal_lookup_bcf36_decoded(const bcf_filter_t *bf,
                                              uint32_t f, uint32_t m,
                                              uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= BCF36_M)
    return false;
  bcf_query_result_t front =
      bf->expansion_level == 0
          ? query_front_bucket_bcf36_base(bf, f, m, r)
          : (BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36,
                                   BCF_TEST_QUERY_KERNEL_SCALAR),
             query_front_bucket_bcf36_expanded(
                 bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES, m, r,
                 bf->front_element_bits));
  return bf->expansion_level == 0
             ? bcf36_lookup_after_front_base(bf, f, m, r, front)
             : bcf36_lookup_after_front(bf, f, m, r, front);
}

static void bcf52t_lock_back_pair(bcf_filter_t *bf, uint32_t b0, uint32_t b1) {
  uint32_t low = b0 < b1 ? b0 : b1;
  uint32_t high = b0 < b1 ? b1 : b0;
  bcf52t_lock_back_for_operation(bf, low);
  if (high != low)
    bcf52t_lock_back_for_operation(bf, high);
}

static void bcf52t_unlock_back_pair(bcf_filter_t *bf, uint32_t b0,
                                    uint32_t b1) {
  uint32_t low = b0 < b1 ? b0 : b1;
  uint32_t high = b0 < b1 ? b1 : b0;
  if (high != low)
    bcf52t_unlock_back_for_operation(bf, high);
  bcf52t_unlock_back_for_operation(bf, low);
}

#ifdef DRAUGR_BCF_TESTING
#define BCF_SCHEDULE_POINT(operation_, phase_, front_, low_, high_)           \
  bcf_test_schedule_point((operation_), (phase_), false, (front_), (low_),   \
                          (high_))
#else
#define BCF_SCHEDULE_POINT(operation_, phase_, front_, low_, high_) ((void)0)
#endif

bcf_err_t bcf_internal_insert_bcf52t_decoded(bcf_filter_t *bf, uint32_t f,
                                              uint32_t m, uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= bf->cfg.minibuckets)
    return BCF_ERR_INVALID_PARAM;
  bcf52t_lock_front_for_operation(bf, f);
  BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_INSERT,
                     BCF_TEST_SCHEDULE_FRONT_LOCKED, f, UINT32_MAX,
                     UINT32_MAX);
  uint8_t *bucket = bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
#if BCF_USE_UINT128
  bcf_bucket_view_t front_view = {.metadata = {
      .lo = bcf_load_metadata_le64(bucket),
      .hi = meta_load_high39_locked(bucket), .bits = BCF52T_META_BITS}};
  front_view.count = bcf_meta_view_count(&front_view.metadata);
#else
  bcf_bucket_view_t front_view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF52T_META_BITS), BCF52T_META_BITS);
#endif
  bool full = front_view.count >= BCF52T_FRONT_CAPACITY;
  uint32_t b0 = 0, b1 = 0, c0, c1;
  if (full) {
    bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);
    bcf52t_lock_back_pair(bf, b0, b1);
    BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_INSERT,
                       BCF_TEST_SCHEDULE_BACKS_LOCKED, f,
                       b0 < b1 ? b0 : b1, b0 < b1 ? b1 : b0);
  }
  bcf_err_t err =
      bf->expansion_level == 0
          ? bcf_internal_insert_bcf52t_base_with_view(bf, f, m, r,
                                                       &front_view)
          : bcf_internal_insert_decoded(bf, f, m, r);
  BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_INSERT,
                     BCF_TEST_SCHEDULE_BEFORE_UNLOCK, f,
                     full ? (b0 < b1 ? b0 : b1) : UINT32_MAX,
                     full ? (b0 < b1 ? b1 : b0) : UINT32_MAX);
  if (full)
    bcf52t_unlock_back_pair(bf, b0, b1);
  bcf52t_unlock_front_for_operation(bf, f);
  return err;
}

static inline __attribute__((always_inline)) bool
bcf_lookup_bcf52t_decoded_generation(bcf_filter_t *bf, uint32_t f,
                                     uint32_t m, uint32_t r, bool base) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= bf->cfg.minibuckets)
    return false;
  bcf52t_lock_front_for_operation(bf, f);
  BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                     BCF_TEST_SCHEDULE_FRONT_LOCKED, f, UINT32_MAX,
                     UINT32_MAX);
  bcf_query_result_t front =
      base
          ? query_front_bucket_bcf52t_base(bf, f, m, r)
          : (BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_52T,
                                   BCF_TEST_QUERY_KERNEL_SCALAR),
             query_front_bucket_bcf52t_expanded(
                 bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES, m, r,
                 bf->front_element_bits));
  if (front != BCF_POTENTIAL_BACKYARD) {
    bool found = front == BCF_PRESENT;
    if (found)
      BCF_TEST_EVENT(query_front_hit);
    else
      BCF_TEST_EVENT(query_pruned_absent);
    BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                       BCF_TEST_SCHEDULE_BEFORE_UNLOCK, f, UINT32_MAX,
                       UINT32_MAX);
    bcf52t_unlock_front_for_operation(bf, f);
    return found;
  }
  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);
  uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;
  uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;

  /* The front lock pins this front's prefix and its two possible backyard
   * owners.  A lookup therefore needs a stable snapshot of only the backyard
   * it is reading: unrelated fronts may mutate either shared backyard, but
   * they cannot move this front's record between the front and backyard while
   * this lock is held.  Taking b0 and b1 one at a time avoids reserving an
   * unrelated shared cache line while the other probe is enough. */
  bcf52t_lock_back_for_operation(bf, b0);
  BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                     BCF_TEST_SCHEDULE_BACKS_LOCKED, f, b0, b0);
  if (!base && __builtin_expect(b1 == b0 && rc0 != rc1, 0)) {
    BCF_TEST_EVENT(query_back_probe_b0);
    const uint32_t choice =
        bcf52t_query_back_bucket_aliased(bf, b0, m, rc0, rc1);
    if (choice != 0u)
      BCF_TEST_EVENT(query_back_probe_b1);
    const bool found = choice != 2u;
    if (choice == 0u)
      BCF_TEST_EVENT(query_back_hit_b0);
    else if (choice == 1u)
      BCF_TEST_EVENT(query_back_hit_b1);
    bcf52t_unlock_back_for_operation(bf, b0);
    BCF_TEST_EVENT(query_back_probe);
    if (found)
      BCF_TEST_EVENT(query_back_hit);
    else
      BCF_TEST_EVENT(query_back_miss);
    BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                       BCF_TEST_SCHEDULE_BEFORE_UNLOCK, f, UINT32_MAX,
                       UINT32_MAX);
    bcf52t_unlock_front_for_operation(bf, f);
    return found;
  }
  BCF_TEST_EVENT(query_back_probe_b0);
  bool found = base
                   ? query_back_bucket_bcf52t_base(bf, b0, m, rc0) ==
                         BCF_PRESENT
                   : query_back_bucket(bf, b0, m, rc0) == BCF_PRESENT;
  bool b0_locked = true;
  if (found) {
    BCF_TEST_EVENT(query_back_hit_b0);
  } else {
    if (b1 == b0) {
      /* The two CRUMB choices may share one physical bucket.  Keep its lock
       * while testing the distinct second CRUMB token. */
      BCF_TEST_EVENT(query_back_probe_b1);
      found = base
                  ? query_back_bucket_bcf52t_base(bf, b1, m, rc1) ==
                        BCF_PRESENT
                  : query_back_bucket(bf, b1, m, rc1) == BCF_PRESENT;
    } else {
      bcf52t_unlock_back_for_operation(bf, b0);
      b0_locked = false;
      bcf52t_lock_back_for_operation(bf, b1);
      BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                         BCF_TEST_SCHEDULE_BACKS_LOCKED, f, b1, b1);
      BCF_TEST_EVENT(query_back_probe_b1);
      found = base
                  ? query_back_bucket_bcf52t_base(bf, b1, m, rc1) ==
                        BCF_PRESENT
                  : query_back_bucket(bf, b1, m, rc1) == BCF_PRESENT;
      bcf52t_unlock_back_for_operation(bf, b1);
    }
    if (found)
      BCF_TEST_EVENT(query_back_hit_b1);
  }
  if (b0_locked)
    bcf52t_unlock_back_for_operation(bf, b0);
  BCF_TEST_EVENT(query_back_probe);
  if (found)
    BCF_TEST_EVENT(query_back_hit);
  else
    BCF_TEST_EVENT(query_back_miss);
  BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                     BCF_TEST_SCHEDULE_BEFORE_UNLOCK, f, UINT32_MAX,
                     UINT32_MAX);
  bcf52t_unlock_front_for_operation(bf, f);
  return found;
}

bool bcf_internal_lookup_bcf52t_decoded(bcf_filter_t *bf, uint32_t f,
                                        uint32_t m, uint32_t r) {
  return bcf_lookup_bcf52t_decoded_generation(
      bf, f, m, r, bf != NULL && bf->expansion_level == 0u);
}

/* Control flow based on Breadcrumb Filters Algorithm 4, with Draugr's
 * documented lexicographic (mini-bucket, remainder) front-prefix refinement.
 * In particular, promotion selects the lexicographically smallest eligible
 * pair rather than applying the paper pseudocode's mini-bucket-only tie rule:
 * 1. Compute (f, m, r) from fingerprint.
 * 2. Check if front bucket is full.
 * 3. If front bucket is NOT full: simply try to remove from front bucket.
 * 4. If front bucket IS full:
 *    - RemoveFrontBucket(f, m, r).
 *    - Compute ((b0,b1), (c0,c1)).
 *    - If deleted: promotion step - find smallest element from back buckets
 *      that originated from f, remove it, and insert into front.
 *    - Else: attempt removal from b0, then b1.
 * ============================================================================
 */

/* ============================================================================
 * Internal delete helper (decoupled from fingerprint decoding)
 *
 * Given already-decoded (f,m,r), performs the complete scalar delete:
 *   1. Checks front capacity.
 *   2. Preflights exact removal and promotion candidates while full.
 *   3. Commits an infallible remove/promote sequence under exclusive access.
 *   4. Falls back to backyard removal if the front misses.
 *   5. Returns BCF_OK or BCF_ERR_NOT_FOUND.
 *
 * Intended as shared impl between single-key delete and grouped batch delete.
 * No fingerprint decoding happens here; callers pass decoded (f,m,r).
 * ===========================================================================
 */

bcf_err_t bcf_internal_delete_decoded(bcf_filter_t *bf, uint32_t f,
                                      uint32_t m, uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets ||
      m >= bf->cfg.minibuckets)
    return BCF_ERR_INVALID_PARAM;

  uint8_t *front_bucket =
      bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  const uint32_t front_count =
      bucket_count(front_bucket, bf->front_meta_bits, bf->cfg.minibuckets);
  const bool front_full = front_count >= bf->cfg.front_capacity;

  /* A non-full front has no remaining records owned by it in either backyard:
   * deletion from a full front promotes an owned backyard record whenever one
   * remains. */
  if (!front_full) {
    if (!remove_front_bucket(bf, f, m, r))
      return BCF_ERR_NOT_FOUND;
    return BCF_OK;
  }

  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);

  /* Establish whether the requested fingerprint is in the retained prefix
   * before changing any bucket. */
  const bool in_front =
      query_front_bucket(bf, f, m, r) == BCF_PRESENT;

  if (in_front) {
    bcf_promotion_candidate_t cand0 = {.found = false};
    bcf_promotion_candidate_t cand1 = {.found = false};
    const bool combined_candidates =
        b0 == b1 && c0 != c1 &&
        find_promotion_candidates_aliased(bf, b0, c0, c1, &cand0, &cand1);
    if (!combined_candidates) {
      find_promotion_candidate(bf, b0, c0, &cand0);
      find_promotion_candidate(bf, b1, c1, &cand1);
    }

    const bcf_promotion_candidate_t *chosen = NULL;
    if (cand0.found && !cand1.found) {
      chosen = &cand0;
    } else if (!cand0.found && cand1.found) {
      chosen = &cand1;
    } else if (cand0.found && cand1.found) {
      if (cand0.m < cand1.m ||
          (cand0.m == cand1.m && cand0.r < cand1.r))
        chosen = &cand0;
      else
        chosen = &cand1;
    }

    if (chosen != NULL) {
      /* Preflight established an exact existing backyard record and an exact
       * existing front record. Exclusive access makes all three mutations
       * infallible. Removing the backyard record first also guarantees that
       * promotion cannot overflow the front after its deletion. */
      const bool removed_back =
          remove_back_bucket(bf, chosen->bucket, chosen->m, chosen->combined);
      const bool removed_front = remove_front_bucket(bf, f, m, r);
      mini_insert_result_t promoted = {.evict_m = 0, .evict_r = 0};
      if (removed_back && removed_front)
        promoted = insert_front_bucket(bf, f, chosen->m, chosen->r,
                                       front_count - 1u);

      if (!removed_back || !removed_front || promoted.evict_m >= 0) {
        assert(0 && "BCF delete promotion violated its preflight contract");
        abort();
      }

      if (chosen == &cand0)
        BCF_TEST_EVENT(promotion_b0);
      else
        BCF_TEST_EVENT(promotion_b1);
      return BCF_OK;
    }

    /* A full front can legitimately have no backyard entries if it has never
     * overflowed. The exact front record established above must be removable. */
    if (!remove_front_bucket(bf, f, m, r)) {
      assert(0 && "BCF front deletion failed after successful preflight");
      abort();
    }
    return BCF_OK;
  }

  const uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;
  const uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;
  if (remove_back_bucket(bf, b0, m, rc0)) {
    BCF_TEST_EVENT(backyard_delete_b0);
    return BCF_OK;
  }
  if (remove_back_bucket(bf, b1, m, rc1)) {
    BCF_TEST_EVENT(backyard_delete_b1);
    return BCF_OK;
  }
  return BCF_ERR_NOT_FOUND;
}

#define BCF_DELETE_NO_VIEW_PARAMETER
#define BCF_DELETE_VIEW_PARAMETER , const bcf_bucket_view_t *precomputed_view
/* The full-front transaction carries two promotion candidates and several
 * packed-image continuations.  Keeping it out of line reduced BCF36 complete
 * deletion cycles by about 2--3% in a one-time AMD 9600X PMU comparison.
 * BCF53 instead lost about 3% before forcing the helper back inline; BCF52T
 * retains its established locked layout.
 * Moving BCF53 AVX-512 location into a shared partial/full leaf increased
 * partial-path work. A six-register full-only witness restored that path
 * but gave no confirmed dense-delete gain; keep location in this transaction.
 * Delaying BCF53's CRUMB mapping until after discovery removed early mapping
 * spills but kept the same frame; a five-seed AMD 9600X screen cost 1--2%
 * scalar/AVX2 complete-delete cycles. Keep the shared transaction unchanged. */
#define DEFINE_FIXED_DELETE_DECODED(name_, view_parameter_, view_,            \
                                    find_front_, remove_front_,               \
                                    remove_selected_front_,                   \
                                    replace_front_, remove_back_,             \
                                    remove_selected_, find_candidate_, M_,    \
                                    FC_, REM_BITS_, full_attr_)               \
  static full_attr_ bcf_err_t name_##_full(                                  \
      bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,                  \
      const bcf_bucket_view_t *front_view) {                                  \
    uint32_t b0, b1, c0, c1;                                                \
    bcf_fixed_c8_front_to_back(f, bf->scale, &b0, &b1, &c0, &c1);            \
    const uint32_t front_index =                                             \
        find_front_(bf, f, m, r, front_view);                                \
    if (front_index != UINT32_MAX) {                                         \
      bcf_promotion_candidate_t cand0;                                       \
      bcf_promotion_candidate_t cand1;                                       \
      const bool combined_candidates =                                      \
          b0 == b1 && c0 != c1 &&                                            \
          find_promotion_candidates_aliased(bf, b0, c0, c1, &cand0, &cand1); \
      if (!combined_candidates) {                                            \
        find_candidate_(bf, b0, c0, &cand0, (M_) - 1u);                     \
        find_candidate_(bf, b1, c1, &cand1,                                 \
                        (M_) == BCF36_M && cand0.found                       \
                            ? cand0.m : (M_) - 1u);                         \
      }                                                                       \
      const bcf_promotion_candidate_t *chosen = NULL;                         \
      if (cand0.found && !cand1.found)                                       \
        chosen = &cand0;                                                      \
      else if (!cand0.found && cand1.found)                                  \
        chosen = &cand1;                                                      \
      else if (cand0.found && cand1.found)                                   \
        chosen = (cand0.m < cand1.m ||                                       \
                  (cand0.m == cand1.m && cand0.r < cand1.r))                 \
                     ? &cand0                                                 \
                     : &cand1;                                                \
      if (chosen != NULL) {                                                   \
        const bool removed_back = remove_selected_(bf, chosen);              \
        const bool replaced_front =                                          \
            removed_back && replace_front_(bf, f, m, r, front_index,         \
                                            chosen->m, chosen->r,             \
                                            front_view);                      \
        if (!removed_back || !replaced_front) {                              \
          assert(0 && "BCF fixed delete violated its promotion preflight"); \
          abort();                                                            \
        }                                                                     \
        if (chosen == &cand0)                                                 \
          BCF_TEST_EVENT(promotion_b0);                                       \
        else                                                                  \
          BCF_TEST_EVENT(promotion_b1);                                       \
        return BCF_OK;                                                        \
      }                                                                       \
      if (!remove_selected_front_(bf, f, m, r, front_index, front_view)) {    \
        assert(0 && "BCF fixed front deletion failed after preflight");     \
        abort();                                                              \
      }                                                                       \
      return BCF_OK;                                                          \
    }                                                                         \
    /* A full BCF36 front's last one is at terminal_m + 27. After an exact    \
     * front miss, a higher suffix bit proves this mini cannot own a back     \
     * match under the prefix invariant. Equal/above-terminal minis continue. \
     * Twenty paired AMD 9600X PMU trials saved 21% verified-negative delete  \
     * cycles; this is not a successful-deletion speedup. */                  \
    if ((M_) == BCF36_M &&                                                    \
        (front_view->metadata.lo >> (m + BCF36_FRONT_CAPACITY - 1u)) > 1u)  \
      return BCF_ERR_NOT_FOUND;                                               \
    const uint32_t rc0 = (c0 << (REM_BITS_)) | r;                            \
    const uint32_t rc1 = (c1 << (REM_BITS_)) | r;                            \
    if (remove_back_(bf, b0, m, rc0)) {                                     \
      BCF_TEST_EVENT(backyard_delete_b0);                                     \
      return BCF_OK;                                                          \
    }                                                                         \
    if (remove_back_(bf, b1, m, rc1)) {                                     \
      BCF_TEST_EVENT(backyard_delete_b1);                                     \
      return BCF_OK;                                                          \
    }                                                                         \
    return BCF_ERR_NOT_FOUND;                                                 \
  }                                                                           \
  static __attribute__((unused)) bcf_err_t name_(                            \
      bcf_filter_t *bf, uint32_t f, uint32_t m,                              \
      uint32_t r view_parameter_) {                                          \
    if (bf == NULL || f >= bf->num_front_buckets || m >= (M_))               \
      return BCF_ERR_INVALID_PARAM;                                           \
    uint8_t *front_bucket =                                                   \
        bf->front_buckets + (size_t)f * bf->front_bucket_bytes;              \
    bcf_bucket_view_t front_view = (view_);                                   \
    if (front_view.count < (FC_))                                             \
      return remove_front_(bf, f, m, r, &front_view)                         \
                 ? BCF_OK                                                     \
                 : BCF_ERR_NOT_FOUND;                                        \
    return name_##_full(bf, f, m, r, &front_view);                           \
  }

#if defined(__CBMC__) ||                                                     \
    !(defined(__x86_64__) || defined(__i386__))
#define BCF36_PARTIAL_FRONT_DELETE remove_front_bucket_bcf36_base
#else
#define BCF36_PARTIAL_FRONT_DELETE remove_front_bucket_bcf36_partial_selected
#endif

DEFINE_FIXED_DELETE_DECODED(bcf_internal_delete_bcf53_base,
                            BCF_DELETE_NO_VIEW_PARAMETER,
                            bcf_bucket_view_load(bucket_meta_const(
                                                     front_bucket,
                                                     BCF53_META_BITS),
                                                 BCF53_META_BITS),
                            find_front_match_bcf53_base,
                            remove_front_bucket_bcf53_base,
                            remove_selected_front_bcf53_base,
                            replace_promoted_front_bcf53_base,
                            remove_back_bucket_bcf53_base,
                            remove_selected_back_bcf53_base,
                            find_promotion_candidate_bcf53_selected, BCF53_M,
                            BCF53_FRONT_CAPACITY, BCF53_REM_BITS,
                            inline __attribute__((always_inline)))

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, noipa))
#else
__attribute__((noinline))
#endif
bcf_err_t bcf53_base_delete_full_continuation(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint64_t metadata_lo, uint64_t metadata_hi) {
  /* The private selected leaf calls this only after an exact population
   * count reaches the fixed capacity; valid metadata cannot exceed it.
   * A separate AVX-512 full-delete continuation with these same scalar
   * scans raised dense-window cycles about 3% in paired AMD 9600X trials.
   * Keep that transaction shared; the selected promotion leaf specializes
   * only candidate discovery, not the complete continuation. */
  const bcf_bucket_view_t view = {
      .metadata = {.lo = metadata_lo,
                   .hi = metadata_hi,
                   .bits = BCF53_META_BITS},
      .count = BCF53_FRONT_CAPACITY,
  };
  return bcf_internal_delete_bcf53_base_full(bf, f, m, r, &view);
}

/* Keep this inner transaction in its already outlined continuation, not
 * behind a second call and metadata-view argument. */
DEFINE_FIXED_DELETE_DECODED(bcf_internal_delete_bcf36_base,
                            BCF_DELETE_NO_VIEW_PARAMETER,
                            bcf_bucket_view_load(bucket_meta_const(
                                                     front_bucket,
                                                     BCF36_META_BITS),
                                                 BCF36_META_BITS),
                            find_front_match_bcf36_base,
                            BCF36_PARTIAL_FRONT_DELETE,
                            remove_selected_front_bcf36_base,
                            replace_promoted_front_bcf36_base,
                            remove_back_bucket_bcf36_base,
                            remove_selected_back_bcf36_base,
                            find_promotion_candidate_bcf36_selected, BCF36_M,
                            BCF36_FRONT_CAPACITY, BCF36_REM_BITS,
                            inline __attribute__((always_inline)))

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, noipa))
#else
__attribute__((noinline))
#endif
bcf_err_t bcf36_base_delete_full_continuation(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata) {
  /* See the corresponding BCF53 continuation contract above. */
  assert(front_count == BCF36_FRONT_CAPACITY);
  (void)front_count;
  /* Retain the count contract/ABI, but expose its fixed value to the inlined
   * transaction. Paired AMD 9600X PMU trials saved about 1% of AVX-512
   * complete-delete cycles; the outer noinline boundary still isolates the
   * full-front frame from ordinary partial deletion. */
  const bcf_bucket_view_t view = {
      .metadata = {.lo = metadata, .hi = 0u, .bits = BCF36_META_BITS},
      .count = BCF36_FRONT_CAPACITY,
  };
  return bcf_internal_delete_bcf36_base_full(bf, f, m, r, &view);
}

DEFINE_FIXED_DELETE_DECODED(bcf_internal_delete_bcf52t_base_with_view,
                            BCF_DELETE_VIEW_PARAMETER,
                            ((void)front_bucket, *precomputed_view),
                            find_front_match_bcf52t_base,
                            remove_front_bucket_bcf52t_base,
                            remove_selected_front_bcf52t_base,
                            replace_promoted_front_bcf52t_base,
                            remove_back_bucket, remove_selected_back_exact,
                            find_promotion_candidate_bcf52t_base, BCF52T_M,
                            BCF52T_FRONT_CAPACITY, BCF52T_REM_BITS,
                            inline __attribute__((always_inline)))
#undef BCF36_PARTIAL_FRONT_DELETE
#undef DEFINE_FIXED_DELETE_DECODED
#undef BCF_DELETE_VIEW_PARAMETER
#undef BCF_DELETE_NO_VIEW_PARAMETER
#if !BCF_USE_UINT128
#undef remove_back_bucket_bcf53_base
#undef remove_back_bucket_bcf36_base
#undef remove_selected_back_bcf53_base
#undef remove_selected_back_bcf36_base
#endif

static __attribute__((unused)) bcf_err_t
bcf_internal_delete_bcf52t_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets)
    return BCF_ERR_INVALID_PARAM;
  uint8_t *front_bucket =
      bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES;
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(front_bucket, BCF52T_META_BITS), BCF52T_META_BITS);
  return bcf_internal_delete_bcf52t_base_with_view(bf, f, m, r, &view);
}

bcf_err_t bcf_internal_delete_bcf52t_decoded(bcf_filter_t *bf, uint32_t f,
                                              uint32_t m, uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= bf->cfg.minibuckets)
    return BCF_ERR_INVALID_PARAM;
  bcf52t_lock_front_for_operation(bf, f);
  BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_DELETE,
                     BCF_TEST_SCHEDULE_FRONT_LOCKED, f, UINT32_MAX,
                     UINT32_MAX);
  uint8_t *bucket = bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  bcf_bucket_view_t front_view = bcf_bucket_view_load(
      bucket_meta_const(bucket, BCF52T_META_BITS), BCF52T_META_BITS);
  bool full = front_view.count >= BCF52T_FRONT_CAPACITY;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(BCF_BMI2_DISPATCH)
  /* Keep this optional leaf outside the scalar transaction. In paired AMD
   * 9600X PMU trials it saved 21% of complete-delete cycles and 7% of churn
   * cycles; dispatch inside the scalar helper instead taxed scalar/AVX2
   * deletion by 2--3%. Full and expanded fronts retain their old paths. */
  if (!full && bf->expansion_level == 0u &&
      g_bcf52t_partial_delete != NULL) {
    const bcf_err_t result =
        g_bcf52t_partial_delete(bucket, m, r, &front_view)
            ? BCF_OK : BCF_ERR_NOT_FOUND;
    BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_DELETE,
                       BCF_TEST_SCHEDULE_BEFORE_UNLOCK, f,
                       UINT32_MAX, UINT32_MAX);
    bcf52t_unlock_front_for_operation(bf, f);
    return result;
  }
#endif
  uint32_t b0 = 0, b1 = 0, c0, c1;
  if (full) {
    bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);
    bcf52t_lock_back_pair(bf, b0, b1);
    BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_DELETE,
                       BCF_TEST_SCHEDULE_BACKS_LOCKED, f,
                       b0 < b1 ? b0 : b1, b0 < b1 ? b1 : b0);
  }
  bcf_err_t err =
      bf->expansion_level == 0
          ? bcf_internal_delete_bcf52t_base_with_view(bf, f, m, r,
                                                       &front_view)
          : bcf_internal_delete_decoded(bf, f, m, r);
  BCF_SCHEDULE_POINT(BCF_TEST_SCHEDULE_DELETE,
                     BCF_TEST_SCHEDULE_BEFORE_UNLOCK, f,
                     full ? (b0 < b1 ? b0 : b1) : UINT32_MAX,
                     full ? (b0 < b1 ? b1 : b0) : UINT32_MAX);
  if (full)
    bcf52t_unlock_back_pair(bf, b0, b1);
  bcf52t_unlock_front_for_operation(bf, f);
  return err;
}

bcf_err_t bcf_internal_insert_bcf52t(bcf_filter_t *bf,
                                     uint64_t fingerprint) {
  if (bf == NULL)
    return BCF_ERR_INVALID_PARAM;
  uint32_t f, m, r;
  bcf_decode_fast(bf, fingerprint, &f, &m, &r);
  return bcf_internal_insert_bcf52t_decoded(bf, f, m, r);
}

bool bcf_internal_lookup_bcf52t(bcf_filter_t *bf,
                                uint64_t fingerprint) {
  if (bf == NULL)
    return false;
  uint32_t f, m, r;
  bcf_decode_fast(bf, fingerprint, &f, &m, &r);
  return bcf_internal_lookup_bcf52t_decoded(bf, f, m, r);
}

#ifdef DRAUGR_BCF_TESTING
bool bcf_test_bcf52t_lookup_scalar(bcf_filter_t *bf,
                                   uint64_t fingerprint) {
  if (bf == NULL)
    return false;
  uint32_t f, m, r;
  bcf_decode_fast(bf, fingerprint, &f, &m, &r);
  bcf52t_lock_front_for_operation(bf, f);
  bcf_query_result_t front =
      bf->expansion_level == 0
          ? mini_filter_query_bcf52t_front_scalar(
                bf->front_buckets + (size_t)f * BCF52T_BUCKET_BYTES, m, r,
                BCF52T_BUCKET_BYTES)
          : query_front_bucket_core(bf, f, m, r, false);
  if (front != BCF_POTENTIAL_BACKYARD) {
    bool found = front == BCF_PRESENT;
    bcf52t_unlock_front_for_operation(bf, f);
    return found;
  }
  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);
  bcf52t_lock_back_pair(bf, b0, b1);
  uint32_t rc0 = (c0 << bf->cfg.rem_bits) | r;
  uint32_t rc1 = (c1 << bf->cfg.rem_bits) | r;
  bool found = query_back_bucket(bf, b0, m, rc0) == BCF_PRESENT ||
               query_back_bucket(bf, b1, m, rc1) == BCF_PRESENT;
  bcf52t_unlock_back_pair(bf, b0, b1);
  bcf52t_unlock_front_for_operation(bf, f);
  return found;
}
#endif

bcf_err_t bcf_internal_delete_bcf52t(bcf_filter_t *bf,
                                     uint64_t fingerprint) {
  if (bf == NULL)
    return BCF_ERR_INVALID_PARAM;
  uint32_t f, m, r;
  bcf_decode_fast(bf, fingerprint, &f, &m, &r);
  return bcf_internal_delete_bcf52t_decoded(bf, f, m, r);
}

/* ============================================================================
 * Public single-key delete: decodes fingerprint once, delegates to helper.
 * ===========================================================================
 */
bcf_err_t bcf_internal_delete_unlocked(bcf_filter_t *bf, uint64_t fingerprint) {
  if (bf == NULL)
    return BCF_ERR_INVALID_PARAM;

  /* Decode fingerprint components */
  uint32_t f, m, r;
  bcf_decode_fast(bf, fingerprint, &f, &m, &r);
  return bcf_internal_delete_decoded(bf, f, m, r);
}

bcf_err_t bcf_internal_insert_decoded(bcf_filter_t *bf, uint32_t f,
                                      uint32_t m, uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= bf->cfg.minibuckets)
    return BCF_ERR_INVALID_PARAM;

  uint32_t b0 = 0u, b1 = 0u, c0 = 0u, c1 = 0u;
  uint8_t *front_bucket =
      bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  uint32_t front_count =
      bucket_count(front_bucket, bf->front_meta_bits, bf->cfg.minibuckets);
#ifdef DRAUGR_BCF_TESTING
  bool direct_overflow = false;
#endif
  uint32_t count0 = 0, count1 = 0;
  bool backyard_preflight = false;

  /* Establish backyard capacity before touching a full front bucket. */
  if (front_count >= bf->cfg.front_capacity) {
    bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0,
                                   &c1);
#ifdef DRAUGR_BCF_TESTING
    uint32_t max_m = 0, max_r = 0;
    bool has_max = front_max_pair_with_offset(
        front_bucket, bf->front_meta_bits, bf->cfg.minibuckets,
        bf->front_element_bits, bf->front_data_bit_offset,
        bf->front_bucket_bytes, &max_m, &max_r);
    direct_overflow = has_max && (m > max_m || (m == max_m && r > max_r));
#endif
    count0 = bucket_count(
        bf->back_buckets + (size_t)b0 * bf->back_bucket_bytes,
        bf->back_meta_bits, bf->cfg.minibuckets);
    count1 = bucket_count(
        bf->back_buckets + (size_t)b1 * bf->back_bucket_bytes,
        bf->back_meta_bits, bf->cfg.minibuckets);
    if (count0 >= bf->cfg.back_capacity && count1 >= bf->cfg.back_capacity) {
      BCF_TEST_EVENT(both_choices_full);
      return BCF_ERR_FULL;
    }
    backyard_preflight = true;
  }

  mini_insert_result_t result = insert_front_bucket(bf, f, m, r, front_count);
  if (result.evict_m < 0) {
    BCF_TEST_EVENT(front_insert);
    return BCF_OK;
  }

  /* Front insertion can evict only after the full-front preflight above.
   * Keep this contract explicit: an unexpected kernel result must not turn
   * unprepared backyard state into a write. */
  if (!backyard_preflight) {
    assert(0 && "front eviction without backyard preflight");
    return BCF_ERR_INTEGRITY;
  }

  uint32_t overflow_m = (uint32_t)result.evict_m;
  uint32_t overflow_r = result.evict_r;
#ifdef DRAUGR_BCF_TESTING
  if (direct_overflow)
    BCF_TEST_EVENT(direct_overflow);
  else
    BCF_TEST_EVENT(eviction);
#endif
  uint32_t rc0 = (c0 << bf->cfg.rem_bits) | overflow_r;
  uint32_t rc1 = (c1 << bf->cfg.rem_bits) | overflow_r;
  if ((count0 >= bf->cfg.back_capacity) !=
      (count1 >= bf->cfg.back_capacity))
    BCF_TEST_EVENT(one_choice_full);

  mini_insert_result_t back_result;
  if (count0 < count1) {
    back_result = insert_back_bucket(bf, b0, overflow_m, rc0);
    if (back_result.evict_m < 0)
      BCF_TEST_EVENT(choose_b0);
  } else {
    back_result = insert_back_bucket(bf, b1, overflow_m, rc1);
    if (back_result.evict_m < 0)
      BCF_TEST_EVENT(choose_b1);
  }
  if (back_result.evict_m < 0)
    return BCF_OK;

  assert(0 && "BCF backyard insertion failed after successful preflight");
  abort();
}

/* Generate the fixed-profile level-zero insertion orchestration without a
 * runtime layout test.  The bucket primitives remain shared, but the front
 * representation is selected at the public variant call site. */
#ifdef DRAUGR_BCF_TESTING
static bool bcf_test_is_direct_overflow(const bcf_filter_t *bf,
                                        const uint8_t *front_bucket,
                                        uint32_t minibuckets, uint32_t m,
                                        uint32_t r) {
  uint32_t max_m = 0, max_r = 0;
  bool has_max = front_max_pair_with_offset(
      front_bucket, bf->front_meta_bits, minibuckets, bf->front_element_bits,
      0, bf->front_bucket_bytes, &max_m, &max_r);
  return has_max && (m > max_m || (m == max_m && r > max_r));
}
#define BCF_DIRECT_OVERFLOW_FOR_EVENTS(bf_, bucket_, M_, m_, r_)              \
  bcf_test_is_direct_overflow((bf_), (bucket_), (M_), (m_), (r_))
#else
#define BCF_DIRECT_OVERFLOW_FOR_EVENTS(bf_, bucket_, M_, m_, r_) false
#endif

#define BCF_NO_VIEW_PARAMETER
#define BCF_VIEW_PARAMETER , const bcf_bucket_view_t *precomputed_view
#define DEFINE_FIXED_INSERT_DECODED_SPLIT(                                    \
    name_, view_parameter_, view_, front_insert_, front_partial_,             \
    back_insert_, back_count_, M_, FC_, META_, full_attr_)                    \
  static full_attr_ bcf_err_t name_##_full(                                   \
      bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,                  \
      uint8_t *front_bucket, uint32_t front_count,                           \
      const bcf_bucket_view_t *front_view) {                                 \
    assert(front_count >= (FC_));                                             \
    (void)front_bucket;                                                       \
    uint32_t b0, b1, c0, c1;                                                \
    bcf_fixed_c8_front_to_back(f, bf->scale, &b0, &b1, &c0, &c1);          \
    const bool direct_overflow = BCF_DIRECT_OVERFLOW_FOR_EVENTS(             \
        bf, front_bucket, (M_), m, r);                                       \
    const uint32_t count0 = back_count_(                                     \
        bf->back_buckets + (size_t)b0 * bf->back_bucket_bytes);             \
    const uint32_t count1 = back_count_(                                     \
        bf->back_buckets + (size_t)b1 * bf->back_bucket_bytes);             \
    if (count0 >= bf->cfg.back_capacity &&                                  \
        count1 >= bf->cfg.back_capacity) {                                  \
      BCF_TEST_EVENT(both_choices_full);                                     \
      return BCF_ERR_FULL;                                                   \
    }                                                                        \
    const mini_insert_result_t result =                                      \
        front_insert_(bf, f, m, r, front_count, front_view);                 \
    assert(result.evict_m >= 0);                                             \
    uint32_t overflow_m = (uint32_t)result.evict_m;                          \
    uint32_t overflow_r = result.evict_r;                                    \
    if (direct_overflow)                                                      \
      BCF_TEST_EVENT(direct_overflow);                                        \
    else                                                                      \
      BCF_TEST_EVENT(eviction);                                               \
    uint32_t rc0 = (c0 << bf->cfg.rem_bits) | overflow_r;                    \
    uint32_t rc1 = (c1 << bf->cfg.rem_bits) | overflow_r;                    \
    if ((count0 >= bf->cfg.back_capacity) !=                                 \
        (count1 >= bf->cfg.back_capacity))                                   \
      BCF_TEST_EVENT(one_choice_full);                                        \
    mini_insert_result_t back_result;                                         \
    if (count0 < count1) {                                                    \
      back_result = back_insert_(bf, b0, overflow_m, rc0);                   \
      if (back_result.evict_m < 0)                                            \
        BCF_TEST_EVENT(choose_b0);                                            \
    } else {                                                                  \
      back_result = back_insert_(bf, b1, overflow_m, rc1);                   \
      if (back_result.evict_m < 0)                                            \
        BCF_TEST_EVENT(choose_b1);                                            \
    }                                                                         \
    if (back_result.evict_m < 0)                                              \
      return BCF_OK;                                                          \
    assert(0 && "BCF fixed backyard insertion violated capacity preflight");\
    abort();                                                                  \
  }                                                                           \
  static __attribute__((unused)) bcf_err_t name_(                            \
      bcf_filter_t *bf, uint32_t f, uint32_t m,                              \
      uint32_t r view_parameter_) {                                          \
    if (bf == NULL || f >= bf->num_front_buckets || m >= (M_))              \
      return BCF_ERR_INVALID_PARAM;                                          \
    uint8_t *front_bucket =                                                  \
        bf->front_buckets + (size_t)f * bf->front_bucket_bytes;             \
    const bcf_bucket_view_t front_view = (view_);                            \
    const uint32_t front_count = front_view.count;                           \
    if (front_count >= (FC_))                                                \
      return name_##_full(bf, f, m, r, front_bucket, front_count,           \
                          &front_view);                                      \
    const mini_insert_result_t result =                                     \
        front_partial_(bf, f, m, r, front_count, &front_view);              \
    assert(result.evict_m < 0);                                              \
    (void)result;                                                            \
    BCF_TEST_EVENT(front_insert);                                            \
    return BCF_OK;                                                           \
  }

/* BCF53's common non-full insert used to carry the complete two-backyard
 * transaction in its instruction footprint. A one-time paired PMU experiment
 * at the certified high-load state found that outlining only the full-front
 * transaction reduced complete-insert cycles by 1.3--1.8%, instructions by
 * 7.5%, and branches by 3.9%. BCF36 needs the same boundary together with
 * split generation decoding: that composition reduced complete-fill cycles
 * by about 5% and instructions by 6.6%. BCF52T retains the unsplit form. */
/* Selecting the winning backyard before front mutation reduced the BCF53
 * stack frame but added branches; BCF36 also gained branch misses. Paired
 * complete-fill PMU runs were neutral-to-slower, so keep selection below the
 * front commit while retaining both snapshots for capacity preflight. */
#if defined(__CBMC__) ||                                                     \
    !(defined(__x86_64__) || defined(__i386__))
#define BCF53_PARTIAL_FRONT_INSERT insert_front_bucket_bcf53_base
#define BCF36_PARTIAL_FRONT_INSERT insert_front_bucket_bcf36_base
#else
#define BCF53_PARTIAL_FRONT_INSERT insert_front_bucket_bcf53_partial_selected
#define BCF36_PARTIAL_FRONT_INSERT insert_front_bucket_bcf36_partial_selected
#endif

/* Inlining this inner transaction removed a wrapper call but did not improve
 * paired fill/dense-insert/churn cycles on AMD 9600X. Keep it outlined. */
static __attribute__((noinline)) bcf_err_t
bcf_internal_insert_bcf53_base_full(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint8_t *front_bucket, uint32_t front_count,
    const bcf_bucket_view_t *front_view) {
  assert(front_count >= BCF53_FRONT_CAPACITY);
  uint32_t b0, b1, c0, c1;
  bcf_fixed_c8_front_to_back(f, bf->scale, &b0, &b1, &c0, &c1);
  const bool direct_overflow = BCF_DIRECT_OVERFLOW_FOR_EVENTS(
      bf, front_bucket, BCF53_M, m, r);
  (void)front_bucket;
  const uint8_t *back0 =
      bf->back_buckets + (size_t)b0 * bf->back_bucket_bytes;
  const bcf53_back_snapshot_t snapshot0 =
      bucket_snapshot_bcf53_back(back0);
  const bcf53_back_snapshot_t snapshot1 =
      b0 == b1 ? snapshot0
               : bucket_snapshot_bcf53_back(
                     bf->back_buckets +
                     (size_t)b1 * bf->back_bucket_bytes);
  if (snapshot0.count >= bf->cfg.back_capacity &&
      snapshot1.count >= bf->cfg.back_capacity) {
    BCF_TEST_EVENT(both_choices_full);
    return BCF_ERR_FULL;
  }

  const mini_insert_result_t result = insert_front_bucket_bcf53_base(
      bf, f, m, r, front_count, front_view);
  assert(result.evict_m >= 0);
  const uint32_t overflow_m = (uint32_t)result.evict_m;
  const uint32_t overflow_r = result.evict_r;
  if (direct_overflow)
    BCF_TEST_EVENT(direct_overflow);
  else
    BCF_TEST_EVENT(eviction);
  const uint32_t rc0 = (c0 << bf->cfg.rem_bits) | overflow_r;
  const uint32_t rc1 = (c1 << bf->cfg.rem_bits) | overflow_r;
  if ((snapshot0.count >= bf->cfg.back_capacity) !=
      (snapshot1.count >= bf->cfg.back_capacity))
    BCF_TEST_EVENT(one_choice_full);

  mini_insert_result_t back_result;
  if (snapshot0.count < snapshot1.count) {
    back_result = insert_back_bucket_bcf53_base_snapshot(
        bf, b0, overflow_m, rc0, &snapshot0);
    if (back_result.evict_m < 0)
      BCF_TEST_EVENT(choose_b0);
  } else {
    back_result = insert_back_bucket_bcf53_base_snapshot(
        bf, b1, overflow_m, rc1, &snapshot1);
    if (back_result.evict_m < 0)
      BCF_TEST_EVENT(choose_b1);
  }
  if (back_result.evict_m < 0)
    return BCF_OK;
  assert(0 && "BCF fixed backyard insertion violated capacity preflight");
  abort();
}

static __attribute__((unused)) bcf_err_t
bcf_internal_insert_bcf53_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                               uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= BCF53_M)
    return BCF_ERR_INVALID_PARAM;
  uint8_t *front_bucket =
      bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  const bcf_bucket_view_t front_view = bcf_bucket_view_load(
      bucket_meta_const(front_bucket, BCF53_META_BITS), BCF53_META_BITS);
  const uint32_t front_count = front_view.count;
  if (front_count >= BCF53_FRONT_CAPACITY)
    return bcf_internal_insert_bcf53_base_full(
        bf, f, m, r, front_bucket, front_count, &front_view);
  const mini_insert_result_t result = BCF53_PARTIAL_FRONT_INSERT(
      bf, f, m, r, front_count, &front_view);
  assert(result.evict_m < 0);
  (void)result;
  BCF_TEST_EVENT(front_insert);
  return BCF_OK;
}

/* Keep the outer full-front boundary, but eliminate its redundant inner call.
 * Together with the selected caller's exact count below, paired AMD 9600X
 * trials saved 1.6--1.9% fill and 2.9--3.5% dense-insertion cycles. Both
 * backyard snapshots/preflight still precede any front mutation. */
static inline __attribute__((always_inline)) bcf_err_t
bcf_internal_insert_bcf36_base_full(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint8_t *front_bucket, uint32_t front_count,
    const bcf_bucket_view_t *front_view) {
  assert(front_count >= BCF36_FRONT_CAPACITY);
  uint32_t b0, b1, c0, c1;
  bcf_fixed_c8_front_to_back(f, bf->scale, &b0, &b1, &c0, &c1);
  const bool direct_overflow = BCF_DIRECT_OVERFLOW_FOR_EVENTS(
      bf, front_bucket, BCF36_M, m, r);
  (void)front_bucket;
  const uint8_t *back0 =
      bf->back_buckets + (size_t)b0 * bf->back_bucket_bytes;
  const bcf36_back_snapshot_t snapshot0 =
      bucket_snapshot_bcf36_back(back0);
  const bcf36_back_snapshot_t snapshot1 =
      b0 == b1 ? snapshot0
               : bucket_snapshot_bcf36_back(
                     bf->back_buckets +
                     (size_t)b1 * bf->back_bucket_bytes);
  if (snapshot0.count >= bf->cfg.back_capacity &&
      snapshot1.count >= bf->cfg.back_capacity) {
    BCF_TEST_EVENT(both_choices_full);
    return BCF_ERR_FULL;
  }

  const mini_insert_result_t result = insert_front_bucket_bcf36_base(
      bf, f, m, r, front_count, front_view);
  assert(result.evict_m >= 0);
  const uint32_t overflow_m = (uint32_t)result.evict_m;
  const uint32_t overflow_r = result.evict_r;
  if (direct_overflow)
    BCF_TEST_EVENT(direct_overflow);
  else
    BCF_TEST_EVENT(eviction);
  const uint32_t rc0 = (c0 << bf->cfg.rem_bits) | overflow_r;
  const uint32_t rc1 = (c1 << bf->cfg.rem_bits) | overflow_r;
  if ((snapshot0.count >= bf->cfg.back_capacity) !=
      (snapshot1.count >= bf->cfg.back_capacity))
    BCF_TEST_EVENT(one_choice_full);

  mini_insert_result_t back_result;
  if (snapshot0.count < snapshot1.count) {
    back_result = insert_back_bucket_bcf36_base_snapshot(
        bf, b0, overflow_m, rc0, &snapshot0);
    if (back_result.evict_m < 0)
      BCF_TEST_EVENT(choose_b0);
  } else {
    back_result = insert_back_bucket_bcf36_base_snapshot(
        bf, b1, overflow_m, rc1, &snapshot1);
    if (back_result.evict_m < 0)
      BCF_TEST_EVENT(choose_b1);
  }
  if (back_result.evict_m < 0)
    return BCF_OK;
  assert(0 && "BCF fixed backyard insertion violated capacity preflight");
  abort();
}

static __attribute__((unused)) bcf_err_t
bcf_internal_insert_bcf36_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                               uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets || m >= BCF36_M)
    return BCF_ERR_INVALID_PARAM;
  uint8_t *front_bucket =
      bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  const bcf_bucket_view_t front_view = bcf_bucket_view_load(
      bucket_meta_const(front_bucket, BCF36_META_BITS), BCF36_META_BITS);
  const uint32_t front_count = front_view.count;
  if (front_count >= BCF36_FRONT_CAPACITY)
    return bcf_internal_insert_bcf36_base_full(
        bf, f, m, r, front_bucket, front_count, &front_view);
  const mini_insert_result_t result = BCF36_PARTIAL_FRONT_INSERT(
      bf, f, m, r, front_count, &front_view);
  assert(result.evict_m < 0);
  (void)result;
  BCF_TEST_EVENT(front_insert);
  return BCF_OK;
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, noipa))
#else
__attribute__((noinline))
#endif
bcf_err_t bcf53_base_insert_full_continuation(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint64_t metadata_lo, uint64_t metadata_hi) {
  bcf_bucket_view_t view = {
      .metadata = {.lo = metadata_lo,
                   .hi = metadata_hi,
                   .bits = BCF53_META_BITS},
      .count = BCF53_FRONT_CAPACITY,
  };
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  return bcf_internal_insert_bcf53_base_full(bf, f, m, r, bucket,
                                              BCF53_FRONT_CAPACITY, &view);
}

/* Selected leaves counted all 64 metadata bits before taking the full branch.
 * Legal occupancy is at most 28, so that branch establishes exactly 28.
 * Preserve the argument/assertion while exposing the constant to the inner
 * transaction; arbitrary/corrupt bucket images are not this leaf's contract. */
static inline uint32_t bcf36_base_full_count(uint32_t front_count) {
  assert(front_count == BCF36_FRONT_CAPACITY);
  (void)front_count;
#ifdef BCF_CBMC_FIXED_FULL_MUTATE_COUNT
  return BCF36_FRONT_CAPACITY - 1u;
#else
  return BCF36_FRONT_CAPACITY;
#endif
}

#ifdef DRAUGR_BCF_TESTING
uint32_t bcf_test_fixed36_full_count(uint32_t front_count) {
  return bcf36_base_full_count(front_count);
}
#endif

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, noipa))
#else
__attribute__((noinline))
#endif
bcf_err_t bcf36_base_insert_full_continuation(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata) {
  const uint32_t full_count = bcf36_base_full_count(front_count);
  bcf_bucket_view_t view = {
      .metadata = {.lo = metadata, .hi = 0u, .bits = BCF36_META_BITS},
      .count = full_count,
  };
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  return bcf_internal_insert_bcf36_base_full(bf, f, m, r, bucket,
                                              full_count, &view);
}

#undef BCF53_PARTIAL_FRONT_INSERT
#undef BCF36_PARTIAL_FRONT_INSERT
#undef DEFINE_FIXED_INSERT_DECODED_SPLIT

#define DEFINE_FIXED_INSERT_DECODED(name_, view_parameter_, view_,           \
                                    front_insert_, back_insert_, back_count_, \
                                    M_, FC_, META_)                           \
  static bcf_err_t name_(bcf_filter_t *bf, uint32_t f, uint32_t m,          \
                         uint32_t r view_parameter_) {                       \
    if (bf == NULL || f >= bf->num_front_buckets || m >= (M_))             \
      return BCF_ERR_INVALID_PARAM;                                         \
    uint32_t b0 = 0u, b1 = 0u, c0 = 0u, c1 = 0u;                          \
    uint8_t *front_bucket =                                                 \
        bf->front_buckets + (size_t)f * bf->front_bucket_bytes;            \
    bcf_bucket_view_t front_view = (view_);                                 \
    uint32_t front_count = front_view.count;                                \
    bool direct_overflow = false;                                           \
    uint32_t count0 = 0, count1 = 0;                                       \
    if (front_count >= (FC_)) {                                             \
      bcf_fixed_c8_front_to_back(f, bf->scale, &b0, &b1, &c0, &c1);       \
      direct_overflow = BCF_DIRECT_OVERFLOW_FOR_EVENTS(                     \
          bf, front_bucket, (M_), m, r);                                    \
      count0 = back_count_(                                                 \
          bf->back_buckets + (size_t)b0 * bf->back_bucket_bytes);          \
      count1 = back_count_(                                                 \
          bf->back_buckets + (size_t)b1 * bf->back_bucket_bytes);          \
      if (count0 >= bf->cfg.back_capacity &&                               \
          count1 >= bf->cfg.back_capacity) {                               \
        BCF_TEST_EVENT(both_choices_full);                                  \
        return BCF_ERR_FULL;                                                \
      }                                                                     \
    }                                                                       \
    mini_insert_result_t result =                                           \
        front_insert_(bf, f, m, r, front_count, &front_view);              \
    if (result.evict_m < 0) {                                               \
      BCF_TEST_EVENT(front_insert);                                         \
      return BCF_OK;                                                        \
    }                                                                       \
    uint32_t overflow_m = (uint32_t)result.evict_m;                        \
    uint32_t overflow_r = result.evict_r;                                  \
    if (direct_overflow)                                                    \
      BCF_TEST_EVENT(direct_overflow);                                      \
    else                                                                    \
      BCF_TEST_EVENT(eviction);                                             \
    uint32_t rc0 = (c0 << bf->cfg.rem_bits) | overflow_r;                  \
    uint32_t rc1 = (c1 << bf->cfg.rem_bits) | overflow_r;                  \
    if ((count0 >= bf->cfg.back_capacity) !=                               \
        (count1 >= bf->cfg.back_capacity))                                 \
      BCF_TEST_EVENT(one_choice_full);                                      \
    mini_insert_result_t back_result;                                       \
    if (count0 < count1) {                                                  \
      back_result = back_insert_(bf, b0, overflow_m, rc0);                 \
      if (back_result.evict_m < 0)                                          \
        BCF_TEST_EVENT(choose_b0);                                          \
    } else {                                                                \
      back_result = back_insert_(bf, b1, overflow_m, rc1);                 \
      if (back_result.evict_m < 0)                                          \
        BCF_TEST_EVENT(choose_b1);                                          \
    }                                                                       \
    if (back_result.evict_m < 0)                                            \
      return BCF_OK;                                                        \
    assert(0 && "BCF fixed backyard insertion violated capacity preflight");\
    abort();                                                                \
  }

/* T already inlines its inner full-front transaction. Exposing a literal 51
 * instead of carrying the view's count saved 0.5--0.9% of insert instructions,
 * but paired AMD 9600X PMU runs and fresh-seed fill rechecks found no repeatable
 * fill/dense-insert/churn cycle gain. Keep the original view/count data flow. */
DEFINE_FIXED_INSERT_DECODED(bcf_internal_insert_bcf52t_base_with_view,
                            BCF_VIEW_PARAMETER,
                            ((void)front_bucket, *precomputed_view),
                            insert_front_bucket_bcf52t_base,
                            insert_back_bucket_bcf52t_base,
                            bucket_count_bcf52t_back, BCF52T_M,
                            BCF52T_FRONT_CAPACITY, BCF52T_META_BITS)
#undef DEFINE_FIXED_INSERT_DECODED
#undef BCF_VIEW_PARAMETER
#undef BCF_NO_VIEW_PARAMETER
#undef BCF_DIRECT_OVERFLOW_FOR_EVENTS
#if !BCF_USE_UINT128
#undef insert_back_bucket_bcf52t_base
#undef insert_back_bucket_bcf53_base
#undef insert_back_bucket_bcf36_base
#endif

static __attribute__((unused)) bcf_err_t
bcf_internal_insert_bcf52t_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                uint32_t r) {
  if (bf == NULL || f >= bf->num_front_buckets)
    return BCF_ERR_INVALID_PARAM;
  const uint8_t *front_bucket =
      bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  bcf_bucket_view_t view = bcf_bucket_view_load(
      bucket_meta_const(front_bucket, BCF52T_META_BITS), BCF52T_META_BITS);
  return bcf_internal_insert_bcf52t_base_with_view(bf, f, m, r, &view);
}

#ifdef DRAUGR_BCF_TESTING
bcf_err_t bcf_test_insert_bcf53_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                     uint32_t r) {
  return bcf_internal_insert_bcf53_base(bf, f, m, r);
}
bcf_err_t bcf_test_insert_bcf36_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                     uint32_t r) {
  return bcf_internal_insert_bcf36_base(bf, f, m, r);
}
bcf_err_t bcf_test_insert_bcf52t_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                      uint32_t r) {
  return bcf_internal_insert_bcf52t_base(bf, f, m, r);
}
bcf_err_t bcf_test_delete_bcf53_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                     uint32_t r) {
  return bcf_internal_delete_bcf53_base(bf, f, m, r);
}
bcf_err_t bcf_test_delete_bcf36_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                     uint32_t r) {
  return bcf_internal_delete_bcf36_base(bf, f, m, r);
}
bcf_err_t bcf_test_delete_bcf52t_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                      uint32_t r) {
  return bcf_internal_delete_bcf52t_base(bf, f, m, r);
}
#endif

bcf_err_t bcf_internal_insert_unlocked(bcf_filter_t *bf,
                                       uint64_t fingerprint) {
  if (bf == NULL)
    return BCF_ERR_INVALID_PARAM;
  uint32_t f, m, r;
  bcf_decode_fast(bf, fingerprint, &f, &m, &r);
  return bcf_internal_insert_decoded(bf, f, m, r);
}

/* ============================================================================
 * Validation helpers
 * ===========================================================================
 */

/* Validate unary-encoded metadata is well-formed.
 * Returns true if metadata has exactly M zeros at valid positions,
 * with ones forming M mini-buckets (s_0, s_1, ..., s_{M-1}). */
static inline bool validate_unary_metadata(const uint8_t *meta,
                                           uint32_t meta_bits, uint32_t M) {
  /* Validate parameters — return false rather than assert. */
  if (M == 0 || M > meta_bits || meta_bits > 256) {
    return false;
  }

  /* The first M zeros are separators.  Every logical bit after the Mth
   * separator is unused capacity and must remain zero.  Accepting ones in
   * that tail lets corrupt metadata hide elements from bucket_count(). */
  uint32_t num_zeros = 0;
  uint32_t num_ones = 0;
  bool saw_last_separator = false;

  for (uint32_t i = 0; i < meta_bits; i++) {
    uint64_t bit = bits_get(meta, i, 1, meta_bits);
    if (saw_last_separator) {
      if (bit != 0)
        return false;
    } else if (bit == 0) {
      if (++num_zeros == M)
        saw_last_separator = true;
    } else {
      num_ones++;
      if (num_ones > meta_bits - M)
        return false;
    }
  }

  return saw_last_separator;
}

/* Validate all derived geometry before any bucket walk.  In addition to
 * catching accidental field drift, this makes deep validation safe when a
 * test deliberately corrupts a public struct field. */
static bool bcf_filter_geometry_valid(const bcf_filter_t *bf) {
  if (bf == NULL || !bcf_config_storage_valid(&bf->cfg))
    return false;
  if (bf->base_num_front_buckets == 0u || bf->base_rem_bits == 0u ||
      bf->base_rem_bits >= 32u)
    return false;
  bcf_config_t base_config = bf->cfg;
  base_config.rem_bits = bf->base_rem_bits;
  uint8_t reciprocal_shift;
  const uint64_t reciprocal = bcf_fixed_front_reciprocal_plan(
      &base_config, bf->base_num_front_buckets, &reciprocal_shift);
  if (bf->num_front_buckets == 0 || bf->num_front_buckets > UINT32_MAX ||
      bf->num_back_buckets == 0 || bf->num_back_buckets > UINT32_MAX ||
      bf->base_front_reciprocal != reciprocal ||
#if defined(__x86_64__)
      bf->base_front_reciprocal_shift != reciprocal_shift ||
#endif
      bf->expansion_level >= bf->base_rem_bits)
    return false;
  if ((uint32_t)bf->cfg.rem_bits + bf->expansion_level != bf->base_rem_bits)
    return false;
  if (bf->expansion_level >= 32 ||
      bf->base_num_front_buckets > (UINT32_MAX >> bf->expansion_level) ||
      bf->num_front_buckets !=
          ((uint64_t)bf->base_num_front_buckets << bf->expansion_level))
    return false;
  uint32_t nf = (uint32_t)bf->num_front_buckets;
  bcf_crumb_geometry_t crumb_geometry;
  if (!bcf_crumb_geometry_for_front_count(bf->cfg.front_back_ratio, nf,
                                           &crumb_geometry) ||
      crumb_geometry.nominal_back_buckets > UINT32_MAX ||
      crumb_geometry.allocated_back_buckets > UINT32_MAX ||
      crumb_geometry.back_scale > UINT32_MAX ||
      bf->nb != crumb_geometry.nominal_back_buckets ||
      bf->num_back_buckets != crumb_geometry.allocated_back_buckets ||
      bf->cfg.num_front_buckets != nf ||
      bf->cfg.num_back_buckets != bf->num_back_buckets)
    return false;
  if (bf->front_meta_bits != bcf_config_front_meta_bits(&bf->cfg) ||
      bf->back_meta_bits != bf->cfg.minibuckets + bf->cfg.back_capacity ||
      bf->front_element_bits != bf->cfg.rem_bits ||
      bf->back_element_bits != bcf_config_back_element_bits(&bf->cfg) ||
      bf->front_data_bit_offset != 0 || bf->back_data_bit_offset != 0 ||
      bf->front_bucket_bytes < bf->cfg.bucket_bytes ||
      bf->back_bucket_bytes < bf->cfg.bucket_bytes)
    return false;
  if (bf->scale != crumb_geometry.back_scale)
    return false;
  if (((uintptr_t)bf->front_buckets & 63u) != 0 ||
      ((uintptr_t)bf->back_buckets & 63u) != 0)
    return false;
  size_t front_region = (size_t)nf * bf->front_bucket_bytes;
  size_t back_region = (size_t)bf->num_back_buckets * bf->back_bucket_bytes;
  size_t expected_front = (front_region + 63u) & ~(size_t)63u;
  size_t expected_back = (back_region + 63u) & ~(size_t)63u;
  if (bf->front_allocation_bytes != expected_front ||
      bf->back_allocation_bytes != expected_back ||
      (bf->front_allocation_bytes & 63u) != 0 ||
      (bf->back_allocation_bytes & 63u) != 0)
    return false;
  return true;
}

/* Validate Draugr's fixed front-prefix refinement after the caller has
 * established geometry, capacity, and unary-metadata validity.
 *
 * Every CRUMB-owned backyard record must belong to a full front bucket and
 * compare no earlier than that front's decoded lexicographic (mini-bucket,
 * remainder) maximum.  This is equivalent to retaining the lexicographically
 * smallest front_capacity copies in the front; equal pairs are
 * interchangeable duplicate copies.  The frontier is derived from the unary
 * metadata and remainders--there is no separately cached boundary field. */
static bool bcf_filter_validate_front_prefix(const bcf_filter_t *bf) {
  for (uint32_t b = 0; b < bf->num_back_buckets; b++) {
    const uint8_t *back =
        bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
    uint32_t count =
        bucket_count(back, bf->back_meta_bits, bf->cfg.minibuckets);
    uint32_t M = bf->cfg.minibuckets;

    for (uint32_t k = 0; k < M; k++) {
      uint32_t m_start =
          back_mini_bucket_start(back, bf->back_meta_bits, k, M);
      uint32_t m_cnt =
          back_mini_bucket_count(back, bf->back_meta_bits, k, M, count);

      for (uint32_t i = m_start; i < m_start + m_cnt && i < count; i++) {
        uint32_t elem = back_read_for_filter(bf, back, i);
        uint32_t crumb = elem >> bf->cfg.rem_bits;
        uint32_t r = elem & ((1u << bf->cfg.rem_bits) - 1);
        uint32_t digit = crumb >> 1;

        if (digit >= bf->cfg.front_back_ratio)
          return false;

        uint32_t f_reconstructed;
        if (!bcf_backyard_to_front_bucket_impl(bf, b, crumb,
                                               &f_reconstructed))
          return false;

        const uint8_t *front =
            bf->front_buckets +
            (size_t)f_reconstructed * bf->front_bucket_bytes;
        uint32_t front_count =
            bucket_count(front, bf->front_meta_bits, bf->cfg.minibuckets);
        if (front_count != bf->cfg.front_capacity)
          return false;

        uint32_t front_max_m, front_max_r;
        if (!front_max_pair_with_offset(
                front, bf->front_meta_bits, bf->cfg.minibuckets,
                bf->front_element_bits, bf->front_data_bit_offset,
                bf->front_bucket_bytes, &front_max_m, &front_max_r))
          return false;

        if (k < front_max_m || (k == front_max_m && r < front_max_r))
          return false;
      }
    }
  }
  return true;
}

static bool bcf_filter_validate_internal(const bcf_filter_t *bf) {
  if (bf == NULL) {
    return false;
  }

  /* --- Check 0: Pointer and derived-geometry sanity --- */
  if (bf->front_buckets == NULL || bf->back_buckets == NULL) {
    return false;
  }
  if (!bcf_filter_geometry_valid(bf)) {
    return false;
  }

  /* --- Check 1: Bucket counts <= capacity --- */
  for (uint32_t f = 0; f < bf->num_front_buckets; f++) {
    const uint8_t *bucket =
        bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
    uint32_t cnt =
        bucket_count(bucket, bf->front_meta_bits, bf->cfg.minibuckets);
    if (cnt > bf->cfg.front_capacity) {
      return false;
    }
  }
  for (uint32_t b = 0; b < bf->num_back_buckets; b++) {
    const uint8_t *bucket =
        bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
    uint32_t cnt =
        bucket_count(bucket, bf->back_meta_bits, bf->cfg.minibuckets);
    if (cnt > bf->cfg.back_capacity) {
      return false;
    }
  }

  /* --- Check 2: Metadata validity --- */
  for (uint32_t f = 0; f < bf->num_front_buckets; f++) {
      const uint8_t *bucket =
          bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
      const uint8_t *meta = bucket_meta_const(bucket, bf->front_meta_bits);
      if (bf->cfg.minibuckets == BCF52T_M &&
          ((bucket[bf->front_meta_bits >> 3u] >>
            (bf->front_meta_bits & 7u)) &
           1u) != 0u)
        return false;
      if (!validate_unary_metadata(meta, bf->front_meta_bits,
                                   bf->cfg.minibuckets)) {
        return false;
      }
  }
  for (uint32_t b = 0; b < bf->num_back_buckets; b++) {
      const uint8_t *bucket =
          bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
      const uint8_t *meta = bucket_meta_const(bucket, bf->back_meta_bits);
      if (bf->cfg.minibuckets == BCF52T_M &&
          ((bucket[bf->back_meta_bits >> 3u] >>
            (bf->back_meta_bits & 7u)) &
           1u) != 0u)
        return false;
      if (!validate_unary_metadata(meta, bf->back_meta_bits,
                                   bf->cfg.minibuckets)) {
        return false;
      }
  }

  return bcf_filter_validate_front_prefix(bf);
}

/* Public validation is deliberately exhaustive. Validation is an explicit,
 * quiescent diagnostic operation, so a shallow geometry-only answer would
 * fail to establish the prefix and CRUMB invariants that make deletion safe. */
bool bcf_filter_validate(const bcf_filter_t *bf) {
  return bcf_filter_validate_internal(bf);
}

/* Wrapper: expose generic mini_filter_query with full parameter list. */
#ifdef DRAUGR_BCF_TESTING
bcf_query_result_t
mini_filter_query_public(const uint8_t *bucket, uint32_t meta_bits, uint32_t M,
                         uint32_t capacity, uint32_t element_bits,
                         uint32_t rem_bits, uint32_t m, uint32_t remainder,
                         uint32_t bucket_bytes) {
  return mini_filter_query(bucket, meta_bits, M, capacity, element_bits,
                           rem_bits, m, remainder, bucket_bytes, 0);
}
#endif

#undef BCF_TEST_VISIBLE

#ifdef DRAUGR_BCF_TESTING
void bcf_test_operation_events_reset(void) {
  memset(&g_bcf_operation_events, 0, sizeof(g_bcf_operation_events));
}

bcf_test_operation_events_t bcf_test_operation_events_get(void) {
  return g_bcf_operation_events;
}

void bcf_test_query_kernel_counts_reset(void) {
  memset(&g_bcf_query_kernel_counts, 0, sizeof(g_bcf_query_kernel_counts));
}

bcf_test_query_kernel_counts_t bcf_test_query_kernel_counts_get(void) {
  return g_bcf_query_kernel_counts;
}

/* BCF36 query-kind accessor — reports which execution kernel was last
 * used for a BCF36 front-yard query.  Mirrors g_bcf36_last_kernel.    */
bcf36_query_kernel_t bcf_test_bcf36_last_query_kernel(void) {
  return __atomic_load_n(&g_bcf36_last_kernel, __ATOMIC_RELAXED);
}

/* ─── Public-dispatch counters ─────────────────────────────
 * Simple scalar-call counters available in every TESTING build.  */

/* Report how many times the packed-scalar-copy path fired.        */
/* Report total AVX2 vector chunks processed (zero until a real kernel).
   Declared after reset so bcf_test_reset_bcf36_query_counters resets it too. */

/* ─── Five-stage AVX2 dispatch-tracing counters ──────────────
 * These track independent pipeline stages for differential testing.
 * When DRAUGR_BCF_TESTING is ON these are non-static so that test-
 * accessor functions (bcf_test_bcf36_*) can read them at link time.
 * See public header docs for field meanings.                     */
/* Reset public-dispatch counters to zero — called before each test run.   */
/* Report total AVX2 vector chunks processed (zero until a real kernel).   */
/* Internal match-count increment — called from bcf_query_bcf36_avx2.c
 * when a vector comparison finds a hit on its first chunk.          */
#endif /* DRAUGR_BCF_TESTING */

#ifdef DRAUGR_BCF_TESTING

/* ============================================================================
 * BCF52T lock/data separation testing helpers
 *
 * These helpers inspect the real bucket layout using the same element-indexing
 * logic as production code: they resolve per-bucket pointers via
 * remainder_region_base_const/(), apply the data_bit_offset, and access
 * elements by logical-slot without duplicating (idx+1) slot-shift logic.
 *
 * Lock-byte readers use __atomic_load_n to avoid TSan warnings on relaxed
 * loads of the CAS-guarded lock byte.
 * ===========================================================================
 */

/* Read logical-element value from a front bucket.
   Uses bf->front_data_bit_offset (zero for current paper layouts).
   Returns the raw element bits (remainder only). */
uint32_t bcf_test_read_front_element(const bcf_filter_t *bf, uint32_t f,
                                     uint32_t logical_slot) {
  assert(f < bf->num_front_buckets);
  const uint8_t *bucket =
      bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  const uint8_t *rem =
      remainder_region_base_const(bucket, bf->front_meta_bits);
  uint32_t off =
      bf->front_data_bit_offset + logical_slot * bf->front_element_bits;
  uint32_t max_bits = bucket_remainder_max_bits(bf, true);
  return (uint32_t)bits_get(rem, off, bf->front_element_bits, max_bits);
}

/* Write logical-element value into a front bucket.
   Operates through the same front_write_element semantics as production. */
void bcf_test_write_front_element(bcf_filter_t *bf, uint32_t f,
                                  uint32_t logical_slot, uint32_t val) {
  assert(f < bf->num_front_buckets);
  uint8_t *bucket = bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
  uint8_t *rem = remainder_region_base(bucket, bf->front_meta_bits);
  uint32_t off =
      bf->front_data_bit_offset + logical_slot * bf->front_element_bits;
  uint32_t max_bits = bucket_remainder_max_bits(bf, true);
  bits_set(rem, off, bf->front_element_bits, val, max_bits);
}

/* Test accessor for front-yard max_m / max_r pair.
 * Mirrors front_max_pair_with_offset() internals using bf's runtime
 * fields so it works with the fixed BCF52T padding-bit lock layout. */
bool bcf_test_front_max_pair(const bcf_filter_t *bf, uint32_t f_idx,
                             uint32_t *out_max_m, uint32_t *out_max_r) {
  assert(f_idx < bf->num_front_buckets);
  const uint8_t *bucket =
      bf->front_buckets + (size_t)f_idx * bf->front_bucket_bytes;
  return front_max_pair_with_offset(
      bucket, bf->front_meta_bits, bf->cfg.minibuckets, bf->front_element_bits,
      bf->front_data_bit_offset, bf->front_bucket_bytes, out_max_m, out_max_r);
}

/* ============================================================================
 * Testing-only reachability gate — memory-safe variant.
 *
 * Collects every fingerprint via bcf_filter_enumerate(), then calls
 * the quiescent core lookup for each UNIQUE fingerprint (skipping
 * duplicates). Returns false on the FIRST lookup miss and prints diagnostic
 * info.
 *
 * Memory-safety properties:
 *   1. NULL filter -> returns false.
 *   2. Non-NULL empty filter -> trivially passes (returns true).
 *   3. Overflow guard: callback refuses to write past capacity.
 *   4. Allocation failure -> prints diagnostic, returns false, no abort.
 *   5. Multiplication overflow check before allocation.
 *   6. Post-enumeration checks that collected count matches filter count
 *      and that enumeration did not overflow its buffer.
 *   7. Quiescent-state semantics: if count changed during enumeration,
 *      validation fails with a clear diagnostic.
 *
 * Intended for CI / regression gates: zero stored-but-unreachable
 * fingerprints required. Slower than exhaustive validation because it performs
 * O(n) lookups; call only at quiescent checkpoints.
 * ===========================================================================
 */

/* Context passed to enumeration callback so we can bound writes. */
typedef struct {
  uint64_t *dst;
  size_t count;
  size_t capacity;
  bool overflow;
} reach_collect_ctx_t;

static int reach_cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* Callback that appends one fingerprint but guards against buffer overrun. */
static bool reach_collect_cb(uint64_t fp, void *arg) {
  reach_collect_ctx_t *ctx = (reach_collect_ctx_t *)arg;
  if (ctx->count >= ctx->capacity) {
    ctx->overflow = true;
    return false; /* stop further enumeration */
  }
  ctx->dst[ctx->count++] = fp;
  return true;
}

static void decode_key_from_fp(const bcf_filter_t *bf, uint64_t k,
                               uint32_t *out_f, uint32_t *out_m,
                               uint32_t *out_r) {
  /* Diagnostics must use the same level-aware mixed-radix split as the
   * operation being diagnosed.  The former ceil(log2(M)) bit-field decoder
   * was wrong for M=53/M=36 and after expansion. */
  *out_f = front_bucket_fast(bf, k);
  *out_m = mini_bucket_fast(bf, k);
  *out_r = remainder_fast(bf, k);
}

bool bcf_filter_validate_reachability(const bcf_filter_t *bf) {
  /* Guard 1: NULL filter is never valid. */
  if (bf == NULL) {
    fprintf(stderr, "[REACH FAIL] NULL filter\n");
    return false;
  }

  uint64_t cnt = bcf_filter_count(bf);

  /* Guard 2: non-NULL empty filter trivially passes. */
  if (cnt == 0) {
    return true;
  }

  /* Guard 3: allocation-size check for cap+1 slots (one extra safety
   * sentinel). Reject the boundary too: (SIZE_MAX / element_size) + 1
   * would wrap when converted to allocation bytes. */
  if (cnt >= SIZE_MAX / sizeof(uint64_t)) {
    fprintf(stderr, "[REACH FAIL] count exceeds allocatable range\n");
    return false;
  }

  size_t cap = (size_t)cnt;
  size_t alloc_cap = cap + 1;

  uint64_t *buf = malloc(alloc_cap * sizeof(uint64_t));
  if (buf == NULL) {
    fprintf(stderr, "[REACH FAIL] allocation of %zu elements failed\n",
            alloc_cap);
    return false;
  }

  /* Bound callback context for safe enumeration. */
  reach_collect_ctx_t ctx = {
      .dst = buf, .count = 0, .capacity = cap, .overflow = false};

  bcf_err_t eerr = bcf_filter_enumerate(bf, reach_collect_cb, &ctx);
  size_t n = ctx.count;

  /* Validate postconditions immediately. Print diagnostics as needed. */
  if (eerr != BCF_OK) {
    fprintf(stderr,
            "[REACH FAIL] enumerate returned %d, "
            "%zu/%zu elements collected\n",
            (int)eerr, n, cap);
  }
  if (ctx.overflow) {
    fprintf(stderr, "[REACH FAIL] enumeration overflow (count=%zu cap=%zu)\n",
            n, ctx.capacity);
  }
  if (bcf_filter_count(bf) != cnt) {
    fprintf(stderr,
            "[REACH FAIL] count changed during enumeration (%zu -> %zu); "
            "quiescent state violated\n",
            n, (size_t)bcf_filter_count(bf));
  }
  if ((uint64_t)n != cnt) {
    fprintf(stderr,
            "[REACH FAIL] enumerated %zu keys mismatch filter count %zu\n", n,
            (size_t)cnt);
  }

  /* Only proceed to sort+lookup if all postconditions hold. */
  bool all_ok = (eerr == BCF_OK && !ctx.overflow &&
                 bcf_filter_count(bf) == cnt && (uint64_t)n == cnt);

  if (all_ok) {
    /* Step 2: sort for duplicate elimination. */
    qsort(buf, n, sizeof(uint64_t), reach_cmp_u64);

    /* Step 3: deduplicate while counting multiplicity, lookup every unique. */
    for (size_t i = 0; i < n;) {
      uint64_t uniq = buf[i];
      size_t mult = 1;
      while (i + mult < n && buf[i + mult] == uniq)
        mult++;

      if (!bcf_internal_lookup_unlocked(bf, uniq)) {
        /* Decode (f,m,r) for the diagnostic. */
        uint32_t mf, mm, mr;
        decode_key_from_fp(bf, uniq, &mf, &mm, &mr);
        fprintf(stderr,
                "[REACH MISS] 0x%016llx  f=%u m=%u r=%u  multiplicity=%zu\n",
                (unsigned long long)uniq, mf, mm, mr, mult);
        all_ok = false;
        /* Stop on first miss. */
        break;
      }
      i += mult;
    }
  }

  free(buf);
  return all_ok;
}

/* Read a logical element from a backyard bucket using the instance's runtime
 * element-region offset (zero for all published layouts). */
uint32_t bcf_test_read_back_element(const bcf_filter_t *bf, uint32_t b,
                                    uint32_t logical_slot) {
  assert(b < bf->num_back_buckets);
  const uint8_t *bucket =
      bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  const uint8_t *rem = remainder_region_base_const(bucket, bf->back_meta_bits);
  uint32_t off =
      bf->back_data_bit_offset + logical_slot * bf->back_element_bits;
  uint32_t max_bits = bucket_remainder_max_bits(bf, false);
  return (uint32_t)bits_get(rem, off, bf->back_element_bits, max_bits);
}

/* Write logical-element value into a backyard bucket. */
void bcf_test_write_back_element(bcf_filter_t *bf, uint32_t b,
                                 uint32_t logical_slot, uint32_t val) {
  assert(b < bf->num_back_buckets);
  uint8_t *bucket = bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  uint8_t *rem = remainder_region_base(bucket, bf->back_meta_bits);
  uint32_t off =
      bf->back_data_bit_offset + logical_slot * bf->back_element_bits;
  uint32_t max_bits = bucket_remainder_max_bits(bf, false);
  bits_set(rem, off, bf->back_element_bits, val, max_bits);
}

/* Read the lock bit from metadata padding.
 * Returns the current lock state (0 = free, 1 = held).
 * Uses __atomic_load_n for TSAN-safe non-atomic reads of the CAS-guarded slot.
 * NOTE: This function does NOT check for concurrent contention — it is for
 * test harnesses that observe lock byte state between controlled lock/unlock
 * ops. */
uint8_t bcf_test_lock_byte(const bcf_filter_t *bf, uint32_t is_front,
                           uint32_t index) {
  const uint8_t *bucket;
  if (is_front) {
    if (index >= bf->num_front_buckets)
      return 0xff;
    bucket =
        (const uint8_t *)(bf->front_buckets +
                          (size_t)index * bf->front_bucket_bytes);
  } else {
    if (index >= bf->num_back_buckets)
      return 0xff;
    bucket =
        (const uint8_t *)(bf->back_buckets +
                          (size_t)index * bf->back_bucket_bytes);
  }
  uint32_t meta_bits = is_front ? bf->front_meta_bits : bf->back_meta_bits;
  const uint8_t *slot = bucket + (meta_bits >> 3);
  uint8_t mask = bcf_metadata_padding_mask(meta_bits);
  return (__atomic_load_n(slot, __ATOMIC_RELAXED) & mask) != 0;
}
#endif /* DRAUGR_BCF_TESTING */

/* ============================================================================
 * Enumeration
 * ============================================================================
 * Enumerate all stored fingerprints. Reconstruct h(x) = (f, m, r) from
 * front-yard elements, and (f, m, r) from backyard elements by inverting
 * the CRUMB hash.
 * ============================================================================
 */

bcf_err_t bcf_filter_enumerate(const bcf_filter_t *bf, bcf_fingerprint_fn fn,
                               void *ctx) {
  if (bf == NULL || fn == NULL)
    return BCF_ERR_INVALID_PARAM;

  uint32_t rem = bf->cfg.rem_bits;

  /* Iterate over all front-yard buckets */
  for (uint64_t f = 0; f < bf->num_front_buckets; f++) {
    const uint8_t *bucket =
        bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
    bcf_bucket_view_t bucket_view;
    bool have_view = bf->front_meta_bits <= 128;
    uint32_t count;
    if (have_view) {
      bucket_view = bcf_bucket_view_load(
          bucket_meta_const(bucket, bf->front_meta_bits), bf->front_meta_bits);
      count = bucket_view.count;
    } else {
      count =
          bucket_count(bucket, bf->front_meta_bits, bf->cfg.minibuckets);
    }
    if (count == 0)
      continue;
    /* Structural guard: corrupt or invalid metadata must never drive
     * out-of-bounds element reads below. Report integrity failure so
     * callers (merge, reachability) fail gracefully. */
    if (count > bf->cfg.front_capacity) {
      fprintf(stderr,
              "ENUMERATE INTEGRITY FAIL: front[%llu] count=%u > capacity=%u\n",
              (unsigned long long)f, count, bf->cfg.front_capacity);
      return BCF_ERR_INTEGRITY;
    }
    /* Enumerate elements by mini-bucket using unified metadata layout.
     * For each mini-bucket k, iterate from start(k) to start(k) + count(k). */
    uint32_t M = bf->cfg.minibuckets;
    if (have_view) {
      uint32_t bit_pos = 0, mini = 0;
      for (uint32_t i = 0; i < count; ++i) {
        if (!bcf_meta_view_next_occupied(&bucket_view.metadata, &bit_pos,
                                         &mini) ||
            mini >= M)
          return BCF_ERR_INTEGRITY;
        uint32_t r = front_read_element(
            bucket, bf->front_meta_bits, i, bf->front_element_bits,
            bf->front_data_bit_offset, bf->front_bucket_bytes);
        uint64_t fingerprint;
        if (!bcf_encode_current_tuple(bf, f, mini, r, &fingerprint))
          return BCF_ERR_INTEGRITY;
        if (!fn(fingerprint, ctx))
          return BCF_ERR_STOPPED;
      }
      continue;
    }
    for (uint32_t k = 0; k < M; k++) {
      uint32_t start = front_mini_bucket_start(bucket, bf->front_meta_bits, k,
                                               bf->cfg.minibuckets);
      uint32_t k_count =
          front_mini_bucket_count(bucket, bf->front_meta_bits, k, M, count);
      for (uint32_t i = start; i < start + k_count; i++) {
        uint32_t r = front_read_element(
            bucket, bf->front_meta_bits, i, bf->front_element_bits,
            bf->front_data_bit_offset, bf->front_bucket_bytes);
        uint64_t fingerprint;
        if (!bcf_encode_current_tuple(bf, f, k, r, &fingerprint))
          return BCF_ERR_INTEGRITY;
        if (!fn(fingerprint, ctx))
          return BCF_ERR_STOPPED;
      }
    }
  }

  /* Iterate over all backyard buckets */
  for (uint64_t b = 0; b < bf->num_back_buckets; b++) {
    /* num_back_buckets is a uint32_t geometry field, so this narrowing keeps
     * the CRUMB inversion API's bucket index exact. */
    assert(b <= UINT32_MAX);
    uint32_t back_index = (uint32_t)b;
    const uint8_t *bucket =
        bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
    bcf_bucket_view_t bucket_view;
    bool have_view = bf->back_meta_bits <= 128;
    uint32_t count;
    if (have_view) {
      bucket_view = bcf_bucket_view_load(
          bucket_meta_const(bucket, bf->back_meta_bits), bf->back_meta_bits);
      count = bucket_view.count;
    } else {
      count = bucket_count(bucket, bf->back_meta_bits, bf->cfg.minibuckets);
    }
    if (count > bf->cfg.back_capacity) {
      fprintf(stderr,
              "ENUMERATE INTEGRITY FAIL: back[%llu] count=%u > capacity=%u\n",
              (unsigned long long)b, count, bf->cfg.back_capacity);
      return BCF_ERR_INTEGRITY;
    }
    uint32_t M = bf->cfg.minibuckets;
    if (have_view) {
      uint32_t bit_pos = 0, mini = 0;
      for (uint32_t i = 0; i < count; ++i) {
        if (!bcf_meta_view_next_occupied(&bucket_view.metadata, &bit_pos,
                                         &mini) ||
            mini >= M)
          return BCF_ERR_INTEGRITY;
        uint32_t elem = back_read_for_filter(bf, bucket, i);
        uint32_t crumb_val = elem >> rem;
        uint32_t r = elem & ((1u << rem) - 1);
        uint32_t f_recovered;
        if (!bcf_backyard_to_front_bucket_impl(bf, back_index, crumb_val,
                                               &f_recovered))
          return BCF_ERR_INTEGRITY;
        uint64_t fingerprint;
        if (!bcf_encode_current_tuple(bf, f_recovered, mini, r,
                                      &fingerprint))
          return BCF_ERR_INTEGRITY;
        if (!fn(fingerprint, ctx))
          return BCF_ERR_STOPPED;
      }
      continue;
    }
    /* Enumerate elements by mini-bucket using unified metadata layout. */
    for (uint32_t k = 0; k < M; k++) {
      uint32_t m_start = back_mini_bucket_start(bucket, bf->back_meta_bits, k,
                                                bf->cfg.minibuckets);
      uint32_t m_count =
          back_mini_bucket_count(bucket, bf->back_meta_bits, k, M, count);
      for (uint32_t i = m_start; i < m_start + m_count && i < count; i++) {
        uint32_t elem = back_read_for_filter(bf, bucket, i);
        uint32_t crumb_val = elem >> rem;
        uint32_t r = elem & ((1u << rem) - 1);

        /* Invert CRUMB hash to recover front-yard bucket f. */
        uint32_t f_recovered;
        if (!bcf_backyard_to_front_bucket_impl(bf, back_index, crumb_val,
                                               &f_recovered)) {
          return BCF_ERR_INTEGRITY;
        }

        uint64_t fingerprint;
        if (!bcf_encode_current_tuple(bf, f_recovered, k, r, &fingerprint))
          return BCF_ERR_INTEGRITY;
        if (!fn(fingerprint, ctx))
          return BCF_ERR_STOPPED;
      }
    }
  }

  return BCF_OK;
}

#ifdef DRAUGR_BCF_TESTING
/* _bcf_merge_count_cb_test: count-only callback for merge diagnostics.
 * Counts enumerated fingerprints so we can compare result->count against
 * actual enumerations rather than source filter counts (which may include
 * overwitten duplicates). */
static bool _bcf_merge_count_cb_test(uint64_t fp, void *ctx) {
  (void)fp;
  size_t *cnt = (size_t *)ctx;
  (*cnt)++;
  return true;
}
#endif

/* Merge callback context. */
typedef struct {
  bcf_filter_t *result;
  bcf_err_t *err;
#ifdef DRAUGR_BCF_TESTING
  bool diagnose_failure;   /* print failure diagnostics when true */
  const char *source_name; /* "A" or "B" for diagnostics */
  size_t insert_ordinal;   /* insertion counter for diagnostics */
#endif
} bcf_merge_ctx_t;

#ifdef DRAUGR_BCF_TESTING
/* qsort comparator for bcf_back_record_t — sort by f, then m, then r. */
static int compare_back_record(const void *a, const void *b) {
  const bcf_back_record_t *ra = (const bcf_back_record_t *)a;
  const bcf_back_record_t *rb = (const bcf_back_record_t *)b;
  if (ra->f < rb->f)
    return -1;
  if (ra->f > rb->f)
    return 1;
  if (ra->m < rb->m)
    return -1;
  if (ra->m > rb->m)
    return 1;
  if (ra->r < rb->r)
    return -1;
  if (ra->r > rb->r)
    return 1;
  return 0;
}

/* ===========================================================================
 * collect_backyard_records
 *
 * Scans all backyard buckets in a filter, decodes each element, reconstructs
 * the front bucket via bcf_backyard_to_front_bucket_impl(), and appends a
 * record.
 *
 * Returns BCF_OK on success, BCF_ERR_INTEGRITY if any crumb is invalid,
 * BCF_ERR_ALLOC if memory allocation fails.
 *
 * Caller must free *out_records when done.
 * ===========================================================================
 */
bcf_err_t collect_backyard_records(const bcf_filter_t *bf,
                                   bcf_back_record_t **out_records,
                                   size_t *out_count) {
  if (bf == NULL || out_records == NULL || out_count == NULL) {
    return BCF_ERR_INVALID_PARAM;
  }

  *out_records = NULL;
  *out_count = 0;

  uint32_t rem = bf->cfg.rem_bits;
  uint32_t M = bf->cfg.minibuckets;

  /* First pass: count backyard elements to allocate exact buffer. */
  size_t total = 0;
  for (uint64_t b = 0; b < bf->num_back_buckets; b++) {
    const uint8_t *bucket =
        bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
    uint32_t count = bucket_count(bucket, bf->back_meta_bits, M);
    for (uint32_t k = 0; k < M; k++) {
      uint32_t m_count =
          back_mini_bucket_count(bucket, bf->back_meta_bits, k, M, count);
      if (total > SIZE_MAX - (size_t)m_count) {
        return BCF_ERR_ALLOC;
      }
      total += m_count;
    }
  }

  /* Allocate output buffer. */
  bcf_back_record_t *records = NULL;
  if (total > 0) {
    if (total > SIZE_MAX / sizeof(*records)) {
      return BCF_ERR_ALLOC;
    }
    records = calloc(total, sizeof(bcf_back_record_t));
    if (records == NULL)
      return BCF_ERR_ALLOC;
  }

  /* Second pass: decode and collect. */
  size_t idx = 0;
  for (uint64_t b = 0; b < bf->num_back_buckets; b++) {
    const uint8_t *bucket =
        bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
    uint32_t count = bucket_count(bucket, bf->back_meta_bits, M);
    for (uint32_t k = 0; k < M; k++) {
      uint32_t m_start =
          back_mini_bucket_start(bucket, bf->back_meta_bits, k, M);
      uint32_t m_count =
          back_mini_bucket_count(bucket, bf->back_meta_bits, k, M, count);
      for (uint32_t i = m_start; i < m_start + m_count && i < count; i++) {
        if (idx >= total) {
          free(records);
          return BCF_ERR_INTEGRITY;
        }
        uint32_t elem = back_read_for_filter(bf, bucket, i);
        uint32_t crumb_val = elem >> rem;
        uint32_t r = elem & ((1u << rem) - 1);

        /* Reconstruct front bucket from crumb. Reject invalid crumbs. */
        uint32_t f_recovered;
        if (!bcf_backyard_to_front_bucket_impl(bf, (uint32_t)b, crumb_val,
                                               &f_recovered)) {
          free(records);
          *out_records = NULL;
          *out_count = 0;
          return BCF_ERR_INTEGRITY;
        }

        records[idx].f = f_recovered;
        records[idx].m = k;
        records[idx].r = r;
        records[idx].source_back = (uint32_t)b;
        records[idx].combined = elem;
        idx++;
      }
    }
  }

  if (idx != total) {
    free(records);
    return BCF_ERR_INTEGRITY;
  }
  /* Sort records by f, then m, then r. */
  if (idx > 1) {
    qsort(records, idx, sizeof(*records), compare_back_record);
  }
  *out_records = records;
  *out_count = total;
  return BCF_OK;
}
#endif

/* Merge callback: insert enumerated fingerprint into result filter. */
static bool _bcf_merge_callback(uint64_t fingerprint, void *ctx) {
  bcf_merge_ctx_t *mctx = (bcf_merge_ctx_t *)ctx;
  if (*mctx->err != BCF_OK)
    return false; /* Short-circuit on prior error. */

#ifdef DRAUGR_BCF_TESTING
  bcf_err_t injected =
      (bcf_err_t)__atomic_exchange_n(&g_bcf_test_force_merge_insert_error,
                                     BCF_OK, __ATOMIC_RELAXED);
  if (injected != BCF_OK) {
    *mctx->err = injected;
    return false;
  }
  mctx->insert_ordinal++;

  /* Decode fingerprint components for post-insertion validation */
  uint32_t f = front_bucket_fast(mctx->result, fingerprint);

  /* Perform insertion */
  *mctx->err = bcf_internal_insert_unlocked(mctx->result, fingerprint);
  /* The fingerprint was enumerated from a table-owned source and the
   * destination was just constructed from compatible geometry. An invalid
   * decoded insertion therefore identifies damaged state, not caller input. */
  if (*mctx->err == BCF_ERR_INVALID_PARAM)
    *mctx->err = BCF_ERR_INTEGRITY;

  /* Require BCF_OK — merge must not lose items */
  if (*mctx->err != BCF_OK) {
    uint32_t m = mini_bucket_fast(mctx->result, fingerprint);
    uint32_t r = remainder_fast(mctx->result, fingerprint);
    uint32_t fc = mctx->result->front_buckets
                      ? bucket_count(mctx->result->front_buckets +
                                         f * mctx->result->front_bucket_bytes,
                                     mctx->result->front_meta_bits,
                                     mctx->result->cfg.minibuckets)
                      : 0;

    /* Identify the ACTUAL candidate backyard buckets for front f. */
    uint32_t b0_idx, b1_idx, c0, c1;
    bcf_frontyard_to_backyard_hash(&mctx->result->cfg, f, mctx->result->scale,
                                   &b0_idx, &b1_idx, &c0, &c1);
    (void)c0;
    (void)c1; /* not printed unless useful for debugging */

    if (b0_idx >= mctx->result->num_back_buckets ||
        b1_idx >= mctx->result->num_back_buckets) {
      if (mctx->diagnose_failure) {
        fprintf(
            stderr,
            "MERGE INSERT FAIL invalid-backyard-index source=%s"
            " ord=%zu fp=%016lx f=%u m=%u r=%u err=%d"
            " result_count=%zu b0_index=%u b1_index=%u num_back_buckets=%u\n",
            mctx->source_name, mctx->insert_ordinal, (unsigned long)fingerprint,
            (unsigned)f, (unsigned)m, (unsigned)r, (int)*mctx->err,
            bcf_filter_count(mctx->result), (unsigned)b0_idx,
            (unsigned)b1_idx,
            (unsigned)mctx->result->num_back_buckets);
      }
      return false;
    }

    const bcf_filter_t *rs = mctx->result;
    uint32_t b0_count =
        bucket_count(rs->back_buckets + (size_t)b0_idx * rs->back_bucket_bytes,
                     rs->back_meta_bits, rs->cfg.minibuckets);
    uint32_t b1_count =
        bucket_count(rs->back_buckets + (size_t)b1_idx * rs->back_bucket_bytes,
                     rs->back_meta_bits, rs->cfg.minibuckets);

    if (mctx->diagnose_failure) {
      fprintf(stderr,
              "MERGE INSERT FAIL source=%s ordinal=%zu fp=%016lx"
              " f=%u m=%u r=%u err=%d result_count=%zu"
              " front_index=%u front_count=%u front_capacity=%u"
              " b0_index=%u b0_count=%u b1_index=%u b1_count=%u"
              " back_capacity=%u num_back_buckets=%u\n",
              mctx->source_name, mctx->insert_ordinal,
              (unsigned long)fingerprint, (unsigned)f, (unsigned)m, (unsigned)r,
              (int)*mctx->err, bcf_filter_count(mctx->result), (unsigned)f,
              (unsigned)fc,
              (unsigned)rs->cfg.front_capacity, (unsigned)b0_idx,
              (unsigned)b0_count, (unsigned)b1_idx, (unsigned)b1_count,
              (unsigned)rs->cfg.back_capacity,
              (unsigned)mctx->result->num_back_buckets);
    }
    return false;
  }

  /* Validate affected front bucket after insertion */
  if (f < mctx->result->num_front_buckets) {
    size_t _off = (size_t)f * mctx->result->front_bucket_bytes;
    uint32_t _cnt = bucket_count(mctx->result->front_buckets + _off,
                                 mctx->result->front_meta_bits,
                                 mctx->result->cfg.minibuckets);
    assert(_cnt <= mctx->result->cfg.front_capacity);
    (void)
        _cnt; /* silence unused-variable in Release+nDEBUG+DRAUGR_BCF_TESTING */
    (void)_off;
  }

  /* Deep validation every 32 inserts */
  if (mctx->insert_ordinal % 32 == 0) {
    assert(bcf_filter_validate(mctx->result));
  }
#else
  *mctx->err = bcf_internal_insert_unlocked(mctx->result, fingerprint);
  if (*mctx->err == BCF_ERR_INVALID_PARAM)
    *mctx->err = BCF_ERR_INTEGRITY;
#endif
  return (*mctx->err == BCF_OK);
}

/* Enumeration represents a false callback return as BCF_ERR_STOPPED. A
 * transform callback may already have recorded its own specific failure, and
 * that cause must take precedence over the generic stop status. */
static inline bcf_err_t
bcf_transform_error_precedence(bcf_err_t enumeration_error,
                              bcf_err_t callback_error) {
  return callback_error != BCF_OK ? callback_error : enumeration_error;
}

/* ============================================================================
 * Merge: enumerate fingerprints from both filters and insert into a new one.
 *
 * Merge two BCFs into a new filter. Both input filters must have the same
 * configuration and capacity. Neither input is modified.
 *
 * ============================================================================
 */

/* Explicit fallback merge: enumerate both inputs and reinsert into output.
 *
 * This is the simple, correct merge implementation that:
 *   - Rejects NULL inputs
 *   - Rejects incompatible configurations
 *   - Allocates a new filter with the same config as inputs
 *   - Enumerates all elements from both inputs into the output
 *   - Preserves duplicates (if key exists in both inputs, it's inserted twice)
 *   - Returns NULL on any enumeration or insertion failure
 *
 * On success:
 *   - out->count == a->count + b->count
 *   - exhaustive validation passes
 *
 * diagnose_failure selects whether failure diagnostics are printed; the
 * algorithm, cleanup, and return values are identical either way. The
 * explicit mode entry diagnoses; internal failover paths pass false so an
 * expected, silent failover stays quiet.
 */
/* ─── Merge configuration-compatibility ─────────────────────────
 * Two filters are merge-compatible only when their configurations
 * agree on EVERY field that determines how a fingerprint decomposes
 * into (f,m,r) and how canonical values decode. Otherwise the same
 * canonical fingerprint could be interpreted differently by the inputs,
 * producing a structurally valid but semantically wrong union.     */
static bool bcf_merge_cfg_compatible(const bcf_config_t *a,
                                     const bcf_config_t *b) {
  return a->minibuckets == b->minibuckets &&
         a->front_capacity == b->front_capacity &&
         a->back_capacity == b->back_capacity && a->rem_bits == b->rem_bits &&
         a->crumb_bits == b->crumb_bits &&
         a->front_back_ratio == b->front_back_ratio &&
         a->bucket_bytes == b->bucket_bytes;
}

bcf_err_t bcf_internal_generation_replay(bcf_filter_t *target,
                                       uint64_t canonical) {
  if (target == NULL || target->base_rem_bits >= 64u ||
      target->cfg.minibuckets == 0u || target->base_num_front_buckets == 0u)
    return BCF_ERR_INVALID_PARAM;
  uint64_t quotient = canonical >> target->base_rem_bits;
  if (quotient / target->cfg.minibuckets >= target->base_num_front_buckets)
    return BCF_ERR_INVALID_PARAM;
  return bcf_internal_insert_unlocked(target, canonical);
}

typedef struct {
  bcf_filter_t *target;
  size_t emitted;
  bcf_err_t error;
} bcf_generation_migration_t;

static bool bcf_generation_migrate_record(uint64_t canonical, void *opaque) {
  bcf_generation_migration_t *context = opaque;
  if (context->emitted == SIZE_MAX) {
    context->error = BCF_ERR_OVERFLOW;
    return false;
  }
#ifdef DRAUGR_BCF_TESTING
  if (g_bcf_test_generation_migrate_ordinal != 0u &&
      --g_bcf_test_generation_migrate_ordinal == 0u) {
    context->error = g_bcf_test_generation_migrate_error;
    g_bcf_test_generation_migrate_error = BCF_OK;
    return false;
  }
#endif
  context->error = bcf_internal_generation_replay(context->target, canonical);
  if (context->error == BCF_ERR_INVALID_PARAM)
    context->error = BCF_ERR_INTEGRITY;
  if (context->error != BCF_OK)
    return false;
  ++context->emitted;
  return true;
}

bcf_err_t bcf_internal_generation_migrate(const bcf_filter_t *source,
                                        bcf_filter_t *target) {
  if (source == NULL || target == NULL || source == target ||
      source->base_num_front_buckets != target->base_num_front_buckets ||
      source->base_rem_bits != target->base_rem_bits ||
      source->expansion_level > target->expansion_level)
    return BCF_ERR_INVALID_PARAM;
  bcf_config_t adjusted = source->cfg;
  adjusted.rem_bits = target->cfg.rem_bits;
  if (!bcf_merge_cfg_compatible(&adjusted, &target->cfg))
    return BCF_ERR_INVALID_PARAM;
  size_t before = bcf_filter_count(target);
  size_t incoming = bcf_filter_count(source);
  if (incoming > SIZE_MAX - before)
    return BCF_ERR_OVERFLOW;
  bcf_generation_migration_t context = {.target = target};
  bcf_err_t enumeration = bcf_filter_enumerate(source,
      bcf_generation_migrate_record, &context);
  if (context.error != BCF_OK)
    return context.error;
  if (enumeration != BCF_OK)
    return enumeration;
  if (context.emitted != incoming ||
      bcf_filter_count(target) != before + incoming)
    return BCF_ERR_INTEGRITY;
  return BCF_OK;
}

static bool bcf_filters_merge_compatible(const bcf_filter_t *a,
                                         const bcf_filter_t *b) {
  if (a == NULL || b == NULL)
    return false;
  return bcf_merge_cfg_compatible(&a->cfg, &b->cfg) &&
         a->num_front_buckets == b->num_front_buckets &&
         a->num_back_buckets == b->num_back_buckets &&
         a->front_bucket_bytes == b->front_bucket_bytes &&
         a->back_bucket_bytes == b->back_bucket_bytes &&
         a->front_meta_bits == b->front_meta_bits &&
         a->back_meta_bits == b->back_meta_bits &&
         a->front_element_bits == b->front_element_bits &&
         a->back_element_bits == b->back_element_bits &&
         a->front_data_bit_offset == b->front_data_bit_offset &&
         a->back_data_bit_offset == b->back_data_bit_offset &&
         a->base_num_front_buckets == b->base_num_front_buckets &&
         a->base_rem_bits == b->base_rem_bits &&
         a->expansion_level == b->expansion_level;
}

/* Construct the next paper expansion level.  M and all per-bucket
 * capacities remain fixed; doubling the front buckets doubles the total
 * number of mini-filters, and the stored remainder loses one bit. */
static bcf_filter_t *bcf_create_next_level(const bcf_filter_t *source,
                                           bcf_err_t *err) {
  if (err != NULL)
    *err = BCF_ERR_INVALID_PARAM;
  if (source == NULL || source->cfg.rem_bits <= 1 ||
      source->num_front_buckets > BCF_MAX_FRONT_BUCKETS / 2u ||
      source->expansion_level == UINT8_MAX)
    return NULL;

  bcf_config_t next = source->cfg;
  next.rem_bits--;
  /* M/capacities/metadata and the published cache-line stride do not
   * change. A smaller remainder can only reduce required storage. */

  bcf_filter_t *out = bcf_internal_configured_create(
      &next, (size_t)source->num_front_buckets * 2u);
  if (out == NULL) {
    if (err != NULL)
      *err = BCF_ERR_ALLOC;
    return NULL;
  }
  out->base_num_front_buckets = source->base_num_front_buckets;
  out->base_front_reciprocal = source->base_front_reciprocal;
#if defined(__x86_64__)
  out->base_front_reciprocal_shift = source->base_front_reciprocal_shift;
#endif
  out->base_rem_bits = source->base_rem_bits;
  out->expansion_level = (uint8_t)(source->expansion_level + 1u);
  /* configured_create() initially constructs a level-zero generation. Finish
   * the lineage before selecting any construction-bound lookup leaf. */
  bcf_bind_generation_lookup(out);
  if (err != NULL)
    *err = BCF_OK;
  return out;
}

static bcf_filter_t *bcf_filter_merge_reinsert_impl(const bcf_filter_t *a,
                                                    const bcf_filter_t *b,
                                                    bool diagnose_failure,
                                                    bcf_err_t *error) {
#ifndef DRAUGR_BCF_TESTING
  (void)diagnose_failure;
#endif
  if (error != NULL)
    *error = BCF_ERR_INVALID_PARAM;
  if (a == NULL || b == NULL)
    return NULL;

  /* Both filters must have the same configuration */
  if (!bcf_filters_merge_compatible(a, b)) {
    return NULL;
  }

  /* A paper merge consumes one fingerprint bit and creates the next level,
   * giving the union twice the bucket mini-filters of either input. */
  bcf_err_t create_err = BCF_OK;
  bcf_filter_t *result = bcf_create_next_level(a, &create_err);
  if (result == NULL) {
    if (error != NULL)
      *error = create_err;
    return NULL;
  }

  /* Enumerate and insert all fingerprints from both filters. */
  bcf_err_t err = BCF_OK;
#ifdef DRAUGR_BCF_TESTING
  bcf_merge_ctx_t mctx = {.result = result,
                          .err = &err,
                          .source_name = "A",
                          .insert_ordinal = 0,
                          .diagnose_failure = diagnose_failure};
#else
  bcf_merge_ctx_t mctx = {.result = result, .err = &err};
#endif

  /* Enumerate first input (source A) */
  bcf_err_t enum_err = bcf_filter_enumerate(a, _bcf_merge_callback, &mctx);
  if (enum_err != BCF_OK || err != BCF_OK) {
    bcf_internal_configured_destroy(result);
    if (error != NULL)
      *error = bcf_transform_error_precedence(enum_err, err);
    return NULL;
  }

#ifdef DRAUGR_BCF_TESTING
  /* After finishing A: require deep validation */
  if (!bcf_filter_validate(result)) {
    if (diagnose_failure) {
      fprintf(stderr,
              "MERGE POST-A VALIDATE_DEEP FAIL: count=%zu expected=%zu\n",
              bcf_filter_count(result), bcf_filter_count(a));
    }
    bcf_internal_configured_destroy(result);
    if (error != NULL)
      *error = BCF_ERR_INTEGRITY;
    return NULL;
  }
#endif

  /* Enumerate second input (source B) */
#ifdef DRAUGR_BCF_TESTING
  mctx.source_name = "B";
#endif
  enum_err = bcf_filter_enumerate(b, _bcf_merge_callback, &mctx);
  if (enum_err != BCF_OK || err != BCF_OK) {
    bcf_internal_configured_destroy(result);
    if (error != NULL)
      *error = bcf_transform_error_precedence(enum_err, err);
    return NULL;
  }

#ifdef DRAUGR_BCF_TESTING
  /* After finishing B: require deep validation */
  if (!bcf_filter_validate(result)) {
    if (diagnose_failure) {
      fprintf(stderr,
              "MERGE POST-B VALIDATE_DEEP FAIL: count=%zu expected=%zu\n",
              bcf_filter_count(result),
              bcf_filter_count(a) + bcf_filter_count(b));
    }
    bcf_internal_configured_destroy(result);
    if (error != NULL)
      *error = BCF_ERR_INTEGRITY;
    return NULL;
  }

  /* Require final output count to equal both source enumerations. */
  {
    /* Count enumerated items from each source independently. */
    size_t enum_a = 0, enum_b = 0;
    bcf_filter_enumerate(a, _bcf_merge_count_cb_test, &enum_a);
    bcf_filter_enumerate(b, _bcf_merge_count_cb_test, &enum_b);
    size_t expected = enum_a + enum_b;
    size_t got = bcf_filter_count(result);
    if (got != expected) {
      if (diagnose_failure) {
        fprintf(stderr,
                "MERGE COUNT MISMATCH: result=%zu "
                "expected=%zu(enum_a=%zu+enum_b=%zu)\n",
                got, expected, enum_a, enum_b);
      }
    }
    assert(got == expected);
  }
#endif

#ifdef DRAUGR_BCF_TESTING
  /* In test builds, validate deep before returning — catches structural
   * corruption that enumeration+reinsertion might miss. */
  if (!bcf_filter_validate(result)) {
    bcf_internal_configured_destroy(result);
    if (error != NULL)
      *error = BCF_ERR_INTEGRITY;
    return NULL;
  }
#else
  /* Each insertion above is transactional. Avoid an additional exhaustive
   * pass in production; test builds perform the structural audit. */
#endif

  if (error != NULL)
    *error = BCF_OK;
  return result;
}

/* Explicit reinsertion mode entry: identical algorithm, with diagnostics
 * enabled for an explicitly requested merge mode. */
bcf_filter_t *bcf_filter_merge_reinsert(const bcf_filter_t *a,
                                        const bcf_filter_t *b) {
  return bcf_filter_merge_reinsert_impl(a, b, true, NULL);
}

/* Write mini-bucket runs directly into an output front bucket.
 * Centralizes metadata construction and element writing so streaming merge
 * does not duplicate this logic inline.
 *
 * Preconditions:
 *   - n <= out->cfg.front_capacity
 *   - pairs are grouped by ascending m; remainders may be unordered
 *   - pairs[i].m < out->cfg.minibuckets for all i
 *
 * Postcondition:
 *   - Output bucket contains exactly n elements with valid unary metadata.
 *   - bucket_count(output_bucket) == n.
 */
static void write_front_pairs_direct_impl(bcf_filter_t *out, uint32_t f,
                                          const bcf_front_pair_t *pairs,
                                          size_t n) {
  uint8_t *bucket = out->front_buckets + (size_t)f * out->front_bucket_bytes;
  uint32_t meta_bits = out->front_meta_bits;
  uint32_t rem_bits = out->cfg.rem_bits;
  uint32_t bucket_bytes = out->front_bucket_bytes;
  uint32_t M = out->cfg.minibuckets;

  /* Clear output bucket first. */
  memset(bucket, 0, bucket_bytes);

  /* Build unary metadata once. Within a run, slot i in mini-bucket m
   * contributes its one at position m+i in the 1^count 0 stream. Accumulating
   * two scalar words avoids walking every empty mini-bucket and repeatedly
   * read/modify/writing individual metadata bytes. */
  uint8_t *meta = bucket_meta(bucket, meta_bits);
  uint64_t meta_lo = 0u, meta_hi = 0u;
  for (size_t i = 0u; i < n; ++i) {
    assert(pairs[i].m < M);
    assert(i == 0u || pairs[i - 1u].m <= pairs[i].m);
    const uint32_t position = pairs[i].m + (uint32_t)i;
    assert(position < meta_bits);
    if (position < 64u)
      meta_lo |= UINT64_C(1) << position;
    else
      meta_hi |= UINT64_C(1) << (position - 64u);
    front_write_element(bucket, meta_bits, (uint32_t)i, pairs[i].r, rem_bits,
                        out->front_data_bit_offset, bucket_bytes);
  }
  const uint64_t stored_lo = bcf_metadata_word_from_le(meta_lo);
  const uint64_t stored_hi = bcf_metadata_word_from_le(meta_hi);
  const size_t meta_bytes = meta_byte_width(meta_bits);
  const size_t lo_bytes = meta_bytes < sizeof(stored_lo)
                              ? meta_bytes
                              : sizeof(stored_lo);
  memcpy(meta, &stored_lo, lo_bytes);
  if (meta_bytes > sizeof(stored_lo))
    memcpy(meta + sizeof(stored_lo), &stored_hi,
           meta_bytes - sizeof(stored_lo));

#ifdef DRAUGR_BCF_TESTING
  /* Verify: written count must match expected. */
  assert(bucket_count(bucket, meta_bits, M) == (uint32_t)n);

  /* Debug verification: check per-mini-bucket counts. */
  {
    uint32_t mb_counts[128];
    memset(mb_counts, 0, sizeof(mb_counts));
    for (size_t i = 0; i < n; i++) {
      mb_counts[pairs[i].m]++;
    }
    for (uint32_t m = 0; m < M; m++) {
      if (mb_counts[m] > 0) {
        uint32_t computed =
            front_mini_bucket_count(bucket, meta_bits, m, M, (uint32_t)n);
        assert(computed == mb_counts[m]);
        (void)computed;
      }
    }
  }
#endif

  /* Suppress "unused variable" warning when NDEBUG disables asserts. */
  (void)M;
}

#ifdef DRAUGR_BCF_TESTING
void write_front_pairs_direct(bcf_filter_t *out, uint32_t f,
                              const bcf_front_pair_t *pairs, size_t n) {
  write_front_pairs_direct_impl(out, f, pairs, n);
}
#endif

#ifdef DRAUGR_BCF_TESTING
/* Diagnostic check for empty backyards in both filters. */
bool bcf_backyards_empty(const bcf_filter_t *a, const bcf_filter_t *b) {
  /* Both must have same num_back_buckets (enforced by caller config check) */
  for (uint64_t i = 0; i < a->num_back_buckets; i++) {
    const uint8_t *ab = a->back_buckets + i * a->back_bucket_bytes;
    const uint8_t *bb = b->back_buckets + i * b->back_bucket_bytes;

    uint32_t count_a = bucket_count(ab, a->back_meta_bits, a->cfg.minibuckets);
    uint32_t count_b = bucket_count(bb, b->back_meta_bits, b->cfg.minibuckets);

    if (count_a != 0 || count_b != 0) {
      return false;
    }
  }
  return true;
}
#endif

/* Place a single overflow record into the backyard using ONE explicit
 * two-choice option.  An assignment algorithm can thus say "place this
 * using choice 0" or "using choice 1" rather than relying on the greedy
 * less-full rule of insert_to_backyard().
 *
 * Parameters:
 *   bf:     target filter
 *   f:      front bucket index (used for CRUMB forward hash)
 *   m:      mini-bucket index (position inside the backyard bucket)
 *   r:      remainder value
 *   choice: 0 -> candidate (b0,c0); 1 -> candidate (b1,c1)
 */
static bool insert_to_backyard_choice(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                      uint32_t r, uint32_t choice) {
  /* Validate arguments. */
  if (bf == NULL || (choice != 0u && choice != 1u)) {
    return false;
  }
  if (m >= bf->cfg.minibuckets) {
    return false;
  }
  if (r >= (1u << bf->cfg.rem_bits)) {
    return false;
  }

  /* Compute forward hash using bf->scale. */
  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);

  /* Select the requested candidate. */
  uint32_t b = (choice == 0u) ? b0 : b1;
  uint32_t c = (choice == 0u) ? c0 : c1;

  if (b >= bf->num_back_buckets) {
    return false;
  }

  /* Read the selected bucket count; refuse when at capacity. */
  uint8_t *bucket = bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
  uint32_t count =
      bucket_count(bucket, bf->back_meta_bits, bf->cfg.minibuckets);
  if (count >= bf->cfg.back_capacity) {
    return false;
  }

  /* Combined crumb+remainder payload for the backyard element. */
  uint32_t combined = ((uint32_t)c << bf->cfg.rem_bits) | r;

  mini_insert_result_t res = insert_back_bucket(bf, b, m, combined);
  return res.evict_m < 0;
}

/* Insert element into backyard using CRUMB inverse mapping.
 * Returns true on success, false if both target buckets are full.
 *
 * Parameters:
 *   bf: output filter
 *   f: front bucket index (used for CRUMB computation)
 *   m: mini-bucket index (used as position in backyard)
 *   r: remainder value
 *
 * Complete placement logic lives in insert_to_backyard_impl();
 * diagnose_failure selects whether failure diagnostics are printed.
 */
static bool insert_to_backyard_impl(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                    uint32_t r, bool diagnose_failure) {
  const uint32_t M = bf->cfg.minibuckets;
  const uint32_t capacity = bf->cfg.back_capacity;

  /* Compute forward hash using bf->scale (not computed from num_back_buckets /
   * R). */
  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&bf->cfg, f, bf->scale, &b0, &b1, &c0, &c1);

  if (b0 >= bf->num_back_buckets || b1 >= bf->num_back_buckets) {
    if (diagnose_failure) {
      fprintf(stderr,
              "BACKYARD PLACE FAIL reason=BAD_INDEX "
              "f=%u m=%u r=%u b0=%u b1=%u "
              "num_back_buckets=%zu\n",
              f, m, r, b0, b1, (size_t)bf->num_back_buckets);
    }
    return false;
  }

  /* Read counts for both target buckets. */
  uint8_t *bucket0 =
      bf->back_buckets + (size_t)b0 * bf->back_bucket_bytes;
  uint8_t *bucket1 =
      bf->back_buckets + (size_t)b1 * bf->back_bucket_bytes;
  uint32_t count0 = bucket_count(bucket0, bf->back_meta_bits, M);
  uint32_t count1 = bucket_count(bucket1, bf->back_meta_bits, M);

  /* Choose destination: prefer lower-count bucket that has space. */
  bool have_space0 = (count0 < capacity);
  bool have_space1 = (count1 < capacity);

  if (!have_space0 && !have_space1) {
    /* Both buckets full — cannot insert. */
    size_t total_back_entries = 0;
    size_t full_back_buckets = 0;
    uint32_t max_back_count = 0;

    for (size_t b = 0; b < (size_t)bf->num_back_buckets; b++) {
      const uint8_t *bucket =
          bf->back_buckets + (size_t)b * bf->back_bucket_bytes;

      uint32_t count =
          bucket_count(bucket, bf->back_meta_bits, bf->cfg.minibuckets);

      total_back_entries += count;

      if (count >= capacity)
        full_back_buckets++;

      if (count > max_back_count)
        max_back_count = count;
    }

    if (diagnose_failure) {
      fprintf(stderr,
              "BACKYARD PLACE FAIL reason=BOTH_FULL "
              "f=%u m=%u r=%u b0=%u count0=%u b1=%u count1=%u "
              "capacity=%u total_back_entries=%zu full_back_buckets=%zu "
              "max_back_count=%u num_back_buckets=%zu\n",
              f, m, r, b0, count0, b1, count1, (unsigned)capacity,
              total_back_entries, full_back_buckets, (unsigned)max_back_count,
              (size_t)bf->num_back_buckets);
    }
    return false;
  }

  if (have_space0 && have_space1) {
    /* Algorithm 2 chooses the first candidate only when it is strictly
     * emptier; equal occupancies deliberately select the second candidate. */
    uint32_t choice = (count0 < count1) ? 0u : 1u;
    bool ok = insert_to_backyard_choice(bf, f, m, r, choice);
    if (!ok) {
      if (diagnose_failure) {
        fprintf(stderr,
                "BACKYARD PLACE FAIL reason=INSERT_REJECTED "
                "selected=%u selected_count=%u capacity=%u "
                "f=%u m=%u r=%u\n",
                (choice == 0u) ? b0 : b1, (choice == 0u) ? count0 : count1,
                (unsigned)capacity, f, m, r);
      }
    }
    return ok;
  }

  if (have_space0) {
    /* Only b0 has space. */
    bool ok = insert_to_backyard_choice(bf, f, m, r, 0u);
    if (!ok) {
      if (diagnose_failure) {
        fprintf(stderr,
                "BACKYARD PLACE FAIL reason=INSERT_REJECTED "
                "selected=%u selected_count=%u capacity=%u "
                "f=%u m=%u r=%u\n",
                b0, count0, (unsigned)capacity, f, m, r);
      }
    }
    return ok;
  }

  /* Only b1 has space. */
  bool ok = insert_to_backyard_choice(bf, f, m, r, 1u);
  if (!ok) {
    if (diagnose_failure) {
      fprintf(stderr,
              "BACKYARD PLACE FAIL reason=INSERT_REJECTED "
              "selected=%u selected_count=%u capacity=%u "
              "f=%u m=%u r=%u\n",
              b1, count1, (unsigned)capacity, f, m, r);
    }
  }
  return ok;
}

/* Silent wrapper used while the direct merge places its staged backyard
 * tail. A placement failure rejects the whole merge without emitting an
 * expected-path diagnostic. */
static bool insert_to_backyard_silent(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                      uint32_t r) {
  return insert_to_backyard_impl(bf, f, m, r, false);
}

typedef struct {
  uint32_t f;
  uint32_t m;
  uint32_t r;
} bcf_direct_merge_record_t;

/* A single logical owner can reside in its front and at most two backyard
 * buckets.  These are production profile capacities, not a stream-size
 * staging allowance: 51 + 2*35 is the largest fixed-profile bound. */
enum { BCF_RESTORE_FIXED_OWNER_LIMIT =
           BCF53_FRONT_CAPACITY + 2u * BCF53_BACK_CAPACITY };
_Static_assert(BCF36_FRONT_CAPACITY + 2u * BCF36_BACK_CAPACITY <=
                   BCF_RESTORE_FIXED_OWNER_LIMIT,
               "fixed restore scratch covers BCF36");
_Static_assert(BCF52T_FRONT_CAPACITY + 2u * BCF52T_BACK_CAPACITY <=
                   BCF_RESTORE_FIXED_OWNER_LIMIT,
               "fixed restore scratch covers BCF52T");

static bcf_err_t bcf_restore_sorted_fixed_owner(
    bcf_filter_t *target, const bcf_direct_merge_record_t *records,
    size_t count) {
  if (target == NULL || records == NULL || count == 0u ||
      count > BCF_RESTORE_FIXED_OWNER_LIMIT)
    return BCF_ERR_INVALID_PARAM;
  const uint32_t owner = records[0].f;
  if (owner >= target->num_front_buckets)
    return BCF_ERR_INTEGRITY;
  bcf_front_pair_t front[BCF_MAX_FRONT_CAPACITY] = {{0u, 0u}};
  const size_t front_count = count < target->cfg.front_capacity
                                 ? count : target->cfg.front_capacity;
  for (size_t i = 0u; i < count; ++i) {
    if (records[i].f != owner || records[i].m >= target->cfg.minibuckets ||
        (i != 0u && (records[i].m < records[i - 1u].m ||
         (records[i].m == records[i - 1u].m &&
          records[i].r < records[i - 1u].r))))
      return BCF_ERR_INTEGRITY;
    if (i < front_count)
      front[i] = (bcf_front_pair_t){.m = records[i].m, .r = records[i].r};
  }
  write_front_pairs_direct_impl(target, owner, front, front_count);
  for (size_t i = front_count; i < count; ++i) {
    bcf_err_t status = bcf_internal_insert_decoded(
        target, records[i].f, records[i].m, records[i].r);
    if (status == BCF_ERR_INVALID_PARAM)
      return BCF_ERR_INTEGRITY;
    if (status != BCF_OK)
      return status;
  }
  return BCF_OK;
}

bcf_err_t bcf_internal_restore_sorted_fixed(
    bcf_filter_t *target, bcf_internal_fixed_record_reader_fn reader,
    void *context, size_t count) {
  if (target == NULL || (count != 0u && reader == NULL) ||
      bcf_filter_count(target) != 0u)
    return BCF_ERR_INVALID_PARAM;
  bcf_direct_merge_record_t group[BCF_RESTORE_FIXED_OWNER_LIMIT];
  size_t group_count = 0u;
  uint32_t prior_owner = 0u, prior_m = 0u, prior_r = 0u;
  bool have_prior = false;
  for (size_t index = 0u; index < count; ++index) {
    uint64_t canonical = 0u;
    bcf_err_t status = reader(context, index, &canonical);
    if (status != BCF_OK)
      return status;
    uint32_t f = 0u, m = 0u, r = 0u;
    bcf_decode_fast(target, canonical, &f, &m, &r);
    if (f >= target->num_front_buckets || m >= target->cfg.minibuckets ||
        (have_prior && (f < prior_owner ||
         (f == prior_owner && (m < prior_m ||
          (m == prior_m && r < prior_r))))))
      return BCF_ERR_INTEGRITY;
    if (group_count != 0u && f != group[0].f) {
      status = bcf_restore_sorted_fixed_owner(target, group, group_count);
      if (status != BCF_OK)
        return status;
      group_count = 0u;
    }
    if (group_count == BCF_RESTORE_FIXED_OWNER_LIMIT)
      return BCF_ERR_FULL;
    group[group_count++] = (bcf_direct_merge_record_t){.f = f, .m = m, .r = r};
    prior_owner = f;
    prior_m = m;
    prior_r = r;
    have_prior = true;
  }
  if (group_count != 0u) {
    bcf_err_t status = bcf_restore_sorted_fixed_owner(target, group, group_count);
    if (status != BCF_OK)
      return status;
  }
  return bcf_filter_count(target) == count ? BCF_OK : BCF_ERR_INTEGRITY;
}

#ifdef DRAUGR_BCF_TESTING
/* Tentative declaration; the diagnostic section below owns the definition. */
static bcf_merge_tail_trace_t g_bcf_merge_tail_trace;
#endif

static int bcf_direct_merge_record_compare(const void *lhs, const void *rhs) {
  const bcf_direct_merge_record_t *a = lhs;
  const bcf_direct_merge_record_t *b = rhs;
  if (a->f != b->f)
    return a->f < b->f ? -1 : 1;
  if (a->m != b->m)
    return a->m < b->m ? -1 : 1;
  if (a->r != b->r)
    return a->r < b->r ? -1 : 1;
  return 0;
}

/* Order one source-front group for direct next-level output without invoking
 * a comparison sort.  Transformation confines every input group to exactly
 * two adjacent target fronts.  A stable radix pass on r, stable counting pass
 * on m, and final stable two-way f partition therefore yield (f,m,r) order.
 *
 * `workspace` has `count` record slots.  The supported geometry bounds M by
 * 256 metadata bits, so the counting table is fixed-size and stack-resident.
 * This is the streaming hot path; qsort remains only in the exceptional exact
 * backyard-assignment recovery, where tail order is not known in advance.
 *
 * Shuffled replay uses a fully ordered sequence for its seed. A
 * one-off AArch64 experiment found bounded insertion ordering only 1.4--1.9%
 * faster for BCF53/BCF52T, so they retain this predictable linear radix path.
 * BCF36's smaller groups saved 8--22% on Cortex-A720. A later paired Zen 5
 * PMU screen confirmed 9.5% fewer cycles at report load and no dense-state
 * regression, so the BCF36-only insertion leaf below is retained. Raw
 * one-off artifacts were kept in ignored local directories and are not part
 * of this checkout. */
static bool bcf_direct_merge_order_local(
    bcf_direct_merge_record_t *records, bcf_direct_merge_record_t *workspace,
    size_t count, uint32_t remainder_bits, uint32_t minibuckets,
    uint32_t source_front) {
  if (count < 2u)
    return true;
  if (records == NULL || workspace == NULL || remainder_bits == 0u ||
      remainder_bits > 32u || minibuckets == 0u || minibuckets > 256u ||
      source_front > (UINT32_MAX - 1u) / 2u)
    return false;

  /* BCF36 source groups are small enough that ordering the complete 15-bit
   * tuple directly avoids three counting/scatter passes. Keep the wider
   * BCF53/BCF52T groups on the linear radix path below. */
  if (minibuckets == bcf36_config.minibuckets) {
    for (size_t i = 1u; i < count; ++i) {
      const bcf_direct_merge_record_t item = records[i];
      size_t j = i;
      while (j != 0u) {
        const bcf_direct_merge_record_t *prior = &records[j - 1u];
        const bool less =
            item.f < prior->f ||
            (item.f == prior->f &&
             (item.m < prior->m ||
              (item.m == prior->m && item.r < prior->r)));
        if (!less)
          break;
        records[j] = *prior;
        --j;
      }
      records[j] = item;
    }
    return true;
  }

  bcf_direct_merge_record_t *src = records;
  bcf_direct_merge_record_t *dst = workspace;
  const uint32_t radix_passes = (remainder_bits + 7u) / 8u;
  size_t offsets[256];

  /* Least-significant-digit radix ordering makes r ascending. */
  for (uint32_t pass = 0u; pass < radix_passes; ++pass) {
    const uint32_t shift = pass * 8u;
    uint32_t digit_bits = remainder_bits - shift;
    if (digit_bits > 8u)
      digit_bits = 8u;
    const uint32_t digit_count = UINT32_C(1) << digit_bits;
    const uint32_t digit_mask = digit_count - 1u;
    memset(offsets, 0, (size_t)digit_count * sizeof(*offsets));
    for (size_t i = 0u; i < count; ++i)
      ++offsets[(src[i].r >> shift) & digit_mask];
    size_t next = 0u;
    for (uint32_t digit = 0u; digit < digit_count; ++digit) {
      size_t width = offsets[digit];
      offsets[digit] = next;
      next += width;
    }
    for (size_t i = 0u; i < count; ++i) {
      uint32_t digit = (src[i].r >> shift) & digit_mask;
      dst[offsets[digit]++] = src[i];
    }
    bcf_direct_merge_record_t *swap = src;
    src = dst;
    dst = swap;
  }

  /* Stable mini-bucket counting makes m primary while retaining r order. */
  memset(offsets, 0, (size_t)minibuckets * sizeof(*offsets));
  for (size_t i = 0u; i < count; ++i) {
    if (src[i].m >= minibuckets)
      return false;
    ++offsets[src[i].m];
  }
  size_t next = 0u;
  for (uint32_t m = 0u; m < minibuckets; ++m) {
    size_t width = offsets[m];
    offsets[m] = next;
    next += width;
  }
  for (size_t i = 0u; i < count; ++i)
    dst[offsets[src[i].m]++] = src[i];
  {
    bcf_direct_merge_record_t *swap = src;
    src = dst;
    dst = swap;
  }

  /* Only target fronts 2f and 2f+1 are legal for this source group. */
  const uint32_t first_front = 2u * source_front;
  const uint32_t second_front = first_front + 1u;
  size_t first_count = 0u;
  for (size_t i = 0u; i < count; ++i) {
    if (src[i].f == first_front)
      ++first_count;
    else if (src[i].f != second_front)
      return false;
  }
  size_t first = 0u;
  size_t second = first_count;
  for (size_t i = 0u; i < count; ++i) {
    if (src[i].f == first_front)
      dst[first++] = src[i];
    else
      dst[second++] = src[i];
  }
  if (first != first_count || second != count)
    return false;
  if (dst != records)
    memcpy(records, dst, count * sizeof(*records));
  return true;
}

/* Move one source-level tuple to the next level by borrowing the high
 * remainder bit for the doubled quotient space.  For a source front f,
 * t lies in [2*f*M, 2*(f+1)*M), hence the result belongs to exactly one of
 * the two corresponding output buckets 2*f or 2*f+1. */
static bool bcf_direct_merge_append_transformed(
    const bcf_filter_t *source, uint32_t f, uint32_t m, uint32_t r,
    bcf_direct_merge_record_t *records, size_t *count, size_t capacity) {
  if (*count >= capacity || source->cfg.rem_bits <= 1u ||
      m >= source->cfg.minibuckets)
    return false;
  uint32_t next_rem_bits = source->cfg.rem_bits - 1u;
  uint64_t t = UINT64_C(2) * ((uint64_t)f * source->cfg.minibuckets + m) +
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_MERGE_SPLIT)
               /* Sensitivity mutation for the bounded merge-refinement
                * proof: retain the wrong borrowed remainder bit. */
               ((r >> next_rem_bits) ^ UINT32_C(1));
#else
               (r >> next_rem_bits);
#endif
  records[*count] = (bcf_direct_merge_record_t){
      .f = (uint32_t)(t / source->cfg.minibuckets),
      .m = (uint32_t)(t % source->cfg.minibuckets),
      .r = r & ((UINT32_C(1) << next_rem_bits) - UINT32_C(1))};
  (*count)++;
  return true;
}

#ifdef DRAUGR_BCF_TESTING
bool bcf_test_direct_merge_transform_tuple(const bcf_config_t *cfg,
                                           uint32_t front, uint32_t minibucket,
                                           uint32_t remainder,
                                           uint32_t *next_front,
                                           uint32_t *next_minibucket,
                                           uint32_t *next_remainder) {
  if (cfg == NULL || next_front == NULL || next_minibucket == NULL ||
      next_remainder == NULL)
    return false;
  bcf_filter_t source = {.cfg = *cfg};
  bcf_direct_merge_record_t transformed;
  size_t count = 0u;
  if (!bcf_direct_merge_append_transformed(&source, front, minibucket,
                                           remainder, &transformed, &count,
                                           1u) ||
      count != 1u)
    return false;
  *next_front = transformed.f;
  *next_minibucket = transformed.m;
  *next_remainder = transformed.r;
  return true;
}
#endif

/* Collect the complete logical group owned by source front bucket f.  The
 * front contribution is contiguous.  Backyard contributions can occur only
 * in CRUMB(f)'s two candidate buckets; reconstructing f from each crumb
 * filters out neighboring groups sharing those physical buckets. */
static bool
bcf_direct_merge_collect_front(const bcf_filter_t *source, uint32_t f,
                               bcf_direct_merge_record_t *records,
                               size_t *count, size_t capacity) {
  const uint32_t M = source->cfg.minibuckets;
  const uint8_t *front_bucket =
      source->front_buckets + (size_t)f * source->front_bucket_bytes;
  const bcf_bucket_view_t front_view = bcf_bucket_view_load(
      bucket_meta_const(front_bucket, source->front_meta_bits),
      source->front_meta_bits);
  uint32_t front_count = front_view.count;
  if (front_count > source->cfg.front_capacity)
    return false;
  /* Walk the coherent two-word metadata view once. Calling the fully general
   * bounded bit extractor for every unary bit dominated direct-merge tuple
   * collection even though the complete metadata is already cache-resident. */
  uint32_t front_pos = 0u, front_m = 0u;
  for (uint32_t front_slot = 0u; front_slot < front_count; ++front_slot) {
    if (!bcf_meta_view_next_occupied(&front_view.metadata, &front_pos,
                                     &front_m) ||
        front_m >= M)
      return false;
    uint32_t r = front_read_element(
        front_bucket, source->front_meta_bits, front_slot,
        source->front_element_bits, source->front_data_bit_offset,
        source->front_bucket_bytes);
    if (!bcf_direct_merge_append_transformed(source, f, front_m, r, records,
                                             count, capacity))
      return false;
  }

  return true;
}

/* The older direct-merge experiment collects fronts and backyards together.
 * Keep that implementation independent of the front-only production
 * experiment so its benchmark/test modes remain a stable comparison. */
static bool
bcf_direct_merge_collect_front_group(const bcf_filter_t *source, uint32_t f,
                                     bcf_direct_merge_record_t *records,
                                     size_t *count, size_t capacity) {
  if (!bcf_direct_merge_collect_front(source, f, records, count, capacity))
    return false;

  const uint32_t M = source->cfg.minibuckets;
  uint32_t b0, b1, c0, c1;
  bcf_frontyard_to_backyard_hash(&source->cfg, f, source->scale, &b0, &b1, &c0,
                                 &c1);
  (void)c0;
  (void)c1;
  uint32_t choices[2] = {b0, b1};
  unsigned choice_count = b0 == b1 ? 1u : 2u;
  uint32_t rem_mask = (UINT32_C(1) << source->cfg.rem_bits) - UINT32_C(1);
  for (unsigned choice = 0; choice < choice_count; choice++) {
    uint32_t bidx = choices[choice];
    if (bidx >= source->num_back_buckets)
      return false;
    const uint8_t *back_bucket =
        source->back_buckets + (size_t)bidx * source->back_bucket_bytes;
    const bcf_bucket_view_t back_view = bcf_bucket_view_load(
        bucket_meta_const(back_bucket, source->back_meta_bits),
        source->back_meta_bits);
    uint32_t back_count = back_view.count;
    if (back_count > source->cfg.back_capacity)
      return false;
    uint32_t back_pos = 0u, back_m = 0u;
    for (uint32_t back_slot = 0u; back_slot < back_count; ++back_slot) {
      if (!bcf_meta_view_next_occupied(&back_view.metadata, &back_pos,
                                       &back_m) ||
          back_m >= M)
        return false;
      uint32_t elem = back_read_for_filter(source, back_bucket, back_slot);
      uint32_t recovered_f;
      if (!bcf_backyard_to_front_bucket_impl(
              source, bidx, elem >> source->cfg.rem_bits, &recovered_f))
        return false;
      if (recovered_f == f &&
          !bcf_direct_merge_append_transformed(source, f, back_m,
                                               elem & rem_mask, records, count,
                                               capacity))
        return false;
    }
  }
  return true;
}

typedef struct {
  size_t *offsets;
  bcf_direct_merge_record_t *records;
} bcf_direct_merge_owner_index_t;

static __attribute__((noinline)) void bcf_direct_merge_owner_index_dispose(
    bcf_direct_merge_owner_index_t *index) {
  free(index->records);
  free(index->offsets);
  *index = (bcf_direct_merge_owner_index_t){0};
}

/* Private exact-route workspace. Both sources are externally quiescent.
 * workspace is the still-inactive tail vector: finish and scatter one source
 * before reusing it for the other, and finish both before emitting any tail.
 * Descriptors retain SOURCE geometry until the existing local transform. */
static __attribute__((cold)) bcf_err_t bcf_direct_merge_owner_index_build(
    const bcf_filter_t *restrict source,
    bcf_direct_merge_record_t *restrict workspace, size_t workspace_count,
    bcf_direct_merge_owner_index_t *restrict index) {
  size_t count = 0u;
  for (uint32_t b = 0u; b < source->num_back_buckets; ++b) {
    const uint8_t *bucket = source->back_buckets +
        (size_t)b * source->back_bucket_bytes;
    const bcf_bucket_view_t view = bcf_bucket_view_load(
        bucket_meta_const(bucket, source->back_meta_bits), source->back_meta_bits);
    if (view.count > source->cfg.back_capacity ||
        view.count > workspace_count - count)
      return BCF_ERR_INTEGRITY;
    count += view.count;
  }
  /* An empty index needs no owner array and never forms a NULL+0 pointer. */
  if (count == 0u)
    return BCF_OK;
  assert(workspace != NULL); /* caller allocated workspace_count live slots */
  if ((uint64_t)source->num_front_buckets + 1u >
          SIZE_MAX / sizeof(*index->offsets) ||
      count > SIZE_MAX / sizeof(*index->records))
    return BCF_ERR_OVERFLOW;
  index->offsets = calloc((size_t)source->num_front_buckets + 1u,
                          sizeof(*index->offsets));
  index->records = malloc(count * sizeof(*index->records));
  if (index->offsets == NULL || index->records == NULL)
    return BCF_ERR_ALLOC;
  const uint32_t mask = (UINT32_C(1) << source->cfg.rem_bits) - 1u;
  size_t n = 0u;
  for (uint32_t b = 0u; b < source->num_back_buckets; ++b) {
    const uint8_t *bucket = source->back_buckets +
        (size_t)b * source->back_bucket_bytes;
    const bcf_bucket_view_t view = bcf_bucket_view_load(
        bucket_meta_const(bucket, source->back_meta_bits), source->back_meta_bits);
    uint32_t pos = 0u, mini = 0u;
    for (uint32_t slot = 0u; slot < view.count; ++slot) {
      uint32_t owner;
      const uint32_t element = back_read_for_filter(source, bucket, slot);
      if (n >= count ||
          !bcf_meta_view_next_occupied(&view.metadata, &pos, &mini) ||
          mini >= source->cfg.minibuckets ||
          !bcf_backyard_to_front_bucket_impl(
              source, b, element >> source->cfg.rem_bits, &owner))
        return BCF_ERR_INTEGRITY;
      workspace[n++] = (bcf_direct_merge_record_t){owner, mini, element & mask};
      ++index->offsets[owner + 1u];
    }
  }
  assert(n == count); /* identical quiescent metadata in both passes */
  for (uint32_t f = 0u; f < source->num_front_buckets; ++f)
    index->offsets[f + 1u] += index->offsets[f];
  /* Reuse starts as scatter cursors, then recover the immutable prefix sums
   * by shifting the completed cursors right. Every descriptor is copied once. */
  for (size_t i = 0u; i < count; ++i) {
    const uint32_t f = workspace[i].f;
    index->records[index->offsets[f]++] = workspace[i];
  }
  for (uint32_t f = source->num_front_buckets; f != 0u; --f)
    index->offsets[f] = index->offsets[f - 1u];
  index->offsets[0] = 0u;
  return BCF_OK;
}

static bool bcf_direct_merge_collect_indexed_group(
    const bcf_filter_t *source, uint32_t f,
    const bcf_direct_merge_owner_index_t *index,
    bcf_direct_merge_record_t *records, size_t *count, size_t capacity) {
  if (!bcf_direct_merge_collect_front(source, f, records, count, capacity))
    return false;
  if (index->offsets != NULL) {
    for (size_t i = index->offsets[f]; i < index->offsets[f + 1u]; ++i) {
      const bcf_direct_merge_record_t *record = &index->records[i];
      if (!bcf_direct_merge_append_transformed(source, f, record->m, record->r,
                                               records, count, capacity))
        return false;
    }
  }
  return true;
}

/* The direct-tail owner-grouping control documented below the generic growth
 * replay leaf also covered this relation-specific merge leaf.  It found no
 * material direct-merge gain, so preserve allocation-free physical order. */
static bcf_err_t
bcf_direct_merge_replay_backyards(const bcf_filter_t *source,
                                  bcf_filter_t *target) {
  const uint32_t M = source->cfg.minibuckets;
  const uint32_t rem_bits = source->cfg.rem_bits;
  const uint32_t rem_mask =
      (UINT32_C(1) << rem_bits) - UINT32_C(1);

  for (uint32_t b = 0u; b < source->num_back_buckets; ++b) {
    const uint8_t *bucket =
        source->back_buckets + (size_t)b * source->back_bucket_bytes;
    bcf_bucket_view_t view = bcf_bucket_view_load(
        bucket_meta_const(bucket, source->back_meta_bits),
        source->back_meta_bits);
    if (view.count > source->cfg.back_capacity)
      return BCF_ERR_INTEGRITY;

    uint32_t bit_pos = 0u, mini = 0u;
    for (uint32_t slot = 0u; slot < view.count; ++slot) {
      if (!bcf_meta_view_next_occupied(&view.metadata, &bit_pos, &mini) ||
          mini >= M)
        return BCF_ERR_INTEGRITY;
      uint32_t element = back_read_for_filter(source, bucket, slot);
      uint32_t front;
      if (!bcf_backyard_to_front_bucket_impl(
              source, b, element >> rem_bits, &front))
        return BCF_ERR_INTEGRITY;

      bcf_direct_merge_record_t transformed;
      size_t transformed_count = 0u;
      if (!bcf_direct_merge_append_transformed(
              source, front, mini, element & rem_mask, &transformed,
              &transformed_count, 1u) ||
          transformed_count != 1u)
        return BCF_ERR_INTEGRITY;
      bcf_err_t status = bcf_internal_insert_decoded(
          target, transformed.f, transformed.m, transformed.r);
      if (status == BCF_ERR_INVALID_PARAM)
        return BCF_ERR_INTEGRITY;
      if (status != BCF_OK)
        return status;
    }
  }
  return BCF_OK;
}

static bool
bcf_direct_merge_append_tail(bcf_direct_merge_record_t **tails, size_t *count,
                             size_t *capacity,
                             const bcf_direct_merge_record_t *record) {
  if (*count == *capacity) {
    size_t next = *capacity == 0 ? 64u : *capacity * 2u;
    if (next < *capacity || next > SIZE_MAX / sizeof(**tails))
      return false;
    void *grown = realloc(*tails, next * sizeof(**tails));
    if (grown == NULL)
      return false;
    *tails = grown;
    *capacity = next;
  }
  (*tails)[(*count)++] = *record;
  return true;
}

#include "bcf_merge_runs.inc"

static bcf_err_t merge_next_level_check(
    const bcf_filter_t *left, const bcf_filter_t *right,
    const bcf_filter_t *target) {
  if (left == NULL || right == NULL || target == NULL ||
      !bcf_filters_merge_compatible(left, right) ||
      left->cfg.front_capacity > BCF_MAX_FRONT_CAPACITY ||
      left->cfg.rem_bits <= 1u ||
      left->expansion_level == UINT8_MAX ||
      target->expansion_level != left->expansion_level + 1u ||
      target->base_num_front_buckets != left->base_num_front_buckets ||
      target->base_rem_bits != left->base_rem_bits ||
      target->num_front_buckets != 2u * left->num_front_buckets ||
      target->cfg.rem_bits + 1u != left->cfg.rem_bits ||
      bcf_filter_count(target) != 0u)
    return BCF_ERR_INVALID_PARAM;

#ifdef DRAUGR_BCF_TESTING
  bcf_err_t injected = (bcf_err_t)__atomic_exchange_n(
      &g_bcf_test_force_direct_front_merge_error, BCF_OK, __ATOMIC_RELAXED);
  if (injected != BCF_OK)
    return injected;
#endif

  bcf_config_t adjusted = left->cfg;
  adjusted.rem_bits--;
  if (!bcf_merge_cfg_compatible(&adjusted, &target->cfg))
    return BCF_ERR_INVALID_PARAM;

  return BCF_OK;
}

bcf_err_t bcf_internal_generation_merge_runs(
    const bcf_filter_t *left, const bcf_filter_t *right,
    bcf_filter_t *target) {
  bcf_err_t status = merge_next_level_check(left, right, target);
  if (status != BCF_OK)
    return status;
  if (!merge_runs_supported(left))
    return BCF_ERR_INVALID_PARAM;
  return merge_fixed_runs(left, right, target);
}

bcf_err_t bcf_internal_generation_merge_direct_fronts(
    const bcf_filter_t *left, const bcf_filter_t *right,
    bcf_filter_t *target) {
  enum { LOCAL_RECORDS = 2u * BCF_MAX_FRONT_CAPACITY };
  _Static_assert(BCF_MAX_FRONT_CAPACITY >= BCF36_FRONT_CAPACITY,
                 "direct merge scratch must cover BCF36");
  _Static_assert(BCF_MAX_FRONT_CAPACITY >= BCF52T_FRONT_CAPACITY,
                 "direct merge scratch must cover BCF52T");

  bcf_err_t status = merge_next_level_check(left, right, target);
  if (status != BCF_OK)
    return status;

  bcf_direct_merge_record_t records[LOCAL_RECORDS];
  bcf_direct_merge_record_t workspace[LOCAL_RECORDS];
  bcf_front_pair_t front[BCF_MAX_FRONT_CAPACITY];

  for (uint32_t source_front = 0u;
       source_front < left->num_front_buckets; ++source_front) {
    size_t count = 0u;
    if (!bcf_direct_merge_collect_front(left, source_front, records, &count,
                                        LOCAL_RECORDS) ||
        !bcf_direct_merge_collect_front(right, source_front, records, &count,
                                        LOCAL_RECORDS) ||
        !bcf_direct_merge_order_local(records, workspace, count,
                                      target->cfg.rem_bits,
                                      target->cfg.minibuckets, source_front))
      return BCF_ERR_INTEGRITY;

    size_t cursor = 0u;
    while (cursor < count) {
      const uint32_t target_front = records[cursor].f;
      size_t end = cursor + 1u;
      while (end < count && records[end].f == target_front)
        ++end;
      const size_t group_count = end - cursor;
      const size_t front_count =
          group_count < target->cfg.front_capacity
              ? group_count
              : target->cfg.front_capacity;
      for (size_t i = 0u; i < front_count; ++i) {
        front[i].m = records[cursor + i].m;
        front[i].r = records[cursor + i].r;
      }
      write_front_pairs_direct_impl(target, target_front, front, front_count);

      for (size_t i = front_count; i < group_count; ++i) {
        bcf_err_t status = bcf_internal_insert_decoded(
            target, records[cursor + i].f, records[cursor + i].m,
            records[cursor + i].r);
        if (status == BCF_ERR_INVALID_PARAM)
          return BCF_ERR_INTEGRITY;
        if (status != BCF_OK)
          return status;
      }
      cursor = end;
    }
  }

  status = bcf_direct_merge_replay_backyards(left, target);
  if (status == BCF_OK)
    status = bcf_direct_merge_replay_backyards(right, target);
  return status;
}

/* Transform a source tuple directly to an arbitrary later generation.  The
 * one-level relation is applied in registers, never through an intermediate
 * candidate: that keeps skipped-level growth transactional with respect to
 * the committed source generation. */
static bool bcf_direct_growth_transform_tuple(
    const bcf_filter_t *source, uint32_t delta, uint32_t source_front,
    uint32_t source_mini, uint32_t source_remainder,
    bcf_direct_merge_record_t *out) {
  if (source == NULL || out == NULL || source_mini >= source->cfg.minibuckets ||
      delta >= source->cfg.rem_bits || delta >= 32u)
    return false;
  uint32_t front = source_front;
  uint32_t mini = source_mini;
  uint32_t remainder = source_remainder;
  uint32_t bits = source->cfg.rem_bits;
  for (uint32_t step = 0u; step < delta; ++step) {
    if (bits <= 1u)
      return false;
    uint32_t transferred = remainder >> (bits - 1u);
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_SPARSE_TRANSFORM)
    /* Sensitivity control for the sparse-stream proof.  Choosing the other
     * borrowed bit changes the transformed canonical identity. */
    transferred ^= UINT32_C(1);
#endif
    uint64_t ordinal =
        UINT64_C(2) * ((uint64_t)front * source->cfg.minibuckets + mini) +
        transferred;
    front = (uint32_t)(ordinal / source->cfg.minibuckets);
    mini = (uint32_t)(ordinal % source->cfg.minibuckets);
    remainder &= (UINT32_C(1) << (bits - 1u)) - UINT32_C(1);
    --bits;
  }
  *out = (bcf_direct_merge_record_t){.f = front, .m = mini, .r = remainder};
  return true;
}

#ifdef DRAUGR_BCF_TESTING
bool bcf_test_direct_growth_transform_tuple(
    const bcf_config_t *cfg, uint32_t delta, uint32_t front,
    uint32_t minibucket, uint32_t remainder, uint32_t *target_front,
    uint32_t *target_minibucket, uint32_t *target_remainder) {
  if (cfg == NULL || target_front == NULL || target_minibucket == NULL ||
      target_remainder == NULL)
    return false;
  bcf_filter_t source = {.cfg = *cfg};
  bcf_direct_merge_record_t transformed;
  if (!bcf_direct_growth_transform_tuple(&source, delta, front, minibucket,
                                         remainder, &transformed))
    return false;
  *target_front = transformed.f;
  *target_minibucket = transformed.m;
  *target_remainder = transformed.r;
  return true;
}
#endif

static bool bcf_direct_growth_collect_front(
    const bcf_filter_t *source, uint32_t source_front, uint32_t delta,
    bcf_direct_merge_record_t *records, size_t *count, size_t capacity) {
  if (source == NULL || records == NULL || count == NULL ||
      source_front >= source->num_front_buckets)
    return false;
  const uint8_t *bucket = source->front_buckets +
      (size_t)source_front * source->front_bucket_bytes;
  const uint8_t *meta = bucket_meta_const(bucket, source->front_meta_bits);
  const uint32_t M = source->cfg.minibuckets;
  const uint32_t front_count =
      bucket_count(bucket, source->front_meta_bits, M);
  if (front_count > source->cfg.front_capacity || front_count > capacity)
    return false;
  uint32_t slots = 0u, zeros = 0u;
  for (uint32_t pos = 0u;
       pos < source->front_meta_bits && zeros < M; ++pos) {
    if (bits_get(meta, pos, 1u, source->front_meta_bits) == 0u) {
      ++zeros;
      continue;
    }
    if (slots >= front_count || *count >= capacity)
      return false;
    uint32_t mini = pos - slots;
    if (mini >= M)
      return false;
    uint32_t remainder = front_read_element(
        bucket, source->front_meta_bits, slots, source->front_element_bits,
        source->front_data_bit_offset, source->front_bucket_bytes);
    if (!bcf_direct_growth_transform_tuple(source, delta, source_front, mini,
                                           remainder, &records[*count]))
      return false;
    ++*count;
    ++slots;
  }
  return zeros == M && slots == front_count;
}

static bool bcf_direct_growth_record_less(
    const bcf_direct_merge_record_t *left,
    const bcf_direct_merge_record_t *right) {
  return left->f < right->f ||
      (left->f == right->f &&
       (left->m < right->m ||
        (left->m == right->m && left->r < right->r)));
}

static void bcf_direct_growth_sort(bcf_direct_merge_record_t *records,
                                   size_t count) {
  for (size_t i = 1u; i < count; ++i) {
    bcf_direct_merge_record_t item = records[i];
    size_t j = i;
    while (j != 0u && bcf_direct_growth_record_less(&item, &records[j - 1u])) {
      records[j] = records[j - 1u];
      --j;
    }
    records[j] = item;
  }
}

/*
 * One-off Cortex-A720 direct-reconstruction qualification compared this
 * physical source order with complete stable destination-owner grouping.
 * At 8K fronts, BCF53 growth changed inclusive cycles by +0.2%, raised L1D
 * refills 45%, and required 7.6 MiB scratch; BCF36/BCF52T and direct merges
 * likewise had no material gain.  The global ceiling missed the 5% bar, so
 * bounded windows, owner sorting, and delayed spill were not pursued.
 * Physical order needs no scratch and remains the reference replay order.
 * Raw tail-locality artifacts were kept in an ignored local directory and
 * are not retained in this checkout.
 */
static bcf_err_t bcf_direct_growth_replay_backyards(
    const bcf_filter_t *source, bcf_filter_t *target, uint32_t delta) {
  const uint32_t M = source->cfg.minibuckets;
  const uint32_t rem_bits = source->cfg.rem_bits;
  const uint32_t rem_mask = (UINT32_C(1) << rem_bits) - UINT32_C(1);
  for (uint32_t back = 0u; back < source->num_back_buckets; ++back) {
    const uint8_t *bucket = source->back_buckets +
        (size_t)back * source->back_bucket_bytes;
    bcf_bucket_view_t view = bcf_bucket_view_load(
        bucket_meta_const(bucket, source->back_meta_bits),
        source->back_meta_bits);
    if (view.count > source->cfg.back_capacity)
      return BCF_ERR_INTEGRITY;
    uint32_t bit_pos = 0u, mini = 0u;
    for (uint32_t slot = 0u; slot < view.count; ++slot) {
      if (!bcf_meta_view_next_occupied(&view.metadata, &bit_pos, &mini) ||
          mini >= M)
        return BCF_ERR_INTEGRITY;
      uint32_t element = back_read_for_filter(source, bucket, slot);
      uint32_t owner = 0u;
      if (!bcf_backyard_to_front_bucket_impl(
              source, back, element >> rem_bits, &owner))
        return BCF_ERR_INTEGRITY;
      bcf_direct_merge_record_t transformed;
      if (!bcf_direct_growth_transform_tuple(source, delta, owner, mini,
                                             element & rem_mask, &transformed))
        return BCF_ERR_INTEGRITY;
      bcf_err_t status = bcf_internal_insert_decoded(
          target, transformed.f, transformed.m, transformed.r);
      if (status == BCF_ERR_INVALID_PARAM)
        return BCF_ERR_INTEGRITY;
      if (status != BCF_OK)
        return status;
    }
  }
  return BCF_OK;
}

/* A source front maps to a disjoint target-front range.  Directly encoding
 * those records removes point insertion from the common case; replaying each
 * physical source backyard exactly once leaves shared two-choice placement
 * and prefix repair to the established insertion implementation. */
bcf_err_t bcf_internal_generation_migrate_direct(const bcf_filter_t *source,
                                                 bcf_filter_t *target) {
  enum { LOCAL_RECORDS = BCF_MAX_FRONT_CAPACITY };
  if (source == NULL || target == NULL || source == target ||
      source->base_num_front_buckets != target->base_num_front_buckets ||
      source->base_rem_bits != target->base_rem_bits ||
      source->expansion_level >= target->expansion_level ||
      bcf_filter_count(target) != 0u)
    return BCF_ERR_INVALID_PARAM;
  /* The retained builder uses uint32_t bucket ordinals and one fixed-size
   * front scratch array.  These are fast-path representation limits, not a
   * statement about whether canonical replay can represent this generation. */
  if (source->num_front_buckets > UINT32_MAX ||
      target->num_front_buckets > UINT32_MAX ||
      source->num_back_buckets > UINT32_MAX ||
      source->cfg.front_capacity > LOCAL_RECORDS)
    return BCF_ERR_FULL;
#ifdef DRAUGR_BCF_TESTING
  /* Keep the established replay-ordinal fault contract meaningful when the
   * managed controller tries direct construction first. */
  if (g_bcf_test_generation_migrate_ordinal != 0u)
    return BCF_ERR_FULL;
#endif
  const uint32_t delta = target->expansion_level - source->expansion_level;
  if (delta >= 32u || delta >= source->cfg.rem_bits ||
      target->cfg.rem_bits + delta != source->cfg.rem_bits ||
      source->num_front_buckets > (UINT64_MAX >> delta) ||
      target->num_front_buckets != (source->num_front_buckets << delta))
    return BCF_ERR_FULL;
  bcf_config_t adjusted = source->cfg;
  adjusted.rem_bits = target->cfg.rem_bits;
  if (!bcf_merge_cfg_compatible(&adjusted, &target->cfg))
    return BCF_ERR_INVALID_PARAM;

  const size_t expected = bcf_filter_count(source);
  bcf_direct_merge_record_t records[LOCAL_RECORDS];
  bcf_front_pair_t pairs[LOCAL_RECORDS];
  for (uint32_t source_front = 0u;
       source_front < source->num_front_buckets; ++source_front) {
    size_t count = 0u;
    if (!bcf_direct_growth_collect_front(source, source_front, delta, records,
                                         &count, LOCAL_RECORDS))
      return BCF_ERR_INTEGRITY;
    bcf_direct_growth_sort(records, count);
    for (size_t cursor = 0u; cursor < count;) {
      const uint32_t target_front = records[cursor].f;
      size_t end = cursor + 1u;
      while (end < count && records[end].f == target_front)
        ++end;
      if (target_front >= target->num_front_buckets ||
          end - cursor > target->cfg.front_capacity)
        return BCF_ERR_INTEGRITY;
      for (size_t i = cursor; i < end; ++i)
        pairs[i - cursor] =
            (bcf_front_pair_t){.m = records[i].m, .r = records[i].r};
      write_front_pairs_direct_impl(target, target_front, pairs, end - cursor);
      cursor = end;
    }
  }
  bcf_err_t status =
      bcf_direct_growth_replay_backyards(source, target, delta);
  if (status != BCF_OK)
    return status;
  return bcf_filter_count(target) == expected ? BCF_OK : BCF_ERR_INTEGRITY;
}

/* One iterator slot is one nonempty target-front contribution from one
 * source front.  Source-front target ranges are ordered and disjoint, so a
 * bounded transformed source front is sufficient to emit a monotone sparse
 * stream without allocating one entry per target front. */
typedef struct {
  const bcf_filter_t *source;
  uint32_t delta;
  uint32_t next_source_front;
  size_t count;
  size_t cursor;
  bcf_direct_merge_record_t records[BCF_MAX_FRONT_CAPACITY];
} bcf_sparse_front_iter_t;

typedef struct {
  uint32_t target_front;
  size_t count;
  bcf_direct_merge_record_t records[BCF_MAX_FRONT_CAPACITY];
} bcf_sparse_front_group_t;

static bool bcf_sparse_front_iter_next(bcf_sparse_front_iter_t *iter,
                                       bcf_sparse_front_group_t *out,
                                       bcf_err_t *error) {
  if (error == NULL || iter == NULL || out == NULL || iter->source == NULL) {
    if (error != NULL)
      *error = BCF_ERR_INVALID_PARAM;
    return false;
  }
  *error = BCF_OK;
  for (;;) {
    if (iter->cursor < iter->count) {
      const size_t begin = iter->cursor;
      const uint32_t target_front = iter->records[begin].f;
      size_t end = begin + 1u;
      while (end < iter->count && iter->records[end].f == target_front)
        ++end;
      if (end - begin > BCF_MAX_FRONT_CAPACITY) {
        *error = BCF_ERR_INTEGRITY;
        return false;
      }
      *out = (bcf_sparse_front_group_t){.target_front = target_front,
                                         .count = end - begin};
      memcpy(out->records, &iter->records[begin],
             out->count * sizeof(*out->records));
      iter->cursor = end;
      return true;
    }
    if (iter->next_source_front >= iter->source->num_front_buckets)
      return false;
    iter->count = 0u;
    iter->cursor = 0u;
    if (!bcf_direct_growth_collect_front(
            iter->source, iter->next_source_front++, iter->delta,
            iter->records, &iter->count, BCF_MAX_FRONT_CAPACITY)) {
      *error = BCF_ERR_INTEGRITY;
      return false;
    }
    bcf_direct_growth_sort(iter->records, iter->count);
  }
}

static bool bcf_sparse_target_compatible(const bcf_filter_t *source,
                                         const bcf_filter_t *target,
                                         uint32_t *delta) {
  if (source == NULL || target == NULL || delta == NULL ||
      source->base_num_front_buckets != target->base_num_front_buckets ||
      source->base_rem_bits != target->base_rem_bits ||
      source->expansion_level > target->expansion_level ||
      source->num_front_buckets > UINT32_MAX ||
      source->num_back_buckets > UINT32_MAX ||
      target->num_front_buckets > UINT32_MAX ||
      source->cfg.front_capacity > BCF_MAX_FRONT_CAPACITY)
    return false;
  *delta = target->expansion_level - source->expansion_level;
  if (*delta >= source->cfg.rem_bits || *delta >= 32u ||
      source->num_front_buckets > (UINT64_MAX >> *delta) ||
      target->num_front_buckets != (source->num_front_buckets << *delta))
    return false;
  bcf_config_t adjusted = source->cfg;
  adjusted.rem_bits = target->cfg.rem_bits;
  return bcf_merge_cfg_compatible(&adjusted, &target->cfg);
}

/* Each equal-level parent contributes to at most 16 consecutive children.
 * Counts fit in a byte because a child can own at most k+2b copies. */
enum { MANY_FIXED_LIMIT = BCF_MAX_FRONT_CAPACITY + 2 * BCF53_BACK_CAPACITY };
typedef struct {
  uint16_t value[MANY_FIXED_LIMIT];
  uint8_t mini[MANY_FIXED_LIMIT], count;
} many_fixed_child_t;

static inline bool many_fixed_add(many_fixed_child_t *children, unsigned M,
                                  unsigned delta, unsigned width,
                                  unsigned mini, uint32_t remainder) {
  unsigned u = (mini << delta) + (remainder >> width);
  unsigned child = M == 36 ? u / 36 : M == 53 ? u / 53 : u / 52;
  many_fixed_child_t *c = &children[child];
  if (c->count == MANY_FIXED_LIMIT)
    return false;
  c->mini[c->count] = (uint8_t)(u - child * M);
  c->value[c->count++] = (uint16_t)(remainder & ((1u << width) - 1));
  return true;
}

static bcf_err_t many_fixed_write(bcf_filter_t *out, uint32_t f,
                                   const many_fixed_child_t *c,
                                   merge_run_tail_t *tail) {
  uint8_t offsets[BCF53_M] = {0};
  uint32_t values[MANY_FIXED_LIMIT];
  bcf_front_pair_t pairs[BCF_MAX_FRONT_CAPACITY];
  unsigned M = out->cfg.minibuckets;
  for (unsigned i = 0; i < c->count; ++i)
    ++offsets[c->mini[i]];
  unsigned end = 0;
  for (unsigned m = 0; m < M; ++m) {
    unsigned n = offsets[m];
    offsets[m] = (uint8_t)end;
    end += n;
  }
  if (c->count <= out->cfg.front_capacity) {
    for (unsigned i = 0; i < c->count; ++i) {
      unsigned mini = c->mini[i];
      pairs[offsets[mini]++] = (bcf_front_pair_t){mini, c->value[i]};
    }
    write_front_pairs_direct_impl(out, f, pairs, c->count);
    return BCF_OK;
  }
  for (unsigned i = 0; i < c->count; ++i)
    values[offsets[c->mini[i]]++] = c->value[i];
  unsigned k = out->cfg.front_capacity, i = 0;
  for (unsigned m = 0; m < M; ++m) {
    if (i < k && k < offsets[m])
      merge_run_select(values + i, offsets[m] - i, k - i, 1u << (out->cfg.rem_bits - 1));
    for (; i < offsets[m]; ++i) {
      if (i < k)
        pairs[i] = (bcf_front_pair_t){m, values[i]};
      else {
        bcf_direct_merge_record_t spill = {f, m, values[i]};
        if (!bcf_direct_merge_append_tail(&tail->records, &tail->count,
                                           &tail->capacity, &spill))
          return BCF_ERR_ALLOC;
      }
    }
  }
  write_front_pairs_direct_impl(out, f, pairs, i < k ? i : k);
  return BCF_OK;
}

bcf_err_t bcf_internal_merge_many(const bcf_filter_t *const *inputs, unsigned n,
                                  bcf_filter_t *out) {
  if (!inputs || n < 2 || n > 16 || !out || bcf_filter_count(out))
    return BCF_ERR_INVALID_PARAM;
  const unsigned M = out->cfg.minibuckets, width = out->cfg.rem_bits;
  if ((M != 36 && M != 52 && M != 53) || !width || width > 16)
    return BCF_ERR_INVALID_PARAM;
  uint32_t delta = 0;
  for (unsigned j = 0; j < n; ++j) {
    const bcf_filter_t *s = inputs[j];
    if (s == out || !bcf_sparse_target_compatible(s, out, &delta) ||
        delta > 4 || !merge_runs_supported(s) ||
        s->expansion_level != inputs[0]->expansion_level)
      return BCF_ERR_INVALID_PARAM;
  }
  merge_source_cache_t cache[16] = {0};
  merge_run_tail_t tail = {0};
  bcf_err_t status = BCF_OK;
  for (uint32_t p = 0; p < inputs[0]->num_front_buckets; ++p) {
    many_fixed_child_t children[16];
    for (unsigned i = 0; i < (1u << delta); ++i)
      children[i].count = 0;
    for (unsigned j = 0; j < n; ++j) {
      const bcf_filter_t *s = inputs[j];
      merge_sources_t src = {0};
      status = merge_run_open(s, p, &src, 0, &cache[j]);
      if (status != BCF_OK)
        goto done;
      const merge_front_t *front = &src.front[0];
      uint32_t slot = 0;
      for (unsigned w = 0; w < 2; ++w) {
        uint64_t bits = w ? front->meta.hi : front->meta.lo;
        for (; bits; bits &= bits - 1) {
          uint32_t m = 64 * w + (unsigned)__builtin_ctzll(bits) - slot;
          uint32_t r = front_read_element(front->bucket, s->front_meta_bits, slot++,
              s->front_element_bits, s->front_data_bit_offset, s->front_bucket_bytes);
          if (!many_fixed_add(children, M, delta, width, m, r)) {
            status = BCF_ERR_FULL;
            goto done;
          }
        }
      }
      for (unsigned i = 0; i < src.backs; ++i) {
        const merge_back_t *b = &src.back[i];
        for (uint64_t mask = b->slots; mask; mask &= mask - 1) {
          unsigned k = (unsigned)__builtin_ctzll(mask);
          if (!many_fixed_add(children, M, delta, width, b->image->minis[k],
                              b->image->values[k])) {
            status = BCF_ERR_FULL;
            goto done;
          }
        }
      }
    }
    for (unsigned i = 0; i < (1u << delta); ++i) {
      if (!children[i].count)
        continue;
      status = many_fixed_write(out, (p << delta) + i, &children[i], &tail);
      if (status != BCF_OK)
        goto done;
    }
  }
  if (tail.count)
    status = merge_place_runs(out, &tail);
done:
  for (unsigned j = 0; j < n; ++j)
    free(cache[j].images);
  free(tail.records);
  return status;
}

static bcf_err_t bcf_sparse_write_group(
    bcf_filter_t *target, const bcf_direct_merge_record_t *records,
    size_t count, bcf_front_pair_t front[BCF_MAX_FRONT_CAPACITY]) {
  if (target == NULL || records == NULL || front == NULL || count == 0u ||
      count > 2u * BCF_MAX_FRONT_CAPACITY)
    return BCF_ERR_INVALID_PARAM;
  const uint32_t target_front = records[0].f;
  if (target_front >= target->num_front_buckets ||
      bucket_count(target->front_buckets +
                       (size_t)target_front * target->front_bucket_bytes,
                   target->front_meta_bits, target->cfg.minibuckets) != 0u)
    return BCF_ERR_INTEGRITY;
  for (size_t i = 0u; i < count; ++i) {
    if (records[i].f != target_front ||
        records[i].m >= target->cfg.minibuckets)
      return BCF_ERR_INTEGRITY;
  }
  const size_t front_count = count < target->cfg.front_capacity
                                 ? count : target->cfg.front_capacity;
  for (size_t i = 0u; i < front_count; ++i)
    front[i] = (bcf_front_pair_t){.m = records[i].m, .r = records[i].r};
  write_front_pairs_direct_impl(target, target_front, front, front_count);
  for (size_t i = front_count; i < count; ++i) {
    bcf_err_t status = bcf_internal_insert_decoded(
        target, records[i].f, records[i].m, records[i].r);
    if (status == BCF_ERR_INVALID_PARAM)
      return BCF_ERR_INTEGRITY;
    if (status != BCF_OK)
      return status;
  }
  return BCF_OK;
}

/* Generalized arbitrary-level merge. It shares tuple transformation and
 * direct bucket writers with growth while leaving current relation-specific
 * merge code intact where PMU evidence favored it. A group spill is replayed
 * immediately; source backyards wait until every direct front has been
 * written, because a backyard record may belong before a later boundary. */
bcf_err_t bcf_internal_generation_merge_direct_sparse(
    const bcf_filter_t *left, const bcf_filter_t *right,
    bcf_filter_t *target) {
  if (left == NULL || right == NULL || target == NULL || target == left ||
      target == right ||
      left->base_num_front_buckets != right->base_num_front_buckets ||
      left->base_rem_bits != right->base_rem_bits ||
      bcf_filter_count(target) != 0u)
    return BCF_ERR_INVALID_PARAM;
#ifdef DRAUGR_BCF_TESTING
  /* Exercise the same-target replay fallback for both retained direct merge
   * shapes. The controller consumes this as a retryable construction reject. */
  bcf_err_t injected = (bcf_err_t)__atomic_exchange_n(
      &g_bcf_test_force_direct_front_merge_error, BCF_OK, __ATOMIC_RELAXED);
  if (injected != BCF_OK)
    return injected;
#endif
  uint32_t left_delta = 0u, right_delta = 0u;
  if (!bcf_sparse_target_compatible(left, target, &left_delta) ||
      !bcf_sparse_target_compatible(right, target, &right_delta))
    return BCF_ERR_FULL;
  size_t expected = bcf_filter_count(left);
  const size_t right_count = bcf_filter_count(right);
  if (right_count > SIZE_MAX - expected)
    return BCF_ERR_OVERFLOW;
  expected += right_count;
  bcf_sparse_front_iter_t left_iter = {.source = left, .delta = left_delta};
  bcf_sparse_front_iter_t right_iter = {.source = right, .delta = right_delta};
  bcf_sparse_front_group_t left_group = {0}, right_group = {0};
  bcf_err_t status = BCF_OK;
  bool have_left = bcf_sparse_front_iter_next(&left_iter, &left_group, &status);
  if (status != BCF_OK)
    return status;
  bool have_right =
      bcf_sparse_front_iter_next(&right_iter, &right_group, &status);
  if (status != BCF_OK)
    return status;
  bcf_direct_merge_record_t merged[2u * BCF_MAX_FRONT_CAPACITY];
  bcf_front_pair_t front[BCF_MAX_FRONT_CAPACITY];
  while (have_left || have_right) {
    const bool take_left = have_left &&
        (!have_right || left_group.target_front < right_group.target_front);
    const bool take_right = have_right &&
        (!have_left || right_group.target_front < left_group.target_front);
    size_t count = 0u;
    if (take_left) {
      memcpy(merged, left_group.records,
             left_group.count * sizeof(*merged));
      count = left_group.count;
      have_left = bcf_sparse_front_iter_next(&left_iter, &left_group, &status);
    } else if (take_right) {
      memcpy(merged, right_group.records,
             right_group.count * sizeof(*merged));
      count = right_group.count;
      have_right =
          bcf_sparse_front_iter_next(&right_iter, &right_group, &status);
    } else {
      if (left_group.target_front != right_group.target_front ||
          left_group.count + right_group.count >
              2u * BCF_MAX_FRONT_CAPACITY)
        return BCF_ERR_INTEGRITY;
      memcpy(merged, left_group.records,
             left_group.count * sizeof(*merged));
      memcpy(merged + left_group.count, right_group.records,
             right_group.count * sizeof(*merged));
      count = left_group.count + right_group.count;
      bcf_direct_growth_sort(merged, count);
      have_left = bcf_sparse_front_iter_next(&left_iter, &left_group, &status);
      if (status == BCF_OK)
        have_right =
            bcf_sparse_front_iter_next(&right_iter, &right_group, &status);
    }
    if (status != BCF_OK)
      return status;
    status = bcf_sparse_write_group(target, merged, count, front);
    if (status != BCF_OK)
      return status;
  }
  status = bcf_direct_growth_replay_backyards(left, target, left_delta);
  if (status == BCF_OK)
    status = bcf_direct_growth_replay_backyards(right, target, right_delta);
  if (status != BCF_OK)
    return status;
  return bcf_filter_count(target) == expected ? BCF_OK : BCF_ERR_INTEGRITY;
}

static uint64_t bcf_direct_merge_mix(uint64_t value) {
  value ^= value >> 30;
  value *= UINT64_C(0xbf58476d1ce4e5b9);
  value ^= value >> 27;
  value *= UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31);
}

static uint64_t bcf_direct_merge_seed(const bcf_filter_t *out,
                                      const bcf_direct_merge_record_t *records,
                                      size_t count) {
  /* Records are sorted before hashing, so the seed depends only on the
   * canonical union (including duplicate multiplicity), not source order. */
  uint64_t seed = bcf_direct_merge_mix(
      ((uint64_t)out->cfg.minibuckets << 32) ^ out->num_front_buckets ^
      ((uint64_t)out->cfg.rem_bits << 56) ^ count);
  for (size_t i = 0; i < count; i++) {
    uint64_t tuple = ((uint64_t)records[i].f << 32) ^
                     ((uint64_t)records[i].m << 24) ^ records[i].r;
    seed = bcf_direct_merge_mix(seed ^ bcf_direct_merge_mix(tuple + i));
  }
  return seed;
}

static void bcf_direct_merge_shuffle(bcf_direct_merge_record_t *records,
                                     size_t count, uint64_t seed) {
  for (size_t i = count; i > 1; i--) {
    seed += UINT64_C(0x9e3779b97f4a7c15);
    uint64_t random = bcf_direct_merge_mix(seed);
    size_t j = (size_t)(random % i);
    bcf_direct_merge_record_t tmp = records[i - 1u];
    records[i - 1u] = records[j];
    records[j] = tmp;
  }
}

/* Failure-only exact placement for a staged backyard tail. The normal merge
 * follows Algorithm 2's cheaper minimum-of-two replay; if that greedy order
 * paints itself into a corner, solve the underlying two-choice capacity
 * problem and replay the resulting assignment. A one-time CPU4 AMD 9600X
 * PMU attribution at 8K fronts (five paired seeds) put flow at about 3% of
 * dense ordered merge cycles, full tuple sorting at 5--6%, and exact encoding
 * at 8--10%; owner-local reconstruction dominated at 79--80%. Bulk encoding
 * needs a coordinated ownership/grouping design, not a flow-only rewrite. */
static bool bcf_direct_merge_place_exact(bcf_filter_t *out,
                                         bcf_direct_merge_record_t *tails,
                                         size_t tail_count) {
  if (tail_count == 0)
    return true;

  qsort(tails, tail_count, sizeof(*tails), bcf_direct_merge_record_compare);
  size_t groups = 1;
  for (size_t i = 1; i < tail_count; i++)
    if (tails[i].f != tails[i - 1u].f)
      groups++;

  if (groups > SIZE_MAX / sizeof(size_t) ||
      groups > SIZE_MAX / sizeof(uint32_t))
    return false;
  size_t *demand = calloc(groups, sizeof(*demand));
  size_t *take0 = calloc(groups, sizeof(*take0));
  uint32_t *choice0 = calloc(groups, sizeof(*choice0));
  uint32_t *choice1 = calloc(groups, sizeof(*choice1));
  if (demand == NULL || take0 == NULL || choice0 == NULL || choice1 == NULL) {
    free(choice1);
    free(choice0);
    free(take0);
    free(demand);
    return false;
  }

  size_t cursor = 0;
  for (size_t g = 0; g < groups; g++) {
    size_t end = cursor + 1u;
    while (end < tail_count && tails[end].f == tails[cursor].f)
      end++;
    uint32_t c0, c1;
    bcf_frontyard_to_backyard_hash(&out->cfg, tails[cursor].f, out->scale,
                                   &choice0[g], &choice1[g], &c0, &c1);
    (void)c0;
    (void)c1;
    demand[g] = end - cursor;
    cursor = end;
  }

  bcf_merge_assign_stats_t stats;
  bcf_merge_assign_status_t status = bcf_solve_two_choice_assignment(
      groups, (size_t)out->num_back_buckets, out->cfg.back_capacity, demand,
      choice0, choice1, take0, &stats);
  bool ok = status == BCF_MERGE_ASSIGN_OK;
  if (ok) {
    memset(out->back_buckets, 0, out->back_allocation_bytes);
    cursor = 0;
    for (size_t g = 0; g < groups && ok; g++) {
      for (size_t i = 0; i < demand[g]; i++) {
        const bcf_direct_merge_record_t *record = &tails[cursor + i];
        uint32_t choice = i < take0[g] ? 0u : 1u;
        ok = insert_to_backyard_choice(out, record->f, record->m, record->r,
                                       choice);
        if (!ok)
          break;
      }
      cursor += demand[g];
    }
  }

  free(choice1);
  free(choice0);
  free(take0);
  free(demand);
  return ok;
}

/* Direct next-level merge derived from the paper's expansion transform.
 * Each corresponding pair of source front buckets is decoded locally and
 * repartitioned into its two output buckets.  The transform performs
 *   t=2*(f*M+m)+high_bit(r), f'=t/M, m'=t%M, r'=low_bits(r).
 * Ordered fixed profiles recover complete source runs and assign the
 * active tail exactly. Shuffled expansion and nonstandard internal layouts
 * retain their existing construction and fallback paths. */
static bcf_filter_t *
bcf_filter_merge_direct_next_level(const bcf_filter_t *a, const bcf_filter_t *b,
                                   bool randomized_backyard,
                                   bcf_err_t *error_out) {
  if (error_out != NULL)
    *error_out = BCF_ERR_INVALID_PARAM;
#ifdef DRAUGR_BCF_TESTING
  if (randomized_backyard) {
    bcf_test_reset_merge_tail_trace();
  }
#endif
  if (a == NULL || (b != NULL && !bcf_filters_merge_compatible(a, b)))
    return NULL;
  if (error_out != NULL)
    *error_out = BCF_ERR_INTEGRITY;
#ifdef DRAUGR_BCF_TESTING
  if (!bcf_filter_validate(a) || (b != NULL && !bcf_filter_validate(b)))
    return NULL;
#endif
  if (!randomized_backyard && b != NULL && merge_runs_supported(a)) {
    bcf_err_t status;
    bcf_filter_t *candidate = bcf_create_next_level(a, &status);
    if (candidate) {
      status = bcf_internal_generation_merge_runs(a, b, candidate);
#ifdef DRAUGR_BCF_TESTING
      if (status == BCF_OK &&
          (!bcf_filter_validate(candidate) ||
           bcf_filter_count(candidate) != bcf_filter_count(a) + bcf_filter_count(b)))
        status = BCF_ERR_INTEGRITY;
#endif
      if (status != BCF_OK) {
        bcf_internal_configured_destroy(candidate);
        candidate = NULL;
      }
    }
    if (error_out)
      *error_out = status;
    return candidate;
  }

  /* The direct transform already streams every source bucket. Reserve its
   * worst-case tail once rather than repeatedly reallocating an unknown tail
   * while the hot front loop is running. */
  size_t count_a = bcf_filter_count(a);
  size_t count_b = b == NULL ? 0u : bcf_filter_count(b);
  if (count_a > SIZE_MAX - count_b)
    return NULL;
  size_t total = count_a + count_b;
  uint64_t tail_bytes;
  if (!bcf_region_bytes_for_limit(total, sizeof(bcf_direct_merge_record_t),
                                  SIZE_MAX, &tail_bytes)) {
    if (error_out != NULL)
      *error_out = BCF_ERR_ALLOC;
    return NULL;
  }
  size_t per_source =
      (size_t)a->cfg.front_capacity + 2u * (size_t)a->cfg.back_capacity;
  size_t source_count = b == NULL ? 1u : 2u;
  if (per_source > SIZE_MAX / source_count ||
      source_count * per_source >
          SIZE_MAX / sizeof(bcf_direct_merge_record_t))
    return NULL;

  bcf_err_t create_err = BCF_OK;
  bcf_filter_t *out = bcf_create_next_level(a, &create_err);
  if (out == NULL) {
    if (error_out != NULL)
      *error_out = create_err;
    return NULL;
  }

  /* For nonstandard configurations outside the run builder bounds,
   * ordered direct merge first uses the front-local builder. It
   * scans each physical source backyard once. The complete-owner fallback
   * below instead indexes resident source records and stages a globally
   * solvable tail. A placement rejection has no semantic
   * authority: discard the private candidate and retry with that exact
   * assignment path at the same level.
   *
   * Paired CPU-4 PMU sweeps on a Ryzen 5 9600X (GCC 15.2, -O3/LTO) found a
   * sharp greedy-rejection cliff above 90% of addressable BCF53/BCF52T slots
   * and 86% of BCF36 slots. Below those bounds this builder reduced cycles by
   * 9%--31% and instructions by 16%--39%; near BCF52T's 90% boundary the
   * reductions were 22%--23% and 36%. Speculating above the profile bounds
   * made the subsequent exact retry 25%--73% slower. Keep the screen
   * arithmetic-only and send dense states directly to the exact path. */
  unsigned direct_percent = 0u;
  if (out->cfg.minibuckets == bcf53_config.minibuckets)
    direct_percent = 90u;
  else if (out->cfg.minibuckets == bcf36_config.minibuckets)
    direct_percent = 86u;
  else if (out->cfg.minibuckets == bcf52t_config.minibuckets)
    direct_percent = 90u;
  const size_t direct_capacity = bcf_filter_slot_capacity(out);
  const size_t direct_limit =
      direct_capacity / 100u * direct_percent +
      (direct_capacity % 100u * direct_percent) / 100u;
  if (!randomized_backyard && direct_percent != 0u &&
      total <= direct_limit) {
    bcf_err_t direct_status =
        bcf_internal_generation_merge_direct_fronts(a, b, out);
#ifdef DRAUGR_BCF_TESTING
    if (direct_status == BCF_OK &&
        (bcf_filter_count(out) != total || !bcf_filter_validate(out)))
      direct_status = BCF_ERR_INTEGRITY;
#endif
    if (direct_status == BCF_OK) {
      if (error_out != NULL)
        *error_out = BCF_OK;
      return out;
    }
    bcf_internal_configured_destroy(out);
    out = NULL;
    if (direct_status != BCF_ERR_FULL) {
      if (error_out != NULL)
        *error_out = direct_status;
      return NULL;
    }
    out = bcf_create_next_level(a, &create_err);
    if (out == NULL) {
      if (error_out != NULL)
        *error_out = create_err;
      return NULL;
    }
  }

  size_t scratch_capacity = source_count * per_source;
  bcf_direct_merge_record_t *scratch = NULL;
  bcf_direct_merge_record_t *ordering = NULL;
  bcf_direct_merge_record_t *tails = NULL;
  bcf_front_pair_t *front = NULL;
  bcf_direct_merge_owner_index_t index_a = {0}, index_b = {0};
  size_t tail_capacity = total;
  if (scratch_capacity != 0) {
    /* Collection initializes exactly local_count slots before ordering. Keep
     * the bounded cold workspaces initialized as well, so that contract is
     * explicit to static analysis at the ordering boundary. */
    scratch = calloc(scratch_capacity, sizeof(*scratch));
    ordering = calloc(scratch_capacity, sizeof(*ordering));
  }
  if (tail_capacity != 0u)
    tails = malloc((size_t)tail_bytes);
  front = malloc((size_t)out->cfg.front_capacity * sizeof(*front));
  if (scratch == NULL || ordering == NULL || front == NULL ||
      (tail_capacity != 0u && tails == NULL)) {
    if (error_out != NULL)
      *error_out = BCF_ERR_ALLOC;
    goto fail;
  }

  if (!randomized_backyard) {
    bcf_err_t index_status = bcf_direct_merge_owner_index_build(
        a, tails, tail_capacity, &index_a);
    if (index_status == BCF_OK && b != NULL)
      index_status = bcf_direct_merge_owner_index_build(
          b, tails, tail_capacity, &index_b);
    if (index_status != BCF_OK) {
      if (error_out != NULL)
        *error_out = index_status;
      goto fail;
    }
  }

#ifdef DRAUGR_BCF_TESTING
  size_t collected = 0;
#endif
  size_t tail_count = 0;
  for (uint32_t source_f = 0; source_f < a->num_front_buckets; source_f++) {
#ifdef DRAUGR_BCF_TESTING
    if (randomized_backyard)
      g_bcf_merge_tail_trace.source_groups++;
#endif
    size_t local_count = 0;
    if (randomized_backyard) {
      if (!bcf_direct_merge_collect_front_group(a, source_f, scratch,
                                                &local_count, scratch_capacity) ||
          (b != NULL &&
           !bcf_direct_merge_collect_front_group(b, source_f, scratch,
                                                 &local_count,
                                                 scratch_capacity)))
        goto fail;
    } else if (!bcf_direct_merge_collect_indexed_group(
                   a, source_f, &index_a, scratch, &local_count, scratch_capacity) ||
               (b != NULL && !bcf_direct_merge_collect_indexed_group(
                   b, source_f, &index_b, scratch, &local_count, scratch_capacity))) {
      goto fail;
    }
#ifdef DRAUGR_BCF_TESTING
    if (collected > total || local_count > total - collected)
      goto fail;
    collected += local_count;
#endif
    if (!bcf_direct_merge_order_local(scratch, ordering, local_count,
                                      out->cfg.rem_bits,
                                      out->cfg.minibuckets, source_f))
      goto fail;

    size_t cursor = 0;
    while (cursor < local_count) {
      uint32_t target_f = scratch[cursor].f;
      if (target_f != 2u * source_f && target_f != 2u * source_f + 1u)
        goto fail;
      size_t end = cursor + 1u;
      while (end < local_count && scratch[end].f == target_f)
        end++;
      size_t group_count = end - cursor;
      size_t front_count = group_count < out->cfg.front_capacity
                               ? group_count
                               : out->cfg.front_capacity;
      for (size_t i = 0; i < front_count; i++) {
        front[i].m = scratch[cursor + i].m;
        front[i].r = scratch[cursor + i].r;
      }
      write_front_pairs_direct_impl(out, target_f, front, front_count);
      for (size_t i = front_count; i < group_count; i++) {
        if (!bcf_direct_merge_append_tail(&tails, &tail_count, &tail_capacity,
                                          &scratch[cursor + i]))
          goto fail;
      }
      cursor = end;
    }
  }
#ifdef DRAUGR_BCF_TESTING
  if (collected != total)
    goto fail;
#endif

#ifdef DRAUGR_BCF_TESTING
  if (randomized_backyard) {
    g_bcf_merge_tail_trace.scratch_records = scratch_capacity;
    g_bcf_merge_tail_trace.staged_tail_records = tail_count;
  }
#endif

  bcf_direct_merge_owner_index_dispose(&index_b);
  bcf_direct_merge_owner_index_dispose(&index_a);
  if (randomized_backyard && tail_count > 1) {
    uint64_t seed = bcf_direct_merge_seed(out, tails, tail_count);
    bcf_direct_merge_shuffle(tails, tail_count, seed);
  }
#ifdef DRAUGR_BCF_TESTING
  if (randomized_backyard) {
    g_bcf_merge_tail_trace.placement_attempts = 1;
    if (g_bcf_test_force_merge_tail_fail == 1)
      goto fail;
  }
#endif
  bool tail_placed = true;
#ifdef DRAUGR_BCF_TESTING
  if (randomized_backyard && g_bcf_test_force_merge_tail_fail == 2)
    tail_placed = false;
#endif
  for (size_t i = 0; tail_placed && i < tail_count; i++) {
    if (!insert_to_backyard_silent(out, tails[i].f, tails[i].m, tails[i].r)) {
      tail_placed = false;
      break;
    }
  }
  if (!tail_placed && !bcf_direct_merge_place_exact(out, tails, tail_count)) {
    if (error_out != NULL)
      *error_out = BCF_ERR_FULL;
    goto fail;
  }

#ifdef DRAUGR_BCF_TESTING
  if (!bcf_filter_validate(out))
    goto fail;
  if (randomized_backyard)
    g_bcf_merge_tail_trace.placement_successes = 1;
#endif
  free(front);
  free(tails);
  free(ordering);
  free(scratch);
  if (error_out != NULL)
    *error_out = BCF_OK;
  return out;

fail:
  bcf_direct_merge_owner_index_dispose(&index_b);
  bcf_direct_merge_owner_index_dispose(&index_a);
  free(front);
  free(tails);
  free(ordering);
  free(scratch);
  bcf_internal_configured_destroy(out);
  return NULL;
}

bcf_filter_t *bcf_filter_merge_direct_ordered(const bcf_filter_t *a,
                                              const bcf_filter_t *b) {
  return bcf_filter_merge_direct_next_level(a, b, false, NULL);
}

/* The retained fixed-core merge defaults to canonical enumeration and
 * reinsertion.
 * Direct modes retain their exact recovery and independently checked local
 * transforms. Exploratory comparisons on a Ryzen 5 9600X (GCC 15.2,
 * -O3 -flto -march=native, runtime SIMD/BMI2; 8K/256K current fronts,
 * levels 0/2, loads .70/.85/.90) showed profile-dependent throughput and
 * direct successes where reinsertion failed. Competing host jobs prevent
 * using those timings as a policy gate. Retain this default until isolated
 * paired measurements establish >=5% gain for each fixed profile without
 * a reproducible >3% case regression; locality alone does not prove speed. */
bcf_filter_t *bcf_filter_merge(const bcf_filter_t *a, const bcf_filter_t *b,
                               bcf_err_t *error) {
  return bcf_filter_merge_reinsert_impl(a, b, true, error);
}

bcf_filter_t *bcf_filter_merge_ex(const bcf_filter_t *a, const bcf_filter_t *b,
                                  bcf_merge_mode_t mode, bcf_err_t *error) {
  if (error != NULL)
    *error = BCF_ERR_INVALID_PARAM;
  if (a == NULL || b == NULL)
    return NULL;

  switch (mode) {
  case BCF_MERGE_REINSERT:
    return bcf_filter_merge(a, b, error);

  case BCF_MERGE_DIRECT_ORDERED:
    return bcf_filter_merge_direct_next_level(a, b, false, error);

  case BCF_MERGE_DIRECT_SHUFFLED:
    return bcf_filter_merge_direct_next_level(a, b, true, error);

  default:
    return NULL;
  }
}

/* ============================================================================
 * Expandability
 * ===========================================================================
 * Double the total number of mini-filters by doubling the front buckets while
 * keeping M fixed and borrowing one remainder bit.  The canonical mixed-radix
 * ordinal is unchanged; its newly exposed low quotient bit extends f.
 * ===========================================================================
 */

/* Expand callback: reinsert the canonical fingerprint.  The destination's
 * lineage-aware decoder borrows one remainder bit to extend f. */
static bool _bcf_expand_callback(uint64_t fingerprint, void *ctx) {
  bcf_merge_ctx_t *mctx = (bcf_merge_ctx_t *)ctx;
#ifdef DRAUGR_BCF_TESTING
  bcf_err_t injected =
      (bcf_err_t)__atomic_exchange_n(&g_bcf_test_force_expand_insert_error,
                                     BCF_OK, __ATOMIC_RELAXED);
  if (injected != BCF_OK) {
    *mctx->err = injected;
    return false;
  }
#endif
  /* Enumeration returns the canonical ordinal H.  The next-level filter's
   * lineage-aware decoder performs the paper bit transfer automatically. */
  *mctx->err = bcf_internal_insert_unlocked(mctx->result, fingerprint);
  return (*mctx->err == BCF_OK);
}

bcf_filter_t *bcf_filter_expand_reinsert(const bcf_filter_t *bf,
                                         bcf_err_t *err) {
  bcf_err_t create_err = BCF_OK;
  bcf_filter_t *new_bf = bcf_create_next_level(bf, &create_err);
  if (new_bf == NULL) {
    if (err != NULL)
      *err = create_err;
    return NULL;
  }

  bcf_err_t expand_err = BCF_OK;
  bcf_merge_ctx_t mctx = {.result = new_bf, .err = &expand_err};
  bcf_err_t enum_err = bcf_filter_enumerate(bf, _bcf_expand_callback, &mctx);

  if (enum_err != BCF_OK || expand_err != BCF_OK) {
    bcf_internal_configured_destroy(new_bf);
    if (err)
      /* A callback stop makes enumeration report STOPPED, but an expansion
       * callback that already recorded a reinsertion failure is the precise
       * cause and must retain its error code. */
      *err = bcf_transform_error_precedence(enum_err, expand_err);
    return NULL;
  }

  if (err)
    *err = BCF_OK;
  return new_bf;
}

bcf_filter_t *bcf_filter_expand_direct(const bcf_filter_t *bf,
                                       bcf_err_t *err) {
  if (bf == NULL) {
    if (err != NULL)
      *err = BCF_ERR_INVALID_PARAM;
    return NULL;
  }
  if (bf->cfg.rem_bits <= 1u) {
    if (err != NULL)
      *err = BCF_ERR_INVALID_PARAM;
    return NULL;
  }

  bcf_err_t direct_err = BCF_ERR_INTEGRITY;
  bcf_filter_t *expanded =
      bcf_filter_merge_direct_next_level(bf, NULL, true, &direct_err);
  if (expanded == NULL) {
    if (err != NULL)
      *err = direct_err;
    return NULL;
  }
  if (err != NULL)
    *err = BCF_OK;
  return expanded;
}

bcf_filter_t *bcf_filter_expand(const bcf_filter_t *bf, bcf_err_t *err) {
  return bcf_filter_expand_reinsert(bf, err);
}

/* ============================================================================
 * CRUMB Inverse Helper - Recover Front Bucket from Backyard Element
 * ===========================================================================
 */

static bool bcf_backyard_to_front_bucket_impl(const bcf_filter_t *bf,
                                              uint32_t back_bucket,
                                              uint32_t crumb,
                                              uint32_t *front_bucket_out) {
  /* Validate inputs */
  if (bf == NULL || front_bucket_out == NULL) {
    return false;
  }
  if (back_bucket >= bf->num_back_buckets) {
    return false;
  }

  /* Decode crumb: digit = crumb >> 1, choice = crumb & 1 */
  uint32_t digit = crumb >> 1;
  uint32_t choice = crumb & 1u;

  /* Validate digit < C */
  if (digit >= bf->cfg.front_back_ratio) {
    return false;
  }

  /* Use precomputed scale exactly — do not compute from bf->nb */
  uint32_t scale = bf->scale;
  uint32_t front_back_ratio = bf->cfg.front_back_ratio;
  uint32_t num_front = (uint32_t)bf->num_front_buckets;

  if (choice == 0) {
    /* h1 inversion: b = f / C, digit = f % C => f = b * C + digit */
    uint64_t f_wide = (uint64_t)back_bucket * front_back_ratio + digit;

    /* Reject if out of bounds */
    if (f_wide >= num_front) {
      return false;
    }
    uint32_t f_candidate = (uint32_t)f_wide;

    /* Verify forward hash returns same b0, c0 */
    uint32_t b0_verify, b1_verify, c0_verify, c1_verify;
    bcf_frontyard_to_backyard_hash(&bf->cfg, f_candidate, scale, &b0_verify,
                                   &b1_verify, &c0_verify, &c1_verify);

    if (b0_verify != back_bucket || c0_verify != crumb) {
      return false;
    }

    *front_bucket_out = f_candidate;
    return true;
  } else {
    /* h2 inversion: iterate c0 to find valid mapping
     * Given b1, c1=crumb, scale:
     *   b1 = floor(b0/R) + c0*(scale+1), c1=b0%R=digit
     * Iterate c0 to find valid b0, then f = b0*R + c0 */
    for (uint32_t c0 = 0; c0 < front_back_ratio; c0++) {
      uint64_t offset = (uint64_t)c0 * ((uint64_t)scale + 1u);
      if ((uint64_t)back_bucket < offset) {
        continue;
      }
      uint64_t k2 = (uint64_t)back_bucket - offset;
      uint64_t b0 = k2 * front_back_ratio + digit;
      uint64_t f_wide = b0 * front_back_ratio + c0;

      if (f_wide < num_front) {
        uint32_t f_cand = (uint32_t)f_wide;
        /* Verify forward hash returns same b1, c1 */
        uint32_t b0_v, b1_v, c0_v, c1_v;
        bcf_frontyard_to_backyard_hash(&bf->cfg, f_cand, scale, &b0_v, &b1_v,
                                       &c0_v, &c1_v);

        if (b1_v == back_bucket && c1_v == crumb) {
          *front_bucket_out = f_cand;
          return true;
        }
      }
    }

    /* No valid candidate found */
    return false;
  }
}

#ifdef DRAUGR_BCF_TESTING
bool bcf_backyard_to_front_bucket(const bcf_filter_t *bf, uint32_t back_bucket,
                                  uint32_t crumb, uint32_t *front_bucket_out) {
  return bcf_backyard_to_front_bucket_impl(bf, back_bucket, crumb,
                                           front_bucket_out);
}
#endif

/* Exact two-choice assignment solver. Its private interface is declared in
 * draugr/bcf_internal.h. Production merge invokes it only after the cheap
 * greedy tail placement fails. */

/* ─────────────────────── Residual-edge representation ──────────────────── */

typedef struct {
  size_t to;       /* destination node                            */
  size_t rev;      /* pool index of the paired reverse edge       */
  size_t cap;      /* residual capacity                           */
  size_t orig_cap; /* initial forward capacity (0 for reverse)    */
} ma_edge_t;

typedef struct {
  ma_edge_t *pool; /* total_pool_slots slots                    */
  size_t *off;     /* n_nodes+1: adjacency run start of node u   */
  size_t *cnt;     /* n_nodes: number of edges of node u        */
  size_t *cur;     /* fill cursor: next free slot of node u     */
  size_t n_nodes;
} ma_graph_t;

static int ma_mul_ok(size_t a, size_t b, size_t *out) {
  if (a != 0 && b > SIZE_MAX / a)
    return 0;
  *out = a * b;
  return 1;
}

static int ma_add_ok(size_t a, size_t b, size_t *out) {
  if (b > SIZE_MAX - a)
    return 0;
  *out = a + b;
  return 1;
}

/* Add a directed edge u->v with the given capacity plus its paired
 * reverse zero-capacity edge (stored consecutively in the pool).
 * Returns the pool index of the forward edge, or SIZE_MAX if u/v are
 * out of range.                                                      */
static size_t ma_add_edge(ma_graph_t *g, size_t u, size_t v, size_t cap) {
  size_t i, iv;
  if (u >= g->n_nodes || v >= g->n_nodes)
    return SIZE_MAX;
  i = g->cur[u]++;  /* new forward slot            */
  iv = g->cur[v]++; /* new reverse slot            */
  g->pool[i].to = v;
  g->pool[i].rev = iv;
  g->pool[i].cap = cap;
  g->pool[i].orig_cap = cap;
  g->pool[iv].to = u;
  g->pool[iv].rev = i;
  g->pool[iv].cap = 0;
  g->pool[iv].orig_cap = 0;
  g->cnt[u]++;
  g->cnt[v]++;
  return i;
}

/* ─────────────────────── BFS level graph ────────────────────────────────── */

/* levels[node] == (size_t)-1 when unreachable.  Returns 0 on success,
 * -1 on allocation failure.                                          */
static int ma_bfs(const ma_graph_t *g, size_t src, size_t *levels) {
  size_t bytes, qh = 0, qt = 0;
  size_t *queue = NULL;

  if (!ma_mul_ok(g->n_nodes, sizeof(*queue), &bytes))
    return -1;
  queue = malloc(bytes ? bytes : 1);
  if (!queue)
    return -1;

  memset(levels, 0xFF, g->n_nodes * sizeof(*levels));
  levels[src] = 0;
  queue[qt++] = src;
  while (qh < qt) {
    size_t u = queue[qh++];
    for (size_t k = 0; k < g->cnt[u]; k++) {
      const ma_edge_t *e = &g->pool[g->off[u] + k];
      if (e->cap > 0 && levels[e->to] == (size_t)-1) {
        levels[e->to] = levels[u] + 1;
        queue[qt++] = e->to;
      }
    }
  }
  free(queue);
  return 0;
}

/* ─────────────────────── DFS blocking flow ─────────────────────────────── */

/* Iterative Dinic DFS. Residual paths can alternate through many left/right
 * nodes, so recursion would make merge success depend on the process stack.
 * The caller supplies n_nodes-sized path arrays allocated with the graph. */
static size_t ma_dfs_iter(ma_graph_t *g, size_t source, size_t sink, size_t cap,
                          const size_t *levels, size_t *it, size_t *path_nodes,
                          size_t *path_edges, size_t *path_caps) {
  size_t depth = 0;
  path_nodes[0] = source;
  path_caps[0] = cap;

  for (;;) {
    size_t u = path_nodes[depth];
    if (u == sink) {
      size_t pushed = path_caps[depth];
      for (size_t d = 0; d < depth; d++) {
        ma_edge_t *edge = &g->pool[path_edges[d]];
        edge->cap -= pushed;
        g->pool[edge->rev].cap += pushed;
      }
      return pushed;
    }

    bool advanced = false;
    while (it[u] < g->cnt[u]) {
      size_t edge_index = g->off[u] + it[u];
      ma_edge_t *edge = &g->pool[edge_index];
      if (edge->cap > 0 && levels[edge->to] == levels[u] + 1u) {
        path_edges[depth] = edge_index;
        path_nodes[depth + 1u] = edge->to;
        path_caps[depth + 1u] =
            path_caps[depth] < edge->cap ? path_caps[depth] : edge->cap;
        depth++;
        advanced = true;
        break;
      }
      it[u]++;
    }
    if (advanced)
      continue;

    it[u] = g->cnt[u];
    if (depth == 0)
      return 0;
    depth--;
    /* The child just proved this edge cannot reach the sink in the current
     * level graph. Move the parent cursor to its next edge. */
    it[path_nodes[depth]]++;
  }
}

/* ─────────────────────── Public solver ─────────────────────────────────── */

#define MA_FREE_ALL                                                            \
  do {                                                                         \
    free(l_e0);                                                                \
    free(l_e1);                                                                \
    free(r_eS);                                                                \
    free(levels);                                                              \
    free(it);                                                                  \
    free(path_nodes);                                                          \
    free(path_edges);                                                          \
    free(path_caps);                                                           \
    free(deg);                                                                 \
    free(g.off);                                                               \
    free(g.cnt);                                                               \
    free(g.cur);                                                               \
    free(g.pool);                                                              \
  } while (0)

#define MA_ZERO_OUTS                                                           \
  do {                                                                         \
    for (size_t zf = 0; zf < n_left; zf++)                                     \
      take0[zf] = 0;                                                           \
    memset(stats, 0, sizeof(*stats));                                          \
  } while (0)

bcf_merge_assign_status_t bcf_solve_two_choice_assignment(
    size_t n_left, size_t n_right, size_t right_capacity, const size_t *demand,
    const uint32_t *choice0, const uint32_t *choice1, size_t *take0,
    bcf_merge_assign_stats_t *stats) {
  ma_graph_t g = {NULL, NULL, NULL, NULL, 0};
  size_t *l_e0 = NULL, *l_e1 = NULL; /* choice edge indices */
  size_t *r_eS = NULL;               /* bucket sink edges   */
  size_t *levels = NULL, *it = NULL, *deg = NULL;
  size_t *path_nodes = NULL, *path_edges = NULL, *path_caps = NULL;
  size_t r_base = 0, sink = 0, n_nodes = 0;
  size_t total_demand = 0;
  size_t max_flow = 0;

  /* Clear every supplied writable output even if another argument is invalid. */
  if (stats != NULL)
    memset(stats, 0, sizeof(*stats));
  if (take0 != NULL)
    for (size_t f = 0; f < n_left; f++)
      take0[f] = 0;

  /* Argument validation: stats is always required; take0 must be
   * usable whenever there are left nodes to fill; the per-node data
   * arrays are dereferenced only when n_left > 0.                */
  if (!stats)
    return BCF_MERGE_ASSIGN_INVALID;
  if (n_left > 0 && (!demand || !choice0 || !choice1 || !take0))
    return BCF_MERGE_ASSIGN_INVALID;

  /* Total demand (checked sum) — computed up front so that the
   * zero-demand feasibility rule is applied before anything else.  */
  for (size_t f = 0; f < n_left; f++)
    if (!ma_add_ok(total_demand, demand[f], &total_demand))
      goto invalid; /* scale not solvable   */

  /* A valid zero-demand graph is trivially feasible — regardless of
   * right_capacity (including right_capacity == 0); no LR edges     */
  /* carry flow and every bucket stays unused.                      */
  if (total_demand == 0) {
    size_t choices_ok = 1;
    for (size_t f = 0; f < n_left; f++)
      if ((size_t)choice0[f] >= n_right || (size_t)choice1[f] >= n_right) {
        choices_ok = 0;
        break;
      }
    if (!choices_ok)
      return BCF_MERGE_ASSIGN_INVALID;
    stats->total_demand = 0;
    stats->max_flow = 0;
    stats->min_bucket_load = 0;
    stats->max_bucket_load = 0;
    stats->full_bucket_count = right_capacity == 0 ? n_right : 0;
    stats->unused_bucket_count = n_right;
    return BCF_MERGE_ASSIGN_OK;
  }

  /* No buckets, positive total demand: the choice-range validation
   * below rejects such inputs (INVALID); a graph that does build    */
  /* with zero right nodes cannot carry flow.                        */

  for (size_t f = 0; f < n_left; f++)
    if ((size_t)choice0[f] >= n_right || (size_t)choice1[f] >= n_right)
      return BCF_MERGE_ASSIGN_INVALID;

  /* Node layout: 0=source, 1..n_left=left, right nodes, last=sink. */
  if (!ma_add_ok(n_left, 2, &r_base) ||     /* 1 + n_left        */
      !ma_add_ok(r_base, n_right, &sink) || /* r_base + n_right  */
      !ma_add_ok(sink, 1, &n_nodes))        /* sink + 1          */
    return BCF_MERGE_ASSIGN_ALLOC;
  r_base = 1 + n_left;
  sink = r_base + n_right;
  n_nodes = sink + 1;

  /* Forward-edge budget (worst case: both choices differ): one
   * source edge, up to two left->right edges per left node, one
   * sink edge per right node.                                       */
  size_t fwd_max, pool_slots, pool_bytes;
  if (!ma_mul_ok(n_left, 3, &fwd_max) ||
      !ma_add_ok(fwd_max, n_right, &fwd_max) ||
      !ma_mul_ok(fwd_max, 2, &pool_slots) || /* fwd + rev slots */
      !ma_mul_ok(pool_slots, sizeof(ma_edge_t), &pool_bytes))
    return BCF_MERGE_ASSIGN_ALLOC;

  { /* checked pointer-array sizes (n_left/n_nodes may be huge)   */
    size_t off_n;
    if (n_nodes == SIZE_MAX || !ma_add_ok(n_nodes, 1, &off_n))
      return BCF_MERGE_ASSIGN_ALLOC;

    size_t le_bytes, rs_bytes, nn_bytes;
    if (!ma_mul_ok(n_left ? n_left : 1, sizeof(size_t), &le_bytes) ||
        !ma_mul_ok(n_right ? n_right : 1, sizeof(size_t), &rs_bytes) ||
        !ma_mul_ok(n_nodes, sizeof(size_t), &nn_bytes))
      return BCF_MERGE_ASSIGN_ALLOC;

    l_e0 = malloc(le_bytes ? le_bytes : 1);
    if (!l_e0)
      return BCF_MERGE_ASSIGN_ALLOC;
    l_e1 = malloc(le_bytes ? le_bytes : 1);
    if (!l_e1) {
      free(l_e0);
      return BCF_MERGE_ASSIGN_ALLOC;
    }
    r_eS = malloc(rs_bytes ? rs_bytes : 1);
    if (!r_eS) {
      free(l_e0);
      free(l_e1);
      return BCF_MERGE_ASSIGN_ALLOC;
    }

    if (!ma_mul_ok(n_nodes, sizeof(size_t), &pool_bytes))
      goto alloc_fail;
    deg = calloc(pool_bytes ? pool_bytes / sizeof(size_t) : 1, sizeof(size_t));
    if (!deg)
      goto alloc_fail;
  }

  /* First pass: per-node edge-slot counts (CSR layout: every added
   * directed edge takes one slot in the source node's run and one
   * in the target node's run).                                    */
  deg[0] = n_left; /* fwd src edges   */
  for (size_t f = 0; f < n_left; f++) {
    size_t lf = 1 + f;
    size_t rb0 = r_base + choice0[f];
    size_t rb1 = r_base + choice1[f];
    /* left run: 1 reverse (src edge) + 1..2 forwards             */
    deg[lf] = 2u + (choice0[f] != choice1[f] ? 1u : 0u);
    deg[rb0] += 1; /* reverse slot    */
    if (choice0[f] != choice1[f])
      deg[rb1] += 1;
  }
  for (size_t b = 0; b < n_right; b++)
    deg[r_base + b] += 1; /* fwd to sink     */
  deg[sink] = n_right;

  /* Adjacency offsets (checked prefix sum).                        */
  g.n_nodes = n_nodes;
  if (n_nodes == SIZE_MAX)
    goto alloc_fail; /* n_nodes + 1     */
  g.off = calloc(n_nodes + 1, sizeof(size_t));
  if (!g.off)
    goto alloc_fail;
  {
    size_t acc = 0;
    for (size_t u = 0; u < n_nodes; u++) {
      g.off[u] = acc;
      if (!ma_add_ok(acc, deg[u], &acc))
        goto alloc_fail; /* total overflow  */
      if (acc > pool_slots)
        goto alloc_fail; /* budget exceed   */
    }
    g.off[n_nodes] = acc;
  }
  g.pool = calloc(pool_slots ? pool_slots : 1, sizeof(ma_edge_t));
  if (!g.pool)
    goto alloc_fail;

  g.cnt = calloc(n_nodes ? n_nodes : 1, sizeof(size_t));
  g.cur = calloc(n_nodes ? n_nodes : 1, sizeof(size_t));
  if (!g.cnt || !g.cur)
    goto alloc_fail;
  memcpy(g.cur, g.off, n_nodes * sizeof(*g.cur));

  if (!ma_mul_ok(n_nodes, sizeof(size_t), &pool_bytes))
    goto alloc_fail;
  levels = malloc(pool_bytes ? pool_bytes : 1);
  if (!levels)
    goto alloc_fail;
  it = malloc(pool_bytes ? pool_bytes : 1);
  if (!it)
    goto alloc_fail;
  path_nodes = malloc(pool_bytes ? pool_bytes : 1);
  path_edges = malloc(pool_bytes ? pool_bytes : 1);
  path_caps = malloc(pool_bytes ? pool_bytes : 1);
  if (!path_nodes || !path_edges || !path_caps)
    goto alloc_fail;
  /* Second pass: build the residual graph.                        */
  for (size_t f = 0; f < n_left; f++) {
    size_t lf = 1 + f;
    size_t rb0 = r_base + choice0[f];
    size_t rb1 = r_base + choice1[f];
    if (ma_add_edge(&g, 0, lf, demand[f]) == SIZE_MAX)
      goto alloc_fail;
    l_e0[f] = ma_add_edge(&g, lf, rb0, demand[f]);
    if (l_e0[f] == SIZE_MAX)
      goto alloc_fail;
    if (choice0[f] != choice1[f]) {
      l_e1[f] = ma_add_edge(&g, lf, rb1, demand[f]);
      if (l_e1[f] == SIZE_MAX)
        goto alloc_fail;
    } else {
      l_e1[f] = SIZE_MAX; /* shared-choice flag */
    }
  }
  for (size_t b = 0; b < n_right; b++) {
    size_t sink_capacity = right_capacity;
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_ASSIGN_CAPACITY)
    /* Sensitivity mutation for the assignment-refinement proof: admitting
     * one extra unit at a backyard must make its independent witness check
     * fail. The bounded harness uses capacities zero and one. */
    sink_capacity++;
#endif
    r_eS[b] = ma_add_edge(&g, r_base + b, sink, sink_capacity);
    if (r_eS[b] == SIZE_MAX)
      goto alloc_fail;
  }

  /* Dinic: repeated BFS level graphs + recursive DFS blocking flows */
  for (;;) {
    if (ma_bfs(&g, 0, levels) != 0)
      goto alloc_fail; /* transient malloc   */
    if (levels[sink] == (size_t)-1)
      break; /* no more paths      */
    memset(it, 0, n_nodes * sizeof(*it));
    for (;;) { /* blocking-flow phase */
      size_t pushed = ma_dfs_iter(&g, 0, sink, (size_t)-1, levels, it,
                                  path_nodes, path_edges, path_caps);
      if (pushed == 0)
        break;
      max_flow += pushed;
      if (max_flow >= total_demand)
        goto dinic_done; /* early exit        */
    }
  }
dinic_done:;

  /* Valid graph whose max flow falls short of total demand.       */
  if (max_flow != total_demand) {
    /* Populate stats even on failure so callers can diagnose how
     * far the flow got (total vs achieved).                    */
    stats->total_demand = total_demand;
    stats->max_flow = max_flow;
    size_t min_load = SIZE_MAX, max_load = 0;
    size_t full_cnt = 0, unused_cnt = 0;
    for (size_t b = 0; b < n_right; b++) {
      size_t load = right_capacity - g.pool[r_eS[b]].cap; /* residual */
      if (load < min_load)
        min_load = load;
      if (load > max_load)
        max_load = load;
      if (load >= right_capacity)
        full_cnt++;
      if (load == 0)
        unused_cnt++;
    }
    stats->min_bucket_load = (min_load == SIZE_MAX) ? 0 : min_load;
    stats->max_bucket_load = max_load;
    stats->full_bucket_count = full_cnt;
    stats->unused_bucket_count = unused_cnt;
    MA_FREE_ALL;
    return BCF_MERGE_ASSIGN_INFEASIBLE;
  }

  /* Recover take0 from used capacity on each choice0 edge:
   *   take0[f] = original_capacity - residual_capacity.          */
  for (size_t f = 0; f < n_left; f++) {
    const ma_edge_t *e = &g.pool[l_e0[f]];
    size_t t0 = e->orig_cap - e->cap;
    if (t0 > demand[f])
      goto invalid; /* invariant guard   */
    take0[f] = t0;  /* implied choice1   */
    /* amount: demand[f] - take0[f]                              */
  }

  /* Validate final right-bucket loads and compute statistics.     */
  {
    size_t min_ld = (size_t)-1, max_ld = 0;
    size_t full_cnt = 0, unused_cnt = 0;
    for (size_t b = 0; b < n_right; b++) {
      const ma_edge_t *e_s = &g.pool[r_eS[b]];
      if (e_s->to != sink)
        goto invalid; /* invariant guard   */
      size_t load = e_s->orig_cap - e_s->cap;
      if (load > right_capacity)
        goto invalid; /* invariant guard    */
      if (load < min_ld)
        min_ld = load;
      if (load > max_ld)
        max_ld = load;
      if (load == right_capacity)
        full_cnt++;
      if (load == 0)
        unused_cnt++;
    }
    stats->total_demand = total_demand;
    stats->max_flow = max_flow;
    stats->min_bucket_load = min_ld;
    stats->max_bucket_load = max_ld;
    stats->full_bucket_count = full_cnt;
    stats->unused_bucket_count = unused_cnt;
  }

  MA_FREE_ALL;
  return BCF_MERGE_ASSIGN_OK;

alloc_fail:
  MA_FREE_ALL;
  MA_ZERO_OUTS;
  return BCF_MERGE_ASSIGN_ALLOC;

invalid:
  MA_FREE_ALL;
  MA_ZERO_OUTS;
  return BCF_MERGE_ASSIGN_INVALID;
}

#ifdef DRAUGR_BCF_TESTING
/* Direct backyard-tail trace storage (testing only). */
static bcf_merge_tail_trace_t g_bcf_merge_tail_trace;

void bcf_test_reset_merge_tail_trace(void) {
  memset(&g_bcf_merge_tail_trace, 0, sizeof(g_bcf_merge_tail_trace));
}

bool bcf_test_get_merge_tail_trace(bcf_merge_tail_trace_t *out) {
  if (out == NULL) {
    return false;
  }
  *out = g_bcf_merge_tail_trace;
  return out->placement_attempts != 0;
}

void bcf_test_force_merge_tail_failure(int enabled) {
  g_bcf_test_force_merge_tail_fail = enabled ? 1 : 0;
}

void bcf_test_force_merge_exact_fallback(int enabled) {
  g_bcf_test_force_merge_tail_fail = enabled ? 2 : 0;
}

void bcf_test_force_expand_insert_error(bcf_err_t error) {
  g_bcf_test_force_expand_insert_error = error;
}

void bcf_test_force_merge_insert_error(bcf_err_t error) {
  g_bcf_test_force_merge_insert_error = error;
}

bcf_err_t bcf_test_exchange_direct_front_merge_error(bcf_err_t error) {
  return (bcf_err_t)__atomic_exchange_n(
      &g_bcf_test_force_direct_front_merge_error, error, __ATOMIC_RELAXED);
}

void bcf_test_force_generation_migrate_error(size_t ordinal, bcf_err_t error) {
  assert((ordinal == 0u && error == BCF_OK) ||
         (ordinal != 0u && error != BCF_OK));
  g_bcf_test_generation_migrate_ordinal = ordinal;
  g_bcf_test_generation_migrate_error = error;
}

bcf_err_t bcf_test_expand_error_precedence(bcf_err_t enumeration_error,
                                           bcf_err_t callback_error) {
  return bcf_transform_error_precedence(enumeration_error, callback_error);
}
#endif /* DRAUGR_BCF_TESTING */

bcf_filter_t *bcf_filter_merge_direct_shuffled(const bcf_filter_t *bf1,
                                               const bcf_filter_t *bf2) {
  return bcf_filter_merge_direct_next_level(bf1, bf2, true, NULL);
}

/* Public fixed-variant adapters. Keeping these in this translation unit lets
 * optimized builds specialize through the complete operation. */

#define CORE_MUT(bf) ((bf) == NULL ? NULL : &(bf)->state.core)
#define CORE_CONST(bf) ((bf) == NULL ? NULL : &(bf)->state.core)

/* Decode once with a compile-time mini-bucket count. Expansion changes the
 * front/remainder split but not a variant's M or canonical fingerprint
 * lineage. Constant M lets optimized builds replace division with reciprocal
 * multiplication while preserving the exact expansion mapping.
 *
 * A one-off Cortex-A720 evaluation compared the former level-zero decode plus
 * canonical re-split with direct current-level mixed-radix decomposition.
 * BCF36 and BCF52T retain the direct expanded path: high-load negative lookup
 * throughput improved about 4--5%, insertion about 6--9%, and deletion about
 * 3--4%. BCF53 remains on the reference path because empty-history insertion
 * regressed about 4%; all X profiles also remain on their reference decoder
 * because lookup gains were inconsistent and BCF53X live deletion regressed
 * about 4%. Level zero is unchanged for every profile.
 *
 * At level L, dividing H >> (R0-L) once by M yields the current mini-bucket
 * and an ordinal whose low L bits are the low current-front bits. Reducing the
 * remaining high part modulo the immutable base-front count recovers the high
 * current-front bits. The hash domain and generation-admission boundaries are
 * unchanged. */
#define DEFINE_FIXED_DECODER(                                                \
    profile_prefix, MINIBUCKETS_, USE_DIRECT_EXPANDED_)                      \
  static inline __attribute__((unused)) void                                 \
  profile_prefix##_decode_reference_expanded(const bcf_filter_t *filter,     \
      uint64_t hash, uint32_t *front_out, uint32_t *mini_out,                \
      uint32_t *remainder_out) {                                             \
    assert(filter->expansion_level != 0u);                                   \
    const uint64_t base_mask =                                               \
        (UINT64_C(1) << filter->base_rem_bits) - UINT64_C(1);                \
    const uint64_t base_remainder = hash & base_mask;                        \
    const uint64_t base_ordinal = hash >> filter->base_rem_bits;             \
    const uint64_t base_front_quotient = base_ordinal / (MINIBUCKETS_);      \
    const uint64_t base_minibucket =                                         \
        base_ordinal - base_front_quotient * (MINIBUCKETS_);                 \
    const uint64_t base_front =                                              \
        bcf_fixed_reduce_ordinal(filter, base_ordinal, base_front_quotient); \
    const uint64_t canonical =                                               \
        (((base_front * (MINIBUCKETS_)) + base_minibucket)                   \
            << filter->base_rem_bits) |                                      \
        base_remainder;                                                      \
    const uint64_t current_ordinal = canonical >> filter->cfg.rem_bits;      \
    *front_out = (uint32_t)(current_ordinal / (MINIBUCKETS_));               \
    *mini_out = (uint32_t)(current_ordinal % (MINIBUCKETS_));                \
    *remainder_out =                                                         \
        (uint32_t)(canonical &                                               \
                   ((UINT64_C(1) << filter->cfg.rem_bits) - UINT64_C(1)));   \
  }                                                                          \
  static inline void profile_prefix##_decode_reference(                      \
      const bcf_filter_t *filter, uint64_t hash, uint32_t *front_out,        \
      uint32_t *mini_out, uint32_t *remainder_out) {                         \
    const uint64_t base_mask =                                               \
        (UINT64_C(1) << filter->base_rem_bits) - UINT64_C(1);                \
    const uint64_t base_remainder = hash & base_mask;                        \
    const uint64_t base_ordinal = hash >> filter->base_rem_bits;             \
    const uint64_t base_front_quotient = base_ordinal / (MINIBUCKETS_);      \
    const uint64_t base_minibucket =                                         \
        base_ordinal - base_front_quotient * (MINIBUCKETS_);                 \
    const uint64_t base_front =                                              \
        bcf_fixed_reduce_ordinal(filter, base_ordinal, base_front_quotient); \
    if (filter->expansion_level == 0u) {                                     \
      *front_out = (uint32_t)base_front;                                     \
      *mini_out = (uint32_t)base_minibucket;                                 \
      *remainder_out = (uint32_t)base_remainder;                             \
      return;                                                                \
    }                                                                        \
    const uint64_t canonical =                                               \
        (((base_front * (MINIBUCKETS_)) + base_minibucket)                   \
            << filter->base_rem_bits) |                                      \
        base_remainder;                                                      \
    const uint64_t current_ordinal = canonical >> filter->cfg.rem_bits;      \
    *front_out = (uint32_t)(current_ordinal / (MINIBUCKETS_));               \
    *mini_out = (uint32_t)(current_ordinal % (MINIBUCKETS_));                \
    *remainder_out =                                                         \
        (uint32_t)(canonical &                                               \
                   ((UINT64_C(1) << filter->cfg.rem_bits) - UINT64_C(1)));   \
  }                                                                          \
  static inline void profile_prefix##_decode_direct_expanded(                \
      const bcf_filter_t *filter, uint64_t hash, uint32_t *front_out,        \
      uint32_t *mini_out, uint32_t *remainder_out) {                         \
    const uint32_t level = filter->expansion_level;                          \
    const uint32_t low_bits = (uint32_t)filter->base_rem_bits - level;       \
    const uint64_t quotient = hash >> low_bits;                              \
    const uint64_t ordinal = quotient / (MINIBUCKETS_);                      \
    const uint64_t minibucket = quotient - ordinal * (MINIBUCKETS_);         \
    const uint64_t level_mask = (UINT64_C(1) << level) - UINT64_C(1);        \
    const uint64_t front_low = ordinal & level_mask;                         \
    const uint64_t base_front_quotient = ordinal >> level;                   \
    const uint64_t front_high = bcf_fixed_reduce_ordinal(                    \
        filter, hash >> filter->base_rem_bits, base_front_quotient);         \
    const uint64_t front = (front_high << level) | front_low;                \
    assert(level != 0u && low_bits == filter->cfg.rem_bits);                 \
    assert(front < filter->num_front_buckets && front <= UINT32_MAX);        \
    *front_out = (uint32_t)front;                                            \
    *mini_out = (uint32_t)minibucket;                                        \
    *remainder_out =                                                         \
        (uint32_t)(hash & ((UINT64_C(1) << low_bits) - UINT64_C(1)));        \
  }                                                                          \
  static inline void profile_prefix##_decode(const bcf_filter_t *filter,     \
      uint64_t hash, uint32_t *front_out, uint32_t *mini_out,                \
      uint32_t *remainder_out) {                                             \
    if (!(USE_DIRECT_EXPANDED_) || filter->expansion_level == 0u) {          \
      profile_prefix##_decode_reference(                                     \
          filter, hash, front_out, mini_out, remainder_out);                 \
      return;                                                                \
    }                                                                        \
    profile_prefix##_decode_direct_expanded(                                 \
        filter, hash, front_out, mini_out, remainder_out);                   \
  }

DEFINE_FIXED_DECODER(bcf53, BCF53_M, 0)
DEFINE_FIXED_DECODER(bcf36, BCF36_M, 1)
DEFINE_FIXED_DECODER(bcf52t, BCF52T_M, 1)

#define DEFINE_FIXED_BASE_KEY_DECODER(profile_prefix, MINIBUCKETS_, REM_BITS_) \
  static inline __attribute__((always_inline)) void                            \
  profile_prefix##_decode_base_key(const bcf_filter_t *filter, uint64_t hash,  \
      uint32_t *front_out, uint32_t *mini_out, uint32_t *remainder_out) {      \
    const uint64_t quotient = hash >> (REM_BITS_);                             \
    const uint64_t front_quotient = quotient / (MINIBUCKETS_);                 \
    *front_out =                                                               \
        (uint32_t)bcf_fixed_reduce_ordinal(filter, quotient, front_quotient);  \
    *mini_out = (uint32_t)(quotient - front_quotient * (MINIBUCKETS_));        \
    *remainder_out =                                                           \
        (uint32_t)(hash & ((UINT64_C(1) << (REM_BITS_)) - UINT64_C(1)));       \
  }

DEFINE_FIXED_BASE_KEY_DECODER(bcf53, BCF53_M, BCF53_REM_BITS)
DEFINE_FIXED_BASE_KEY_DECODER(bcf36, BCF36_M, BCF36_REM_BITS)
DEFINE_FIXED_BASE_KEY_DECODER(bcf52t, BCF52T_M, BCF52T_REM_BITS)
#undef DEFINE_FIXED_BASE_KEY_DECODER

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(BCF_BMI2_DISPATCH) && !defined(DRAUGR_BCF_TESTING) &&          \
    !defined(__CBMC__) && (defined(__x86_64__) || defined(__i386__))
/* For BCF36 at level zero, quotient < 2^48. Rounding the reciprocal up adds
 * less than 2^-16 to quotient/36, below its minimum nonzero distance 1/36
 * from the next integer; high64 therefore gives the exact quotient directly.
 * Twenty paired AMD 9600X PMU seeds saved 1.25% present-query cycles and
 * 3.3% instructions; absent cycles were near neutral with an unresolved
 * interval. Its AVX2 use stays restricted to general-geometry lookup; the
 * AVX-512 consumer below is qualified separately.
 * Sharing it with mutations previously cost 3.4% AVX2 fill cycles; mutations
 * and other query leaves keep their independently qualified divide.
 * Reducing the combined ordinal first would serialize the mini quotient
 * behind reduction; keep the two products independent. */
static inline __attribute__((always_inline, unused)) uint64_t
bcf36_lookup_base_mini_quotient(uint64_t quotient) {
#if BCF_USE_UINT128
  const uint64_t reciprocal = UINT64_MAX / BCF36_M + UINT64_C(1);
  return (uint64_t)(((__uint128_t)quotient * reciprocal) >> 64u);
#else
  return quotient / BCF36_M;
#endif
}

#define DEFINE_FIXED_BOUND_LOOKUP_QUOTIENT(                                \
    name_, prefix_, M_, rem_bits_, isa_, lookup_, reduce_, mini_quotient_)  \
  static __attribute__((target(isa_))) bool name_(                          \
      const bcf_filter_t *core, uint64_t key) {                             \
    const uint64_t quotient = key >> (rem_bits_);                           \
    const uint64_t front_quotient = (mini_quotient_);                        \
    const uint32_t f = (uint32_t)(reduce_);                                 \
    const uint32_t m =                                                      \
        (uint32_t)(quotient - front_quotient * (M_));                       \
    const uint32_t r = (uint32_t)(key &                                    \
        ((UINT64_C(1) << (rem_bits_)) - UINT64_C(1)));                      \
    return lookup_(core, f, m, r);                                          \
  }

#define DEFINE_FIXED_BOUND_LOOKUP(name_, prefix_, M_, rem_bits_, isa_,       \
                                  lookup_, reduce_)                        \
  DEFINE_FIXED_BOUND_LOOKUP_QUOTIENT(                                      \
      name_, prefix_, M_, rem_bits_, isa_, lookup_, reduce_, quotient / (M_))

#define DEFINE_FIXED_BOUND_PROFILE_AVX2(prefix_, M_, rem_bits_)             \
  DEFINE_FIXED_BOUND_LOOKUP(                                                \
      prefix_##_lookup_key_pow2_avx2, prefix_, M_, rem_bits_, "avx2,bmi2", \
      prefix_##_lookup_base_fused_avx2,                                     \
      front_quotient & (core->base_num_front_buckets - UINT64_C(1)))        \
  DEFINE_FIXED_BOUND_LOOKUP(                                                \
      prefix_##_lookup_key_general_avx2, prefix_, M_, rem_bits_,            \
      "avx2,bmi2", prefix_##_lookup_base_fused_avx2,                       \
      bcf_fixed_reduce_ordinal_nonpower2(core, quotient, front_quotient))

/* A bounded no-shift quotient reduced pow2-query instructions about 1.7%,
 * but twenty paired AMD 9600X seeds did not establish a cycle gain across
 * present and absent queries. Keep both pow2 backends' original division. */
DEFINE_FIXED_BOUND_LOOKUP(
    bcf36_lookup_key_pow2_avx2, bcf36, BCF36_M, BCF36_REM_BITS, "avx2,bmi2",
    bcf36_lookup_base_fused_avx2,
    front_quotient & (core->base_num_front_buckets - UINT64_C(1)))
#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
/* Reuse the common multiplier input instead of shuffling it through MUL's
 * implicit result registers. Twenty-pair AMD 9600X blocks saved 1.3--1.4%
 * present cycles; absent results ranged from neutral to 1% better, and a
 * 95%-negative mix was neutral. No leaf growth; other routes stay unchanged. */
/* A RIP-relative constant operand avoids MOVABS/register transport. Twenty
 * paired AMD 9600X seeds saved about 2% present and 1--2% absent general L0
 * AVX2 query cycles. Mixed/all-FP point coordinates instead cost 3--4%.
 * Keep the independent integer products and the separate AVX512 binding. */
static const uint64_t bcf36_lookup_base_mini_reciprocal =
    UINT64_MAX / BCF36_M + UINT64_C(1);
static __attribute__((target("avx2,bmi2"))) bool
bcf36_lookup_key_general_avx2(const bcf_filter_t *core, uint64_t key) {
  const uint64_t quotient = key >> BCF36_REM_BITS;
  uint64_t low0, low1, mini, combined;
  /* The two unsigned products share their RDX input. Early-clobber outputs
   * may not overwrite it; flags and memory are untouched. High-only intrinsics
   * were lowered back to MUL, restoring the operand shuffles under test. */
  __asm__("mulx %[coefficient], %[low], %[high]"
          : [low] "=&r"(low0), [high] "=&r"(mini)
          : "d"(quotient), [coefficient] "m"(bcf36_lookup_base_mini_reciprocal));
  __asm__("mulx %[coefficient], %[low], %[high]"
          : [low] "=&r"(low1), [high] "=&r"(combined)
          : "d"(quotient), [coefficient] "rm"(core->base_front_reciprocal));
  (void)low0;
  (void)low1;
  const uint32_t f = (uint32_t)(mini -
      (combined >> core->base_front_reciprocal_shift) *
          core->base_num_front_buckets);
  const uint32_t m = (uint32_t)(quotient - mini * BCF36_M);
  const uint32_t r = (uint32_t)(key & UINT64_C(0xffff));
  return bcf36_lookup_base_fused_avx2(core, f, m, r);
}
#else
DEFINE_FIXED_BOUND_LOOKUP_QUOTIENT(
    bcf36_lookup_key_general_avx2, bcf36, BCF36_M, BCF36_REM_BITS,
    "avx2,bmi2", bcf36_lookup_base_fused_avx2,
    bcf_fixed_reduce_ordinal_nonpower2(core, quotient, front_quotient),
    bcf36_lookup_base_mini_quotient(quotient))
#endif
DEFINE_FIXED_BOUND_PROFILE_AVX2(bcf53, BCF53_M, BCF53_REM_BITS)
#undef DEFINE_FIXED_BOUND_PROFILE_AVX2

#if defined(DRAUGR_BCF_AVX512)
DEFINE_FIXED_BOUND_LOOKUP(
    bcf36_lookup_key_pow2_avx512, bcf36, BCF36_M, BCF36_REM_BITS,
    "avx512f,avx512bw,bmi2", bcf36_lookup_base_fused_avx512,
    front_quotient & (core->base_num_front_buckets - UINT64_C(1)))
DEFINE_FIXED_BOUND_LOOKUP(
    bcf36_lookup_key_pow2_vbmi, bcf36, BCF36_M, BCF36_REM_BITS,
    "avx512f,avx512bw,bmi2", bcf36_lookup_base_fused_vbmi,
    front_quotient & (core->base_num_front_buckets - UINT64_C(1)))
#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
/* Reuse the AVX2 consumer's unsigned high-product contract, not its vector
 * policy. In a one-time twenty-seed AMD 9600X PMU campaign this general L0
 * leaf saved about 3--4% present/absent cycles and 3--4% on the tested mixed
 * schedules, retiring about 5% fewer instructions without a frame or new call.
 * Removing the mini quotient's shift and MUL operand moves also shrank the
 * leaf by 16 bytes.
 * Pow2, mutation, threaded and variable-width bindings remain separate. */
/* A fractional-coordinate replacement removed one multiply but serialized
 * address and mini readiness. Five paired AMD 9600X seeds cost 6--10% more
 * present/absent/95%-negative cycles; retain the independent products. */
/* Sharing a=H>>18 for exact /9 and /9F products removed the address postshift
 * and retired about 1.7% fewer AVX512 instructions. Twenty paired seeds plus
 * a descriptor-only control did not establish a repeatable absent/mixed
 * cycle benefit sufficient to justify an extra private coefficient. AVX2
 * retired the same work and its five-seed screen was inconclusive. */
static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline)) bool
bcf36_lookup_key_general_wide_body(const bcf_filter_t *core, uint64_t key,
                                  bcf_base_lookup_decoded_fn lookup) {
  /* A two-coefficient IFMA/VL point decoder also reused this fused consumer,
   * but packing/extracting its lanes cost 4--6% query cycles in paired AMD
   * 9600X screens. Exact split52 products did not rescue that setup cost. */
  const uint64_t quotient = key >> BCF36_REM_BITS;
  const uint64_t coefficient = UINT64_MAX / BCF36_M + UINT64_C(1);
  uint64_t low0, low1, mini, combined;
  __asm__("mulx %[coefficient], %[low], %[high]"
          : [low] "=&r"(low0), [high] "=&r"(mini)
          : "d"(quotient), [coefficient] "rm"(coefficient));
  __asm__("mulx %[coefficient], %[low], %[high]"
          : [low] "=&r"(low1), [high] "=&r"(combined)
          : "d"(quotient), [coefficient] "rm"(core->base_front_reciprocal));
  (void)low0;
  (void)low1;
  const uint32_t f = (uint32_t)(mini -
      (combined >> core->base_front_reciprocal_shift) *
          core->base_num_front_buckets);
  const uint32_t m = (uint32_t)(quotient - mini * BCF36_M);
  const uint32_t r = (uint32_t)(key & UINT64_C(0xffff));
  return lookup(core, f, m, r);
}
static __attribute__((target("avx512f,avx512bw,bmi2"))) bool
bcf36_lookup_key_general_avx512(const bcf_filter_t *core, uint64_t key) {
  return bcf36_lookup_key_general_wide_body(
      core, key, bcf36_lookup_base_fused_avx512);
}
static __attribute__((target("avx512f,avx512bw,bmi2"))) bool
bcf36_lookup_key_general_vbmi(const bcf_filter_t *core, uint64_t key) {
  return bcf36_lookup_key_general_wide_body(
      core, key, bcf36_lookup_base_fused_vbmi);
}
#else
DEFINE_FIXED_BOUND_LOOKUP_QUOTIENT(
    bcf36_lookup_key_general_avx512, bcf36, BCF36_M, BCF36_REM_BITS,
    "avx512f,avx512bw,bmi2", bcf36_lookup_base_fused_avx512,
    bcf_fixed_reduce_ordinal_nonpower2(core, quotient, front_quotient),
    bcf36_lookup_base_mini_quotient(quotient))
DEFINE_FIXED_BOUND_LOOKUP_QUOTIENT(
    bcf36_lookup_key_general_vbmi, bcf36, BCF36_M, BCF36_REM_BITS,
    "avx512f,avx512bw,bmi2", bcf36_lookup_base_fused_vbmi,
    bcf_fixed_reduce_ordinal_nonpower2(core, quotient, front_quotient),
    bcf36_lookup_base_mini_quotient(quotient))
#endif
DEFINE_FIXED_BOUND_LOOKUP(
    bcf53_lookup_key_pow2_avx512, bcf53, BCF53_M, BCF53_REM_BITS,
    "avx512f,avx512bw,bmi2", bcf53_lookup_base_fused_avx512,
    front_quotient & (core->base_num_front_buckets - UINT64_C(1)))
static __attribute__((target("avx512f,avx512bw,bmi2"))) bool
bcf53_lookup_key_general_avx512(const bcf_filter_t *core, uint64_t key) {
  /* Preparing the byte needle before division kept this leaf frame-free,
   * but added retired work and cost about 7.5% absent-query cycles in a
   * five-seed AMD 9600X screen. Keep broadcast in the fused front consumer. */
  const uint64_t quotient = key >> BCF53_REM_BITS;
  const uint64_t front_quotient = quotient / BCF53_M;
  uint32_t f = (uint32_t)bcf_fixed_reduce_ordinal_nonpower2(
      core, quotient, front_quotient);
  uint32_t m = (uint32_t)(quotient - front_quotient * BCF53_M);
  uint32_t r = (uint32_t)(key & UINT64_C(0xff));
  /* End decoder operand lifetimes before inlined selection. This emits no
   * instruction, but prevents GCC 15 from adding callee-saved register spills.
   * It neither publishes state nor synchronizes memory. */
  __asm__("" : "+r"(f), "+r"(m), "+r"(r));
  return bcf53_lookup_base_fused_avx512_body(core, f, m, r);
}
#endif
#undef DEFINE_FIXED_BOUND_LOOKUP
#undef DEFINE_FIXED_BOUND_LOOKUP_QUOTIENT

static bool bcf53_lookup_key_base_selected(const bcf_filter_t *core,
                                           uint64_t key) {
  uint32_t f, m, r;
  bcf53_decode_base_key(core, key, &f, &m, &r);
  return g_bcf53_base_lookup(core, f, m, r);
}

static bool bcf53_lookup_key_expanded_selected(const bcf_filter_t *core,
                                               uint64_t key) {
  uint32_t f, m, r;
  bcf53_decode_reference_expanded(core, key, &f, &m, &r);
  const bcf_query_result_t front = query_front_bucket_bcf53_expanded(
      core->front_buckets + (size_t)f * BCF53_BUCKET_BYTES, m, r,
      core->front_element_bits);
  return bcf_lookup_after_front(core, f, m, r, front);
}

static bool bcf36_lookup_key_base_selected(const bcf_filter_t *core,
                                           uint64_t key) {
  uint32_t f, m, r;
  bcf36_decode_base_key(core, key, &f, &m, &r);
  return g_bcf36_base_lookup(core, f, m, r);
}

/* Expanded BCF36 keeps its 36 separators and 28-slot front. The selected
 * run's exclusive end certifies underfull/below-boundary misses directly;
 * only a full terminal run needs the greater-than scan. Twenty paired AMD
 * 9600X seeds at level 3 and 85% load saved 14--15% present and 23--24%
 * absent point-query cycles across static and managed paths. All widths
 * 1--15 share this reader; scalar and decoded/batch bindings stay separate.
 * Combined LTO also changed an untouched X helper's lowering: its noisy
 * present-query guard medians cost 2.9%, then 0.9%. This disclosed compiler
 * interaction was accepted; it is not a T/X performance improvement. */
/* This private reader consumes initialized BCF36 generations: width=16-L
 * is 1--15 and slot is 0--27. Its four-byte load ends at payload offset
 * floor(27*15/8)+4=54, inside the 56 readable payload bytes. SHRX/BZHI
 * avoids general-width cases and a live mask register without changing the
 * read footprint. Twenty paired AMD 9600X O3/LTO trials at level 3 and 85%
 * load saved 2.4--2.6% present/absent point-query cycles and 4--6% instructions.
 * Generic readers, scalar fallback and tagged X records keep their domains. */
/* Bit-position-only loops with one-hot endpoints saved instructions and
 * two registers, but twenty paired AMD 9600X L3 trials cost 2.3% present-query
 * cycles. Keep slot/count induction: endpoint setup and loop control can
 * outweigh the smaller scan state. */
static inline __attribute__((target("bmi2"), always_inline)) uint32_t
bcf36_read_expanded_front_bmi2(const uint8_t *payload, uint32_t slot,
                              uint32_t width) {
  const uint32_t bit = slot * width;
  uint32_t word;
  memcpy(&word, payload + (bit >> 3u), sizeof(word));
  word = bcf_metadata_word32_from_le(word);
  return _bzhi_u32(word >> (bit & 7u), width);
}

/* Record countdowns saved 4--5% of query instructions and one register on
 * AMD 9600X, but paired full-query screens and a longer follow-up did not
 * qualify a cycle gain. Keep the interval loops and their entry shape. */
static inline __attribute__((target("bmi2"), always_inline)) bcf_query_result_t
query_front_bucket_bcf36_expanded_bmi2(const uint8_t *bucket, uint32_t m,
                                      uint32_t remainder,
                                      uint32_t element_bits) {
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  const uint64_t rank = UINT64_C(1) << m;
  const uint64_t ending = _pdep_u64(rank, ~metadata);
  const uint64_t preceding = _pdep_u64(rank, ~(metadata << 1u));
  const uint64_t live = (ending - preceding) >> m;
  uint32_t start = 0u, end = 0u;
  const uint8_t *payload = bucket + 8u;
  if (live != 0u) {
    start = (uint32_t)__builtin_ctzll(live);
    end = start + (uint32_t)__builtin_popcountll(live);
    for (uint32_t i = start; i < end; ++i)
      if (bcf36_read_expanded_front_bmi2(payload, i, element_bits) == remainder)
        return BCF_PRESENT;
  }
  if ((ending >> m) < (UINT64_C(1) << BCF36_FRONT_CAPACITY))
    return BCF_ABSENT;
  for (uint32_t i = start; i < end; ++i)
    if (bcf36_read_expanded_front_bmi2(payload, i, element_bits) > remainder)
      return BCF_ABSENT;
  return BCF_POTENTIAL_BACKYARD;
}

/* Only canonical expanded fixed BCF36 reaches this continuation. Its 58-bit
 * metadata and 5--19-bit records admit one bounded four-byte read per live
 * slot, without generic layout/view scratch. Twenty paired AMD 9600X L3
 * trials saved 11--12% of complete-query cycles; width, CRUMB and live-run tests
 * remain exact, and the second choice is still queried only after a miss. */
static inline __attribute__((target("bmi2"), always_inline)) bool
bcf36_query_expanded_back_bmi2(const bcf_filter_t *core, uint32_t b,
                              uint32_t m, uint32_t combined, uint32_t width) {
  const uint8_t *bucket = core->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = bcf_metadata_word_from_le(metadata) & UINT64_C(0x03ffffffffffffff);
  const bcf_query_run_mask_t run = bcf_query_run_mask(metadata, 0u, m, 0u, false);
  if (run.mask == 0u)
    return false;
  const uint32_t start = (uint32_t)__builtin_ctzll(run.mask);
  const uint32_t end = start + (uint32_t)__builtin_popcountll(run.mask);
  for (uint32_t slot = start; slot < end; ++slot) {
    const uint32_t bit = slot * width;
    uint32_t word;
    memcpy(&word, bucket + 8u + (bit >> 3u), sizeof(word));
    word = bcf_metadata_word32_from_le(word);
    if (_bzhi_u32(word >> (bit & 7u), width) == combined)
      return true;
  }
  return false;
}
static __attribute__((target("bmi2"), noinline)) bool
bcf36_expanded_backyards_bmi2(const bcf_filter_t *core, uint32_t f,
                             uint32_t m, uint32_t r) {
  BCF_TEST_EVENT(query_back_probe);
  uint32_t b0, b1, c0, c1;
  bcf_fixed_c8_front_to_back(f, core->scale, &b0, &b1, &c0, &c1);
  const uint32_t bits = BCF36_REM_BITS - core->expansion_level;
  BCF_TEST_EVENT(query_back_probe_b0);
  if (bcf36_query_expanded_back_bmi2(core, b0, m, r | (c0 << bits), bits + 4u)) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b0);
    return true;
  }
  BCF_TEST_EVENT(query_back_probe_b1);
  if (bcf36_query_expanded_back_bmi2(core, b1, m, r | (c1 << bits), bits + 4u)) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b1);
    return true;
  }
  BCF_TEST_EVENT(query_back_miss);
  return false;
}
static __attribute__((target("bmi2"), noinline)) bool
bcf36_expanded_verdict_bmi2(const bcf_filter_t *core, uint32_t f,
                           uint32_t m, uint32_t r, bcf_query_result_t result) {
  if (result == BCF_PRESENT) {
    BCF_TEST_EVENT(query_front_hit);
    return true;
  }
  if (result != BCF_POTENTIAL_BACKYARD) {
    BCF_TEST_EVENT(query_pruned_absent);
    return false;
  }
  return bcf36_expanded_backyards_bmi2(core, f, m, r);
}
static __attribute__((target("bmi2"))) bool
bcf36_lookup_key_expanded_bmi2(const bcf_filter_t *core, uint64_t key) {
  /* Direct current-geometry reduction saved about 4% absent-query cycles,
   * but cost 6.6% present-query cycles in paired AMD 9600X L3 screens and
   * follow-up, with about 6% more branches. Keep the split/rejoin decoder. */
  uint32_t f, m, r;
  bcf36_decode_direct_expanded(core, key, &f, &m, &r);
  const bcf_query_result_t front = query_front_bucket_bcf36_expanded_bmi2(
      core->front_buckets + (size_t)f * BCF36_BUCKET_BYTES, m, r,
      (uint32_t)core->base_rem_bits - core->expansion_level);
  /* Direct front-result returns with a shared cold continuation retired
   * fewer instructions but cost about 7% present-query cycles in a paired
   * five-seed screen. Keep the tri-state join: branch count alone did not
   * predict successful-hit cost. */
  /* An earlier typed continuation exceeded its text budget before timing.
   * Specializing only the unresolved body keeps the tri-state join compact. */
  return bcf36_expanded_verdict_bmi2(core, f, m, r, front);
}

#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
/* With F=B*2^L, w=16-L and q=H>>w, the canonical coordinates are
 * u=floor(q/36), v=floor((H>>16)/(36*B)), f=u-v*F, m=q-36*u.
 * The established base reciprocal computes v independently of u. Binding
 * GENERAL geometry before publication removes the old per-query geometry
 * branch; pow2 keeps its original mask decoder. Twenty paired AMD 9600X L3
 * trials saved 4--5% of cycles across present and negative mixes. */
/* Batch specialization below requires this real production binding;
 * testing/proof configurations intentionally omit it. */
#define BCF36_GENERAL_L3_BINDING 1
static inline __attribute__((always_inline)) uint32_t
bcf36_decode_expanded_general(const bcf_filter_t *core, uint64_t key,
                              uint32_t *f, uint32_t *m, uint32_t *r) {
  const uint32_t width = BCF36_REM_BITS - core->expansion_level;
  const uint64_t q = key >> width;
  const uint64_t u = q / BCF36_M;
  const uint64_t v = (uint64_t)(((__uint128_t)(key >> BCF36_REM_BITS) *
                                core->base_front_reciprocal) >> 64u) >>
                     core->base_front_reciprocal_shift;
  *f = (uint32_t)(u - v * core->num_front_buckets);
  *m = (uint32_t)(q - u * BCF36_M);
  *r = (uint32_t)(key & ((UINT64_C(1) << width) - 1u));
  return width;
}
static __attribute__((target("bmi2"))) bool
bcf36_lookup_key_expanded_general_bmi2(const bcf_filter_t *core, uint64_t key) {
  uint32_t f, m, r;
  const uint32_t width = bcf36_decode_expanded_general(core, key, &f, &m, &r);
  const bcf_query_result_t front = query_front_bucket_bcf36_expanded_bmi2(
      core->front_buckets + (size_t)f * BCF36_BUCKET_BYTES, m, r, width);
  return bcf36_expanded_verdict_bmi2(core, f, m, r, front);
}
/* At L8 the 28 front records are bytes. One 256-bit image replaces packed
 * extraction; its four extra lanes are excluded by the exact live-run mask.
 * Twenty paired AMD 9600X O3/LTO trials saved 48% present and 55% absent
 * point-query cycles at 85% load, and 40% sparse-present cycles. Native VL
 * predicates did not improve on this narrow AVX2 algorithm. Keep equality
 * first and compute unsigned greater-than only for a full terminal miss.
 * The load ends at byte 39 of the native bucket, not at a serialized buffer. */
static inline __attribute__((target("avx2,bmi2"), always_inline))
bcf_query_result_t bcf36_front_l8_bytes_avx2(
    const uint8_t *bucket, uint32_t m, uint32_t r) {
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  const uint64_t rank = UINT64_C(1) << m;
  const uint64_t ending = _pdep_u64(rank, ~metadata);
  const uint64_t preceding = _pdep_u64(rank, ~(metadata << 1u));
  const uint32_t live = (uint32_t)((ending - preceding) >> m);
  const __m256i image = _mm256_loadu_si256((const __m256i_u *)(bucket + 8u));
  const __m256i needle = _mm256_set1_epi8((char)r);
  const uint32_t equal = (uint32_t)_mm256_movemask_epi8(
      _mm256_cmpeq_epi8(image, needle));
  if (equal & live)
    return BCF_PRESENT;
  if ((ending >> m) < (UINT64_C(1) << BCF36_FRONT_CAPACITY))
    return BCF_ABSENT;
  if (live == 0u)
    return BCF_POTENTIAL_BACKYARD;
  const __m256i sign = _mm256_set1_epi8((char)0x80);
  const uint32_t greater = (uint32_t)_mm256_movemask_epi8(
      _mm256_cmpgt_epi8(_mm256_xor_si256(image, sign),
                       _mm256_xor_si256(needle, sign)));
  return greater & live ? BCF_ABSENT : BCF_POTENTIAL_BACKYARD;
}
static __attribute__((target("avx2,bmi2"))) bool
bcf36_lookup_key_l8_general_avx2(const bcf_filter_t *core, uint64_t key) {
  uint32_t f, m, r;
  (void)bcf36_decode_expanded_general(core, key, &f, &m, &r);
  const bcf_query_result_t front = bcf36_front_l8_bytes_avx2(
      core->front_buckets + (size_t)f * BCF36_BUCKET_BYTES, m, r);
  return bcf36_expanded_verdict_bmi2(core, f, m, r, front);
}
/* L2 keeps the L3 first-hit gate before repeated-needle setup. Four 14-bit
 * fields occupy 56 bits; clipped guard flags exclude the partial last group.
 * Twenty paired AMD 9600X trials saved about 4.7% dense-present and 4.4%
 * sparse-present point-query cycles. Literal scalar14 alone did not help.
 * The longest eight-byte read ends at bucket byte 62. Greater-than still
 * examines the entire original run, including the peeled first record. */
static inline __attribute__((target("bmi2"), always_inline)) bcf_query_result_t
bcf36_front_l2_first_groups(const uint8_t *bucket, uint32_t m, uint32_t r) {
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  const uint64_t rank = UINT64_C(1) << m;
  const uint64_t ending = _pdep_u64(rank, ~metadata);
  const uint64_t preceding = _pdep_u64(rank, ~(metadata << 1u));
  const uint64_t live = (ending - preceding) >> m;
  const uint8_t *payload = bucket + 8u;
  uint32_t start = 0u, end = 0u;
  if (live != 0u) {
    start = (uint32_t)__builtin_ctzll(live);
    if (bcf36_read_expanded_front_bmi2(payload, start, 14u) == r)
      return BCF_PRESENT;
    const uint64_t remaining = live & (live - 1u);
    end = start + 1u;
    if (remaining != 0u) {
      end += (uint32_t)__builtin_popcountll(remaining);
      const uint64_t low = UINT64_C(0x40010004001);
      const uint64_t guard = UINT64_C(0x80020008002000);
      const uint64_t needle = r * low;
      for (uint32_t i = start + 1u; i < end; i += 4u) {
        const uint32_t bit = i * 14u;
        uint64_t word;
        memcpy(&word, payload + (bit >> 3u), sizeof(word));
        const uint64_t x = (bcf_metadata_word_from_le(word) >> (bit & 7u)) ^ needle;
        const uint64_t flags = ~(((x | guard) - low) | x) & guard;
        const uint32_t n = end - i < 4u ? end - i : 4u;
        if ((flags & (guard >> ((4u - n) * 14u))) != 0u)
          return BCF_PRESENT;
      }
    }
  }
  if ((ending >> m) < (UINT64_C(1) << BCF36_FRONT_CAPACITY))
    return BCF_ABSENT;
  for (uint32_t i = start; i < end; ++i)
    if (bcf36_read_expanded_front_bmi2(payload, i, 14u) > r)
      return BCF_ABSENT;
  return BCF_POTENTIAL_BACKYARD;
}
static __attribute__((target("bmi2"))) bool
bcf36_lookup_key_l2_general_bmi2(const bcf_filter_t *core, uint64_t key) {
  uint32_t f, m, r;
  (void)bcf36_decode_expanded_general(core, key, &f, &m, &r);
  const bcf_query_result_t front = bcf36_front_l2_first_groups(
      core->front_buckets + (size_t)f * BCF36_BUCKET_BYTES, m, r);
  return bcf36_expanded_verdict_bmi2(core, f, m, r, front);
}
#if defined(DRAUGR_BCF_AVX512)
/* L4 backyard records are native 16-bit words, including their CRUMB.
 * Keep the empty-run gate and query the second choice only after a miss.
 * The whole-image word mask is shifted past four metadata words and clipped
 * to the exact run; unused physical words cannot match. Twenty paired AMD
 * 9600X trials saved 3.9% present and 3.1% absent complete-query cycles.
 * Scalar16 and two-image AVX2 alternatives did not qualify. Other widths
 * retain packed readers; this load is never used on a T lock byte. */
static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline)) bool
bcf36_l4_back_words(const bcf_filter_t *core, uint32_t b, uint32_t m,
                    uint32_t combined) {
  const uint8_t *bucket = core->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata &= UINT64_C(0x03ffffffffffffff);
  const bcf_query_run_mask_t run = bcf_query_run_mask(metadata, 0u, m, 0u, false);
  if (run.mask == 0u)
    return false;
  const __m512i image = _mm512_loadu_si512((const void *)bucket);
  const uint32_t equal = (uint32_t)_mm512_cmpeq_epi16_mask(
      image, _mm512_set1_epi16((short)combined));
  return ((equal >> 4u) & (uint32_t)run.mask) != 0u;
}
static __attribute__((target("avx512f,avx512bw,bmi2"), noinline)) bool
bcf36_l4_verdict_words(const bcf_filter_t *core, uint32_t f, uint32_t m,
                       uint32_t r, bcf_query_result_t result) {
  if (result == BCF_PRESENT) {
    BCF_TEST_EVENT(query_front_hit);
    return true;
  }
  if (result != BCF_POTENTIAL_BACKYARD) {
    BCF_TEST_EVENT(query_pruned_absent);
    return false;
  }
  BCF_TEST_EVENT(query_back_probe);
  uint32_t b0, b1, c0, c1;
  bcf_fixed_c8_front_to_back(f, core->scale, &b0, &b1, &c0, &c1);
  BCF_TEST_EVENT(query_back_probe_b0);
  if (bcf36_l4_back_words(core, b0, m, r | (c0 << 12u))) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b0);
    return true;
  }
  BCF_TEST_EVENT(query_back_probe_b1);
  if (bcf36_l4_back_words(core, b1, m, r | (c1 << 12u))) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b1);
    return true;
  }
  BCF_TEST_EVENT(query_back_miss);
  return false;
}
static __attribute__((target("bmi2"))) bool
bcf36_lookup_key_l4_general_avx512(const bcf_filter_t *core, uint64_t key) {
  uint32_t f, m, r;
  const uint32_t width = bcf36_decode_expanded_general(core, key, &f, &m, &r);
  const bcf_query_result_t front = query_front_bucket_bcf36_expanded_bmi2(
      core->front_buckets + (size_t)f * BCF36_BUCKET_BYTES, m, r, width);
  return bcf36_l4_verdict_words(core, f, m, r, front);
}
#endif
/* GENERAL L3 fixes the front/back widths at 13/17 bits; other levels, pow2
 * and scalar keep their separate bindings. Unconditional grouped front
 * equality cost about 7% sparse-present cycles in paired AMD 9600X trials.
 * Testing the first record before group setup repaired that loss (see below).
 * Grouped 17-bit backyards lost present-query cycles; a first-hit repair
 * brought that path near neutral but did not earn retention. Keep scalar17. */
static __attribute__((target("bmi2"), noinline)) bool
bcf36_l3_backyards_bmi2(const bcf_filter_t *core, uint32_t f,
                       uint32_t m, uint32_t r) {
  BCF_TEST_EVENT(query_back_probe);
  uint32_t b0, b1, c0, c1;
  bcf_fixed_c8_front_to_back(f, core->scale, &b0, &b1, &c0, &c1);
  BCF_TEST_EVENT(query_back_probe_b0);
  if (bcf36_query_expanded_back_bmi2(core, b0, m, r | (c0 << 13u), 17u)) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b0);
    return true;
  }
  BCF_TEST_EVENT(query_back_probe_b1);
  if (bcf36_query_expanded_back_bmi2(core, b1, m, r | (c1 << 13u), 17u)) {
    BCF_TEST_EVENT(query_back_hit);
    BCF_TEST_EVENT(query_back_hit_b1);
    return true;
  }
  BCF_TEST_EVENT(query_back_miss);
  return false;
}
static __attribute__((target("bmi2"), noinline)) bool
bcf36_l3_verdict_bmi2(const bcf_filter_t *core, uint32_t f, uint32_t m,
                     uint32_t r, bcf_query_result_t result) {
  if (result == BCF_PRESENT) {
    BCF_TEST_EVENT(query_front_hit);
    return true;
  }
  if (result != BCF_POTENTIAL_BACKYARD) {
    BCF_TEST_EVENT(query_pruned_absent);
    return false;
  }
  return bcf36_l3_backyards_bmi2(core, f, m, r);
}
/* Pay POPCNT and repeated-needle setup only after the first record misses.
 * Twenty paired AMD 9600X O3/LTO L3 trials saved 9% dense-present and 4.5%
 * sparse-present cycles versus the literal scalar loop. Pure-negative cycles
 * were inconclusive: extra instructions traded against fewer branch misses.
 * Guarded flags are exact per field; clip inactive fields before testing.
 * The last eight-byte read starts at bucket byte 51 and ends at byte 58,
 * within the 56-byte native payload.
 * A scalar word reservoir added live-field branches without a useful gain.
 * Borrow-tolerant Boolean flags and a VBMI extractor also missed their
 * incremental gates; fewer instructions alone did not justify those paths. */
static inline __attribute__((target("bmi2"), always_inline)) bcf_query_result_t
bcf36_front_l3_first_groups(const uint8_t *bucket, uint32_t m, uint32_t r) {
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  const uint64_t rank = UINT64_C(1) << m;
  const uint64_t ending = _pdep_u64(rank, ~metadata);
  const uint64_t preceding = _pdep_u64(rank, ~(metadata << 1u));
  const uint64_t live = (ending - preceding) >> m;
  const uint8_t *payload = bucket + 8u;
  uint32_t start = 0u, end = 0u;
  if (live != 0u) {
    start = (uint32_t)__builtin_ctzll(live);
    if (bcf36_read_expanded_front_bmi2(payload, start, 13u) == r)
      return BCF_PRESENT;
    const uint64_t remaining = live & (live - 1u);
    end = start + 1u;
    if (remaining != 0u) {
      end += (uint32_t)__builtin_popcountll(remaining);
      const uint64_t low = UINT64_C(0x8004002001);
      const uint64_t guard = UINT64_C(0x8004002001000);
      const uint64_t needle = r * low;
      for (uint32_t i = start + 1u; i < end; i += 4u) {
        const uint32_t bit = i * 13u;
        uint64_t word;
        memcpy(&word, payload + (bit >> 3u), sizeof(word));
        const uint64_t x = (bcf_metadata_word_from_le(word) >> (bit & 7u)) ^ needle;
        const uint64_t flags = ~(((x | guard) - low) | x) & guard;
        const uint32_t n = end - i < 4u ? end - i : 4u;
        if ((flags & (guard >> ((4u - n) * 13u))) != 0u)
          return BCF_PRESENT;
      }
    }
  }
  if ((ending >> m) < (UINT64_C(1) << BCF36_FRONT_CAPACITY))
    return BCF_ABSENT;
  for (uint32_t i = start; i < end; ++i)
    if (bcf36_read_expanded_front_bmi2(payload, i, 13u) > r)
      return BCF_ABSENT;
  return BCF_POTENTIAL_BACKYARD;
}
static __attribute__((target("bmi2"))) bool
bcf36_lookup_key_l3_general_bmi2(const bcf_filter_t *core, uint64_t key) {
  /* Same split/rejoin identity as bcf36_decode_expanded_general: the
   * generation supplies F=B*8, while the base reciprocal still consumes
   * H>>16. The full input domain and both independent quotients are retained. */
  const uint64_t q = key >> 13u;
  const uint64_t u = q / BCF36_M;
  const uint64_t v = (uint64_t)(((__uint128_t)(key >> BCF36_REM_BITS) *
                                core->base_front_reciprocal) >> 64u) >>
                     core->base_front_reciprocal_shift;
  const uint32_t f = (uint32_t)(u - v * core->num_front_buckets);
  const uint32_t m = (uint32_t)(q - u * BCF36_M);
  const uint32_t r = (uint32_t)(key & 8191u);
  const bcf_query_result_t front = bcf36_front_l3_first_groups(
      core->front_buckets + (size_t)f * BCF36_BUCKET_BYTES, m, r);
  return bcf36_l3_verdict_bmi2(core, f, m, r, front);
}
#endif
static bool bcf36_lookup_key_expanded_selected(const bcf_filter_t *core,
                                               uint64_t key) {
  /* A separate bounded /36 point leaf for levels 1--11 added over 800 bytes
   * to a whole-program build, even when sharing cold backyard work. Keep one
   * expanded decoder rather than clone it to remove a single quotient shift. */
  uint32_t f, m, r;
  bcf36_decode_direct_expanded(core, key, &f, &m, &r);
  const bcf_query_result_t front = query_front_bucket_bcf36_expanded(
      core->front_buckets + (size_t)f * BCF36_BUCKET_BYTES, m, r,
      core->front_element_bits);
  return bcf36_lookup_after_front(core, f, m, r, front);
}

#define DEFINE_FIXED_EXPANDED_MUTATIONS(prefix_, decode_)                    \
  static bcf_err_t prefix_##_insert_key_expanded(                            \
      bcf_filter_t *core, uint64_t key) {                                    \
    uint32_t f, m, r;                                                        \
    decode_(core, key, &f, &m, &r);                                          \
    return bcf_internal_insert_decoded(core, f, m, r);                        \
  }                                                                         \
  static bcf_err_t prefix_##_delete_key_expanded(                            \
      bcf_filter_t *core, uint64_t key) {                                    \
    uint32_t f, m, r;                                                        \
    decode_(core, key, &f, &m, &r);                                          \
    return bcf_internal_delete_decoded(core, f, m, r);                        \
  }
DEFINE_FIXED_EXPANDED_MUTATIONS(bcf53, bcf53_decode_reference_expanded)
DEFINE_FIXED_EXPANDED_MUTATIONS(bcf36, bcf36_decode_direct_expanded)
#undef DEFINE_FIXED_EXPANDED_MUTATIONS

#define DEFINE_FIXED_FALLBACK_MUTATIONS(prefix_, insert_, delete_)            \
  static bcf_err_t prefix_##_insert_key_fallback(                            \
      bcf_filter_t *core, uint64_t key) {                                    \
    return core->expansion_level == 0u                                      \
               ? insert_(core, key)                                        \
               : prefix_##_insert_key_expanded(core, key);                  \
  }                                                                         \
  static bcf_err_t prefix_##_delete_key_fallback(                            \
      bcf_filter_t *core, uint64_t key) {                                    \
    return core->expansion_level == 0u                                      \
               ? delete_(core, key)                                        \
               : prefix_##_delete_key_expanded(core, key);                  \
  }
DEFINE_FIXED_FALLBACK_MUTATIONS(bcf53, g_bcf53_base_insert_key, g_bcf53_base_delete_key)
DEFINE_FIXED_FALLBACK_MUTATIONS(bcf36, g_bcf36_base_insert_key, g_bcf36_base_delete_key)
#undef DEFINE_FIXED_FALLBACK_MUTATIONS

static bool bcf52t_lookup_key_base_selected(const bcf_filter_t *core,
                                            uint64_t key) {
  uint32_t f, m, r;
  /* One-time AMD 9600X trials did not qualify separate geometry leaves.
   * A later bounded /52 saved under 1% of instructions without a consistent
   * query-cycle gain; shared-input MULX added a saved register and increased
   * pow2 work. Factor-first /13 also failed the query guards. Keep this decoder. */
  bcf52t_decode_base_key(core, key, &f, &m, &r);
  /* Point lookup owns the mutable lock state; the generation binding itself
   * is representation-immutable and therefore uses the common const leaf
   * signature shared by all fixed profiles. */
  return bcf_lookup_bcf52t_decoded_generation((bcf_filter_t *)core, f, m, r,
                                               true);
}

static bool bcf52t_lookup_key_expanded_selected(const bcf_filter_t *core,
                                                uint64_t key) {
  uint32_t f, m, r;
  bcf52t_decode_direct_expanded(core, key, &f, &m, &r);
  return bcf_lookup_bcf52t_decoded_generation((bcf_filter_t *)core, f, m, r,
                                               false);
}

static inline bool bcf_has_fixed_profile_geometry(const bcf_filter_t *bf,
                                                  uint32_t minibuckets,
                                                  uint32_t front_capacity,
                                                  uint32_t back_capacity,
                                                  uint32_t rem_bits) {
  return bf->cfg.minibuckets == minibuckets &&
         bf->cfg.front_capacity == front_capacity &&
         bf->cfg.back_capacity == back_capacity &&
         bf->base_rem_bits == rem_bits &&
         (uint32_t)bf->cfg.rem_bits + bf->expansion_level == rem_bits &&
         bf->cfg.crumb_bits == BCF53_CRUMB_BITS &&
         bf->cfg.front_back_ratio == BCF53_FRONT_BACK_RATIO &&
         bf->cfg.bucket_bytes == BCF53_BUCKET_BYTES;
}

static void bcf_bind_generation_lookup(bcf_filter_t *bf) {
  /* Bind mutation leaves at the same prepublication seam as lookup. The
   * matching-profile static entry points require an initialized generation;
   * ordinary fallback bindings preserve their existing nonstandard-geometry
   * dispatch without adding a NULL/level test to every optimized operation. */
  bf->fixed_lookup_key = NULL;
  bf->fixed_insert_key = NULL;
  bf->fixed_delete_key = NULL;
  if (bf->cfg.minibuckets == BCF36_M) {
    bf->fixed_insert_key = bcf36_insert_key_fallback;
    bf->fixed_delete_key = bcf36_delete_key_fallback;
  } else if (bf->cfg.minibuckets == BCF53_M) {
    bf->fixed_insert_key = bcf53_insert_key_fallback;
    bf->fixed_delete_key = bcf53_delete_key_fallback;
  }
  const bool profile36 = bcf_has_fixed_profile_geometry(
      bf, BCF36_M, BCF36_FRONT_CAPACITY, BCF36_BACK_CAPACITY, BCF36_REM_BITS);
  const bool profile53 = bcf_has_fixed_profile_geometry(
      bf, BCF53_M, BCF53_FRONT_CAPACITY, BCF53_BACK_CAPACITY, BCF53_REM_BITS);
  const bool profile52t = bcf_has_fixed_profile_geometry(
      bf, BCF52T_M, BCF52T_FRONT_CAPACITY, BCF52T_BACK_CAPACITY,
      BCF52T_REM_BITS);
  if (!profile36 && !profile53 && !profile52t)
    return;
  if (profile36) {
    bf->fixed_insert_key = bf->expansion_level == 0u
        ? g_bcf36_base_insert_key : bcf36_insert_key_expanded;
    bf->fixed_delete_key = bf->expansion_level == 0u
        ? g_bcf36_base_delete_key : bcf36_delete_key_expanded;
  } else if (profile53) {
    bf->fixed_insert_key = bf->expansion_level == 0u
        ? g_bcf53_base_insert_key : bcf53_insert_key_expanded;
    bf->fixed_delete_key = bf->expansion_level == 0u
        ? g_bcf53_base_delete_key : bcf53_delete_key_expanded;
  }
  if (profile52t) {
    /* Native-LTO bound front leaves with a shared locked continuation
     * removed an indirect call, but added over 2 KiB of linked text even
     * after sharing and lifetime rescues. They were not timed or retained. */
    bf->fixed_lookup_key = bf->expansion_level == 0u
                               ? bcf52t_lookup_key_base_selected
                               : bcf52t_lookup_key_expanded_selected;
    return;
  }
  if (bf->expansion_level != 0u) {
    bf->fixed_lookup_key = profile36
                               ? bcf36_lookup_key_expanded_selected
                               : bcf53_lookup_key_expanded_selected;
    if (profile36 && bcf_runtime_dispatch_has_bmi2() &&
        bcf_runtime_dispatch_get_selected_kernel() != 0) {
      bf->fixed_lookup_key = bcf36_lookup_key_expanded_bmi2;
#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
      if ((bf->base_num_front_buckets & (bf->base_num_front_buckets - 1u)) != 0u) {
        bf->fixed_lookup_key = bf->expansion_level == 3u
            ? bcf36_lookup_key_l3_general_bmi2
            : bcf36_lookup_key_expanded_general_bmi2;
        if (bf->expansion_level == 8u && __builtin_cpu_supports("avx2"))
          bf->fixed_lookup_key = bcf36_lookup_key_l8_general_avx2;
        else if (bf->expansion_level == 2u)
          bf->fixed_lookup_key = bcf36_lookup_key_l2_general_bmi2;
#if defined(DRAUGR_BCF_AVX512)
        else if (bf->expansion_level == 4u &&
                 bcf_runtime_dispatch_get_selected_kernel() == 2)
          bf->fixed_lookup_key = bcf36_lookup_key_l4_general_avx512;
#endif
      }
#endif
    }
    return;
  }
  bf->fixed_lookup_key = profile36
                             ? bcf36_lookup_key_base_selected
                             : bcf53_lookup_key_base_selected;
  if (!bcf_runtime_dispatch_has_bmi2())
    return;
  const bool power2 =
      (bf->base_num_front_buckets & (bf->base_num_front_buckets - 1u)) == 0u;
  const int kernel = bcf_runtime_dispatch_get_selected_kernel();
  if (kernel == 1) {
    if (profile36)
      bf->fixed_lookup_key = power2 ? bcf36_lookup_key_pow2_avx2
                                    : bcf36_lookup_key_general_avx2;
    else
      bf->fixed_lookup_key = power2 ? bcf53_lookup_key_pow2_avx2
                                    : bcf53_lookup_key_general_avx2;
  } else if (kernel == 2) {
#if defined(DRAUGR_BCF_AVX512)
#if defined(__x86_64__)
    if (profile36 && !power2 &&
        bf->fixed_delete_key == bcf36_base_delete_key_avx512)
      bf->fixed_delete_key = bcf36_base_delete_key_general_avx512;
#endif
    if (profile36) {
      if (bcf_runtime_dispatch_has_avx512vbmi())
        bf->fixed_lookup_key = power2 ? bcf36_lookup_key_pow2_vbmi
                                      : bcf36_lookup_key_general_vbmi;
      else
        bf->fixed_lookup_key = power2 ? bcf36_lookup_key_pow2_avx512
                                      : bcf36_lookup_key_general_avx512;
    } else
      bf->fixed_lookup_key = power2 ? bcf53_lookup_key_pow2_avx512
                                    : bcf53_lookup_key_general_avx512;
#endif
  }
}
#else
static void bcf_bind_generation_lookup(bcf_filter_t *bf) {
  bf->fixed_lookup_key = NULL;
  bf->fixed_insert_key = NULL;
  bf->fixed_delete_key = NULL;
}
#endif

/* Construction binds each optimized fixed generation to a whole-key leaf. This
 * removes repeated level/profile/dispatch branches and lets expanded leaves
 * call their specialized front scan directly. A one-time AMD 9600X paired PMU
 * experiment measured 1--6% fewer level-zero cycles and 10--20% fewer
 * branches; expanded controls retired 6--26% fewer instructions and 21--37%
 * fewer branches for BCF53/36. Specializing the unchanged BCF52T lock protocol
 * reduced level-zero cycles about 1--3% and level-three cycles about 24%, with
 * 13--15% fewer instructions. The empty asm keeps the immutable function
 * pointer in a register: without it GCC emitted a memory-indirect call that
 * erased the saved work. Benchmark dispatch overrides must therefore precede
 * creation. Portable, testing, and proof builds keep the ordinary dispatcher
 * below. */
static inline __attribute__((always_inline)) bool
bcf53_internal_lookup_static_key(
    const bcf_filter_t *core, uint64_t key) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(BCF_BMI2_DISPATCH) && !defined(DRAUGR_BCF_TESTING) &&          \
    !defined(__CBMC__) && (defined(__x86_64__) || defined(__i386__))
  bcf_fixed_lookup_key_fn lookup = core->fixed_lookup_key;
  __asm__ volatile("" : "+r"(lookup));
  return lookup(core, key);
#endif
  if (core->expansion_level == 0u) {
    uint32_t f, m, r;
    bcf53_decode_base_key(core, key, &f, &m, &r);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
    return g_bcf53_base_lookup(core, f, m, r);
#endif
    return bcf_internal_lookup_bcf53_decoded(core, f, m, r);
  }
  uint32_t f, m, r;
  bcf53_decode_reference_expanded(core, key, &f, &m, &r);
  return bcf_internal_lookup_bcf53_decoded(core, f, m, r);
}

static inline __attribute__((always_inline)) bool
bcf36_internal_lookup_static_key(
    const bcf_filter_t *core, uint64_t key) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(BCF_BMI2_DISPATCH) && !defined(DRAUGR_BCF_TESTING) &&          \
    !defined(__CBMC__) && (defined(__x86_64__) || defined(__i386__))
  bcf_fixed_lookup_key_fn lookup = core->fixed_lookup_key;
  __asm__ volatile("" : "+r"(lookup));
  return lookup(core, key);
#endif
  if (core->expansion_level == 0u) {
    uint32_t f, m, r;
    bcf36_decode_base_key(core, key, &f, &m, &r);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
    return g_bcf36_base_lookup(core, f, m, r);
#endif
    return bcf_internal_lookup_bcf36_decoded(core, f, m, r);
  }
  uint32_t f, m, r;
  bcf36_decode_direct_expanded(core, key, &f, &m, &r);
  return bcf_internal_lookup_bcf36_decoded(core, f, m, r);
}

/* L0 lookup only: q < 2^56 and the rounded /52 reciprocal has delta 36,
 * so q*36 < 2^64 and high64(q*c) is the exact quotient. Twenty paired
 * Cortex-A720 trials saved 7--9% NEON point cycles; scalar present saved 1.1%
 * while scalar absent was unresolved. Mutation/expanded/batch decoders and
 * front reduction are unchanged. No-uint128 and non-ARM use the old divide. */
static inline __attribute__((always_inline)) void
bcf52t_decode_lookup_base_key(const bcf_filter_t *core, uint64_t key,
                              uint32_t *f, uint32_t *m, uint32_t *r) {
#if defined(__aarch64__) && BCF_USE_UINT128
  const uint64_t quotient = key >> BCF52T_REM_BITS;
  const uint64_t coefficient = UINT64_C(0x04ec4ec4ec4ec4ed);
  const uint64_t front_quotient =
      (uint64_t)(((__uint128_t)quotient * coefficient) >> 64u);
  *f = (uint32_t)bcf_fixed_reduce_ordinal(core, quotient, front_quotient);
  *m = (uint32_t)(quotient - front_quotient * BCF52T_M);
  *r = (uint32_t)(key & ((UINT64_C(1) << BCF52T_REM_BITS) - UINT64_C(1)));
#else
  bcf52t_decode_base_key(core, key, f, m, r);
#endif
}

static inline __attribute__((always_inline)) bool
bcf52t_internal_lookup_static_key(
    bcf_filter_t *core, uint64_t key) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(BCF_BMI2_DISPATCH) && !defined(DRAUGR_BCF_TESTING) &&          \
    !defined(__CBMC__) && (defined(__x86_64__) || defined(__i386__))
  bcf_fixed_lookup_key_fn lookup = core->fixed_lookup_key;
  __asm__ volatile("" : "+r"(lookup));
  return lookup(core, key);
#endif
  if (core->expansion_level == 0u) {
    uint32_t f, m, r;
    bcf52t_decode_lookup_base_key(core, key, &f, &m, &r);
    return bcf_internal_lookup_bcf52t_decoded(core, f, m, r);
  }
  uint32_t f, m, r;
  bcf52t_decode_direct_expanded(core, key, &f, &m, &r);
  return bcf_internal_lookup_bcf52t_decoded(core, f, m, r);
}

#define DEFINE_FIXED_INSERT_KEY(prefix, base_insert_, insert_,               \
                                expanded_decode_)                            \
  static inline __attribute__((always_inline)) bcf_err_t                     \
  prefix##_internal_insert_static_key(                                       \
      bcf_filter_t *core, uint64_t key) {                                    \
    uint32_t f, m, r;                                                        \
    if (core->expansion_level == 0u) {                                       \
      prefix##_decode_base_key(core, key, &f, &m, &r);                       \
      return base_insert_(core, f, m, r);                                    \
    }                                                                         \
    expanded_decode_(core, key, &f, &m, &r);                                \
    return insert_(core, f, m, r);                                           \
  }

#define DEFINE_FIXED_DELETE_KEY(prefix, base_delete_, delete_,               \
                                expanded_decode_)                            \
  static inline __attribute__((always_inline)) bcf_err_t                     \
  prefix##_internal_delete_static_key(                                       \
      bcf_filter_t *core, uint64_t key) {                                    \
    uint32_t f, m, r;                                                        \
    if (core->expansion_level == 0u) {                                       \
      prefix##_decode_base_key(core, key, &f, &m, &r);                       \
      return base_delete_(core, f, m, r);                                    \
    }                                                                         \
    expanded_decode_(core, key, &f, &m, &r);                                \
    return delete_(core, f, m, r);                                           \
  }

/* A one-time AMD 9600X PMU comparison retained split generation/decode
 * routing for BCF53 insertion/deletion, BCF36 deletion, and BCF52T insertion.
 * High-population cycles improved about 1--4% with less retired work. BCF36
 * insertion initially failed that screen, but passed after its full-front
 * transaction was outlined: the composed level-zero path improved another
 * 1.6--1.8%, and expanded insertion retired 1.55% fewer instructions.
 * BCF52T deletion keeps its combined decoder below.
 * A later twenty-pair AMD 9600X PMU experiment bound the unchanged BCF53/36
 * whole-key mutation leaves at construction: complete fill/empty used 3--5%
 * fewer vector cycles and 4--7% fewer scalar deletion cycles. Two pointers
 * add 16 bytes per core on LP64, included in normal size accounting (managed
 * T handle alignment can round this increase up to a whole cache line).
 * Keep dispatch overrides before construction and carry bindings on adoption;
 * portable/test/proof builds retain the original routing below. */

static inline __attribute__((always_inline)) bcf_err_t
bcf53_internal_insert_static_key(bcf_filter_t *core, uint64_t key) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && !defined(DRAUGR_BCF_TESTING) && !defined(__CBMC__) && \
    (defined(__x86_64__) || defined(__i386__))
  bcf_fixed_mutation_key_fn fn = core->fixed_insert_key;
  __asm__ volatile("" : "+r"(fn));
  return fn(core, key);
#endif
  if (core->expansion_level == 0u) {
#if defined(__CBMC__) ||                                                     \
    !(defined(__x86_64__) || defined(__i386__))
    uint32_t f, m, r;
    bcf53_decode_base_key(core, key, &f, &m, &r);
    return bcf_internal_insert_bcf53_base(core, f, m, r);
#elif defined(DRAUGR_BCF_RUNTIME_DISPATCH)
    return g_bcf53_base_insert_key(core, key);
#else
    return bcf53_base_insert_key_portable(core, key);
#endif
  }
  uint32_t f, m, r;
  bcf53_decode_reference_expanded(core, key, &f, &m, &r);
  return bcf_internal_insert_decoded(core, f, m, r);
}
static inline __attribute__((always_inline)) bcf_err_t
bcf53_internal_delete_static_key(bcf_filter_t *core, uint64_t key) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && !defined(DRAUGR_BCF_TESTING) && !defined(__CBMC__) && \
    (defined(__x86_64__) || defined(__i386__))
  bcf_fixed_mutation_key_fn fn = core->fixed_delete_key;
  __asm__ volatile("" : "+r"(fn));
  return fn(core, key);
#endif
  if (core->expansion_level == 0u) {
#if defined(__CBMC__) ||                                                     \
    !(defined(__x86_64__) || defined(__i386__))
    uint32_t f, m, r;
    bcf53_decode_base_key(core, key, &f, &m, &r);
    return bcf_internal_delete_bcf53_base(core, f, m, r);
#elif defined(DRAUGR_BCF_RUNTIME_DISPATCH)
    return g_bcf53_base_delete_key(core, key);
#else
    return bcf53_base_delete_key_portable(core, key);
#endif
  }
  uint32_t f, m, r;
  bcf53_decode_reference_expanded(core, key, &f, &m, &r);
  return bcf_internal_delete_decoded(core, f, m, r);
}

static inline __attribute__((always_inline)) bcf_err_t
bcf36_internal_insert_static_key(bcf_filter_t *core, uint64_t key) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && !defined(DRAUGR_BCF_TESTING) && !defined(__CBMC__) && \
    (defined(__x86_64__) || defined(__i386__))
  bcf_fixed_mutation_key_fn fn = core->fixed_insert_key;
  __asm__ volatile("" : "+r"(fn));
  return fn(core, key);
#endif
  if (core->expansion_level == 0u) {
#if defined(__CBMC__) ||                                                     \
    !(defined(__x86_64__) || defined(__i386__))
    uint32_t f, m, r;
    bcf36_decode_base_key(core, key, &f, &m, &r);
    return bcf_internal_insert_bcf36_base(core, f, m, r);
#elif defined(DRAUGR_BCF_RUNTIME_DISPATCH)
    return g_bcf36_base_insert_key(core, key);
#else
    return bcf36_base_insert_key_portable(core, key);
#endif
  }
  uint32_t f, m, r;
  bcf36_decode_direct_expanded(core, key, &f, &m, &r);
  return bcf_internal_insert_decoded(core, f, m, r);
}
static inline __attribute__((always_inline)) bcf_err_t
bcf36_internal_delete_static_key(bcf_filter_t *core, uint64_t key) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(BCF_BMI2_DISPATCH) && !defined(DRAUGR_BCF_TESTING) && !defined(__CBMC__) && \
    (defined(__x86_64__) || defined(__i386__))
  bcf_fixed_mutation_key_fn fn = core->fixed_delete_key;
  __asm__ volatile("" : "+r"(fn));
  return fn(core, key);
#endif
  if (core->expansion_level == 0u) {
#if defined(__CBMC__) ||                                                     \
    !(defined(__x86_64__) || defined(__i386__))
    uint32_t f, m, r;
    bcf36_decode_base_key(core, key, &f, &m, &r);
    return bcf_internal_delete_bcf36_base(core, f, m, r);
#elif defined(DRAUGR_BCF_RUNTIME_DISPATCH)
    return g_bcf36_base_delete_key(core, key);
#else
    return bcf36_base_delete_key_portable(core, key);
#endif
  }
  uint32_t f, m, r;
  bcf36_decode_direct_expanded(core, key, &f, &m, &r);
  return bcf_internal_delete_decoded(core, f, m, r);
}

DEFINE_FIXED_INSERT_KEY(bcf52t, bcf_internal_insert_bcf52t_decoded,
                        bcf_internal_insert_bcf52t_decoded,
                        bcf52t_decode_direct_expanded)
/* BCF52T deletion regressed 1--1.3% in cycles and about 4.5% in retired work
 * when its decode and operation-level generation decisions were separated. */
static inline __attribute__((always_inline)) bcf_err_t
bcf52t_internal_delete_static_key(
    bcf_filter_t *core, uint64_t key) {
  uint32_t f, m, r;
  bcf52t_decode(core, key, &f, &m, &r);
  return bcf_internal_delete_bcf52t_decoded(core, f, m, r);
}

#undef DEFINE_FIXED_INSERT_KEY
#undef DEFINE_FIXED_DELETE_KEY

#ifdef DRAUGR_BCF_TESTING
bool bcf_test_fixed_lookup_base_52t(const bcf_filter_t *core, uint64_t key,
                                    uint32_t tuple[3]) {
  if (core == NULL || tuple == NULL || core->expansion_level != 0u ||
      core->cfg.minibuckets != BCF52T_M ||
      core->base_rem_bits != BCF52T_REM_BITS)
    return false;
  bcf52t_decode_lookup_base_key(core, key, &tuple[0], &tuple[1], &tuple[2]);
  return true;
}

bool bcf_test_fixed_decode_pair(bcf_profile_id_t profile,
                                const bcf_filter_t *bf,
                                uint64_t key, uint32_t reference[3],
                                uint32_t direct[3]) {
  if (bf == NULL || reference == NULL || direct == NULL ||
      bf->expansion_level == 0u)
    return false;
  switch (profile) {
  case BCF_PROFILE_53:
    bcf53_decode_reference(bf, key, &reference[0], &reference[1],
                           &reference[2]);
    bcf53_decode_direct_expanded(bf, key, &direct[0], &direct[1], &direct[2]);
    return true;
  case BCF_PROFILE_36:
    bcf36_decode_reference(bf, key, &reference[0], &reference[1],
                           &reference[2]);
    bcf36_decode_direct_expanded(bf, key, &direct[0], &direct[1], &direct[2]);
    return true;
  case BCF_PROFILE_52T:
    bcf52t_decode_reference(bf, key, &reference[0], &reference[1],
                            &reference[2]);
    bcf52t_decode_direct_expanded(bf, key, &direct[0], &direct[1],
                                  &direct[2]);
    return true;
  default:
    return false;
  }
}
#endif

/* Managed adapters reserve before decoding; the fixed single-threaded paths
 * inline a null gate and retain their profile-specialized point kernels. */
static inline bcf_gate_t *bcf53_gate(const struct bcf53_t *bf) {
  (void)bf;
  return NULL;
}
static inline bcf_gate_t *bcf36_gate(const struct bcf36_t *bf) {
  (void)bf;
  return NULL;
}
static inline bcf_gate_t *bcf52t_gate(struct bcf52t_t *bf) {
  return &bf->gate;
}
static bcf_gate_t *bcf52t_gate_from_handle(void *handle) {
  return bcf52t_gate(handle);
}

static inline bool bcf_fixed_release_attempt_lease(bcf_err_t result) {
#if defined(DRAUGR_BCF_TESTING) && defined(BCF_MUTATE_GROW_HOLD_LEASE)
  /* Mutation control: retaining this lease into growth would make the writer
   * wait for itself. Test-only gate bookkeeping must reject this explicitly. */
  return result != BCF_ERR_FULL;
#else
  (void)result;
  return true;
#endif
}

#define FIXED_DESCRIPTOR(prefix, id_, cfg_, gate_accessor_)                   \
  static const bcf_fixed_descriptor_t prefix##_descriptor = {                 \
    (id_), &(cfg_), sizeof(struct prefix##_t), _Alignof(struct prefix##_t),    \
    (gate_accessor_)                                                         \
  }
FIXED_DESCRIPTOR(bcf53, BCF_PROFILE_53, bcf53_config, NULL);
FIXED_DESCRIPTOR(bcf36, BCF_PROFILE_36, bcf36_config, NULL);
FIXED_DESCRIPTOR(bcf52t, BCF_PROFILE_52T, bcf52t_config,
                 bcf52t_gate_from_handle);
#undef FIXED_DESCRIPTOR

#define DEFINE_FIXED_POINTS(                                                  \
    prefix, qualifier_, insert_key_, lookup_key_, delete_key_)                \
  bcf_err_t prefix##_internal_insert_static(                                  \
      bcf_filter_t *core, uint64_t key) {                                     \
    return insert_key_(core, key);                                            \
  }                                                                           \
  bool prefix##_internal_lookup_static(                                       \
      qualifier_ bcf_filter_t *core, uint64_t key) {                          \
    return lookup_key_(core, key);                                            \
  }                                                                           \
  bcf_err_t prefix##_internal_delete_static(                                  \
      bcf_filter_t *core, uint64_t key) {                                     \
    return delete_key_(core, key);                                            \
  }                                                                           \
  bcf_err_t prefix##_insert(struct prefix##_t *bf, uint64_t key) {            \
    if (bf == NULL)                                                           \
      return BCF_ERR_INVALID_PARAM;                                           \
    bcf_gate_t *gate = prefix##_gate(bf);                                     \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                \
    bcf_err_t result = prefix##_internal_insert_static(CORE_MUT(bf), key);    \
    if (gate != NULL && bcf_fixed_release_attempt_lease(result))              \
      bcf_gate_leave(gate, lease);                                            \
    return result == BCF_ERR_FULL ? bcf_fixed_grow_insert(&bf->state, gate,   \
                                        prefix##_internal_insert_static, key) \
                                  : result;                                   \
  }                                                                           \
  bool prefix##_lookup(qualifier_ struct prefix##_t *bf, uint64_t key) {      \
    if (bf == NULL)                                                           \
      return false;                                                           \
    bcf_gate_t *gate = prefix##_gate(bf);                                     \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                \
    bool found = prefix##_internal_lookup_static(CORE_MUT(bf), key);          \
    if (gate != NULL)                                                         \
      bcf_gate_leave(gate, lease);                                            \
    return found;                                                             \
  }                                                                           \
  bcf_err_t prefix##_delete(struct prefix##_t *bf, uint64_t key) {            \
    if (bf == NULL)                                                           \
      return BCF_ERR_INVALID_PARAM;                                           \
    bcf_gate_t *gate = prefix##_gate(bf);                                     \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                \
    bcf_err_t result = prefix##_internal_delete_static(CORE_MUT(bf), key);    \
    if (gate != NULL)                                                         \
      bcf_gate_leave(gate, lease);                                            \
    return result;                                                            \
  }

DEFINE_FIXED_POINTS(bcf53, const, bcf53_internal_insert_static_key,
                    bcf53_internal_lookup_static_key,
                    bcf53_internal_delete_static_key)
DEFINE_FIXED_POINTS(bcf36, const, bcf36_internal_insert_static_key,
                    bcf36_internal_lookup_static_key,
                    bcf36_internal_delete_static_key)
DEFINE_FIXED_POINTS(bcf52t, , bcf52t_internal_insert_static_key,
                    bcf52t_internal_lookup_static_key,
                    bcf52t_internal_delete_static_key)
#undef DEFINE_FIXED_POINTS

/* A speculative address is valid only for this generation. Use the
 * current remainder width, so the quotient already includes child routing.
 * Leave small tables on the ordinary loop and never cache a bucket view. */
enum { FIXED_PREFETCH_MIN_FRONTS = 1u << 19, FIXED_INSERT_GROUP = 16 };

static inline void fixed_prefetch_insert(const bcf_filter_t *core, uint64_t key,
                                         uint32_t minis, uint32_t bits) {
  uint64_t q = (key >> (bits - core->expansion_level)) / minis;
  uint64_t n = core->num_front_buckets;
  size_t owner = (n & (n - 1u)) == 0u ? q & (n - 1u) : q % n;
  __builtin_prefetch(core->front_buckets + owner * core->front_bucket_bytes, 1, 3);
}

/* Coalesce consecutive level-zero keys with the same unreduced owner.
 * Equality suffices for every base size. Different quotients can still
 * alias, in which case the ordinary scalar path handles them. Only seed
 * empty fronts, so no existing payload, spill or growth can intervene. */
static __attribute__((noinline)) size_t
fixed_batch_seed_owner(bcf_filter_t *bf, const uint64_t *keys, size_t count,
                 uint32_t minis, uint32_t bits) {
  const uint64_t ordinal = keys[0] >> bits;
  const uint64_t parent = ordinal / minis;
  const uint32_t owner = (uint32_t)bcf_fixed_reduce_ordinal(bf, ordinal, parent);
  const bool threaded = minis == BCF52T_M;
  uint8_t offsets[BCF53_M + 1u] = {0};
  uint8_t mini[BCF53_FRONT_CAPACITY];
  uint32_t n = 0u;
  while (n < count && n < bf->cfg.front_capacity) {
    const uint64_t m = (keys[n] >> bits) - parent * minis;
    if (m >= minis)
      break;
    mini[n++] = (uint8_t)m;
    ++offsets[m + 1u];
  }
  if (n < 12u)
    return 0u;

  if (threaded)
    bcf52t_lock_front_bucket(bf, owner);
  uint8_t *front = bf->front_buckets + (size_t)owner * bf->front_bucket_bytes;
  if (bcf_bucket_view_load(front, bf->front_meta_bits).count != 0u) {
    if (threaded)
      bcf52t_unlock_front_bucket(bf, owner);
    return 0u;
  }
  bool append = false;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(BCF_BMI2_DISPATCH) && !defined(__CBMC__)
#if defined(DRAUGR_BCF_AVX512)
  append = (minis == BCF53_M && g_bcf53_base_insert_key == bcf53_base_insert_key_avx512) ||
           (minis == BCF36_M && g_bcf36_base_insert_key == bcf36_base_insert_key_avx512);
#endif
#if defined(DRAUGR_BCF_AVX2)
  append |= minis == BCF36_M && g_bcf36_base_insert_key == bcf36_base_insert_key_avx2;
#endif
#endif
  for (uint32_t i = 1u; i < minis; ++i)
    offsets[i] += offsets[i - 1u];
  uint64_t lo = 0u, hi = 0u;
  for (uint32_t k = 0u; k < n; ++k) {
    const uint32_t i = append ? k : n - 1u - k;
    const uint32_t j = offsets[mini[i]]++;
    const uint32_t bit = j + mini[i];
    if (bit < 64u)
      lo |= UINT64_C(1) << bit;
    else
      hi |= UINT64_C(1) << (bit - 64u);
    if (bits == 8u)
      front[13u + j] = (uint8_t)keys[i];
    else
      bcf_store_front16(front + 8u, j, (uint32_t)keys[i]);
  }
  bcf_store_metadata_le64(front, lo);
  if (threaded) {
    meta_store_high39_locked(front, hi);
    bcf52t_unlock_front_bucket(bf, owner);
  } else if (minis == BCF53_M) {
    bcf_store_le40(front + 8u, hi);
  }
  return n;
}

static inline size_t fixed_batch_seed(bcf_filter_t *bf, const uint64_t *keys,
                                      size_t count, uint32_t minis,
                                      uint32_t bits) {
  if (count < 12u || bf->expansion_level != 0u ||
      (keys[0] >> bits) / minis != (keys[11] >> bits) / minis)
    return 0u;
  return fixed_batch_seed_owner(bf, keys, count, minis, bits);
}

#define DEFINE_BATCH_MUTATION(prefix, operation_)                       \
  bcf_batch_result_t prefix##_batch_##operation_(                       \
      struct prefix##_t *bf, const uint64_t *keys, size_t count) {      \
    bcf_batch_result_t result = {0u, BCF_OK};                           \
    if (bf == NULL || (count != 0u && keys == NULL)) {                  \
      result.error = BCF_ERR_INVALID_PARAM;                             \
      return result;                                                    \
    }                                                                   \
    for (; result.completed < count; ++result.completed) {              \
      result.error = prefix##_##operation_(bf, keys[result.completed]); \
      if (result.error != BCF_OK)                                       \
        break;                                                          \
    }                                                                   \
    return result;                                                      \
  }

enum {
  BCF52T_MUTATION_BATCH_THRESHOLD = 2u,
  BCF52T_MUTATION_BATCH_CHUNK = 16u
};

/* One-off Cortex-A720 evaluation compared the former per-element admission
 * handshake with bounded generation leases for threaded mutation batches.
 * BCF52T retains 16-element chunks for counts of at least two: level-zero
 * insert/delete throughput improved about 18--19%, expanded-level samples
 * improved 14--22%, and a full chunk uses one reservation instead of 16.
 * Chunk 32 did not materially improve throughput and increased the competing
 * growth-writer p99 by about 9%; chunk 16 left total writer p99 effectively
 * unchanged. BCF52TX and the nonthreaded profiles remain on the reference
 * path because their aggregate results did not meet the retention bar.
 *
 * The shared lease protects only generation lifetime. Each element retains
 * its ordinary bucket locks and linearization point. FULL releases admission
 * before managed growth; a following chunk reacquires admission and therefore
 * cannot retain generation-relative state across adoption. */
bcf_batch_result_t bcf52t_batch_insert(struct bcf52t_t *bf,
                                       const uint64_t *keys, size_t count) {
  bcf_batch_result_t result = {0u, BCF_OK};
  if (bf == NULL || (count != 0u && keys == NULL)) {
    result.error = BCF_ERR_INVALID_PARAM;
    return result;
  }
  if (count < BCF52T_MUTATION_BATCH_THRESHOLD) {
    for (; result.completed < count; ++result.completed) {
      result.error = bcf52t_insert(bf, keys[result.completed]);
      if (result.error != BCF_OK)
        break;
    }
    return result;
  }

  bcf_gate_t *gate = bcf52t_gate(bf);
  while (result.completed < count) {
    size_t remaining = count - result.completed;
    size_t attempts = remaining < BCF52T_MUTATION_BATCH_CHUNK
                          ? remaining
                          : BCF52T_MUTATION_BATCH_CHUNK;
    size_t end = result.completed + attempts;
    uint32_t lease = bcf_gate_enter(gate);
    bool lease_active = true;
    result.completed += fixed_batch_seed(CORE_MUT(bf), keys + result.completed,
                                         attempts, BCF52T_M, BCF52T_REM_BITS);
    if (CORE_MUT(bf)->num_front_buckets >= FIXED_PREFETCH_MIN_FRONTS) {
      for (size_t j = result.completed; j < end; ++j)
        fixed_prefetch_insert(CORE_MUT(bf), keys[j], BCF52T_M, BCF52T_REM_BITS);
    }
    while (result.completed < end) {
      uint64_t key = keys[result.completed];
      result.error =
          bcf52t_internal_insert_static(CORE_MUT(bf), key);
      if (result.error == BCF_OK) {
        ++result.completed;
        continue;
      }
      if (bcf_fixed_release_attempt_lease(result.error)) {
        bcf_gate_leave(gate, lease);
        lease_active = false;
      }
      if (result.error != BCF_ERR_FULL)
        return result;
      result.error = bcf_fixed_grow_insert(
          &bf->state, gate, bcf52t_internal_insert_static, key);
      if (result.error != BCF_OK)
        return result;
      ++result.completed;
      break;
    }
    if (lease_active)
      bcf_gate_leave(gate, lease);
  }
  return result;
}

bcf_batch_result_t bcf52t_batch_delete(struct bcf52t_t *bf,
                                       const uint64_t *keys, size_t count) {
  bcf_batch_result_t result = {0u, BCF_OK};
  if (bf == NULL || (count != 0u && keys == NULL)) {
    result.error = BCF_ERR_INVALID_PARAM;
    return result;
  }
  if (count < BCF52T_MUTATION_BATCH_THRESHOLD) {
    for (; result.completed < count; ++result.completed) {
      result.error = bcf52t_delete(bf, keys[result.completed]);
      if (result.error != BCF_OK)
        break;
    }
    return result;
  }

  bcf_gate_t *gate = bcf52t_gate(bf);
  while (result.completed < count) {
    size_t remaining = count - result.completed;
    size_t attempts = remaining < BCF52T_MUTATION_BATCH_CHUNK
                          ? remaining
                          : BCF52T_MUTATION_BATCH_CHUNK;
    size_t end = result.completed + attempts;
    uint32_t lease = bcf_gate_enter(gate);
    while (result.completed < end) {
      result.error = bcf52t_internal_delete_static(
          CORE_MUT(bf), keys[result.completed]);
      if (result.error != BCF_OK) {
        bcf_gate_leave(gate, lease);
        return result;
      }
      ++result.completed;
    }
    bcf_gate_leave(gate, lease);
  }
  return result;
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&     \
    defined(DRAUGR_BCF_AVX512) && defined(BCF_BMI2_DISPATCH) &&              \
    (defined(__x86_64__) || defined(__i386__))
/* Select the ISA once, classify two independent front images per tile, and
 * defer only unresolved keys to a bounded backyard pass. Twenty paired AMD
 * 9600X PMU trials (-O3/LTO, level zero, dense full-width hashes) used 32--41%
 * fewer cycles/query for batches of 16/64 than the per-key dispatched loop.
 * Expanded fallback controls were 2--5% slower despite unchanged loop
 * instructions; code placement is a plausible, unproved explanation.
 * This nonthreaded path carries no bucket image across a lock boundary. */
/* Reusing the existing exact packed20 AVX512 tail for pending keys saved
 * 8--18% of complete batch64 cycles in twenty paired AMD 9600X seeds.
 * Keep its live-run/CRUMB intersection and lazy second choice; a physical
 * vector match alone is not membership. No new matcher or workspace. */
/* Two-stage pending compaction and a two-key continuation tile passed release
 * oracles, but native LTO added 2.3--3.5 KiB of linked text even with a shared
 * backyard helper. They exceeded the 1.5 KiB allowance before timing; no
 * throughput gain is established for replacing this compact pending loop. */
/* Factoring the coordinate divisor as 4*9 made a batch decoder exact with
 * two ordinary products, but native-LTO vectorization added about 2 KiB of
 * linked text. It failed the size gate before timing; no cycle gain is claimed.
 * Keep the tile's live arrays separate from the generic fallback. A tiny-batch
 * bound-query loop saved 14--27% cycles on AMD 9600X, but changed register
 * allocation enough to slow expanded batches 8--13%; outlining the tile did
 * not recover those paths. Retain the original small-batch loop. */
/* q < 2^48 and 36 <= d = 36*B < 2^36 convert exactly to binary64. Two RN
 * roundings have error < 1/(8*d), so truncation never exceeds floor(q/d) and is
 * at most one below it. Correcting the integer residual therefore gives exact
 * coordinates, not approximate hashing. Embedded RN/SAE preserves the
 * caller's rounding mode and exception flags, including unmasked exceptions.
 * Twenty paired AMD 9600X general-geometry batch64 trials saved 7--15% of cycles.
 * Batch17 slowed despite fewer instructions: retain the integer predecode
 * below the tested amortization boundary of 32 rather than pay vector setup.
 * Keep scalar residue and no-DQ fallback in ONE shared loop: duplicating the
 * scalar residue made LTO unroll a large decoder and exceed the text budget. */
static inline __attribute__((target("avx512f,avx512dq"), always_inline)) __m512i
bcf36_batch_fp_quotient(__m512i q, __m512d floating_q, __m512d coefficient,
                        __m512i divisor) {
  const __m512d estimate = _mm512_mul_round_pd(
      floating_q, coefficient, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
  const __m512i t = _mm512_cvtt_roundpd_epu64(estimate, _MM_FROUND_NO_EXC);
  const __m512i residual = _mm512_sub_epi64(q, _mm512_mullo_epi64(t, divisor));
  const __mmask8 correction = _mm512_cmp_epu64_mask(residual, divisor, _MM_CMPINT_GE);
  return _mm512_mask_add_epi64(t, correction, t, _mm512_set1_epi64(1));
}
static __attribute__((target("avx512f,avx512bw,avx512dq,bmi2"), noinline)) void
bcf36_batch_decode_base_fp_groups(const bcf_filter_t *core, const uint64_t *keys,
                           size_t count, uint32_t *front, uint32_t *mini,
                           uint32_t *rem) {
  const uint64_t base = core->base_num_front_buckets, d = base * BCF36_M;
  const __m128d inverse = _mm_div_round_sd(
      _mm_set_sd(1.0), _mm_set_sd((double)d),
      _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
  const __m512d divisor_inverse = _mm512_broadcastsd_pd(inverse);
  const __m512d mini_inverse = _mm512_set1_pd(0x1.c71c71c71c71cp-6);
  const __m512i mini_divisor = _mm512_set1_epi64(BCF36_M);
  const __m512i domain_divisor = _mm512_set1_epi64((long long)d);
  const __m512i base_vector = _mm512_set1_epi64((long long)base);
  size_t i = 0u;
  for (; i + 8u <= count; i += 8u) {
    const __m512i hashes = _mm512_loadu_si512((const void *)(keys + i));
    const __m512i q = _mm512_srli_epi64(hashes, BCF36_REM_BITS);
    const __m512d fq = _mm512_cvt_roundepu64_pd(
        q, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    const __m512i u = bcf36_batch_fp_quotient(q, fq, mini_inverse, mini_divisor);
    const __m512i v = bcf36_batch_fp_quotient(q, fq, divisor_inverse, domain_divisor);
    const __m512i f = _mm512_sub_epi64(u, _mm512_mullo_epi64(v, base_vector));
    const __m512i m = _mm512_sub_epi64(q, _mm512_mullo_epi64(u, mini_divisor));
    const __m512i r = _mm512_and_si512(hashes, _mm512_set1_epi64(65535));
    _mm256_storeu_si256((__m256i *)(void *)(front + i), _mm512_cvtepi64_epi32(f));
    _mm256_storeu_si256((__m256i *)(void *)(mini + i), _mm512_cvtepi64_epi32(m));
    _mm256_storeu_si256((__m256i *)(void *)(rem + i), _mm512_cvtepi64_epi32(r));
    for (size_t j = i; j < i + 8u; ++j)
      __builtin_prefetch(core->front_buckets + (size_t)front[j] * 64u, 0, 1);
  }
}
#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
static inline
    __attribute__((target("avx512f,avx512dq,avx512ifma"), always_inline))
    __m512i bcf36_ifma_high64(__m512i q, __m512i lo, __m512i hi) {
  /* C = lo + 2^52*hi. For q < 2^51 and hi < 2^12, q*hi and its sum
   * with floor(q*lo/2^52) are below 2^63. This gives high64(q*C) without
   * truncating an IFMA operand or losing carry bits. */
  /* Exact low52/high52 reconstruction removed the wide variable product,
   * but its extra IFMA work lost complete-batch cycles in AMD 9600X screens.
   * A projected low32 front product also showed no useful whole-batch gain. */
  const __m512i a = _mm512_madd52hi_epu64(_mm512_setzero_si512(), q, lo);
  const __m512i b = _mm512_mullo_epi64(q, hi);
  return _mm512_srli_epi64(_mm512_add_epi64(a, b), 12u);
}
static __attribute__((target("avx512f,avx512bw,avx512dq,avx512ifma,bmi2"),
                      noinline)) void
bcf36_batch_decode_base_ifma_groups(const bcf_filter_t *core,
                                    const uint64_t *keys, size_t count,
                                    uint32_t *front, uint32_t *mini,
                                    uint32_t *rem) {
  const uint64_t cm = UINT64_MAX / 36u + 1u, cf = core->base_front_reciprocal;
  const uint64_t limb_mask = (UINT64_C(1) << 52u) - 1u;
  const __m512i cm0 = _mm512_set1_epi64((long long)(cm & limb_mask));
  const __m512i cm1 = _mm512_set1_epi64((long long)(cm >> 52u));
  const __m512i cf0 = _mm512_set1_epi64((long long)(cf & limb_mask));
  const __m512i cf1 = _mm512_set1_epi64((long long)(cf >> 52u));
  const __m512i shift = _mm512_set1_epi64(core->base_front_reciprocal_shift);
  const __m512i base = _mm512_set1_epi64(core->base_num_front_buckets);
  for (size_t i = 0; i + 8u <= count; i += 8u) {
    const __m512i hashes = _mm512_loadu_si512((const void *)(keys + i));
    const __m512i q = _mm512_srli_epi64(hashes, 16u);
    const __m512i u = bcf36_ifma_high64(q, cm0, cm1);
    const __m512i v = _mm512_srlv_epi64(bcf36_ifma_high64(q, cf0, cf1), shift);
    const __m512i f = _mm512_sub_epi64(u, _mm512_mullo_epi64(v, base));
    const __m512i m =
        _mm512_sub_epi64(q, _mm512_mullo_epi64(u, _mm512_set1_epi64(36)));
    const __m512i r = _mm512_and_si512(hashes, _mm512_set1_epi64(65535));
    _mm256_storeu_si256((__m256i *)(void *)(front + i),
                        _mm512_cvtepi64_epi32(f));
    _mm256_storeu_si256((__m256i *)(void *)(mini + i),
                        _mm512_cvtepi64_epi32(m));
    _mm256_storeu_si256((__m256i *)(void *)(rem + i), _mm512_cvtepi64_epi32(r));
    for (size_t j = i; j < i + 8u; ++j)
      __builtin_prefetch(core->front_buckets + (size_t)front[j] * 64u, 0, 1);
  }
}
#if defined(BCF36_GENERAL_L3_BINDING)
static __attribute__((target("avx512f,avx512dq,avx512ifma,bmi2"), noinline)) void
bcf36_batch_decode_l3_ifma_groups(const bcf_filter_t *core,
    const uint64_t *keys, size_t count, uint32_t *front, uint32_t *mini,
    uint32_t *rem) {
  /* Unlike L0, u uses H>>13 while the existing base reciprocal still uses
   * H>>16. Rejoin with CURRENT F=B*8, not B. The widened q13<2^51 bound
   * fits IFMA and the exact high-product sum; no low52 truncation is legal.
   * A four-lane AVX2 producer under the same L3 consumer retired 11--14%
   * more instructions and cost 2--8% more complete-batch cycles in five
   * paired AMD 9600X cohorts. Keep it for AVX2 selection rather than
   * replacing the IFMA route. */
  const uint64_t cm = UINT64_MAX / 36u + 1u, cf = core->base_front_reciprocal;
  const uint64_t mask = (UINT64_C(1) << 52u) - 1u;
  const __m512i cm0 = _mm512_set1_epi64((long long)(cm & mask));
  const __m512i cm1 = _mm512_set1_epi64((long long)(cm >> 52u));
  const __m512i cf0 = _mm512_set1_epi64((long long)(cf & mask));
  const __m512i cf1 = _mm512_set1_epi64((long long)(cf >> 52u));
  const __m512i shift = _mm512_set1_epi64(core->base_front_reciprocal_shift);
  const __m512i current_fronts = _mm512_set1_epi64(core->num_front_buckets);
  for (size_t i = 0u; i + 8u <= count; i += 8u) {
    const __m512i hashes = _mm512_loadu_si512((const void *)(keys + i));
    const __m512i q13 = _mm512_srli_epi64(hashes, 13u);
    const __m512i q16 = _mm512_srli_epi64(hashes, 16u);
    const __m512i u = bcf36_ifma_high64(q13, cm0, cm1);
    const __m512i v = _mm512_srlv_epi64(bcf36_ifma_high64(q16, cf0, cf1), shift);
    const __m512i f = _mm512_sub_epi64(u, _mm512_mullo_epi64(v, current_fronts));
    const __m512i m = _mm512_sub_epi64(q13, _mm512_mullo_epi64(u, _mm512_set1_epi64(36)));
    const __m512i r = _mm512_and_si512(hashes, _mm512_set1_epi64(8191));
    _mm256_storeu_si256((__m256i *)(void *)(front + i), _mm512_cvtepi64_epi32(f));
    _mm256_storeu_si256((__m256i *)(void *)(mini + i), _mm512_cvtepi64_epi32(m));
    _mm256_storeu_si256((__m256i *)(void *)(rem + i), _mm512_cvtepi64_epi32(r));
    for (size_t j = i; j < i + 8u; ++j)
      __builtin_prefetch(core->front_buckets + (size_t)front[j] * 64u, 0, 1);
  }
}
#endif
#endif
/* A producer-local tail dispatcher preserves both the coordinator's register
 * allocation and the original FP body. Selection inside either body cost
 * about 4% balanced-batch or 1.5% pow2 cycles in paired AMD 9600X trials.
 * An ordinary eight-lane, four-partial-product lift added about 4.5%
 * instructions and did not beat IFMA in paired AMD 9600X complete-batch
 * screens. That result does not qualify a replacement on IFMA-less CPUs.
 * Calling the existing four-lane AVX2 producer under the wide consumer also
 * lost: complete L0 batches retired 17--18% more instructions and negative
 * queries cost about 12% more cycles. Keep producer preference separate from
 * the independently useful AVX2 fallback.
 * The isolated dispatcher saved 2--3% complete general L0 batch32/64 cycles
 * in the final twenty-seed composition, with neutral pow2 controls. Keep
 * the existing FP fallback and integer residue below 32. Outward FP/direct-FMA
 * alternatives retired less work but missed the 3% complete-batch gate. */
static __attribute__((target("avx512f,avx512bw,avx512dq,bmi2"), noinline)) void
bcf36_batch_decode_base_vector_groups(const bcf_filter_t *core,
                                      const uint64_t *keys, size_t count,
                                      uint32_t *front, uint32_t *mini,
                                      uint32_t *rem) {
#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
  const uint64_t b = core->base_num_front_buckets;
  if ((b & (b - 1u)) != 0u && __builtin_cpu_supports("avx512ifma")) {
    bcf36_batch_decode_base_ifma_groups(core, keys, count, front, mini, rem);
    return;
  }
#endif
  bcf36_batch_decode_base_fp_groups(core, keys, count, front, mini, rem);
}
/* A packed output word reduced scratch by 256 B, but field/address extraction
 * cost 7--11% present/batch64 cycles in paired screens. Keep the separate
 * coordinate arrays rather than repeat that store-count-only optimization. */
static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline)) uint64_t
bcf36_batch_query_base_wide_body(const bcf_filter_t *core, const uint64_t *keys,
                                size_t count, bool compact) {
  uint32_t front[64], mini[64], rem[64];
  uint8_t pending[64];
  size_t pending_count = 0u;
  uint64_t matches = 0u;
  size_t decoded = 0u;
  if (count >= 32u && __builtin_cpu_supports("avx512dq")) {
    bcf36_batch_decode_base_vector_groups(core, keys, count, front, mini, rem);
    decoded = count & ~(size_t)7u;
  }
  for (size_t i = decoded; i < count; ++i) {
    bcf36_decode_base_key(core, keys[i], &front[i], &mini[i], &rem[i]);
    __builtin_prefetch(core->front_buckets + (size_t)front[i] * 64u, 0, 1);
  }
  size_t i = 0u;
  /* Joint hit/pending flags reduced branches, but added 24--25% instructions
   * and 22--24% cycles in dense L0 batch64 screens on AMD 9600X. The needed
   * terminal predicates were rare; keep each front's early verdict exits. */
  for (; i + 1u < count; i += 2u) {
    const uint8_t *a = core->front_buckets + (size_t)front[i] * 64u;
    const uint8_t *b = core->front_buckets + (size_t)front[i + 1u] * 64u;
    const __m512i line_a = _mm512_loadu_si512((const void *)a);
    const __m512i line_b = _mm512_loadu_si512((const void *)b);
    uint64_t metadata_a, metadata_b;
    memcpy(&metadata_a, a, sizeof(metadata_a));
    memcpy(&metadata_b, b, sizeof(metadata_b));
    BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36, BCF_TEST_QUERY_KERNEL_AVX512);
    BCF_TEST_QUERY_KERNEL(BCF_TEST_QUERY_FAMILY_36, BCF_TEST_QUERY_KERNEL_AVX512);
#ifdef DRAUGR_BCF_TESTING
    __atomic_store_n(&g_bcf36_last_kernel, BCF36_QUERY_AVX512, __ATOMIC_RELAXED);
#endif
    const bcf_query_result_t result_a = bcf36_classify_front_image_avx512(
        line_a, metadata_a, mini[i], rem[i]);
    const bcf_query_result_t result_b = bcf36_classify_front_image_avx512(
        line_b, metadata_b, mini[i + 1u], rem[i + 1u]);
    matches |= (uint64_t)(result_a == BCF_PRESENT) << i;
    matches |= (uint64_t)(result_b == BCF_PRESENT) << (i + 1u);
    if (result_a == BCF_POTENTIAL_BACKYARD)
      pending[pending_count++] = (uint8_t)i;
    if (result_b == BCF_POTENTIAL_BACKYARD)
      pending[pending_count++] = (uint8_t)(i + 1u);
  }
  if (i < count) {
    const bcf_query_result_t result = query_front_bucket_bcf36_fused_avx512(
        core, front[i], mini[i], rem[i]);
    matches |= (uint64_t)(result == BCF_PRESENT) << i;
    if (result == BCF_POTENTIAL_BACKYARD)
      pending[pending_count++] = (uint8_t)i;
  }
  for (size_t j = 0u; j < pending_count; ++j) {
    const size_t index = pending[j];
    const bool found = compact
        ? bcf36_lookup_backyards_base_vbmi(core, front[index], mini[index],
                                          rem[index])
        : bcf36_lookup_backyards_base_avx512(core, front[index], mini[index],
                                            rem[index]);
    if (found)
      matches |= UINT64_C(1) << index;
  }
  return matches;
}
static __attribute__((target("avx512f,avx512bw,bmi2"), noinline)) uint64_t
bcf36_batch_query_base_avx512(const bcf_filter_t *core, const uint64_t *keys,
                              size_t count) {
  return bcf36_batch_query_base_wide_body(core, keys, count, false);
}
static __attribute__((target("avx512f,avx512bw,bmi2"), noinline)) uint64_t
bcf36_batch_query_base_vbmi(const bcf_filter_t *core, const uint64_t *keys,
                            size_t count) {
  return bcf36_batch_query_base_wide_body(core, keys, count, true);
}
#define BCF_BATCH_SELECTED_bcf36(core_, keys_, count_)                       \
  if ((count_) >= 16u && (core_)->expansion_level == 0u &&                   \
      g_bcf36_base_lookup == bcf36_lookup_base_fused_avx512)                 \
    return bcf36_batch_query_base_avx512((core_), (keys_), (count_));         \
  if ((count_) >= 16u && (core_)->expansion_level == 0u &&                    \
      g_bcf36_base_lookup == bcf36_lookup_base_fused_vbmi)                   \
    return bcf36_batch_query_base_vbmi((core_), (keys_), (count_));
#else
#define BCF_BATCH_SELECTED_bcf36(core_, keys_, count_)
#endif
#define BCF_BATCH_SELECTED_bcf53(core_, keys_, count_)
#define BCF_BATCH_SELECTED_bcf52t(core_, keys_, count_)

/* A native-LTO two-key BCF36 AVX2 tile passed whole-bitmap oracles but added
 * over 3 KiB of linked text even with compact predecode and a deferred tail
 * pass. A later single-classifier batch and immediate-tail rescue still added
 * 1.3--1.4 KiB, failing their 1 KiB gate before timing. Keep the existing loop;
 * none of these prototypes established a cycle gain.
 * An earlier expanded-BMI2 transfer also exceeded its 1 KiB text budget:
 * 3.6 KiB initially and 2.6 KiB with sharing. Its oracles passed, but it was
 * not timed. The later literal-L3 handoff below reuses the existing decode/
 * prefetch coordinator instead of cloning that machinery. */
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) &&        \
    defined(BCF_BMI2_DISPATCH) && defined(BCF_BOUNDED_FRONT_RECIPROCAL) &&     \
    defined(__x86_64__)
static inline __attribute__((target("avx2,bmi2"), always_inline))
__m256i bcf36_avx2_high64(__m256i q, __m256i c0, __m256i c1) {
  /* Bounded48 carry folding paired with a two-product /36 radix fold saved
   * about 2% complete-batch cycles in twenty paired AMD 9600X trials, below
   * the retention gate. A fixed half-lane output shuffle did not improve it. */
  /* Four unsigned 32-bit partial products, including the middle-limb carry.
   * Both low cross-products contribute to that carry. */
  const __m256i mask = _mm256_set1_epi64x(UINT64_C(0xffffffff));
  const __m256i q1 = _mm256_srli_epi64(q, 32u);
  const __m256i p00 = _mm256_mul_epu32(q, c0), p01 = _mm256_mul_epu32(q, c1);
  const __m256i p10 = _mm256_mul_epu32(q1, c0), p11 = _mm256_mul_epu32(q1, c1);
  const __m256i s =
      _mm256_add_epi64(_mm256_srli_epi64(p00, 32u),
                       _mm256_add_epi64(_mm256_and_si256(p01, mask),
                                        _mm256_and_si256(p10, mask)));
  return _mm256_add_epi64(
      p11, _mm256_add_epi64(_mm256_srli_epi64(p01, 32u),
                            _mm256_add_epi64(_mm256_srli_epi64(p10, 32u),
                                             _mm256_srli_epi64(s, 32u))));
}
/* Four-lane predecode reuses the existing generic arrays and consumer. Twenty
 * paired AMD 9600X seeds saved 6--8% complete general L0 batch32/64 cycles
 * and about 13% instructions. Scalar, expanded and pow2 paths stay separate.
 * Check the selected ISA BEFORE entering this targeted body: an early return
 * inside it does not guarantee an ISA-free prologue/epilogue. */
static __attribute__((target("avx2,bmi2"), noinline)) size_t
bcf36_batch_predecode_avx2(const bcf_filter_t *core, const uint64_t *keys,
                           size_t count, uint32_t *front, uint32_t *mini,
                           uint32_t *rem) {
  if (core->expansion_level != 0u ||
      (core->base_num_front_buckets & (core->base_num_front_buckets - 1u)) ==
          0u)
    return 0u;
  const uint64_t cm = UINT64_MAX / 36u + 1u, cf = core->base_front_reciprocal;
  const __m256i cm0 =
      _mm256_set1_epi64x((long long)(cm & UINT64_C(0xffffffff)));
  const __m256i cm1 = _mm256_set1_epi64x((long long)(cm >> 32u));
  const __m256i cf0 =
      _mm256_set1_epi64x((long long)(cf & UINT64_C(0xffffffff)));
  const __m256i cf1 = _mm256_set1_epi64x((long long)(cf >> 32u));
  const __m256i shift = _mm256_set1_epi64x(core->base_front_reciprocal_shift);
  const __m256i base = _mm256_set1_epi32((int)core->base_num_front_buckets);
  const __m256i lanes = _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6);
  size_t i = 0u;
  for (; i + 4u <= count; i += 4u) {
    const __m256i hashes =
        _mm256_loadu_si256((const __m256i *)(const void *)(keys + i));
    const __m256i q = _mm256_srli_epi64(hashes, 16u);
    const __m256i u = bcf36_avx2_high64(q, cm0, cm1);
    const __m256i v = _mm256_srlv_epi64(bcf36_avx2_high64(q, cf0, cf1), shift);
    /* f < 2^30 and m < 36 are exact in the low 32-bit ring. Select only the
     * even dwords after these products; the other lanes are not coordinates. */
    const __m256i f = _mm256_sub_epi32(u, _mm256_mullo_epi32(v, base));
    const __m256i m =
        _mm256_sub_epi32(q, _mm256_mullo_epi32(u, _mm256_set1_epi32(36)));
    const __m256i r = _mm256_and_si256(hashes, _mm256_set1_epi64x(65535));
    _mm_storeu_si128(
        (__m128i *)(void *)(front + i),
        _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(f, lanes)));
    _mm_storeu_si128(
        (__m128i *)(void *)(mini + i),
        _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(m, lanes)));
    _mm_storeu_si128(
        (__m128i *)(void *)(rem + i),
        _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(r, lanes)));
    for (size_t j = i; j < i + 4u; ++j)
      __builtin_prefetch(core->front_buckets + (size_t)front[j] * 64u, 0, 1);
  }
  return i;
}
/* A six-stage, eight-lane vector-popcount rank descent halved instructions
 * but cost about 9% more cycles than scalar PDEP in a one-time AMD 9600X
 * contiguous-input screen, before batch packing and consumption. Fewer
 * instructions did not justify replacing the per-key selector. */
#if defined(BCF36_GENERAL_L3_BINDING)
#if defined(DRAUGR_BCF_AVX512)
static size_t bcf36_batch_predecode_l3_selected(const bcf_filter_t *core,
    const uint64_t *keys, size_t count, uint32_t *front, uint32_t *mini,
    uint32_t *rem) {
  if (core->fixed_lookup_key == bcf36_lookup_key_l3_general_bmi2 &&
      (g_bcf36_base_lookup == bcf36_lookup_base_fused_avx512 ||
       g_bcf36_base_lookup == bcf36_lookup_base_fused_vbmi) &&
      __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512ifma")) {
    bcf36_batch_decode_l3_ifma_groups(core, keys, count, front, mini, rem);
    return count & ~(size_t)7u;
  }
  return 0u;
}
#define BCF_BATCH_L3_DECODE(core, keys, count, f, m, r) \
  bcf36_batch_predecode_l3_selected(core, keys, count, f, m, r)
#else
#define BCF_BATCH_L3_DECODE(core, keys, count, f, m, r) ((size_t)0)
#endif
static __attribute__((target("avx2,bmi2"), noinline)) size_t
bcf36_batch_predecode_l3_avx2(const bcf_filter_t *core, const uint64_t *keys,
    size_t count, uint32_t *front, uint32_t *mini, uint32_t *rem) {
  const uint64_t cm = UINT64_MAX / 36u + 1u, cf = core->base_front_reciprocal;
  const __m256i cm0 = _mm256_set1_epi64x((long long)(cm & UINT64_C(0xffffffff)));
  const __m256i cm1 = _mm256_set1_epi64x((long long)(cm >> 32u));
  const __m256i cf0 = _mm256_set1_epi64x((long long)(cf & UINT64_C(0xffffffff)));
  const __m256i cf1 = _mm256_set1_epi64x((long long)(cf >> 32u));
  const __m256i shift = _mm256_set1_epi64x(core->base_front_reciprocal_shift);
  const __m256i current = _mm256_set1_epi32((int)core->num_front_buckets);
  const __m256i lanes = _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6);
  size_t i = 0u;
  for (; i + 4u <= count; i += 4u) {
    const __m256i hashes = _mm256_loadu_si256((const __m256i *)(const void *)(keys + i));
    const __m256i q13 = _mm256_srli_epi64(hashes, 13u);
    const __m256i q16 = _mm256_srli_epi64(hashes, 16u);
    const __m256i u = bcf36_avx2_high64(q13, cm0, cm1);
    const __m256i v = _mm256_srlv_epi64(bcf36_avx2_high64(q16, cf0, cf1), shift);
    /* The exact f<2^30 and m<36 fit the low dwords. Project only after
     * the full unsigned high products; odd dwords are not coordinates. */
    const __m256i f = _mm256_sub_epi32(u, _mm256_mullo_epi32(v, current));
    const __m256i m = _mm256_sub_epi32(q13, _mm256_mullo_epi32(u, _mm256_set1_epi32(36)));
    const __m256i r = _mm256_and_si256(hashes, _mm256_set1_epi64x(8191));
    _mm_storeu_si128((__m128i *)(void *)(front + i),
        _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(f, lanes)));
    _mm_storeu_si128((__m128i *)(void *)(mini + i),
        _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(m, lanes)));
    _mm_storeu_si128((__m128i *)(void *)(rem + i),
        _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(r, lanes)));
    for (size_t j = i; j < i + 4u; ++j)
      __builtin_prefetch(core->front_buckets + (size_t)front[j] * 64u, 0, 1);
  }
  return i;
}
static size_t bcf36_batch_predecode_avx2_selected(const bcf_filter_t *core,
    const uint64_t *keys, size_t count, uint32_t *front, uint32_t *mini, uint32_t *rem) {
  /* Keep selection outside the existing L0 producer: changing that body's
   * lifetimes previously cost complete-batch cycles despite less work. */
  if (core->fixed_lookup_key == bcf36_lookup_key_l3_general_bmi2)
    return bcf36_batch_predecode_l3_avx2(core, keys, count, front, mini, rem);
  return bcf36_batch_predecode_avx2(core, keys, count, front, mini, rem);
}
#define BCF_BATCH_DECODE_bcf36(core, keys, count, f, m, r)                     \
  (g_bcf36_base_lookup == bcf36_lookup_base_fused_avx2                         \
       ? bcf36_batch_predecode_avx2_selected(core, keys, count, f, m, r)       \
       : BCF_BATCH_L3_DECODE(core, keys, count, f, m, r))
#else
#define BCF_BATCH_DECODE_bcf36(core, keys, count, f, m, r)                     \
  (g_bcf36_base_lookup == bcf36_lookup_base_fused_avx2                         \
       ? bcf36_batch_predecode_avx2(core, keys, count, f, m, r)                \
       : (size_t)0)
#endif
#else
#define BCF_BATCH_DECODE_bcf36(core, keys, count, f, m, r) ((size_t)0)
#endif
#define BCF_BATCH_DECODE_bcf53(core, keys, count, f, m, r) ((size_t)0)
#define BCF_BATCH_DECODE_bcf52t(core, keys, count, f, m, r) ((size_t)0)
#if defined(BCF36_GENERAL_L3_BINDING) && defined(__x86_64__)
static __attribute__((target("bmi2"), noinline)) uint64_t
bcf36_batch_consume_l3_general(const bcf_filter_t *core, size_t count,
    const uint32_t *front, const uint32_t *mini, const uint32_t *rem) {
  /* Reuse the existing coordinate arrays and prefetch pass; do not call
   * the whole-key leaf and decode again. One-time paired AMD 9600X L3
   * trials found a substantial complete-batch gain from this literal-width
   * handoff, before adding either vector producer. Small batches and
   * nonmatching bindings retain the generic consumer and its original frame. */
  uint64_t matches = 0u;
  for (size_t i = 0u; i < count; ++i) {
    const bcf_query_result_t result = bcf36_front_l3_first_groups(
        core->front_buckets + (size_t)front[i] * 64u, mini[i], rem[i]);
    if (bcf36_l3_verdict_bmi2(core, front[i], mini[i], rem[i], result))
      matches |= UINT64_C(1) << i;
  }
  return matches;
}
/* Reuse the existing decoded arrays and prefetch pass at the count32 boundary.
 * Twenty paired AMD 9600X batch64 trials saved 27--38% cycles at L2/L4 and
 * 61--71% at L8 versus the generic consumer. Coordinate production and small-
 * batch handling are unchanged; exact generation bindings select the reader. */
#define DEFINE_BCF36_EXPANDED_BATCH_CONSUMER(name, target_, reader, verdict)  \
static __attribute__((target(target_), noinline)) uint64_t name(             \
    const bcf_filter_t *core, size_t count, const uint32_t *front,             \
    const uint32_t *mini, const uint32_t *rem) {                             \
  uint64_t matches = 0u;                                                    \
  for (size_t i = 0u; i < count; ++i) {                                     \
    const bcf_query_result_t result = reader(                              \
        core->front_buckets + (size_t)front[i] * 64u, mini[i], rem[i]);       \
    if (verdict(core, front[i], mini[i], rem[i], result))                    \
      matches |= UINT64_C(1) << i;                                         \
  }                                                                        \
  return matches;                                                          \
}
DEFINE_BCF36_EXPANDED_BATCH_CONSUMER(bcf36_batch_consume_l2_general, "bmi2",
    bcf36_front_l2_first_groups, bcf36_expanded_verdict_bmi2)
DEFINE_BCF36_EXPANDED_BATCH_CONSUMER(bcf36_batch_consume_l8_general, "avx2,bmi2",
    bcf36_front_l8_bytes_avx2, bcf36_expanded_verdict_bmi2)
#if defined(DRAUGR_BCF_AVX512)
#define BCF36_L4_BATCH_FRONT_READ(bucket, m, r) \
  query_front_bucket_bcf36_expanded_bmi2(bucket, m, r, \
      (uint32_t)core->base_rem_bits - core->expansion_level)
DEFINE_BCF36_EXPANDED_BATCH_CONSUMER(bcf36_batch_consume_l4_general, \
    "avx512f,avx512bw,bmi2", BCF36_L4_BATCH_FRONT_READ, bcf36_l4_verdict_words)
#undef BCF36_L4_BATCH_FRONT_READ
#define BCF_BATCH_CONSUME_L4_bcf36(core, count, f, m, r) \
  if ((core)->fixed_lookup_key == bcf36_lookup_key_l4_general_avx512) \
    return bcf36_batch_consume_l4_general(core, count, f, m, r);
#else
#define BCF_BATCH_CONSUME_L4_bcf36(core, count, f, m, r)
#endif
#undef DEFINE_BCF36_EXPANDED_BATCH_CONSUMER
#define BCF_BATCH_CONSUME_bcf36(core, count, f, m, r) \
  if ((core)->fixed_lookup_key == bcf36_lookup_key_l3_general_bmi2) \
    return bcf36_batch_consume_l3_general(core, count, f, m, r); \
  if ((core)->fixed_lookup_key == bcf36_lookup_key_l2_general_bmi2) \
    return bcf36_batch_consume_l2_general(core, count, f, m, r); \
  if ((core)->fixed_lookup_key == bcf36_lookup_key_l8_general_avx2) \
    return bcf36_batch_consume_l8_general(core, count, f, m, r); \
  BCF_BATCH_CONSUME_L4_bcf36(core, count, f, m, r)
#else
#define BCF_BATCH_CONSUME_bcf36(core, count, f, m, r)
#endif
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX2) && \
    defined(DRAUGR_BCF_AVX512) && defined(BCF_BMI2_DISPATCH) && \
    (defined(__x86_64__) || defined(__i386__))
/* Reuse the selected point reader after the existing decode/prefetch pass,
 * instead of dispatching the front and rebuilding a generic continuation for
 * every key. Twenty paired AMD 9600X O3/LTO trials saved 27% present and 40%
 * negative L0 batch64 cycles. The existing narrow reader also helped, but the
 * wide reader won both polarities. Small, expanded and fallback batches retain
 * their original paths; no extra scratch or eager backyard probes are needed. */
static __attribute__((target("avx512f,avx512bw,bmi2"), noinline)) uint64_t
bcf53_batch_consume_base_wide(const bcf_filter_t *core, size_t count,
    const uint32_t *front, const uint32_t *mini, const uint32_t *rem) {
  uint64_t matches = 0u;
  for (size_t i = 0u; i < count; ++i)
    if (bcf53_lookup_base_fused_avx512(core, front[i], mini[i], rem[i]))
      matches |= UINT64_C(1) << i;
  return matches;
}
#define BCF_BATCH_CONSUME_bcf53(core, count, f, m, r) \
  if ((core)->expansion_level == 0u && \
      g_bcf53_base_lookup == bcf53_lookup_base_fused_avx512) \
    return bcf53_batch_consume_base_wide(core, count, f, m, r);
#else
#define BCF_BATCH_CONSUME_bcf53(core, count, f, m, r)
#endif
#define BCF_BATCH_CONSUME_bcf52t(core, count, f, m, r)
#define DEFINE_BATCH_QUERY(prefix, qualifier_, lookup_, threshold_)            \
  uint64_t prefix##_internal_batch_query_static(                               \
      qualifier_ bcf_filter_t *core, const uint64_t *keys, size_t count) {     \
    if (core == NULL || keys == NULL || count == 0u || count > 64u)            \
      return 0u;                                                               \
    BCF_BATCH_SELECTED_##prefix(core, keys, count) uint64_t matches = 0u;      \
    if (count < (threshold_)) {                                                \
      for (size_t i = 0u; i < count; ++i) {                                    \
        uint32_t f, m, r;                                                      \
        prefix##_decode(core, keys[i], &f, &m, &r);                            \
        if (lookup_(core, f, m, r))                                            \
          matches |= UINT64_C(1) << i;                                         \
      }                                                                        \
    } else {                                                                   \
      uint32_t front[64], mini[64], rem[64];                                   \
      const size_t decoded =                                                   \
          BCF_BATCH_DECODE_##prefix(core, keys, count, front, mini, rem);      \
      for (size_t i = decoded; i < count; ++i) {                               \
        prefix##_decode(core, keys[i], &front[i], &mini[i], &rem[i]);          \
        __builtin_prefetch(core->front_buckets +                               \
                               (size_t)front[i] * core->front_bucket_bytes,    \
                           0, 1);                                              \
      }                                                                        \
      BCF_BATCH_CONSUME_##prefix(core, count, front, mini, rem)                  \
      for (size_t i = 0u; i < count; ++i)                                      \
        if (lookup_(core, front[i], mini[i], rem[i]))                          \
          matches |= UINT64_C(1) << i;                                         \
    }                                                                          \
    return matches;                                                            \
  }                                                                            \
  uint64_t prefix##_batch_query(qualifier_ struct prefix##_t *bf,              \
                                const uint64_t *keys, size_t count) {          \
    if (bf == NULL || keys == NULL || count == 0u || count > 64u)              \
      return 0u;                                                               \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                 \
    uint64_t matches =                                                         \
        prefix##_internal_batch_query_static(CORE_MUT(bf), keys, count);       \
    if (gate != NULL)                                                          \
      bcf_gate_leave(gate, lease);                                             \
    return matches;                                                            \
  }

/* A one-off AArch64 sweep of thresholds 4, 8, 12, 16, 24, and 32 on A720
 * and A520 had no broad win (best aggregate median -0.11%). A decoded-ring
 * pipeline with prefetch distances 2, 4, 8, 12, and 16 also regressed
 * (best -0.81%). Keep the fallback profile-specific decode-and-prefetch
 * thresholds: 16, 32, and disabled for BCF52T. Raw batch-prefetch artifacts
 * were kept in an ignored local directory and are not retained here. */
DEFINE_BATCH_QUERY(bcf53, const, bcf_internal_lookup_bcf53_decoded, 16u)
DEFINE_BATCH_QUERY(bcf36, const, bcf_internal_lookup_bcf36_decoded, 32u)
DEFINE_BATCH_QUERY(bcf52t, , bcf_internal_lookup_bcf52t_decoded, 65u)
#undef DEFINE_BATCH_QUERY
#undef BCF_BATCH_DECODE_bcf53
#undef BCF_BATCH_DECODE_bcf36
#undef BCF_BATCH_DECODE_bcf52t
#undef BCF_BATCH_L3_DECODE
#undef BCF_BATCH_SELECTED_bcf36
#undef BCF_BATCH_SELECTED_bcf53
#undef BCF_BATCH_SELECTED_bcf52t
#undef BCF_BATCH_CONSUME_bcf36
#undef BCF_BATCH_CONSUME_bcf53
#undef BCF_BATCH_CONSUME_bcf52t
#undef BCF36_GENERAL_L3_BINDING

#define DEFINE_FIXED_GLOBAL(prefix, qualifier_)                                \
  bcf_err_t prefix##_plan(const bcf_options_t *options, bcf_plan_t *out) {     \
    return bcf_policy_plan(                                                    \
        prefix##_descriptor.profile, options, sizeof(struct prefix##_t), out); \
  }                                                                            \
  struct prefix##_t *prefix##_create(                                          \
      const bcf_options_t *options, bcf_err_t *error) {                        \
    return bcf_fixed_create(&prefix##_descriptor, options, 0u, error);         \
  }                                                                            \
  void prefix##_destroy(struct prefix##_t *bf) {                               \
    if (bf != NULL)                                                            \
      bcf_fixed_destroy(&bf->state, prefix##_gate(bf));                        \
  }                                                                            \
  bcf_err_t prefix##_reset(struct prefix##_t *bf) {                            \
    if (bf == NULL)                                                            \
      return BCF_ERR_INVALID_PARAM;                                            \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    bcf_fixed_exclusive_enter(gate);                                           \
    bcf_err_t error = bcf_internal_configured_reset(CORE_MUT(bf));             \
    bcf_fixed_exclusive_leave(gate);                                           \
    return error;                                                              \
  }                                                                            \
  size_t prefix##_count(qualifier_ struct prefix##_t *bf) {                    \
    if (bf == NULL)                                                            \
      return 0u;                                                               \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    bcf_fixed_exclusive_enter(gate);                                           \
    size_t count = bcf_filter_count(CORE_CONST(bf));                           \
    bcf_fixed_exclusive_leave(gate);                                           \
    return count;                                                              \
  }                                                                            \
  bool prefix##_validate(qualifier_ struct prefix##_t *bf) {                   \
    if (bf == NULL)                                                            \
      return false;                                                            \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    bcf_fixed_exclusive_enter(gate);                                           \
    bool valid = bcf_filter_validate(CORE_CONST(bf));                          \
    bcf_fixed_exclusive_leave(gate);                                           \
    return valid;                                                              \
  }                                                                            \
  size_t prefix##_slot_capacity(qualifier_ struct prefix##_t *bf) {            \
    if (bf == NULL)                                                            \
      return 0u;                                                               \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    if (gate != NULL)                                                          \
      bcf_gate_writer_lock(gate);                                              \
    size_t count = bcf_filter_slot_capacity(CORE_CONST(bf));                   \
    if (gate != NULL)                                                          \
      bcf_gate_writer_unlock(gate);                                            \
    return count;                                                              \
  }                                                                            \
  size_t prefix##_allocated_bytes(qualifier_ struct prefix##_t *bf) {          \
    if (bf == NULL)                                                            \
      return 0u;                                                               \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    if (gate != NULL)                                                          \
      bcf_gate_writer_lock(gate);                                              \
    size_t count = bcf_fixed_owned(&bf->state);                                \
    if (gate != NULL)                                                          \
      bcf_gate_writer_unlock(gate);                                            \
    return count;                                                              \
  }                                                                            \
  size_t prefix##_logical_bytes(qualifier_ struct prefix##_t *bf) {            \
    if (bf == NULL)                                                            \
      return 0u;                                                               \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    if (gate != NULL)                                                          \
      bcf_gate_writer_lock(gate);                                              \
    size_t count = bcf_filter_logical_bytes(CORE_CONST(bf));                   \
    if (gate != NULL)                                                          \
      bcf_gate_writer_unlock(gate);                                            \
    return count;                                                              \
  }                                                                            \
  double prefix##_load_factor(qualifier_ struct prefix##_t *bf) {              \
    if (bf == NULL)                                                            \
      return 0.0;                                                              \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    bcf_fixed_exclusive_enter(gate);                                           \
    double load = bcf_filter_load_factor(CORE_CONST(bf));                      \
    bcf_fixed_exclusive_leave(gate);                                           \
    return load;                                                               \
  }                                                                            \
  bcf_err_t prefix##_get_info(                                                 \
      qualifier_ struct prefix##_t *bf, bcf_info_t *out) {                     \
    if (out == NULL)                                                           \
      return BCF_ERR_INVALID_PARAM;                                            \
    memset(out, 0, sizeof(*out));                                              \
    if (bf == NULL)                                                            \
      return BCF_ERR_INVALID_PARAM;                                            \
    bcf_gate_t *gate = prefix##_gate(bf);                                      \
    bcf_fixed_exclusive_enter(gate);                                           \
    bcf_fixed_info(&bf->state, prefix##_descriptor.profile,                    \
        gate == NULL ? 0u : gate->slot_count,                                  \
        bcf_filter_count(CORE_CONST(bf)), out);                                \
    bcf_fixed_exclusive_leave(gate);                                           \
    return BCF_OK;                                                             \
  }                                                                            \
  bcf_err_t prefix##_enumerate(                                                \
      const struct prefix##_t *bf, bcf_fingerprint_fn callback, void *ctx) {   \
    if (bf == NULL)                                                            \
      return BCF_ERR_INVALID_PARAM;                                            \
    return bcf_filter_enumerate(CORE_CONST(bf), callback, ctx);                \
  }                                                                            \
  struct prefix##_t *prefix##_merge(const struct prefix##_t *a,                \
      const struct prefix##_t *b, const bcf_options_t *options,                \
      bcf_err_t *err) {                                                        \
    return bcf_fixed_merge(&prefix##_descriptor, a == NULL ? NULL : &a->state, \
        b == NULL ? NULL : &b->state, options, err);                           \
  }                                                                            \
  struct prefix##_t *prefix##_restore(const bcf_record_stream_info_t *stream,  \
      const uint64_t *records, size_t count, const bcf_options_t *options,     \
      bcf_err_t *err) {                                                        \
    return bcf_fixed_restore(                                                  \
        &prefix##_descriptor, stream, records, count, options, err);           \
  }                                                                            \
  struct prefix##_t *prefix##_internal_restore_reader(                         \
      const bcf_record_stream_info_t *stream,                                  \
      bcf_fixed_record_reader_fn reader, void *context, size_t count,          \
      const bcf_options_t *options, bcf_err_t *err) {                          \
    return bcf_fixed_restore_reader_trusted_sorted(                            \
        &prefix##_descriptor, stream, reader, context, count, options, err);   \
  }                                                                            \
  bcf_filter_t *prefix##_internal_core(struct prefix##_t *bf) {                \
    return CORE_MUT(bf);                                                       \
  }                                                                            \
  const bcf_filter_t *prefix##_internal_core_const(                            \
      const struct prefix##_t *bf) {                                           \
    return CORE_CONST(bf);                                                     \
  }

DEFINE_FIXED_GLOBAL(bcf53, const)
DEFINE_FIXED_GLOBAL(bcf36, const)
DEFINE_FIXED_GLOBAL(bcf52t, )
bcf_batch_result_t bcf53_batch_insert(struct bcf53_t *bf,
                                      const uint64_t *keys, size_t count) {
  if (bf == NULL || (count != 0u && keys == NULL))
    return (bcf_batch_result_t){0u, BCF_ERR_INVALID_PARAM};
  bcf_batch_result_t result = {0u, BCF_OK};
  while (count - result.completed >= 12u) {
    size_t n = fixed_batch_seed(CORE_MUT(bf), keys + result.completed,
                                count - result.completed, BCF53_M, BCF53_REM_BITS);
    if (n == 0u)
      break;
    result.completed += n;
  }
  if (count - result.completed >= 4u &&
      CORE_MUT(bf)->num_front_buckets >= FIXED_PREFETCH_MIN_FRONTS) {
    while (count - result.completed >= 4u) {
      size_t n = count - result.completed;
      if (n > FIXED_INSERT_GROUP)
        n = FIXED_INSERT_GROUP;
      for (size_t j = 0u; j < n; ++j)
        fixed_prefetch_insert(CORE_MUT(bf), keys[result.completed + j],
                              BCF53_M, BCF53_REM_BITS);
      for (size_t j = 0u; j < n; ++j) {
        result.error = bcf53_insert(bf, keys[result.completed]);
        if (result.error != BCF_OK)
          return result;
        ++result.completed;
      }
    }
  }
  for (; result.completed < count; ++result.completed) {
    result.error = bcf53_insert(bf, keys[result.completed]);
    if (result.error != BCF_OK)
      break;
  }
  return result;
}
DEFINE_BATCH_MUTATION(bcf53, delete)
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(DRAUGR_BCF_AVX2) && defined(BCF_BMI2_DISPATCH) && \
    defined(BCF_BOUNDED_FRONT_RECIPROCAL) && defined(__x86_64__) && \
    !defined(DRAUGR_BCF_TESTING) && !defined(__CBMC__)
static __attribute__((noinline)) bcf_batch_result_t
bcf36_batch_insert_predecoded(struct bcf36_t *bf,
                              const uint64_t *keys, size_t count) {
  bcf_batch_result_t result = {0u, BCF_OK};
  if (count >= 32u && __builtin_cpu_supports("avx512dq")) {
    while (result.completed < count) {
      bcf_filter_t *core = CORE_MUT(bf);
      if (core->expansion_level != 0u ||
          core->fixed_insert_key != bcf36_base_insert_key_avx512 ||
          (core->base_num_front_buckets &
           (core->base_num_front_buckets - 1u)) == 0u)
        break;
      const size_t start = result.completed;
      const size_t remaining = count - start;
      const size_t chunk = remaining < 32u ? remaining : 32u;
      uint32_t front[32], mini[32], rem[32];
      bcf36_batch_decode_base_vector_groups(
          core, keys + start, chunk, front, mini, rem);
      for (size_t i = chunk & ~(size_t)7u; i < chunk; ++i)
        bcf36_decode_base_key(
            core, keys[start + i], &front[i], &mini[i], &rem[i]);
      if (core->num_front_buckets >= FIXED_PREFETCH_MIN_FRONTS) {
        for (size_t i = 0u; i < chunk; ++i)
          __builtin_prefetch(core->front_buckets +
              (size_t)front[i] * BCF36_BUCKET_BYTES, 1, 3);
      }
      for (size_t i = 0u; i < chunk; ++i) {
        result.error = bcf36_base_insert_decoded_avx512(
            core, front[i], mini[i], rem[i]);
        if (result.error == BCF_ERR_FULL) {
          /* The controller requires the original hash, not old coordinates.
           * After this call, discard the entire tuple suffix and reacquire
           * the core: successful growth can retire this generation. */
          result.error = bcf36_insert(bf, keys[start + i]);
          if (result.error != BCF_OK)
            return result;
          ++result.completed;
          break;
        }
        if (result.error != BCF_OK)
          return result;
        ++result.completed;
      }
    }
  }
  for (; result.completed < count; ++result.completed) {
    result.error = bcf36_insert(bf, keys[result.completed]);
    if (result.error != BCF_OK)
      break;
  }
  return result;
}

/* Keep coordinate arrays in the eligible coordinator, not the small-call
 * wrapper. Sharing its stack frame cost one-item batches about 11% cycles
 * and 19% instructions in paired guards, although the point edit was unchanged. */
static __attribute__((noinline)) bcf_batch_result_t
bcf36_batch_delete_predecoded(bcf_filter_t *core,
                              const uint64_t *keys, size_t count) {
  bcf_batch_result_t result = {0u, BCF_OK};
  while (result.completed < count) {
    const size_t start = result.completed;
    const size_t remaining = count - start;
    const size_t chunk = remaining < 32u ? remaining : 32u;
    uint32_t front[32], mini[32], rem[32];
    bcf36_batch_decode_base_vector_groups(
        core, keys + start, chunk, front, mini, rem);
    for (size_t i = chunk & ~(size_t)7u; i < chunk; ++i)
      bcf36_decode_base_key(
          core, keys[start + i], &front[i], &mini[i], &rem[i]);
    for (size_t i = 0u; i < chunk; ++i) {
      result.error = bcf36_base_delete_decoded_avx512(
          core, front[i], mini[i], rem[i]);
      if (result.error != BCF_OK)
        return result;
      ++result.completed;
    }
  }
  return result;
}
#endif

bcf_batch_result_t bcf36_batch_insert(struct bcf36_t *bf,
                                     const uint64_t *keys, size_t count) {
  bcf_batch_result_t result = {0u, BCF_OK};
  if (bf == NULL || (count != 0u && keys == NULL)) {
    result.error = BCF_ERR_INVALID_PARAM;
    return result;
  }
  if (count == 1u) {
    result.error = bcf36_insert(bf, keys[0]);
    result.completed = result.error == BCF_OK;
    return result;
  }
  while (count - result.completed >= 12u) {
    size_t n = fixed_batch_seed(CORE_MUT(bf), keys + result.completed,
                                count - result.completed, BCF36_M, BCF36_REM_BITS);
    if (n == 0u)
      break;
    result.completed += n;
  }
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(DRAUGR_BCF_AVX2) && defined(BCF_BMI2_DISPATCH) && \
    defined(BCF_BOUNDED_FRONT_RECIPROCAL) && defined(__x86_64__) && \
    !defined(DRAUGR_BCF_TESTING) && !defined(__CBMC__)
  bcf_filter_t *core = CORE_MUT(bf);
  /* Twenty paired AMD 9600X PMU seeds saved 20% complete-fill and 24--31%
   * loaded-window cycles with public batch-64 insertion. As for deletion,
   * predecode at most 32 tuples, preserve order, and share the point edit.
   * Only this unthreaded L0 binding enters the coordinate coordinator;
   * growth invalidates the tuples rather than changing its transaction. */
  if (result.completed == 0u && count >= 32u && core->expansion_level == 0u &&
      core->fixed_insert_key == bcf36_base_insert_key_avx512 &&
      (core->base_num_front_buckets &
       (core->base_num_front_buckets - 1u)) != 0u &&
      __builtin_cpu_supports("avx512dq"))
    return bcf36_batch_insert_predecoded(bf, keys, count);
#endif
  if (count - result.completed >= 4u &&
      CORE_MUT(bf)->num_front_buckets >= FIXED_PREFETCH_MIN_FRONTS) {
    while (count - result.completed >= 4u) {
      size_t n = count - result.completed;
      if (n > FIXED_INSERT_GROUP)
        n = FIXED_INSERT_GROUP;
      for (size_t j = 0u; j < n; ++j)
        fixed_prefetch_insert(CORE_MUT(bf), keys[result.completed + j],
                              BCF36_M, BCF36_REM_BITS);
      for (size_t j = 0u; j < n; ++j) {
        result.error = bcf36_insert(bf, keys[result.completed]);
        if (result.error != BCF_OK)
          return result;
        ++result.completed;
      }
    }
  }
  for (; result.completed < count; ++result.completed) {
    result.error = bcf36_insert(bf, keys[result.completed]);
    if (result.error != BCF_OK)
      break;
  }
  return result;
}

bcf_batch_result_t bcf36_batch_delete(struct bcf36_t *bf,
                                     const uint64_t *keys, size_t count) {
  bcf_batch_result_t result = {0u, BCF_OK};
  if (bf == NULL || (count != 0u && keys == NULL)) {
    result.error = BCF_ERR_INVALID_PARAM;
    return result;
  }
  /* A one-item batch is exactly the point contract; avoid loop/coordinator
   * setup rather than charging its scalar caller for vector scratch. */
  if (count == 1u) {
    result.error = bcf36_delete(bf, keys[0]);
    result.completed = result.error == BCF_OK;
    return result;
  }
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) && defined(DRAUGR_BCF_AVX512) && \
    defined(DRAUGR_BCF_AVX2) && defined(BCF_BMI2_DISPATCH) && \
    defined(BCF_BOUNDED_FRONT_RECIPROCAL) && defined(__x86_64__) && \
    !defined(DRAUGR_BCF_TESTING) && !defined(__CBMC__)
  bcf_filter_t *core = CORE_MUT(bf);
  /* Twenty paired AMD 9600X PMU seeds saved 22--33% public batch-64
   * deletion cycles across dense, medium and sparse populations. Decode at
   * most 32 immutable tuples (384 bytes), then commit in input order using
   * the point leaf's exact edit. Deletion cannot replace this unthreaded
   * generation; an unsuccessful item still stops the same completed prefix.
   * Other sizes, levels and bindings retain the ordinary point loop. */
  if (count >= 32u &&
      core->fixed_delete_key == bcf36_base_delete_key_general_avx512 &&
      __builtin_cpu_supports("avx512dq"))
    return bcf36_batch_delete_predecoded(core, keys, count);
#endif
  for (; result.completed < count; ++result.completed) {
    result.error = bcf36_delete(bf, keys[result.completed]);
    if (result.error != BCF_OK)
      break;
  }
  return result;
}
#undef DEFINE_FIXED_GLOBAL
#undef DEFINE_BATCH_MUTATION
#undef DEFINE_FIXED_DECODER
#undef CORE_CONST
#undef CORE_MUT
