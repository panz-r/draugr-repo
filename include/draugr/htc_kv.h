#ifndef DRAUGR_HTC_KV_H
#define DRAUGR_HTC_KV_H

/**
 * htc_kv.h — High-level concurrent key-value store backed by htc
 *
 * Wraps htc_table_t with full-key comparison. Distinct keys with the
 * same 64-bit hash share one core record; duplicates compare full keys.
 * Borrowed key and value bytes must remain valid and immutable until
 * their entry is removed (or the table is destroyed). Use insert_copy
 * when the wrapper should own both buffers.
 *
 * Thread safety: point operations use hash-selected reader/writer stripes.
 * A lookup can block behind a same-stripe writer. Destroy, iteration, and
 * set_filter require external quiescence.
 */

#include "draugr/htc.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct htc_kv htc_kv_t;

/* ─── Lifecycle ─────────────────────────────────────────────── */
htc_kv_t *htc_kv_create(const htc_config_t *cfg);
void      htc_kv_destroy(htc_kv_t *kv);

/* ─── Core operations ───────────────────────────────────────── */
/* Insert key-value pair. Key pointer must remain valid for the
 * lifetime of the entry. For copy semantics, use htc_kv_insert_copy. */
htc_error_t htc_kv_insert(htc_kv_t *kv, const void *key, size_t klen,
                          const void *val, size_t vlen);

/* Insert with internal copy of key and value. */
htc_error_t htc_kv_insert_copy(htc_kv_t *kv, const void *key, size_t klen,
                               const void *val, size_t vlen);

/* Find value by key. NOT_FOUND means the full key is absent; other errors
 * do not imply absence. If val is NULL, only checks existence/length.
 * On success with val and vlen, copies min(*vlen, value_length) bytes and
 * sets *vlen to the full value length. Outputs are unchanged on error. */
htc_error_t htc_kv_find(htc_kv_t *kv, const void *key, size_t klen,
                        void *val, size_t *vlen);

/* Remove one full key. A failure leaves its entry unchanged. */
htc_error_t htc_kv_remove(htc_kv_t *kv, const void *key, size_t klen);

/* Attach an AMQ filter to accelerate negative lookups.
 * The filter is NOT owned by htc_kv — caller must destroy it. */
void htc_kv_set_filter(htc_kv_t *kv, const htc_amq_filter_t *amq);

/* ─── Iterator ──────────────────────────────────────────────────
 * Quiescent iterator: walks all live full-key entries, including hash
 * collisions. No concurrent operation or destruction is permitted.
 * ─────────────────────────────────────────────────────────────── */
typedef struct {
    const htc_kv_t *kv;
    uint32_t        stripe;
    const void     *group;       /* private cursor; do not modify */
    const void     *entry;       /* private cursor; do not modify */
    const void     *key;
    size_t          klen;
    const void     *val;
    size_t          vlen;
} htc_kv_iter_t;

/* Initialize iterator. Call before first htc_kv_iter_next. */
void htc_kv_iter_init(htc_kv_iter_t *it, const htc_kv_t *kv);

/* Advance to next live entry. Returns false at end. */
bool htc_kv_iter_next(htc_kv_iter_t *it);

/* ─── Stats ─────────────────────────────────────────────────── */
size_t htc_kv_count(const htc_kv_t *kv);
/* Snapshot of requested bytes in live KV/core allocations, including
 * generations awaiting reclamation and aligned-allocation padding. Excludes
 * allocator internals, borrowed caller-owned keys/values, AMQ, and
 * thread-local cache.
 * The scan holds every stripe exclusively, blocking lookups and mutations.
 * Returns SIZE_MAX on overflow and zero for NULL or a lock failure. */
size_t htc_kv_memory_bytes(const htc_kv_t *kv);

#ifdef __cplusplus
}
#endif

#endif /* DRAUGR_HTC_KV_H */
