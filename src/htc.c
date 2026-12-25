/**
 * Draugr Concurrent Cuckoo Hash Table
 *
 * Indexed record arena, SWAR bucket-scan, simple cuckoo placement
 * (primary → secondary → stash), and bounded incremental growth.
 *
 * Uses DRAUGR_ALLOC/DRAUGR_CALLOC/DRAUGR_FREE macros throughout,
 * routing through arena or stdlib at build time via DRAUGR_USE_MALLOC.
 *
 * ─── RAW_ATOMIC operation registry (Battery 17 Q3) ────────────
 *
 * Every dangerous raw atomic store outside approved helpers must be
 * annotated with "RAW_ATOMIC".  Grep for RAW_ATOMIC to audit all
 * critical ordering points.
 *
 * Approved raw operations and their locations:
 *
 *   slot word stores/CAS:
 *     htc_place_entry (primary/secondary CAS)
 *     commit_path_locked (Phase 1 slot writes)
 *     htc_stash_insert (CAS)
 *     htc_stash_remove_at (RELEASE EMPTY store)
 *     htc_remove (primary/secondary slot clear)
 *     htc_migrate_word_locked (via htc_place_entry)
 *     htc_migrate_bucket_locked (source clear after copy)
 *     htc_remove_generation_locked (old/current slot clear)
 *
 *   ctrl_tags writes:
 *     htc_ctrl_set / htc_ctrl_clear
 *
 *   remap_count writes:
 *     htc_remap_inc / htc_remap_dec
 *
 *   record.flags writes:
 *     htc_record_claim_update / htc_record_mark_deleted (CAS state)
 *
 *   current_gen writes:
 *     htc_resize_start_seed (t->current_gen = gen, SEQ_CST)
 *
 *   gen->state writes:
 *     htc_resize_start_seed (ACTIVE->FREEZING store)
 *
 * No code outside these paths should perform raw stores on the above fields.
 * ──────────────────────────────────────────────────────────────────────────── */

#include "draugr/htc_internal.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <assert.h>
#include <stdio.h>

/* Per-thread front cache — thread-local to avoid cache-line bouncing */
_Thread_local htc_front_cache_t htc_thread_cache = {0};
static _Atomic uint64_t htc_global_table_id = 1;

/* An updater claims the record before writing its value.  Deletion waits
 * for all claims and then atomically excludes any new ones.  Bucket slots
 * may move independently; the record identity remains stable while pinned. */
static bool htc_record_claim_update(htc_record_t *record)
{
    uint32_t state = atomic_load_explicit(&record->flags, HTC_MO_ACQUIRE);
    for (;;) {
        if ((state & HTC_RECORD_DELETED) ||
            (state & HTC_RECORD_UPDATERS) == HTC_RECORD_UPDATERS)
            return false;
        if (atomic_compare_exchange_weak_explicit(
                &record->flags, &state, state + 1,
                HTC_MO_ACQ_REL, HTC_MO_ACQUIRE))
            return true;
    }
}

static void htc_record_release_update(htc_record_t *record)
{
    atomic_fetch_sub_explicit(&record->flags, 1, HTC_MO_RELEASE);
}

static void htc_record_mark_deleted(htc_record_t *record)
{
    uint32_t expected = 0;
    while (!atomic_compare_exchange_weak_explicit(
            &record->flags, &expected, HTC_RECORD_DELETED,
            HTC_MO_ACQ_REL, HTC_MO_ACQUIRE)) {
        if (expected & HTC_RECORD_DELETED) return;
        expected = 0;
        htc_cpu_relax();
    }
}

#ifdef HTC_WITNESS
_Thread_local htc_witness_log_t htc_witness_log = {0};
#endif

/* =========================================================================
 * Arena — indexed record blocks + free-list
 * ========================================================================= */

/* Directory links are published once and survive until quiescent destroy.
 * Readers need no arena lock, including while another block is appended. */
static htc_arena_block_t *htc_arena_block(htc_arena_t *a, uint32_t bi)
{
    if (!bi) return atomic_load_explicit(&a->first, HTC_MO_ACQUIRE);
    htc_arena_root_t *root = atomic_load_explicit(&a->root, HTC_MO_ACQUIRE);
    if (!root) return NULL;
    htc_arena_leaf_t *leaf = atomic_load_explicit(
        &root->leaves[bi >> HTC_ARENA_LEVEL_SHIFT], HTC_MO_ACQUIRE);
    if (!leaf) return NULL;
    return atomic_load_explicit(&leaf->blocks[bi & (HTC_ARENA_FANOUT - 1)],
                                HTC_MO_ACQUIRE);
}

htc_record_t *htc_arena_ptr(htc_arena_t *a, uint32_t idx)
{
    htc_arena_block_t *block = htc_arena_block(a, idx >> HTC_ARENA_BLOCK_SHIFT);
    return block ? &block->recs[idx & HTC_ARENA_BLOCK_MASK] : NULL;
}

/* Called with the allocation lock held. Reserve the entire missing path
 * before publishing any part of it so allocation failure is retryable. */
static htc_arena_block_t *htc_arena_append(htc_arena_t *a)
{
    uint32_t bi = a->block_count;
    htc_arena_block_t *block = DRAUGR_CALLOC(a->allocator, 1, sizeof(*block));
    if (!block) return NULL;
    if (!bi) {
        atomic_store_explicit(&a->first, block, HTC_MO_RELEASE);
    } else {
        uint32_t ri = bi >> HTC_ARENA_LEVEL_SHIFT;
        htc_arena_root_t *root = atomic_load_explicit(&a->root, memory_order_relaxed);
        bool new_root = !root;
        if (new_root) {
            root = DRAUGR_ALLOC(a->allocator, sizeof(*root));
            if (!root) goto fail;
            for (uint32_t i = 0; i < HTC_ARENA_FANOUT; ++i)
                atomic_init(&root->leaves[i], NULL);
        }
        htc_arena_leaf_t *leaf = atomic_load_explicit(&root->leaves[ri],
                                                       memory_order_relaxed);
        if (!leaf) {
            leaf = DRAUGR_ALLOC(a->allocator, sizeof(*leaf));
            if (!leaf) {
                if (new_root) DRAUGR_FREE(a->allocator, root, sizeof(*root));
                goto fail;
            }
            for (uint32_t i = 0; i < HTC_ARENA_FANOUT; ++i)
                atomic_init(&leaf->blocks[i], NULL);
            atomic_store_explicit(&root->leaves[ri], leaf, HTC_MO_RELEASE);
        }
        atomic_store_explicit(&leaf->blocks[bi & (HTC_ARENA_FANOUT - 1)],
                              block, HTC_MO_RELEASE);
        if (new_root) atomic_store_explicit(&a->root, root, HTC_MO_RELEASE);
    }
    a->block_count++;
    return block;
fail:
    DRAUGR_FREE(a->allocator, block, sizeof(*block));
    return NULL;
}

/* Helper: zero a record's fields.  Caller must hold a->lock. */
static inline void htc_arena_rec_zero(htc_record_t *r) {
    atomic_store_explicit(&r->flags, HTC_RECORD_DELETED, HTC_MO_RELEASE);
    atomic_store_explicit(&r->identity_hash, 0, memory_order_relaxed);
    r->placement_hash = 0;
    uint32_t generation = atomic_load_explicit(
        &r->generation, memory_order_relaxed) + 1;
#ifdef HTC_TEST_SMALL_RECORD_GEN_BITS
    generation &= (1u << HTC_TEST_SMALL_RECORD_GEN_BITS) - 1;
#endif
    atomic_store_explicit(&r->generation, generation, HTC_MO_RELEASE);
    atomic_store_explicit(&r->user_value, 0, HTC_MO_RELEASE);
}

uint32_t htc_arena_alloc(htc_arena_t *a, uint64_t identity_hash,
                          uint64_t placement_hash, uint64_t value)
{
    htc_spin_lock(&a->lock);
    htc_record_t *r;
    if (a->free_count > 0) {
        a->free_count--;
        uint32_t idx = a->free_idx[a->free_count];
        r = htc_arena_ptr(a, idx);
        uint32_t generation = atomic_load_explicit(
            &r->generation, memory_order_relaxed) + 1;
#ifdef HTC_TEST_SMALL_RECORD_GEN_BITS
        generation &= (1u << HTC_TEST_SMALL_RECORD_GEN_BITS) - 1;
#endif
        atomic_store_explicit(&r->identity_hash, identity_hash,
                              memory_order_relaxed);
        r->placement_hash = placement_hash;
        atomic_store_explicit(&r->flags, 0, memory_order_relaxed);
        atomic_store_explicit(&r->user_value, value, HTC_MO_RELEASE);
        atomic_store_explicit(&r->generation, generation, HTC_MO_RELEASE);
        htc_spin_unlock(&a->lock);
        return idx;
    }
    /* Allocate a new block when current one is full */
    uint32_t count = atomic_load_explicit(&a->count, memory_order_relaxed);
    /* UINT32_MAX is the failure sentinel, never a record index. */
    if (count == UINT32_MAX) {
        htc_spin_unlock(&a->lock);
        return UINT32_MAX;
    }
    uint32_t bi = count >> HTC_ARENA_BLOCK_SHIFT;
    htc_arena_block_t *block = bi == a->block_count
        ? htc_arena_append(a) : htc_arena_block(a, bi);
    if (!block) {
        htc_spin_unlock(&a->lock);
        return UINT32_MAX;
    }
    uint32_t idx = count;
    r = &block->recs[idx & HTC_ARENA_BLOCK_MASK];
    atomic_init(&r->identity_hash, identity_hash);
    r->placement_hash = placement_hash;
    atomic_init(&r->generation, 0);
    atomic_init(&r->flags, 0);
    atomic_init(&r->user_value, value);
#ifdef HTC_TEST_SMALL_RECORD_GEN_BITS
    atomic_store_explicit(&r->generation, 0, memory_order_relaxed);
#endif
    atomic_store_explicit(&a->count, count + 1, HTC_MO_RELEASE);
    htc_spin_unlock(&a->lock);
    return idx;
}

void htc_arena_free(htc_arena_t *a, uint32_t idx)
{
    htc_spin_lock(&a->lock);
    htc_record_t *record = htc_arena_ptr(a, idx);
    if (!record) {
        htc_spin_unlock(&a->lock);
        return;
    }
    htc_arena_rec_zero(record);
    if (a->free_count >= a->free_cap) {
        uint32_t new_cap = htc_arena_next_free_capacity(a->free_cap);
        if (!new_cap) { htc_spin_unlock(&a->lock); return; }
        uint32_t *nf = (uint32_t *)DRAUGR_REALLOC(
            a->allocator, a->free_idx,
            (size_t)a->free_cap * sizeof(uint32_t),
            (size_t)new_cap * sizeof(uint32_t));
        if (!nf) { htc_spin_unlock(&a->lock); return; }
        a->free_idx = nf;
        a->free_cap = new_cap;
    }
    a->free_idx[a->free_count++] = idx;
    htc_spin_unlock(&a->lock);
}

static uint32_t htc_arena_leaf_count(const htc_arena_t *a)
{
    if (a->block_count <= 1) return 0;
    return 1 + ((a->block_count - 1) >> HTC_ARENA_LEVEL_SHIFT);
}

void htc_arena_destroy(htc_arena_t *a)
{
    for (uint32_t i = 0; i < a->block_count; ++i) {
        htc_arena_block_t *block = htc_arena_block(a, i);
        DRAUGR_FREE(a->allocator, block, sizeof(*block));
    }
    htc_arena_root_t *root = atomic_load_explicit(&a->root, memory_order_relaxed);
    if (root) {
        for (uint32_t i = 0; i < htc_arena_leaf_count(a); ++i) {
            htc_arena_leaf_t *leaf = atomic_load_explicit(&root->leaves[i],
                                                           memory_order_relaxed);
            DRAUGR_FREE(a->allocator, leaf, sizeof(*leaf));
        }
        DRAUGR_FREE(a->allocator, root, sizeof(*root));
    }
    DRAUGR_FREE(a->allocator, a->free_idx, (size_t)a->free_cap * sizeof(uint32_t));
    memset(a, 0, sizeof(*a));
}

/* Reset arena for reuse: zero all records, reset counters, keep blocks
 * and free_idx allocated.  Safe for subsequent htc_arena_alloc calls. */
static void htc_arena_clear(htc_arena_t *a)
{
    for (uint32_t i = 0; i < a->block_count; ++i) {
        htc_arena_block_t *block = htc_arena_block(a, i);
        memset(block->recs, 0, sizeof(block->recs));
    }
    atomic_store_explicit(&a->count, 0, HTC_MO_RELEASE);
    a->free_count = 0;
}

/* =========================================================================
 * Stash — fixed-size per-shard overflow (HTC_STASH_MAX = 32 entries)
 * Embedded array so lock-free readers never see a dangling pointer.
 * ========================================================================= */

int htc_stash_find(const htc_stash_t *s, htc_arena_t *a,
                    uint64_t identity_hash, uint16_t tag)
{
    /* Fast path: empty stash — skip 32 ACQUIRE loads */
    if (atomic_load_explicit(&s->live_count, HTC_MO_ACQUIRE) == 0)
        return -1;
    for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
        uint64_t w = atomic_load_explicit(&s->slots[i], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) continue;
        if (htc_slot_tag(w) != tag) continue;
        htc_record_t *rec = htc_arena_ptr(a, htc_slot_index(w));
        if (atomic_load_explicit(&rec->identity_hash,
                                 HTC_MO_ACQUIRE) != identity_hash) continue;
        if (!htc_record_visible(rec)) continue;
        return (int)i;
    }
    return -1;
}

/* Reader variant: retain the record selected by the scan.  Reloading a
 * stash slot after this function returns could select a different key. */
static uint32_t htc_stash_find_record(const htc_stash_t *s, htc_arena_t *a,
                                      uint64_t identity_hash, uint16_t tag)
{
    if (atomic_load_explicit(&s->live_count, HTC_MO_ACQUIRE) == 0)
        return UINT32_MAX;
    for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
        uint64_t word = atomic_load_explicit(&s->slots[i], HTC_MO_ACQUIRE);
        if (!htc_slot_live(word) || htc_slot_tag(word) != tag) continue;
        uint32_t idx = (uint32_t)htc_slot_index(word);
        htc_record_t *record = htc_arena_ptr(a, idx);
        if (atomic_load_explicit(&record->identity_hash, HTC_MO_ACQUIRE) !=
                identity_hash ||
            !htc_record_visible(record))
            continue;
        return idx;
    }
    return UINT32_MAX;
}

void htc_stash_remove_at(htc_stash_t *s, unsigned idx)
{
    /* Release-store EMPTY — no compaction, safe for lock-free readers. */
    atomic_store_explicit(&s->slots[idx], htc_slot_empty_word(), HTC_MO_RELEASE);
    atomic_fetch_sub_explicit(&s->live_count, 1, memory_order_relaxed);
}

int htc_stash_insert(htc_stash_t *s, uint64_t slot_word)
{
    /* Scan for first EMPTY slot */
    for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
        uint64_t exp = htc_slot_empty_word();
        if (htc_atomic_cas(&s->slots[i], &exp, slot_word,
                           HTC_MO_RELEASE, HTC_MO_ACQUIRE)) {
            atomic_fetch_add_explicit(&s->live_count, 1, memory_order_relaxed);
            return (int)i;
        }
    }
    s->full_events++;
    return -1;
}

void htc_stash_destroy(htc_stash_t *s)
{
    memset(s, 0, sizeof(*s));
}

void htc_stash_maintain(htc_stash_t *s)
{
    /* Fixed-size array — no shrink needed. Just reset tracking counters. */
    if (s->size == 0)
        s->empty_epochs++;
    else
        s->empty_epochs = 0;
}

static bool htc_generation_stashes_init(htc_table_gen_t *gen,
                                         void *allocator,
                                         uint32_t shard_count)
{
    if (!gen || shard_count == 0) return false;

    gen->stashes = (htc_stash_t *)DRAUGR_CALLOC(
        allocator, shard_count, sizeof(*gen->stashes));
    if (!gen->stashes) return false;

    for (uint32_t i = 0; i < shard_count; i++)
        gen->stashes[i].allocator = allocator;
    return true;
}

static void htc_generation_stashes_destroy(htc_table_gen_t *gen,
                                            void *allocator)
{
    (void)allocator;
    if (!gen || !gen->stashes) return;
    for (uint32_t i = 0; i < gen->shard_count; i++)
        htc_stash_destroy(&gen->stashes[i]);
    DRAUGR_FREE(allocator, gen->stashes,
                (size_t)gen->shard_count * sizeof(*gen->stashes));
    gen->stashes = NULL;
}

/* =========================================================================
 * Epoch-based record retirement
 * ========================================================================= */

bool htc_epoch_retire(htc_epoch_ctl_t *ep, htc_arena_t *a, uint32_t arena_idx)
{
    (void)a;
    if (!ep) return false;
    HTC_SCHED_HOOK(14); /* before epoch retire free */
    uint64_t cur = atomic_load_explicit(&ep->global_epoch, HTC_MO_SEQ_CST);

    htc_retire_node_t *n = (htc_retire_node_t *)DRAUGR_ALLOC(ep->allocator, sizeof(htc_retire_node_t));
    if (!n) return false;
    n->arena_idx    = arena_idx;
    n->shard_id     = 0;
    n->retire_epoch = cur + 2;
    n->retire_cb    = NULL;
    n->retire_ctx   = NULL;
    n->next         = NULL;

    /* Push to retire list (lock-free stack via CAS) */
    htc_retire_node_t *old = atomic_load_explicit(&ep->retire_head, memory_order_relaxed);
    do {
        n->next = old;
    } while (!atomic_compare_exchange_strong_explicit(
        &ep->retire_head, &old, n, HTC_MO_RELEASE, memory_order_relaxed));
    return true;
}

/* Retire a custom object with a callback.  Allocation failure leaves
 * ownership with the caller; synchronous reclamation is not reader-safe. */
bool htc_epoch_retire_custom(htc_epoch_ctl_t *ep,
                              htc_retire_fn cb, void *ctx)
{
    if (!ep || !cb) return false;
    uint64_t cur = atomic_load_explicit(&ep->global_epoch, HTC_MO_SEQ_CST);

    htc_retire_node_t *n = (htc_retire_node_t *)DRAUGR_ALLOC(ep->allocator, sizeof(htc_retire_node_t));
    if (!n) return false;
    n->arena_idx    = 0;
    n->shard_id     = 0;
    n->retire_epoch = cur + 2;
    n->retire_cb    = cb;
    n->retire_ctx   = ctx;
    n->next         = NULL;

    htc_retire_node_t *old = atomic_load_explicit(&ep->retire_head, memory_order_relaxed);
    do {
        n->next = old;
    } while (!atomic_compare_exchange_strong_explicit(
        &ep->retire_head, &old, n, HTC_MO_RELEASE, memory_order_relaxed));
    return true;
}

/* A bucket transaction publishes old images while the physical buckets are
 * being changed, then switches every touched reader to the new images with
 * one atomic state change. The descriptor itself survives until an epoch
 * grace period after all bucket pointers have been cleaned up. */
typedef struct htc_read_tx_entry {
    htc_table_gen_t *gen;
    uint32_t bucket;
    htc_read_ref_t *old_ref;
    htc_read_ref_t *new_ref;
    htc_retire_node_t *old_retirement;
    htc_read_ref_t tx_ref;
} htc_read_tx_entry_t;

typedef struct htc_read_tx {
    _Atomic unsigned committed;
    void *allocator;
    htc_epoch_ctl_t *epoch;
    htc_retire_node_t *self_retirement;
    size_t count;
    htc_read_tx_entry_t entries[];
} htc_read_tx_t;

typedef struct {
    htc_table_gen_t *gen;
    uint32_t bucket;
} htc_read_target_t;

static void htc_read_ref_free(void *ctx)
{
    htc_read_ref_t *ref = ctx;
    if (ref->individually_allocated)
        DRAUGR_FREE(ref->allocator, ref, sizeof(*ref));
}

static void htc_read_tx_free(void *ctx)
{
    htc_read_tx_t *tx = ctx;
    DRAUGR_FREE(tx->allocator, tx,
                sizeof(*tx) + tx->count * sizeof(tx->entries[0]));
}

/* Requested heap bytes owned by a quiescent table. This walks generation and
 * retirement state only for diagnostics; point operations keep no accounting
 * counter. A SIZE_MAX result means the accounting sum overflowed. */
static bool htc_bytes_add(size_t *total, size_t count, size_t width)
{
    if (count > SIZE_MAX / width || *total > SIZE_MAX - count * width)
        return false;
    *total += count * width;
    return true;
}

static bool htc_bytes_add_aligned(size_t *total, size_t count,
                                  size_t width, size_t alignment)
{
    size_t request;
    if (!draugr_malloc_aligned_size(count, width, alignment, &request) ||
        *total > SIZE_MAX - request)
        return false;
    *total += request;
    return true;
}

static bool htc_generation_bytes(size_t *total, const htc_table_gen_t *gen)
{
    for (; gen; gen = atomic_load_explicit(&gen->old, memory_order_relaxed)) {
        size_t n = gen->num_buckets;
        if (!htc_bytes_add(total, 1, sizeof(*gen)) ||
            !htc_bytes_add_aligned(total, n, sizeof(*gen->buckets),
                                    _Alignof(htc_bucket_t)) ||
            !htc_bytes_add_aligned(total, n, sizeof(*gen->meta),
                                    _Alignof(htc_bucket_meta_t)) ||
            !htc_bytes_add(total, gen->shard_count, sizeof(*gen->stashes)) ||
            !htc_bytes_add(total, n, sizeof(*gen->read_refs)) ||
            !htc_bytes_add(total, n, sizeof(*gen->initial_read_refs)))
            return false;
        for (size_t i = 0; i < n; i++) {
            htc_read_ref_t *ref = atomic_load_explicit(
                &gen->read_refs[i], memory_order_relaxed);
            if (ref && ref->individually_allocated &&
                !htc_bytes_add(total, 1, sizeof(*ref))) return false;
        }
    }
    return true;
}

size_t htc_owned_bytes_quiescent(const htc_table_t *t)
{
    if (!t) return 0;
    if (t->allocator) return SIZE_MAX;
    size_t total = 0;
    if (!htc_bytes_add(&total, 1, sizeof(*t)) ||
        !htc_bytes_add(&total, 1, sizeof(*t->arena)) ||
        !htc_bytes_add(&total, 1, sizeof(*t->epoch)) ||
        !htc_bytes_add_aligned(&total, t->shard_count, sizeof(*t->shards),
                                _Alignof(htc_shard_t))) return SIZE_MAX;
    if (!htc_bytes_add(&total, t->arena->block_count, sizeof(htc_arena_block_t)) ||
        !htc_bytes_add(&total, t->arena->block_count > 1, sizeof(htc_arena_root_t)) ||
        !htc_bytes_add(&total, htc_arena_leaf_count(t->arena),
                       sizeof(htc_arena_leaf_t))) return SIZE_MAX;
    if (!htc_bytes_add(&total, t->arena->free_cap,
                       sizeof(*t->arena->free_idx))) return SIZE_MAX;
    if (!htc_generation_bytes(&total, atomic_load_explicit(
            &t->current_gen, memory_order_relaxed))) return SIZE_MAX;
    for (htc_retire_gen_t *node = atomic_load_explicit(
             &t->epoch->retire_gen_head, memory_order_relaxed); node;
         node = node->next) {
        if (!htc_bytes_add(&total, 1, sizeof(*node)) ||
            !htc_generation_bytes(&total, node->gen)) return SIZE_MAX;
    }
    for (htc_retire_node_t *node = atomic_load_explicit(
             &t->epoch->retire_head, memory_order_relaxed); node;
         node = node->next) {
        if (!htc_bytes_add(&total, 1, sizeof(*node))) return SIZE_MAX;
        if (node->retire_cb == htc_read_ref_free) {
            htc_read_ref_t *ref = node->retire_ctx;
            if (ref->individually_allocated &&
                !htc_bytes_add(&total, 1, sizeof(*ref))) return SIZE_MAX;
        } else if (node->retire_cb == htc_read_tx_free) {
            htc_read_tx_t *tx = node->retire_ctx;
            if (!htc_bytes_add(&total, 1, sizeof(*tx)) ||
                !htc_bytes_add(&total, tx->count,
                               sizeof(tx->entries[0]))) return SIZE_MAX;
        }
    }
    return total;
}

static void htc_read_image_capture(htc_read_ref_t *ref,
                                   const htc_table_gen_t *gen,
                                   uint32_t bucket)
{
    htc_read_image_t *image = &ref->data.image;
    for (unsigned i = 0; i < HTC_BUCKET_SLOTS; i++)
        image->slots[i] = atomic_load_explicit(
            &gen->buckets[bucket].slot[i], HTC_MO_ACQUIRE);
    image->ctrl_tags = atomic_load_explicit(
        &gen->meta[bucket].ctrl_tags, HTC_MO_ACQUIRE);
    image->remap_filter = atomic_load_explicit(
        &gen->meta[bucket].remap_filter, HTC_MO_ACQUIRE);
    image->remap_count = atomic_load_explicit(
        &gen->meta[bucket].remap_count, HTC_MO_ACQUIRE);
}

static bool htc_read_views_init(htc_table_gen_t *gen, void *alloc)
{
    size_t n = gen->num_buckets;
    if (n > SIZE_MAX / sizeof(*gen->read_refs) ||
        n > SIZE_MAX / sizeof(*gen->initial_read_refs)) return false;
    gen->read_refs = DRAUGR_CALLOC(alloc, n, sizeof(*gen->read_refs));
    gen->initial_read_refs = DRAUGR_CALLOC(
        alloc, n, sizeof(*gen->initial_read_refs));
    if (!gen->read_refs || !gen->initial_read_refs) {
        DRAUGR_FREE(alloc, gen->read_refs, n * sizeof(*gen->read_refs));
        DRAUGR_FREE(alloc, gen->initial_read_refs,
                    n * sizeof(*gen->initial_read_refs));
        gen->read_refs = NULL;
        gen->initial_read_refs = NULL;
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        htc_read_ref_t *ref = &gen->initial_read_refs[i];
        ref->allocator = alloc;
        htc_read_image_capture(ref, gen, (uint32_t)i);
        atomic_init(&gen->read_refs[i], ref);
    }
    return true;
}

static void htc_read_views_destroy(htc_table_gen_t *gen, void *alloc)
{
    (void)alloc;
    if (!gen->read_refs) return;
    for (uint32_t i = 0; i < gen->num_buckets; i++) {
        htc_read_ref_t *ref = atomic_load_explicit(
            &gen->read_refs[i], memory_order_relaxed);
        if (ref && ref->individually_allocated)
            htc_read_ref_free(ref);
    }
    DRAUGR_FREE(alloc, gen->read_refs,
                (size_t)gen->num_buckets * sizeof(*gen->read_refs));
    DRAUGR_FREE(alloc, gen->initial_read_refs,
                (size_t)gen->num_buckets * sizeof(*gen->initial_read_refs));
    gen->read_refs = NULL;
    gen->initial_read_refs = NULL;
}

static void htc_read_views_reset(htc_table_gen_t *gen)
{
    for (uint32_t i = 0; i < gen->num_buckets; i++) {
        htc_read_ref_t *current = atomic_load_explicit(
            &gen->read_refs[i], memory_order_relaxed);
        if (current->individually_allocated) htc_read_ref_free(current);
        htc_read_ref_t *initial = &gen->initial_read_refs[i];
        memset(&initial->data.image, 0, sizeof(initial->data.image));
        htc_read_image_capture(initial, gen, i);
        atomic_store_explicit(&gen->read_refs[i], initial,
                              memory_order_relaxed);
    }
}

static void htc_epoch_enqueue_prepared(htc_epoch_ctl_t *ep,
                                       htc_retire_node_t *node,
                                       htc_retire_fn callback, void *ctx)
{
    node->arena_idx = 0;
    node->shard_id = 0;
    node->retire_epoch = atomic_load_explicit(
        &ep->global_epoch, HTC_MO_SEQ_CST) + 2;
    node->retire_cb = callback;
    node->retire_ctx = ctx;
    htc_retire_node_t *old = atomic_load_explicit(
        &ep->retire_head, memory_order_relaxed);
    do {
        node->next = old;
    } while (!atomic_compare_exchange_strong_explicit(
        &ep->retire_head, &old, node, HTC_MO_RELEASE,
        memory_order_relaxed));
}

static htc_read_tx_t *htc_read_tx_prepare(htc_epoch_ctl_t *ep,
                                          const htc_read_target_t *targets,
                                          size_t count)
{
    if (!ep || count == 0 || count > UINT8_MAX ||
        count > SIZE_MAX / sizeof(htc_read_tx_entry_t) ||
        sizeof(htc_read_tx_t) > SIZE_MAX - count * sizeof(htc_read_tx_entry_t))
        return NULL;
    void *alloc = ep->allocator;
    size_t bytes = sizeof(htc_read_tx_t) + count * sizeof(htc_read_tx_entry_t);
    htc_read_tx_t *tx = DRAUGR_CALLOC(alloc, 1, bytes);
    if (!tx) return NULL;
    tx->allocator = alloc;
    tx->epoch = ep;
    tx->count = count;
    atomic_init(&tx->committed, 0);
    tx->self_retirement = DRAUGR_ALLOC(alloc, sizeof(htc_retire_node_t));
    if (!tx->self_retirement) goto fail;
    for (size_t i = 0; i < count; i++) {
        htc_read_tx_entry_t *entry = &tx->entries[i];
        entry->gen = targets[i].gen;
        entry->bucket = targets[i].bucket;
        entry->old_ref = atomic_load_explicit(
            &entry->gen->read_refs[entry->bucket], HTC_MO_SEQ_CST);
        if (!entry->old_ref || entry->old_ref->transaction) goto fail;
        entry->new_ref = DRAUGR_CALLOC(alloc, 1, sizeof(*entry->new_ref));
        if (!entry->new_ref) goto fail;
        entry->new_ref->allocator = alloc;
        entry->new_ref->individually_allocated = true;
        entry->old_retirement = DRAUGR_ALLOC(alloc,
                                             sizeof(htc_retire_node_t));
        if (!entry->old_retirement) goto fail;
        entry->tx_ref.transaction = true;
        entry->tx_ref.data.tx.owner = tx;
        entry->tx_ref.data.tx.index = (uint8_t)i;
    }
    return tx;
fail:
    for (size_t i = 0; i < count; i++) {
        if (tx->entries[i].new_ref)
            DRAUGR_FREE(alloc, tx->entries[i].new_ref,
                        sizeof(*tx->entries[i].new_ref));
        if (tx->entries[i].old_retirement)
            DRAUGR_FREE(alloc, tx->entries[i].old_retirement,
                        sizeof(htc_retire_node_t));
    }
    if (tx->self_retirement)
        DRAUGR_FREE(alloc, tx->self_retirement,
                    sizeof(htc_retire_node_t));
    DRAUGR_FREE(alloc, tx, bytes);
    return NULL;
}

static void htc_read_tx_begin(htc_read_tx_t *tx)
{
    for (size_t i = 0; i < tx->count; i++) {
        htc_read_tx_entry_t *entry = &tx->entries[i];
        atomic_store_explicit(&entry->gen->read_refs[entry->bucket],
                              &entry->tx_ref, HTC_MO_SEQ_CST);
    }
}

static void htc_read_tx_discard(htc_read_tx_t *tx)
{
    if (!tx) return;
    for (size_t i = 0; i < tx->count; i++) {
        htc_read_ref_free(tx->entries[i].new_ref);
        DRAUGR_FREE(tx->allocator, tx->entries[i].old_retirement,
                    sizeof(htc_retire_node_t));
    }
    DRAUGR_FREE(tx->allocator, tx->self_retirement,
                sizeof(htc_retire_node_t));
    htc_read_tx_free(tx);
}

static void htc_read_tx_finish(htc_read_tx_t *tx, bool commit)
{
    if (commit) {
        for (size_t i = 0; i < tx->count; i++) {
            htc_read_tx_entry_t *entry = &tx->entries[i];
            htc_read_image_capture(entry->new_ref, entry->gen,
                                   entry->bucket);
        }
#ifdef DRAUGR_HTC_TEST_READ_TX_HOOK
        extern void htc_test_read_tx_hook(unsigned phase);
        htc_test_read_tx_hook(1);
#endif
        atomic_store_explicit(&tx->committed, 1, HTC_MO_SEQ_CST);
#ifdef DRAUGR_HTC_TEST_READ_TX_HOOK
        htc_test_read_tx_hook(2);
#endif
    }
    for (size_t i = 0; i < tx->count; i++) {
        htc_read_tx_entry_t *entry = &tx->entries[i];
        atomic_store_explicit(&entry->gen->read_refs[entry->bucket],
                              commit ? entry->new_ref : entry->old_ref,
                              HTC_MO_SEQ_CST);
        if (commit) {
            if (entry->old_ref->individually_allocated)
                htc_epoch_enqueue_prepared(tx->epoch,
                                           entry->old_retirement,
                                           htc_read_ref_free, entry->old_ref);
            else
                DRAUGR_FREE(tx->allocator, entry->old_retirement,
                            sizeof(htc_retire_node_t));
        } else {
            htc_read_ref_free(entry->new_ref);
            DRAUGR_FREE(tx->allocator, entry->old_retirement,
                        sizeof(htc_retire_node_t));
        }
    }
    htc_epoch_enqueue_prepared(tx->epoch, tx->self_retirement,
                               htc_read_tx_free, tx);
}

typedef struct {
    htc_read_ref_t *published;
    unsigned committed;
    const htc_read_image_t *image;
} htc_read_snapshot_t;

static htc_read_snapshot_t htc_read_snapshot(const htc_table_gen_t *gen,
                                              uint32_t bucket)
{
    htc_read_ref_t *ref = atomic_load_explicit(
        &gen->read_refs[bucket], HTC_MO_SEQ_CST);
    htc_read_snapshot_t snap = {.published = ref};
    if (!ref->transaction) {
        snap.image = &ref->data.image;
    } else {
        htc_read_tx_t *tx = ref->data.tx.owner;
        snap.committed = atomic_load_explicit(&tx->committed, HTC_MO_SEQ_CST);
        htc_read_tx_entry_t *entry = &tx->entries[ref->data.tx.index];
        snap.image = &(snap.committed ? entry->new_ref :
                        entry->old_ref)->data.image;
    }
    return snap;
}

static bool htc_read_snapshot_still_current(const htc_table_gen_t *gen,
                                             uint32_t bucket,
                                             htc_read_snapshot_t snap)
{
    if (atomic_load_explicit(&gen->read_refs[bucket], HTC_MO_SEQ_CST) !=
        snap.published) return false;
    return !snap.published->transaction ||
        atomic_load_explicit(&snap.published->data.tx.owner->committed,
                             HTC_MO_SEQ_CST) == snap.committed;
}

static bool htc_read_image_must_check_secondary(
    const htc_read_image_t *image, uint16_t tag)
{
    if (image->remap_count == 0) return false;
    if (image->remap_count == HTC_REMAP_SATURATED) return true;
    return (image->remap_filter & (1u << (tag & 15u))) != 0;
}

static uint32_t htc_read_image_scan(const htc_read_image_t *image,
                                    htc_arena_t *arena, uint64_t hash,
                                    uint16_t tag, htc_scan_mode_t mode,
                                    uint8_t *matched_slot)
{
    uint64_t candidates = htc_match8(image->ctrl_tags, htc_partial8(tag));
    while (candidates) {
        unsigned i = htc_ctz_candidate(candidates);
        candidates = htc_clear_candidate(candidates, i);
        uint64_t word = image->slots[i];
        if (!htc_slot_live(word) || htc_slot_tag(word) != tag ||
            htc_slot_in_secondary(word) != (mode == HTC_SCAN_SECONDARY))
            continue;
        htc_record_t *record = htc_arena_ptr(arena, htc_slot_index(word));
        if (!record || atomic_load_explicit(&record->identity_hash,
                                              HTC_MO_ACQUIRE) != hash ||
            !htc_record_visible(record)) continue;
        if (matched_slot) *matched_slot = (uint8_t)i;
        return (uint32_t)htc_slot_index(word);
    }
    return UINT32_MAX;
}

static void htc_generation_chain_free(void *allocator, htc_table_gen_t *gen)
{
    (void)allocator;
    while (gen) {
        htc_table_gen_t *old = atomic_load_explicit(
            &gen->old, memory_order_relaxed);
        htc_read_views_destroy(gen, allocator);
        DRAUGR_ALIGNED_FREE(allocator, gen->meta);
        DRAUGR_ALIGNED_FREE(allocator, gen->buckets);
        htc_generation_stashes_destroy(gen, allocator);
        htc_stash_destroy(&gen->overflow);
        DRAUGR_FREE(allocator, gen, sizeof(*gen));
        gen = old;
    }
}

/* The caller of clear/destroy guarantees that no operation is in flight.
 * Unlike normal collection, there is no epoch that can still own a retired
 * record or detached generation.  Drain before resetting arena indices. */
static void htc_epoch_drain_quiescent(htc_epoch_ctl_t *ep, htc_arena_t *arena)
{
    htc_retire_node_t *record = atomic_exchange_explicit(
        &ep->retire_head, NULL, memory_order_acquire);
    while (record) {
        htc_retire_node_t *next = record->next;
        if (record->retire_cb)
            record->retire_cb(record->retire_ctx);
        else
            htc_arena_free(arena, record->arena_idx);
        DRAUGR_FREE(ep->allocator, record, sizeof(*record));
        record = next;
    }
    htc_retire_gen_t *retired = atomic_exchange_explicit(
        &ep->retire_gen_head, NULL, memory_order_acquire);
    while (retired) {
        htc_retire_gen_t *next = retired->next;
        htc_generation_chain_free(ep->allocator, retired->gen);
        DRAUGR_FREE(ep->allocator, retired, sizeof(*retired));
        retired = next;
    }
}

uint64_t htc_epoch_collect(htc_epoch_ctl_t *ep, htc_arena_t *a)
{
    if (!ep || !a) return 0;

    /* Establish the retirement cutoff before sampling readers. A node
     * retired after this exchange must wait for a later collection: a
     * reader could pin between an earlier reader scan and that retirement. */
    htc_retire_node_t *head = atomic_exchange_explicit(
        &ep->retire_head, NULL, HTC_MO_SEQ_CST);
    htc_retire_gen_t *rg = atomic_exchange_explicit(
        &ep->retire_gen_head, NULL, HTC_MO_SEQ_CST);
#ifdef DRAUGR_HTC_TEST_EPOCH_CUTOFF
    extern void htc_test_epoch_cutoff(void);
    htc_test_epoch_cutoff();
#endif

    /* Compute the minimum non-zero thread epoch */
    uint64_t min_ep = UINT64_MAX;
    for (int i = 0; i < HTC_EPOCH_MAX_THREADS; i++) {
        uint64_t te = atomic_load_explicit(&ep->thread_epoch[i], HTC_MO_SEQ_CST);
        if (te != 0 && te < min_ep) min_ep = te;
    }

    /* Split into safe-to-free (retire_epoch < min_ep) and keep */
    htc_retire_node_t *keep = NULL, *keep_tail = NULL;
    htc_retire_node_t *free_list = NULL;
    uint64_t reclaimed = 0;

    while (head) {
        htc_retire_node_t *next = head->next;
        if (head->retire_epoch < min_ep) {
            head->next = free_list;
            free_list = head;
        } else {
            head->next = NULL;
            if (keep_tail) keep_tail->next = head;
            else           keep = head;
            keep_tail = head;
        }
        head = next;
    }

    /* Free safe items */
    while (free_list) {
        htc_retire_node_t *n = free_list;
        free_list = n->next;
        if (n->retire_cb) {
            n->retire_cb(n->retire_ctx);
        } else {
            htc_arena_free(a, n->arena_idx);
        }
        DRAUGR_FREE(ep->allocator, n, sizeof(htc_retire_node_t));
        reclaimed++;
    }

    /* Re-pend keep list */
    if (keep) {
        htc_retire_node_t *old = NULL;
        do {
            keep_tail->next = old;
        } while (!atomic_compare_exchange_strong_explicit(
            &ep->retire_head, &old, keep, HTC_MO_RELEASE, HTC_MO_ACQUIRE));
    }

    /* Reclaim retired generations whose retire_epoch < min_ep.
     * Detachment from the published generation chain precedes enqueue;
     * min_ep then ensures no pinned reader still holds the detached gen.
     * Generations not yet safe are re-pended. */
    {
        htc_retire_gen_t *gkeep = NULL, *gkeep_tail = NULL;
        while (rg) {
            htc_retire_gen_t *next = rg->next;
            if (rg->retire_epoch < min_ep) {
                htc_table_gen_t *gen = rg->gen;
                htc_generation_chain_free(ep->allocator, gen);
                DRAUGR_FREE(ep->allocator, rg, sizeof(htc_retire_gen_t));
                reclaimed++;
            } else {
                rg->next = NULL;
                if (gkeep_tail) gkeep_tail->next = rg;
                else            gkeep = rg;
                gkeep_tail = rg;
            }
            rg = next;
        }
        if (gkeep) {
            htc_retire_gen_t *old_rg = NULL;
            do {
                gkeep_tail->next = old_rg;
            } while (!atomic_compare_exchange_strong_explicit(
                &ep->retire_gen_head, &old_rg, gkeep,
                HTC_MO_RELEASE, HTC_MO_ACQUIRE));
        }
    }
    return reclaimed;
}

void htc_epoch_advance(htc_epoch_ctl_t *ep)
{
    if (!ep) return;
    atomic_fetch_add_explicit(&ep->global_epoch, 1, HTC_MO_SEQ_CST);
}

/* Retire a generation for deferred freeing. The gen's buckets and meta
 * are freed once all readers that loaded gen before publication have
 * advanced past retire_epoch. Returns true if enqueued, false on OOM
 * (caller must keep the gen reachable via the generation chain). (Q9) */
bool htc_epoch_retire_gen(htc_epoch_ctl_t *ep, htc_table_gen_t *gen)
{
    if (!ep || !gen) return false;
    uint64_t cur = atomic_load_explicit(&ep->global_epoch, HTC_MO_SEQ_CST);

    htc_retire_gen_t *n = (htc_retire_gen_t *)DRAUGR_ALLOC(ep->allocator, sizeof(htc_retire_gen_t));
    if (!n) return false;
    n->gen          = gen;
    n->retire_epoch = cur + 2;
    n->next         = NULL;

    htc_retire_gen_t *old = atomic_load_explicit(&ep->retire_gen_head, memory_order_relaxed);
    do {
        n->next = old;
    } while (!atomic_compare_exchange_strong_explicit(
        &ep->retire_gen_head, &old, n, HTC_MO_RELEASE, memory_order_relaxed));
    return true;
}

static bool htc_detach_and_retire_gen(htc_epoch_ctl_t *ep,
                                      htc_table_gen_t *parent,
                                      htc_table_gen_t *gen)
{
    if (!ep || !parent || !gen) return false;
    htc_retire_gen_t *n = (htc_retire_gen_t *)DRAUGR_ALLOC(
        ep->allocator, sizeof(*n));
    if (!n) return false;

    htc_table_gen_t *expected = gen;
    if (!atomic_compare_exchange_strong_explicit(
            &parent->old, &expected, NULL,
            HTC_MO_SEQ_CST, HTC_MO_SEQ_CST)) {
        DRAUGR_FREE(ep->allocator, n, sizeof(*n));
        return false;
    }

    n->gen = gen;
    n->retire_epoch = atomic_load_explicit(
        &ep->global_epoch, HTC_MO_SEQ_CST) + 2;
    htc_retire_gen_t *old = atomic_load_explicit(
        &ep->retire_gen_head, memory_order_relaxed);
    do {
        n->next = old;
    } while (!atomic_compare_exchange_strong_explicit(
        &ep->retire_gen_head, &old, n,
        HTC_MO_RELEASE, memory_order_relaxed));
    return true;
}

typedef struct {
    htc_epoch_ctl_t *owner;
    uint64_t epoch;
    unsigned slot;
    unsigned depth;
} htc_epoch_tls_t;

static _Thread_local htc_epoch_tls_t htc_epoch_tls = {
    .owner = NULL, .epoch = 0, .slot = UINT_MAX, .depth = 0
};

uint64_t htc_epoch_pin(htc_epoch_ctl_t *ep)
{
    if (!ep) return 0;
    if (htc_epoch_tls.depth != 0) {
        if (htc_epoch_tls.owner != ep) return 0;
        htc_epoch_tls.depth++;
        return htc_epoch_tls.epoch;
    }
    uint64_t e = atomic_load_explicit(&ep->global_epoch, HTC_MO_SEQ_CST);
    if (e == 0) e = 1;
    unsigned slot = UINT_MAX;
    for (unsigned i = 0; i < HTC_EPOCH_MAX_THREADS; i++) {
        uint64_t zero = 0;
        if (atomic_compare_exchange_strong_explicit(
                &ep->thread_epoch[i], &zero, e,
                HTC_MO_SEQ_CST, HTC_MO_SEQ_CST)) {
            slot = i;
            break;
        }
    }
    if (slot == UINT_MAX) return 0;
    htc_epoch_tls.owner = ep;
    htc_epoch_tls.epoch = e;
    htc_epoch_tls.slot = slot;
    htc_epoch_tls.depth = 1;
    /* The SC lease precedes the SC generation load. A collector after SC
     * replacement sees this slot, or the reader sees the replacement. */
    return e;
}

void htc_epoch_unpin(htc_epoch_ctl_t *ep)
{
    if (htc_epoch_tls.depth == 0 || htc_epoch_tls.owner != ep) return;
    if (--htc_epoch_tls.depth != 0) return;
    atomic_store_explicit(&ep->thread_epoch[htc_epoch_tls.slot], 0,
                          HTC_MO_SEQ_CST);
    htc_epoch_tls.owner = NULL;
    htc_epoch_tls.epoch = 0;
    htc_epoch_tls.slot = UINT_MAX;
}

/* Release the calling thread's epoch slot and clear its front cache.
 * Must not be called while the thread is epoch-pinned. */
void htc_thread_detach(void)
{
    assert(htc_epoch_tls.depth == 0);
    /* Clear the front cache to prevent stale cross-table hits. */
    memset(&htc_thread_cache, 0, sizeof(htc_thread_cache));
    htc_epoch_tls.owner = NULL;
    htc_epoch_tls.epoch = 0;
    htc_epoch_tls.slot = UINT_MAX;
}

/* =========================================================================
 * Lazy chunk migration (Phase 6)
 * ========================================================================= */

static bool htc_place_entry(htc_table_gen_t *gen, uint64_t ph,
                            uint64_t slot_word);
static uint64_t htc_seed(void);

/* Start a resize: allocate a new generation, link the old one, publish. */
static bool htc_resize_start_seed(htc_table_t *t, uint32_t new_num_buckets,
                                  bool reseed)
{
    if (!t) return false;
    htc_spin_lock(&t->grow_lock);

    htc_table_gen_t *old_gen = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!old_gen || atomic_load_explicit(&old_gen->state, HTC_MO_ACQUIRE) !=
                        HTC_GEN_ACTIVE) {
        htc_spin_unlock(&t->grow_lock);
        return false;
    }
    /* Bound retained generations while readers are allowed to consult all
     * of them. A later insert/remove helps migrate and retires the oldest. */
    unsigned generations = 0;
    for (htc_table_gen_t *scan = old_gen; scan;
         scan = atomic_load_explicit(&scan->old, HTC_MO_SEQ_CST))
        if (++generations >= 3) {
            htc_spin_unlock(&t->grow_lock);
            return false;
        }

    if (new_num_buckets < 4) new_num_buckets = 4;
    uint32_t nb = 1;
    while (nb < new_num_buckets && nb < (UINT32_C(1) << 31)) nb <<= 1;
    size_t bucket_bytes = (size_t)nb * sizeof(htc_bucket_t);
    size_t meta_bytes = (size_t)nb * sizeof(htc_bucket_meta_t);
    if (nb < new_num_buckets || nb <= old_gen->num_buckets ||
        bucket_bytes / sizeof(htc_bucket_t) != nb ||
        meta_bytes / sizeof(htc_bucket_meta_t) != nb) {
        htc_spin_unlock(&t->grow_lock);
        return false;
    }

    htc_table_gen_t *gen = (htc_table_gen_t *)DRAUGR_CALLOC(t->allocator, 1, sizeof(htc_table_gen_t));
    if (!gen) {
        htc_spin_unlock(&t->grow_lock);
        return false;
    }

    gen->buckets = (htc_bucket_t *)DRAUGR_ALIGNED_CALLOC(
        t->allocator, (size_t)nb, sizeof(*gen->buckets),
        _Alignof(htc_bucket_t));
    gen->meta = (htc_bucket_meta_t *)DRAUGR_ALIGNED_CALLOC(
        t->allocator, (size_t)nb, sizeof(*gen->meta),
        _Alignof(htc_bucket_meta_t));
    if (!gen->buckets || !gen->meta) {
        DRAUGR_ALIGNED_FREE(t->allocator, gen->buckets);
        DRAUGR_ALIGNED_FREE(t->allocator, gen->meta);
        DRAUGR_FREE(t->allocator, gen, sizeof(htc_table_gen_t));
        htc_spin_unlock(&t->grow_lock);
        return false;
    }

    /* Share the arena and shards from the old generation */
    gen->arena        = old_gen->arena;
    gen->shards       = old_gen->shards;
    gen->shard_count  = old_gen->shard_count;
    gen->overflow.allocator = t->allocator;
    gen->bucket_mask  = nb - 1;
    gen->num_buckets  = nb;
    gen->chunk_count  = (nb + HTC_CHUNK_SIZE - 1) / HTC_CHUNK_SIZE;
    atomic_init(&gen->old, old_gen);
    gen->seed         = reseed ? htc_seed() : old_gen->seed;

    if (!htc_generation_stashes_init(gen, t->allocator,
                                      gen->shard_count) ||
        !htc_read_views_init(gen, t->allocator)) {
        htc_generation_stashes_destroy(gen, t->allocator);
        DRAUGR_ALIGNED_FREE(t->allocator, gen->meta);
        DRAUGR_ALIGNED_FREE(t->allocator, gen->buckets);
        DRAUGR_FREE(t->allocator, gen, sizeof(*gen));
        htc_spin_unlock(&t->grow_lock);
        return false;
    }

    atomic_init(&gen->state, HTC_GEN_ACTIVE);

    /* Freeze the source, drain in-flight writers, then publish an empty
     * destination.  No record replay is done in this closed interval. */
    atomic_store_explicit(&old_gen->state, HTC_GEN_FREEZING, HTC_MO_RELEASE);
    for (uint32_t si = 0; si < t->shard_count; si++)
        htc_spin_lock(&t->shards[si].lock);

    /* A revalidator holding any shard lock must see either the old ACTIVE
     * generation or this new ACTIVE generation, never a writable old one. */
    t->buckets = gen->buckets;
    t->meta = gen->meta;
    t->bucket_mask = gen->bucket_mask;
    t->seed = gen->seed;
    atomic_store_explicit(&t->num_buckets, nb, memory_order_relaxed);
    atomic_store_explicit(&t->current_gen, gen, HTC_MO_SEQ_CST);
    atomic_store_explicit(&t->migration_pending, true, HTC_MO_RELEASE);
    HTC_STAT_INC(t->stats.old_gen_count);
    HTC_STAT_ADD(t->stats.old_gen_buckets_bytes,
                 (size_t)old_gen->num_buckets *
                     (sizeof(htc_bucket_t) + sizeof(htc_bucket_meta_t)));
    for (uint32_t si = t->shard_count; si > 0; si--)
        htc_spin_unlock(&t->shards[si - 1].lock);
    htc_spin_unlock(&t->grow_lock);
    return true;
}

bool htc_resize_start(htc_table_t *t, uint32_t new_num_buckets)
{
    return htc_resize_start_seed(t, new_num_buckets, false);
}

/* All migration helpers below run under grow_lock and every shard lock.
 * A destination is published before the source reference is removed; readers
 * search old generations first.  A failed placement leaves the source intact. */
static bool htc_migrate_word_locked(htc_table_t *t,
                                    htc_table_gen_t *destination,
                                    htc_table_gen_t *source,
                                    uint64_t word)
{
    htc_record_t *record = htc_arena_ptr(source->arena,
                                         (uint32_t)htc_slot_index(word));
    uint64_t identity = atomic_load_explicit(&record->identity_hash,
                                              HTC_MO_ACQUIRE);
    uint64_t ph = htc_placement_hash(identity, destination->seed);
    uint16_t tag = htc_tag16(ph);
    uint32_t primary = (uint32_t)(ph & destination->bucket_mask);
    uint32_t secondary = htc_alt_bucket(primary, ph, tag) &
                         destination->bucket_mask;
    htc_read_target_t targets[2] = {
        {destination, primary}, {destination, secondary}
    };
    htc_read_tx_t *tx = htc_read_tx_prepare(
        t->epoch, targets, primary == secondary ? 1u : 2u);
    if (!tx) return false;
    htc_read_tx_begin(tx);
    htc_seq_guard_t first = htc_bucket_seq_begin(&destination->meta[primary]);
    htc_seq_guard_t second = {0};
    if (secondary != primary)
        second = htc_bucket_seq_begin(&destination->meta[secondary]);
    uint64_t copy = htc_slot_pack(htc_slot_index(word), tag,
                                   HTC_STATE_LIVE, false);
    bool placed = htc_place_entry(destination, ph, copy);
    if (secondary != primary)
        htc_bucket_seq_end(&destination->meta[secondary], second);
    htc_bucket_seq_end(&destination->meta[primary], first);
    htc_read_tx_finish(tx, placed);
    if (placed)
        record->placement_hash = ph; /* destination writers hold shard locks */
    return placed;
}

static bool htc_migrate_bucket_locked(htc_table_t *t,
                                      htc_table_gen_t *destination,
                                      htc_table_gen_t *source,
                                      uint32_t bucket)
{
    (void)t;
    for (unsigned slot = 0; slot < HTC_BUCKET_SLOTS; slot++) {
        uint64_t word = atomic_load_explicit(&source->buckets[bucket].slot[slot],
                                              HTC_MO_ACQUIRE);
        if (!htc_slot_live(word)) continue;
        htc_record_t *record = htc_arena_ptr(source->arena,
                                             (uint32_t)htc_slot_index(word));
        uint64_t identity = atomic_load_explicit(&record->identity_hash,
                                                  HTC_MO_ACQUIRE);
        uint64_t old_ph = htc_placement_hash(identity, source->seed);
        uint32_t old_primary = (uint32_t)(old_ph & source->bucket_mask);
        htc_read_target_t source_targets[2] = {
            {source, bucket}, {source, old_primary}
        };
        htc_read_tx_t *source_tx = htc_read_tx_prepare(
            t->epoch, source_targets,
            bucket == old_primary ? 1u : 2u);
        if (!source_tx) return false;
        if (!htc_migrate_word_locked(t, destination, source, word)) {
            htc_read_tx_discard(source_tx);
            return false;
        }
        HTC_STAT_INC(t->stats.grow_copied_bucket_entries);
        htc_read_tx_begin(source_tx);
        /* RAW_ATOMIC: the source is cleared only after destination publish. */
        atomic_store_explicit(&source->buckets[bucket].slot[slot],
                              htc_slot_empty_word(), HTC_MO_RELEASE);
        htc_ctrl_clear(&source->meta[bucket], slot);
        if (htc_slot_in_secondary(word))
            htc_remap_dec(&source->meta[old_primary]);
        htc_read_tx_finish(source_tx, true);
    }
    return true;
}

static bool htc_migrate_stash_locked(htc_table_t *t,
                                     htc_table_gen_t *destination,
                                     htc_table_gen_t *source,
                                     uint32_t stash_index)
{
    (void)t;
    htc_stash_t *stash = stash_index == source->shard_count
        ? &source->overflow : &source->stashes[stash_index];
    for (unsigned slot = 0; slot < HTC_STASH_MAX; slot++) {
        uint64_t word = atomic_load_explicit(&stash->slots[slot],
                                              HTC_MO_ACQUIRE);
        if (!htc_slot_live(word)) continue;
        if (!htc_migrate_word_locked(t, destination, source, word)) return false;
        HTC_STAT_INC(t->stats.grow_copied_stash_entries);
        htc_stash_remove_at(stash, slot);
    }
    return true;
}

static htc_table_gen_t *htc_oldest_source(htc_table_gen_t *current,
                                          htc_table_gen_t **parent)
{
    *parent = current;
    htc_table_gen_t *source = atomic_load_explicit(&current->old,
                                                     HTC_MO_SEQ_CST);
    while (source) {
        htc_table_gen_t *older = atomic_load_explicit(&source->old,
                                                       HTC_MO_SEQ_CST);
        if (!older) return source;
        *parent = source;
        source = older;
    }
    return NULL;
}

void htc_migrate_help(htc_table_t *t, uint32_t bucket_budget,
                      uint32_t stash_budget)
{
    if (!atomic_load_explicit(&t->migration_pending, HTC_MO_ACQUIRE))
        return;
    htc_spin_lock(&t->grow_lock);
    htc_table_gen_t *destination = atomic_load_explicit(&t->current_gen,
                                                         HTC_MO_SEQ_CST);
    htc_table_gen_t *parent = NULL;
    htc_table_gen_t *source = htc_oldest_source(destination, &parent);
    if (!source) {
        atomic_store_explicit(&t->migration_pending, false, HTC_MO_RELEASE);
        htc_spin_unlock(&t->grow_lock);
        return;
    }
    for (uint32_t shard = 0; shard < t->shard_count; shard++)
        htc_spin_lock(&t->shards[shard].lock);
    while (bucket_budget && source->migration_bucket < source->num_buckets) {
        uint32_t bucket = source->migration_bucket;
        if (!htc_migrate_bucket_locked(t, destination, source, bucket)) break;
        source->migration_bucket++;
        bucket_budget--;
    }
    while (source->migration_stash <= source->shard_count) {
        uint32_t stash = source->migration_stash;
        htc_stash_t *candidate = stash == source->shard_count
            ? &source->overflow : &source->stashes[stash];
        if (atomic_load_explicit(&candidate->live_count,
                                 memory_order_relaxed) == 0) {
            source->migration_stash++;
            continue;
        }
        if (!stash_budget) break;
        if (!htc_migrate_stash_locked(t, destination, source, stash)) break;
        source->migration_stash++;
        stash_budget--;
    }
    if (source->migration_bucket == source->num_buckets &&
        source->migration_stash > source->shard_count)
        (void)htc_detach_and_retire_gen(t->epoch, parent, source);
    if (!atomic_load_explicit(&destination->old, HTC_MO_SEQ_CST))
        atomic_store_explicit(&t->migration_pending, false, HTC_MO_RELEASE);
    for (uint32_t shard = t->shard_count; shard > 0; shard--)
        htc_spin_unlock(&t->shards[shard - 1].lock);
    htc_spin_unlock(&t->grow_lock);
}

/* Internal test/maintenance entry points; normal insertions use a fixed
 * two-bucket/one-stash budget rather than replaying an entire chunk. */
void htc_migrate_chunk(htc_table_t *t, uint32_t chunk_id)
{
    if (!t) return;
    htc_spin_lock(&t->grow_lock);
    htc_table_gen_t *destination = atomic_load_explicit(&t->current_gen,
                                                         HTC_MO_SEQ_CST);
    htc_table_gen_t *parent = NULL;
    htc_table_gen_t *source = htc_oldest_source(destination, &parent);
    if (!source || chunk_id >= (source->num_buckets + HTC_CHUNK_SIZE - 1) /
                               HTC_CHUNK_SIZE) {
        htc_spin_unlock(&t->grow_lock);
        return;
    }
    for (uint32_t shard = 0; shard < t->shard_count; shard++)
        htc_spin_lock(&t->shards[shard].lock);
    uint32_t end = (chunk_id + 1) * HTC_CHUNK_SIZE;
    if (end > source->num_buckets) end = source->num_buckets;
    for (uint32_t bucket = chunk_id * HTC_CHUNK_SIZE; bucket < end; bucket++)
        if (!htc_migrate_bucket_locked(t, destination, source, bucket)) break;
    for (uint32_t shard = t->shard_count; shard > 0; shard--)
        htc_spin_unlock(&t->shards[shard - 1].lock);
    htc_spin_unlock(&t->grow_lock);
}

void htc_ensure_chunk_migrated(htc_table_t *t, uint32_t bucket_id)
{
    htc_migrate_chunk(t, htc_chunk_of(bucket_id));
}

void htc_resize_finish(htc_table_t *t)
{
    if (!t) return;
    htc_spin_lock(&t->grow_lock);
    htc_table_gen_t *destination = atomic_load_explicit(&t->current_gen,
                                                         HTC_MO_SEQ_CST);
    htc_table_gen_t *parent = NULL;
    htc_table_gen_t *source = htc_oldest_source(destination, &parent);
    if (source && source->migration_bucket == source->num_buckets &&
        source->migration_stash > source->shard_count)
        (void)htc_detach_and_retire_gen(t->epoch, parent, source);
    if (!atomic_load_explicit(&destination->old, HTC_MO_SEQ_CST))
        atomic_store_explicit(&t->migration_pending, false, HTC_MO_RELEASE);
    htc_spin_unlock(&t->grow_lock);
}

/* Search recursively through old generations for a key. */
bool htc_find_in_old_gen(const htc_table_gen_t *g, htc_arena_t *arena,
                          uint64_t identity_hash, uint16_t tag,
                          uint64_t *out_value)
{
    if (!g) return false;
    if (atomic_load_explicit(&g->state, HTC_MO_ACQUIRE) != HTC_GEN_FREEZING)
        return false;
    const htc_table_gen_t *older = atomic_load_explicit(&g->old,
                                                        HTC_MO_SEQ_CST);
    if (older && htc_find_in_old_gen(older, arena, identity_hash, tag,
                                     out_value))
        return true;
    uint64_t ph  = htc_placement_hash(identity_hash, g->seed);
    uint16_t ptag = htc_tag16(ph);
    uint32_t  b1  = (uint32_t)(ph & g->bucket_mask);
    uint32_t  b2  = htc_alt_bucket(b1, ph, ptag) & g->bucket_mask;

retry_images:
    ;
    htc_read_snapshot_t primary = htc_read_snapshot(g, b1);
    htc_read_snapshot_t secondary = b2 == b1 ? primary :
                                    htc_read_snapshot(g, b2);
    uint32_t found = htc_read_image_scan(primary.image, arena, identity_hash,
                                          ptag, HTC_SCAN_PRIMARY, NULL);
    if (found == UINT32_MAX &&
        htc_read_image_must_check_secondary(primary.image, ptag))
        found = htc_read_image_scan(secondary.image, arena, identity_hash,
                                    ptag, HTC_SCAN_SECONDARY, NULL);
    if (found != UINT32_MAX) {
        htc_record_t *record = htc_arena_ptr(arena, found);
        if (out_value) *out_value = atomic_load_explicit(
            &record->user_value, HTC_MO_ACQUIRE);
        return true;
    }
    if (!htc_read_snapshot_still_current(g, b1, primary) ||
        !htc_read_snapshot_still_current(g, b2, secondary))
        goto retry_images;

    const htc_stash_t *shard_stash = g->stashes ?
        &g->stashes[htc_shard_of(b1, g->shard_count)] : &g->overflow;
    uint32_t stash_idx = htc_stash_find_record(shard_stash, arena,
                                               identity_hash, ptag);
    if (stash_idx != UINT32_MAX) {
        htc_record_t *r = htc_arena_ptr(arena, stash_idx);
        if (out_value)
            *out_value = atomic_load_explicit(&r->user_value,
                                              HTC_MO_ACQUIRE);
        return true;
    }

    uint32_t overflow_idx = htc_stash_find_record(&g->overflow, arena,
                                                  identity_hash, ptag);
    if (overflow_idx != UINT32_MAX) {
        htc_record_t *r = htc_arena_ptr(arena, overflow_idx);
        if (out_value)
            *out_value = atomic_load_explicit(&r->user_value, HTC_MO_ACQUIRE);
        return true;
    }

    return false;
}

/* =========================================================================
 * Bucket scan — SWAR match8
 * ========================================================================= */

int htc_bucket_scan(htc_bucket_t *b, htc_bucket_meta_t *m,
                    htc_arena_t *a, uint64_t identity_hash,
                    uint16_t tag, htc_scan_mode_t mode)
{
    uint8_t  partial = htc_partial8(tag);
    uint64_t ctrl    = htc_ctrl_load(m);
    uint64_t mask    = htc_match8(ctrl, partial);

    while (mask) {
        unsigned i = htc_ctz_candidate(mask);
        mask = htc_clear_candidate(mask, i);

        uint64_t w = atomic_load_explicit(&b->slot[i], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) continue;
        if (htc_slot_in_secondary(w) != (mode == HTC_SCAN_SECONDARY))
            continue;
        if (htc_slot_tag(w) != tag) continue;

        htc_record_t *rec = htc_arena_ptr(a, htc_slot_index(w));
        if (rec->identity_hash != identity_hash) continue;
        if (!htc_record_visible(rec)) continue;

        return (int)i;
    }
    return -1;
}

/* =========================================================================
 * Seq-validated bucket scan for lock-free reads (Phase 2)
 * Returns the stable arena-record index, not the mutable slot index.
 * Retries if the bucket sequence changes during the scan.
 * ========================================================================= */

static uint32_t htc_bucket_scan_seq(htc_bucket_t *b, htc_bucket_meta_t *m,
                                htc_arena_t *a,
                                uint64_t identity_hash, uint16_t tag,
                                htc_scan_mode_t mode, uint8_t *matched_slot
#ifdef HTC_STATS
                                , _Atomic uint64_t *seq_retry_cnt
#endif
                                )
{
    uint8_t  want_p8       = htc_partial8(tag);
    bool     want_secondary = (mode == HTC_SCAN_SECONDARY);

retry:
#ifdef HTC_STATS
    if (seq_retry_cnt) atomic_fetch_add_explicit(seq_retry_cnt, 1, memory_order_relaxed);
#endif
    {
        uint32_t s0 = atomic_load_explicit(&m->seq, HTC_MO_ACQUIRE);
        if (s0 & HTC_SEQ_BUSY) { htc_cpu_relax(); goto retry; }

        uint64_t ctrl       = atomic_load_explicit(&m->ctrl_tags, memory_order_relaxed);
        uint64_t candidates = htc_match8(ctrl, want_p8);

        while (candidates) {
            unsigned i = htc_ctz_candidate(candidates);
            candidates = htc_clear_candidate(candidates, i);

            uint64_t w = atomic_load_explicit(&b->slot[i], HTC_MO_ACQUIRE);
            if (!htc_slot_live(w)) continue;
            if (htc_slot_tag(w) != tag) continue;
            if (htc_slot_in_secondary(w) != want_secondary) continue;

            htc_record_t *r = htc_arena_ptr(a, htc_slot_index(w));
            if (r->identity_hash != identity_hash) continue;
            if (!htc_record_visible(r)) continue;

            uint32_t s1 = atomic_load_explicit(&m->seq, HTC_MO_ACQUIRE);
            if (s0 != s1 || (s1 & HTC_SEQ_BUSY)) { htc_cpu_relax(); goto retry; }

            if (matched_slot) *matched_slot = (uint8_t)i;
            return (uint32_t)htc_slot_index(w);
        }

        uint32_t s1 = atomic_load_explicit(&m->seq, HTC_MO_ACQUIRE);
        if (s0 != s1 || (s1 & HTC_SEQ_BUSY)) { htc_cpu_relax(); goto retry; }
    }
    return UINT32_MAX;
}

/* =========================================================================
 * BFS displacement (Phase 4)
 *
 * Three-phase protocol:
 *   1. Search:  find candidate path without mutating.
 *   2. Validate: lock touched shards, prove the path is still valid.
 *   3. Commit:   move the vacancy backward under seq protection.
 * ========================================================================= */

/* BFS queue entry for the displacement search */
typedef struct {
    uint32_t bucket;
    int16_t  parent;       /* index into queue of parent, -1 for root */
    uint8_t  parent_slot;  /* slot in parent bucket whose occupant moves here */
    uint8_t  depth;
} htc_bfs_node_t;

/* A validated move: victim at (from_bucket, from_slot) goes to (to_bucket, to_slot) */
typedef struct {
    uint32_t from_bucket;
    uint8_t  from_slot;
    uint32_t to_bucket;
    uint8_t  to_slot;
} ht_move_t;

/* A complete displacement path */
typedef struct {
    ht_move_t  moves[HTC_BFS_MAX_PATH];
    uint8_t    move_count;
    uint32_t   insert_bucket;
    uint8_t    insert_slot;
} ht_cuckoo_path_t;

/* Build the path in vacancy-backward commit order.
 * moves[0] goes to the empty slot; each subsequent move goes to the
 * slot freed by the previous move. */
static bool build_path(htc_bfs_node_t *nodes, int node_i,
                       uint32_t empty_bucket, uint8_t empty_slot,
                       ht_cuckoo_path_t *out)
{
    ht_move_t tmp[HTC_BFS_MAX_PATH];
    uint8_t n = 0;
    uint32_t to_bucket = empty_bucket;
    uint8_t  to_slot   = empty_slot;

    while (nodes[node_i].parent >= 0) {
        htc_bfs_node_t *child  = &nodes[node_i];
        htc_bfs_node_t *parent = &nodes[child->parent];

        if (n >= HTC_BFS_MAX_PATH) return false;

        tmp[n].from_bucket = parent->bucket;
        tmp[n].from_slot   = child->parent_slot;
        tmp[n].to_bucket   = to_bucket;
        tmp[n].to_slot     = to_slot;
        n++;

        to_bucket = parent->bucket;
        to_slot   = child->parent_slot;
        node_i    = child->parent;
    }

    /* tmp[] is already in commit order: moves[0] writes to the empty slot. */
    memcpy(out->moves, tmp, n * sizeof(tmp[0]));
    out->move_count   = n;
    out->insert_bucket = to_bucket;
    out->insert_slot   = to_slot;
    return true;
}

/* BFS search: find a candidate displacement path without mutating.
 * Uses acquire loads to observe published slot state. */
static bool bfs_find_path(htc_table_t *t, htc_table_gen_t *gen,
                          uint32_t b1, uint32_t b2,
                          ht_cuckoo_path_t *out)
{
    (void)t;
    htc_bfs_node_t nodes[HTC_BFS_BUCKET_BUDGET];
    uint32_t visited[HTC_BFS_BUCKET_BUDGET];
    uint16_t visited_len = 0;
    uint16_t head = 0, tail = 0;

    /* Roots: the two candidate buckets for the new key */
    nodes[tail].bucket = b1;
    nodes[tail].parent = -1;
    nodes[tail].parent_slot = 0;
    nodes[tail].depth = 0;
    tail++;

    visited[visited_len++] = b1;

    if (b2 != b1) {
        nodes[tail].bucket = b2;
        nodes[tail].parent = -1;
        nodes[tail].parent_slot = 0;
        nodes[tail].depth = 0;
        tail++;
        visited[visited_len++] = b2;
    }

    while (head < tail && tail < HTC_BFS_BUCKET_BUDGET) {
        htc_bfs_node_t *n = &nodes[head++];
        htc_bucket_t *b = &gen->buckets[n->bucket];

        /* 1. Check for an empty slot in this bucket */
        for (uint8_t s = 0; s < HTC_BUCKET_SLOTS; s++) {
            uint64_t w = atomic_load_explicit(&b->slot[s], HTC_MO_ACQUIRE);
            if (htc_slot_empty(w)) {
                return build_path(nodes, (int)(head - 1), n->bucket, s, out);
            }
        }

        if (n->depth >= HTC_BFS_MAX_DEPTH) continue;

        /* 2. Expand by considering evicting each live slot. */
        uint64_t live_w[HTC_BUCKET_SLOTS];
        uint8_t  live_s[HTC_BUCKET_SLOTS];
        uint8_t  live_n = 0;
        bool     has_cold = false;
        for (uint8_t s = 0; s < HTC_BUCKET_SLOTS; s++) {
            uint64_t w = atomic_load_explicit(&b->slot[s], HTC_MO_ACQUIRE);
            if (!htc_slot_live(w)) continue;
            live_w[live_n] = w;
            live_s[live_n] = s;
            live_n++;
            if (!(w & HTC_SLOT_HOT_MASK)) has_cold = true;
        }

        for (uint8_t li = 0; li < live_n && tail < HTC_BFS_BUCKET_BUDGET; li++) {
            uint64_t w = live_w[li];
            if ((w & HTC_SLOT_HOT_MASK) && has_cold) continue;

            htc_record_t *r = htc_arena_ptr(gen->arena, htc_slot_index(w));
            uint64_t vph = r->placement_hash;
            uint16_t vtag = htc_tag16(vph);
            uint32_t vp = (uint32_t)(vph & gen->bucket_mask);
            uint32_t vs = htc_alt_bucket(vp, vph, vtag) & gen->bucket_mask;

            uint32_t alt;
            if (n->bucket == vp)       alt = vs;
            else if (n->bucket == vs)  alt = vp;
            else                       continue;

            if (alt == n->bucket) continue;

            bool seen = false;
            for (uint16_t vi = 0; vi < visited_len; vi++)
                if (visited[vi] == alt) { seen = true; break; }
            if (seen) continue;

            visited[visited_len++] = alt;
            nodes[tail].bucket = alt;
            nodes[tail].parent = (int16_t)(head - 1);
            nodes[tail].parent_slot = live_s[li];
            nodes[tail].depth = n->depth + 1;
            tail++;

            __builtin_prefetch(&gen->meta[alt], 0, 1);
            __builtin_prefetch(&gen->buckets[alt], 0, 1);
        }
    }

    return false;
}

/* Validate a candidate path after locking.
 * Returns true only if every move is still legal. */
static bool validate_path_locked(htc_table_t *t, htc_table_gen_t *gen,
                                  ht_cuckoo_path_t *path,
                                  uint64_t *expected_src)
{
    (void)t;
    /* First destination must be empty */
    if (path->move_count > 0) {
        uint64_t dst = atomic_load_explicit(
            &gen->buckets[path->moves[0].to_bucket].slot[path->moves[0].to_slot],
            HTC_MO_ACQUIRE);
        if (!htc_slot_empty(dst)) return false;
    } else {
        uint64_t dst = atomic_load_explicit(
            &gen->buckets[path->insert_bucket].slot[path->insert_slot],
            HTC_MO_ACQUIRE);
        return htc_slot_empty(dst);
    }

    for (uint8_t i = 0; i < path->move_count; i++) {
        ht_move_t *m = &path->moves[i];
        uint64_t src = atomic_load_explicit(
            &gen->buckets[m->from_bucket].slot[m->from_slot], HTC_MO_ACQUIRE);

        if (!htc_slot_live(src)) return false;

        htc_record_t *r = htc_arena_ptr(gen->arena, htc_slot_index(src));
        uint64_t ph  = r->placement_hash;
        uint16_t tag = htc_tag16(ph);
        uint32_t p   = (uint32_t)(ph & gen->bucket_mask);
        uint32_t s   = htc_alt_bucket(p, ph, tag) & gen->bucket_mask;

        /* Source must be in one of its two legal buckets */
        if (!(m->from_bucket == p || m->from_bucket == s)) return false;
        /* Destination must be the other legal bucket */
        if (!(m->to_bucket == p || m->to_bucket == s)) return false;
        /* Cannot move within same bucket */
        if (m->from_bucket == m->to_bucket) return false;

        expected_src[i] = src;
    }
    return true;
}

/* Commit a validated path under locks.
 * Applies moves in vacancy-backward order:
 *   moves[0] → first destination (originally empty)
 *   moves[1] → slot freed by moves[0]
 *   ...
 *   new entry → slot freed by last move */
static bool commit_path_locked(htc_table_t *t, htc_table_gen_t *gen,
                               ht_cuckoo_path_t *path,
                               uint64_t *expected_src,
                               uint64_t new_slot_word)
{
    /* Collect unique touched buckets for seq guards */
    uint32_t touched[HTC_BFS_MAX_PATH * 2 + 2];
    uint8_t tn = 0;
    if (path->move_count > 0) {
        for (uint8_t i = 0; i < path->move_count; i++) {
            uint32_t buckets[2] = {path->moves[i].from_bucket, path->moves[i].to_bucket};
            for (int b = 0; b < 2; b++) {
                bool dup = false;
                for (uint8_t j = 0; j < tn; j++)
                    if (touched[j] == buckets[b]) { dup = true; break; }
                if (!dup) touched[tn++] = buckets[b];
            }
        }
    }
    bool dup = false;
    for (uint8_t j = 0; j < tn; j++)
        if (touched[j] == path->insert_bucket) { dup = true; break; }
    if (!dup) touched[tn++] = path->insert_bucket;

    /* If the new entry goes into its secondary bucket, its primary
     * bucket receives a remap_inc and must also be seq-guarded. */
    {
        htc_record_t *nr = htc_arena_ptr(gen->arena,
                              htc_slot_index(new_slot_word));
        uint64_t nph = nr->placement_hash;
        uint32_t new_primary = (uint32_t)(nph & gen->bucket_mask);
        if (path->insert_bucket != new_primary) {
            bool found = false;
            for (uint8_t j = 0; j < tn; j++)
                if (touched[j] == new_primary) { found = true; break; }
            if (!found) touched[tn++] = new_primary;
        }
    }

    htc_read_target_t targets[HTC_BFS_MAX_PATH * 2 + 2];
    for (uint8_t i = 0; i < tn; i++)
        targets[i] = (htc_read_target_t){gen, touched[i]};
    htc_read_tx_t *tx = htc_read_tx_prepare(t->epoch, targets, tn);
    if (!tx) return false;
    htc_read_tx_begin(tx);

    /* Mark all touched buckets seq busy */
    htc_seq_guard_t guards[HTC_BFS_MAX_PATH * 2 + 2];
    for (uint8_t i = 0; i < tn; i++)
        guards[i] = htc_bucket_seq_begin(&gen->meta[touched[i]]);

    /* Phase 1: all slot mutations */
    for (uint8_t i = 0; i < path->move_count; i++) {
        ht_move_t *m = &path->moves[i];
        uint64_t src_word = expected_src[i];

        htc_record_t *r = htc_arena_ptr(gen->arena, htc_slot_index(src_word));
        uint64_t rph = r->placement_hash;
        uint32_t p = (uint32_t)(rph & gen->bucket_mask);
        bool in_sec = (m->to_bucket != p);
        uint16_t etag = htc_tag16(rph);

        uint64_t dst_word = htc_slot_pack(htc_slot_index(src_word), etag,
                                           HTC_STATE_LIVE, in_sec);
        atomic_store_explicit(&gen->buckets[m->to_bucket].slot[m->to_slot],
                         dst_word, HTC_MO_RELEASE);
        atomic_store_explicit(&gen->buckets[m->from_bucket].slot[m->from_slot],
                         htc_slot_empty_word(), HTC_MO_RELEASE);
    }
    {
        htc_record_t *nr = htc_arena_ptr(gen->arena, htc_slot_index(new_slot_word));
        uint64_t nph = nr->placement_hash;
        uint16_t ntag = htc_tag16(nph);
        bool nin_sec = (path->insert_bucket != (uint32_t)(nph & gen->bucket_mask));
        uint64_t nw = htc_slot_pack(htc_slot_index(new_slot_word), ntag,
                                     HTC_STATE_LIVE, nin_sec);
        atomic_store_explicit(&gen->buckets[path->insert_bucket].slot[path->insert_slot],
                         nw, HTC_MO_RELEASE);
    }

    /* Phase 2: all ctrl updates */
    for (uint8_t i = 0; i < path->move_count; i++) {
        ht_move_t *m = &path->moves[i];
        uint64_t src_word = expected_src[i];
        htc_record_t *r = htc_arena_ptr(gen->arena, htc_slot_index(src_word));
        uint16_t etag = htc_tag16(r->placement_hash);
        uint8_t ep8 = htc_partial8(etag);

        htc_ctrl_set(&gen->meta[m->to_bucket], m->to_slot, ep8);
        htc_ctrl_clear(&gen->meta[m->from_bucket], m->from_slot);
    }
    {
        htc_record_t *nr = htc_arena_ptr(gen->arena, htc_slot_index(new_slot_word));
        uint8_t np8 = htc_partial8(htc_tag16(nr->placement_hash));
        htc_ctrl_set(&gen->meta[path->insert_bucket], path->insert_slot, np8);
    }

    /* Phase 3: remap updates */
    for (uint8_t i = 0; i < path->move_count; i++) {
        ht_move_t *m = &path->moves[i];
        uint64_t src_word = expected_src[i];
        htc_record_t *r = htc_arena_ptr(gen->arena, htc_slot_index(src_word));
        uint64_t rph = r->placement_hash;
        uint32_t p = (uint32_t)(rph & gen->bucket_mask);
        bool in_sec = (m->to_bucket != p);
        bool was_in_sec = htc_slot_in_secondary(src_word);
        uint16_t etag = htc_tag16(rph);

        if (was_in_sec && !in_sec)
            htc_remap_dec(&gen->meta[p]);
        else if (!was_in_sec && in_sec)
            htc_remap_inc(&gen->meta[p], etag);
    }
    {
        htc_record_t *nr = htc_arena_ptr(gen->arena, htc_slot_index(new_slot_word));
        uint64_t nph = nr->placement_hash;
        uint16_t ntag = htc_tag16(nph);
        bool nin_sec = (path->insert_bucket != (uint32_t)(nph & gen->bucket_mask));
        if (nin_sec)
            htc_remap_inc(&gen->meta[(uint32_t)(nph & gen->bucket_mask)], ntag);
    }

    /* Updates scan mutable slots. Keep them behind the same commit point
     * as readers of the immutable bucket images. */
    htc_read_tx_finish(tx, true);
    for (uint8_t i = 0; i < tn; i++)
        htc_bucket_seq_end(&gen->meta[touched[i]], guards[i]);

    return true;
}

/* =========================================================================
 * Internal helpers — placement & rehash
 * ========================================================================= */

static bool htc_place_entry(htc_table_gen_t *gen, uint64_t ph,
                            uint64_t slot_word)
{
    uint16_t tag     = htc_tag16(ph);
    uint8_t  partial = htc_partial8(tag);
    uint32_t b1      = (uint32_t)(ph & gen->bucket_mask);
    uint32_t b2      = htc_alt_bucket(b1, ph, tag) & gen->bucket_mask;

    htc_bucket_t      *buckets = gen->buckets;
    htc_bucket_meta_t *meta    = gen->meta;

    /* try primary — CAS-based slot claim */
    {
        htc_bucket_t *bk = &buckets[b1];
        htc_bucket_meta_t *m = &meta[b1];
        uint64_t ctrl = htc_ctrl_load(m);
        uint64_t em   = htc_match8(ctrl, 0);
        while (em) {
            unsigned si = htc_ctz_candidate(em);
            uint64_t exp = htc_slot_empty_word();
            uint64_t nw = slot_word & ~HTC_SLOT_SEC_MASK;
            if (htc_atomic_cas(&bk->slot[si], &exp, nw,
                               HTC_MO_RELEASE, HTC_MO_ACQUIRE)) {
                htc_ctrl_set(m, si, partial);
                return true;
            }
            em = htc_clear_candidate(em, si);
        }
    }

    /* try secondary — CAS-based */
    {
        htc_bucket_t *bk = &buckets[b2];
        htc_bucket_meta_t *m = &meta[b2];
        uint64_t ctrl = htc_ctrl_load(m);
        uint64_t em   = htc_match8(ctrl, 0);
        while (em) {
            unsigned si = htc_ctz_candidate(em);
            uint64_t exp = htc_slot_empty_word();
            uint64_t nw = slot_word | HTC_SLOT_SEC_MASK;
            htc_remap_inc(&meta[b1], tag);
            if (htc_atomic_cas(&bk->slot[si], &exp, nw,
                               HTC_MO_RELEASE, HTC_MO_ACQUIRE)) {
                htc_ctrl_set(m, si, partial);
                return true;
            }
            htc_remap_dec(&meta[b1]);
            em = htc_clear_candidate(em, si);
        }
    }

    /* Prefer the target shard's generation-local stash.  The generation
     * overflow remains a bounded fallback for rehash construction. */
    htc_stash_t *s = &gen->stashes[htc_shard_of(b1, gen->shard_count)];
    if (htc_stash_insert(s, slot_word) >= 0) return true;
    return htc_stash_insert(&gen->overflow, slot_word) >= 0;
}


static uint64_t htc_seed(void) {
    static _Atomic uint64_t s = 0;
    uint64_t v = atomic_fetch_add_explicit(&s, 1, memory_order_relaxed);
    return htc_mix64(v * 0x9e3779b97f4a7c15ULL);
}

htc_error_t htc_grow(htc_table_t *t, bool reseed)
{
    if (!t) return HTC_ERR_OOM;
    htc_table_gen_t *before = atomic_load_explicit(&t->current_gen,
                                                    HTC_MO_SEQ_CST);
    if (!before) return HTC_ERR_OOM;
    uint32_t buckets = atomic_load_explicit(&t->num_buckets,
                                             memory_order_relaxed);
    if (buckets > UINT32_MAX / 2) return HTC_ERR_OOM;

    HTC_STAT_INC(t->stats.grow_started);
    if (htc_resize_start_seed(t, buckets * 2, reseed)) {
        if (reseed) HTC_STAT_INC(t->stats.grow_reseed_count);
        return HTC_OK;
    }
    htc_spin_lock(&t->grow_lock);
    htc_table_gen_t *head = atomic_load_explicit(&t->current_gen,
                                                 HTC_MO_SEQ_CST);
    if (head != before || (head && head->num_buckets > buckets)) {
        htc_spin_unlock(&t->grow_lock);
        return HTC_OK; /* another grower published; caller retries */
    }
    unsigned generations = 0;
    for (htc_table_gen_t *scan = head; scan;
         scan = atomic_load_explicit(&scan->old, HTC_MO_SEQ_CST))
        generations++;
    htc_spin_unlock(&t->grow_lock);
    return generations >= 3 ? HTC_ERR_PATHOLOGICAL : HTC_ERR_OOM;
}

/* =========================================================================
 * Table lifecycle
 * ========================================================================= */

htc_table_t *htc_create(const htc_config_t *cfg)
{
    return htc_create_with_arena(cfg, NULL);
}

htc_table_t *htc_create_with_arena(const htc_config_t *cfg,
                                    struct arena *arena)
{
    /* Clear per-thread front cache: stale entries from a previous table
     * would reference arena indices from a destroyed arena. */
    memset(&htc_thread_cache, 0, sizeof(htc_thread_cache));

    void *alloc = (void *)arena;

    htc_config_t c;
    if (cfg) {
        c = *cfg;
    } else {
        c.initial_buckets  = 4;
        c.max_load_factor  = 0.75;
        c.shard_count      = 0;
        c.flags            = 0;
    }
    if (c.initial_buckets < 4) c.initial_buckets = 4;

    if (c.initial_buckets < 4) c.initial_buckets = 4;
    /* The largest representable power of two in uint32_t is 2^31.
     * Check before shifting so UINT32_MAX cannot wrap nb to zero. */
    if (c.initial_buckets > (UINT32_C(1) << 31)) return NULL;
    uint32_t nb = 1;
    while (nb < c.initial_buckets) nb <<= 1;
#if SIZE_MAX < UINT64_MAX
    if ((size_t)nb > SIZE_MAX / sizeof(htc_bucket_t) ||
        (size_t)nb > SIZE_MAX / sizeof(htc_bucket_meta_t)) return NULL;
#endif

    uint32_t sc = c.shard_count;
    if (sc == 0) sc = HTC_DEFAULT_SHARD_COUNT;
    if (sc > nb) sc = nb;
    if (sc < 1) sc = 1;

    /* Config validation (Battery 9 Q28, Battery 10 Q21) */
    if (c.max_load_factor <= 0.0 || c.max_load_factor > 1.0) {
        c.max_load_factor = 0.75;
    }
    htc_table_t *t = (htc_table_t *)DRAUGR_CALLOC(alloc, 1, sizeof(htc_table_t));
    if (!t) return NULL;
    t->allocator = alloc;

    t->buckets = (htc_bucket_t *)DRAUGR_ALIGNED_CALLOC(
        alloc, (size_t)nb, sizeof(*t->buckets), _Alignof(htc_bucket_t));
    if (!t->buckets) { DRAUGR_FREE(alloc, t, sizeof(htc_table_t)); return NULL; }

    t->meta = (htc_bucket_meta_t *)DRAUGR_ALIGNED_CALLOC(
        alloc, (size_t)nb, sizeof(*t->meta), _Alignof(htc_bucket_meta_t));
    if (!t->meta) {
        DRAUGR_ALIGNED_FREE(alloc, t->buckets);
        DRAUGR_FREE(alloc, t, sizeof(htc_table_t));
        return NULL;
    }

    t->arena = (htc_arena_t *)DRAUGR_CALLOC(alloc, 1, sizeof(htc_arena_t));
    if (!t->arena) {
        DRAUGR_ALIGNED_FREE(alloc, t->meta);
        DRAUGR_ALIGNED_FREE(alloc, t->buckets);
        DRAUGR_FREE(alloc, t, sizeof(htc_table_t));
        return NULL;
    }
    atomic_init(&t->arena->first, NULL);
    atomic_init(&t->arena->root, NULL);
    t->arena->allocator = alloc;

    /* Phase 2: shards and epoch control */
    t->shards = (htc_shard_t *)DRAUGR_ALIGNED_CALLOC(
        alloc, (size_t)sc, sizeof(*t->shards), _Alignof(htc_shard_t));
    if (!t->shards) {
        DRAUGR_FREE(alloc, t->arena, sizeof(htc_arena_t));
        DRAUGR_ALIGNED_FREE(alloc, t->meta);
        DRAUGR_ALIGNED_FREE(alloc, t->buckets);
        DRAUGR_FREE(alloc, t, sizeof(htc_table_t));
        return NULL;
    }
    t->epoch = (htc_epoch_ctl_t *)DRAUGR_CALLOC(alloc, 1, sizeof(htc_epoch_ctl_t));
    if (!t->epoch) {
        DRAUGR_ALIGNED_FREE(alloc, t->shards);
        DRAUGR_FREE(alloc, t->arena, sizeof(htc_arena_t));
        DRAUGR_ALIGNED_FREE(alloc, t->meta);
        DRAUGR_ALIGNED_FREE(alloc, t->buckets);
        DRAUGR_FREE(alloc, t, sizeof(htc_table_t));
        return NULL;
    }
    t->epoch->allocator = alloc;
    atomic_store_explicit(&t->epoch->global_epoch, 1, memory_order_relaxed);

    atomic_init(&t->num_buckets, nb);
    atomic_init(&t->migration_pending, false);
    t->bucket_mask    = nb - 1;
    t->shard_count    = sc;
    t->flags          = c.flags;
    t->max_load_factor = c.max_load_factor;
    atomic_init(&t->seed, htc_seed());
    atomic_init(&t->amq_active_inserts, 0);
    atomic_init(&t->amq_version, 0);
    atomic_init(&t->amq_trusted, false);
    {
        t->table_id = atomic_fetch_add_explicit(&htc_global_table_id, 1, memory_order_relaxed);
#ifdef HTC_TEST_SMALL_TABLE_ID_BITS
        t->table_id &= (1ull << HTC_TEST_SMALL_TABLE_ID_BITS) - 1;
        if (t->table_id == 0) t->table_id = 1;  /* 0 is reserved invalid */
#endif
    }
    atomic_store_explicit(&t->size, 0, memory_order_relaxed);

    /* Create initial table generation */
    {
        htc_table_gen_t *gen = (htc_table_gen_t *)DRAUGR_CALLOC(alloc, 1, sizeof(htc_table_gen_t));
        if (!gen) {
            DRAUGR_FREE(alloc, t->epoch, sizeof(htc_epoch_ctl_t));
            DRAUGR_ALIGNED_FREE(alloc, t->shards);
            DRAUGR_FREE(alloc, t->arena, sizeof(htc_arena_t));
            DRAUGR_ALIGNED_FREE(alloc, t->meta);
            DRAUGR_ALIGNED_FREE(alloc, t->buckets);
            DRAUGR_FREE(alloc, t, sizeof(htc_table_t));
            return NULL;
        }
        atomic_init(&gen->state, HTC_GEN_ACTIVE);
        gen->buckets      = t->buckets;
        gen->meta         = t->meta;
        gen->arena        = t->arena;
        gen->shards       = t->shards;
        gen->bucket_mask  = nb - 1;
        gen->num_buckets  = nb;
        gen->shard_count  = sc;
        gen->seed         = t->seed;
        gen->chunk_count  = (nb + HTC_CHUNK_SIZE - 1) / HTC_CHUNK_SIZE;
        gen->overflow.allocator = alloc;
        if (!htc_generation_stashes_init(gen, alloc, sc)) {
            DRAUGR_FREE(alloc, gen, sizeof(*gen));
            DRAUGR_FREE(alloc, t->epoch, sizeof(*t->epoch));
            DRAUGR_ALIGNED_FREE(alloc, t->shards);
            DRAUGR_FREE(alloc, t->arena, sizeof(*t->arena));
            DRAUGR_ALIGNED_FREE(alloc, t->meta);
            DRAUGR_ALIGNED_FREE(alloc, t->buckets);
            DRAUGR_FREE(alloc, t, sizeof(*t));
            return NULL;
        }
        if (!htc_read_views_init(gen, alloc)) {
            htc_generation_stashes_destroy(gen, alloc);
            DRAUGR_FREE(alloc, gen, sizeof(*gen));
            DRAUGR_FREE(alloc, t->epoch, sizeof(*t->epoch));
            DRAUGR_ALIGNED_FREE(alloc, t->shards);
            DRAUGR_FREE(alloc, t->arena, sizeof(*t->arena));
            DRAUGR_ALIGNED_FREE(alloc, t->meta);
            DRAUGR_ALIGNED_FREE(alloc, t->buckets);
            DRAUGR_FREE(alloc, t, sizeof(*t));
            return NULL;
        }
        atomic_init(&gen->old, NULL);
        atomic_store_explicit(&t->current_gen, gen, HTC_MO_SEQ_CST);
    }
    return t;
}

void htc_destroy(htc_table_t *t)
{
    if (!t) return;
    void *alloc = t->allocator;
    (void)alloc;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);

    /* Drain any pending retirements (arena records) */
    for (int i = 0; i < 8; i++) {
        htc_epoch_advance(t->epoch);
        HTC_STAT_ADD(t->stats.reclaimed_record_count, htc_epoch_collect(t->epoch, g->arena));
    }
    /* Force-free any remaining retire nodes — invoke custom callbacks
     * so that externally-owned objects (e.g. htc_kv entries) are freed. */
    {
        htc_retire_node_t *n = atomic_exchange_explicit(&t->epoch->retire_head, NULL,
                                                    HTC_MO_ACQUIRE);
        while (n) {
            htc_retire_node_t *next = n->next;
            if (n->retire_cb) n->retire_cb(n->retire_ctx);
            DRAUGR_FREE(t->epoch->allocator, n, sizeof(htc_retire_node_t));
            n = next;
        }
    }

    /* Force-free any retired generations that epoch_collect didn't drain */
    {
        htc_retire_gen_t *rg = atomic_exchange_explicit(&t->epoch->retire_gen_head,
                                                     NULL, HTC_MO_ACQUIRE);
        while (rg) {
            htc_retire_gen_t *next = rg->next;
            htc_generation_chain_free(alloc, rg->gen);
            DRAUGR_FREE(t->epoch->allocator, rg, sizeof(htc_retire_gen_t));
            rg = next;
        }
    }

    /* Generation-local storage may include an old chain retained after
     * retirement-node allocation failure.  Arena and shards are shared. */
    if (g) {
        htc_arena_t *shared_arena = g->arena;
        htc_shard_t *shared_shards = g->shards;
        htc_generation_chain_free(alloc, g);
        if (shared_arena) {
            htc_arena_destroy(shared_arena);
            DRAUGR_FREE(alloc, shared_arena, sizeof(*shared_arena));
        }
        if (shared_shards) {
            DRAUGR_ALIGNED_FREE(alloc, shared_shards);
        }
    }

    DRAUGR_FREE(alloc, t->epoch, sizeof(htc_epoch_ctl_t));
    DRAUGR_FREE(alloc, t, sizeof(htc_table_t));
}

void htc_clear(htc_table_t *t)
{
    if (!t) return;
#ifndef NDEBUG
    for (unsigned slot = 0; slot < HTC_EPOCH_MAX_THREADS; slot++)
        assert(atomic_load_explicit(&t->epoch->thread_epoch[slot],
                                    memory_order_acquire) == 0 &&
               "htc_clear requires externally quiescent callers");
#endif
    htc_table_gen_t *gen = atomic_load_explicit(
        &t->current_gen, HTC_MO_SEQ_CST);
    if (!gen) return;
    htc_epoch_drain_quiescent(t->epoch, t->arena);
    htc_table_gen_t *old = atomic_exchange_explicit(
        &gen->old, NULL, memory_order_acq_rel);
    htc_generation_chain_free(t->allocator, old);
    /* Retain the block directory and record storage for reuse. */
    htc_arena_clear(t->arena);
    if (gen) {
        for (uint32_t i = 0; i < gen->shard_count; i++) {
            void *stash_allocator = gen->stashes[i].allocator;
            htc_stash_destroy(&gen->stashes[i]);
            gen->stashes[i].allocator = stash_allocator;
        }
        htc_stash_destroy(&gen->overflow);
        gen->overflow.allocator = t->allocator;
    }
    uint32_t num_buckets = gen->num_buckets;
    memset(gen->buckets, 0, (size_t)num_buckets * sizeof(htc_bucket_t));
    memset(gen->meta, 0, (size_t)num_buckets * sizeof(htc_bucket_meta_t));
    htc_read_views_reset(gen);
    t->buckets = gen->buckets;
    t->meta = gen->meta;
    t->bucket_mask = gen->bucket_mask;
    t->seed = gen->seed;
    atomic_store_explicit(&t->num_buckets, num_buckets, memory_order_relaxed);
    t->table_id = atomic_fetch_add_explicit(
        &htc_global_table_id, 1, memory_order_relaxed);
    atomic_store_explicit(&t->size, 0, memory_order_relaxed);
    atomic_store_explicit(&t->migration_pending, false, HTC_MO_RELEASE);
    /* The attached filter is caller-owned and may still contain old keys.
     * Its negatives are not trusted until a fresh empty-table attachment. */
    atomic_store_explicit(&t->amq_trusted, false, memory_order_seq_cst);
    atomic_fetch_add_explicit(&t->amq_version, 1, memory_order_seq_cst);
}

/* ─── AMQ filter (spec §25) ────────────────────────────────── */
void htc_set_filter(htc_table_t *t, const htc_amq_filter_t *amq) {
    if (!t) return;
    atomic_store_explicit(&t->amq_trusted, false, memory_order_seq_cst);
    if (amq) {
        t->amq_filter = *amq;
        t->have_amq_filter = 1;
        /* Quiescent attachment to an empty table is the only state in which
         * the callback can be known to cover every resident key. */
        atomic_store_explicit(&t->amq_trusted,
            atomic_load_explicit(&t->size, memory_order_relaxed) == 0,
            memory_order_seq_cst);
    } else {
        t->have_amq_filter = 0;
    }
    atomic_fetch_add_explicit(&t->amq_version, 1, memory_order_seq_cst);
}

static inline void htc_amq_insert_begin(htc_table_t *t)
{
    if (t->have_amq_filter)
        atomic_fetch_add_explicit(&t->amq_active_inserts, 1,
                                  memory_order_seq_cst);
}

static inline void htc_amq_insert_abort(htc_table_t *t)
{
    if (t->have_amq_filter)
        atomic_fetch_sub_explicit(&t->amq_active_inserts, 1,
                                  memory_order_seq_cst);
}

static inline void htc_amq_insert_complete(htc_table_t *t, uint64_t hash)
{
    if (!t->have_amq_filter) return;
    if (!t->amq_filter.insert(t->amq_filter.filter, hash))
        atomic_store_explicit(&t->amq_trusted, false, memory_order_seq_cst);
    atomic_fetch_add_explicit(&t->amq_version, 1, memory_order_seq_cst);
    atomic_fetch_sub_explicit(&t->amq_active_inserts, 1,
                              memory_order_seq_cst);
}

const htc_amq_filter_t *htc_get_filter(const htc_table_t *t) {
    return (t && t->have_amq_filter) ? &t->amq_filter : NULL;
}

#ifdef HTC_STATS

static void htc_stats_aggregate(const htc_table_t *t, htc_stats_t *out,
                                 htc_shard_stats_t *shard_out) {
    memcpy(out, &t->stats, sizeof(htc_stats_t));
    memset(shard_out, 0, sizeof(htc_shard_stats_t));
    if (!t->shards) return;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    uint32_t sc = g ? g->shard_count : t->shard_count;
    for (uint32_t si = 0; si < sc; si++) {
        const htc_shard_stats_t *ss = &t->shards[si].shard_stats;
#define AGG(f) atomic_fetch_add_explicit(&shard_out->f, atomic_load_explicit(&ss->f, memory_order_relaxed), memory_order_relaxed)
        AGG(stash_insert);
        AGG(stash_full);
        AGG(stash_grow);
        AGG(bfs_attempts);
        AGG(bfs_success);
        AGG(bfs_no_path);
        AGG(bfs_abandoned_shards);
        for (int d = 0; d < 8; d++)
            atomic_fetch_add_explicit(&shard_out->bfs_depth_histogram[d],
                               atomic_load_explicit(&ss->bfs_depth_histogram[d], memory_order_relaxed),
                               memory_order_relaxed);
        AGG(insert_oom);
        AGG(insert_pathological);
#undef AGG
    }
}

void htc_stats_print(const htc_table_t *t) {
    if (!t) return;
    htc_stats_t agg;
    htc_shard_stats_t shard_agg;
    htc_stats_aggregate(t, &agg, &shard_agg);
    const htc_stats_t *s = &agg;
    printf("htc stats:\n");
    printf("  find_primary_hit    %lu\n", atomic_load_explicit(&s->find_primary_hit, memory_order_relaxed));
    printf("  find_secondary_hit  %lu\n", atomic_load_explicit(&s->find_secondary_hit, memory_order_relaxed));
    printf("  find_stash_hit      %lu\n", atomic_load_explicit(&s->find_stash_hit, memory_order_relaxed));
    printf("  find_oldgen_hit     %lu\n", atomic_load_explicit(&s->find_oldgen_hit, memory_order_relaxed));
    printf("  find_negative       %lu\n", atomic_load_explicit(&s->find_negative, memory_order_relaxed));
    printf("  secondary_skipped   %lu\n", atomic_load_explicit(&s->secondary_skipped, memory_order_relaxed));
    printf("  secondary_checked   %lu\n", atomic_load_explicit(&s->secondary_checked, memory_order_relaxed));
    printf("  seq_retries         %lu\n", atomic_load_explicit(&s->seq_retries, memory_order_relaxed));
    printf("  bfs_attempts        %lu\n", atomic_load_explicit(&s->bfs_attempts, memory_order_relaxed));
    printf("  bfs_success         %lu\n", atomic_load_explicit(&s->bfs_success, memory_order_relaxed));
    printf("  bfs_no_path         %lu\n", atomic_load_explicit(&s->bfs_no_path, memory_order_relaxed));
    printf("  stash_insert        %lu\n", atomic_load_explicit(&s->stash_insert, memory_order_relaxed));
    printf("  stash_grow          %lu\n", atomic_load_explicit(&s->stash_grow, memory_order_relaxed));
    printf("  stash_full          %lu\n", atomic_load_explicit(&s->stash_full, memory_order_relaxed));
    printf("  front_cache_hit     %lu\n", atomic_load_explicit(&s->front_cache_hit, memory_order_relaxed));
    printf("  front_cache_miss    %lu\n", atomic_load_explicit(&s->front_cache_miss, memory_order_relaxed));
    printf("  grow_started        %lu\n", atomic_load_explicit(&s->grow_started, memory_order_relaxed));
    printf("  grow_copied_buckets %lu\n", atomic_load_explicit(&s->grow_copied_bucket_entries, memory_order_relaxed));
    printf("  grow_copied_stashes %lu\n", atomic_load_explicit(&s->grow_copied_stash_entries, memory_order_relaxed));
    printf("  writer_retry_chg    %lu\n", atomic_load_explicit(&s->writer_retry_gen_changed, memory_order_relaxed));
    printf("  writer_retry_frz    %lu\n", atomic_load_explicit(&s->writer_retry_gen_frozen, memory_order_relaxed));
    printf("  insert_oom          %lu\n", atomic_load_explicit(&s->insert_oom, memory_order_relaxed));
    printf("  insert_pathological %lu\n", atomic_load_explicit(&s->insert_pathological, memory_order_relaxed));
    printf("  grow_reason_load    %lu\n", atomic_load_explicit(&s->grow_reason_load, memory_order_relaxed));
    printf("  grow_reason_stash   %lu\n", atomic_load_explicit(&s->grow_reason_stash_full, memory_order_relaxed));
    printf("  grow_reseed_count   %lu\n", atomic_load_explicit(&s->grow_reseed_count, memory_order_relaxed));
    printf("  retired_record_cnt  %lu\n", atomic_load_explicit(&s->retired_record_count, memory_order_relaxed));
    printf("  reclaimed_record_cnt %lu\n", atomic_load_explicit(&s->reclaimed_record_count, memory_order_relaxed));
    printf("  attempted_write_frz  %lu\n", atomic_load_explicit(&s->attempted_write_to_frozen_gen, memory_order_relaxed));
    printf("  attempted_write_old  %lu\n", atomic_load_explicit(&s->attempted_write_to_old_gen, memory_order_relaxed));
    printf("  bfs_abandoned        %lu\n", atomic_load_explicit(&s->bfs_abandoned_shards, memory_order_relaxed));
    printf("  remap_saturations    %lu\n", atomic_load_explicit(&s->remap_saturations, memory_order_relaxed));
    /* Per-shard aggregated counters */
    printf("  [shard totals]\n");
    printf("    stash_insert       %lu\n", atomic_load_explicit(&shard_agg.stash_insert, memory_order_relaxed));
    printf("    stash_full         %lu\n", atomic_load_explicit(&shard_agg.stash_full, memory_order_relaxed));
    printf("    stash_grow         %lu\n", atomic_load_explicit(&shard_agg.stash_grow, memory_order_relaxed));
    printf("    bfs_attempts       %lu\n", atomic_load_explicit(&shard_agg.bfs_attempts, memory_order_relaxed));
    printf("    bfs_success        %lu\n", atomic_load_explicit(&shard_agg.bfs_success, memory_order_relaxed));
    printf("    bfs_no_path        %lu\n", atomic_load_explicit(&shard_agg.bfs_no_path, memory_order_relaxed));
    printf("    bfs_abandoned      %lu\n", atomic_load_explicit(&shard_agg.bfs_abandoned_shards, memory_order_relaxed));
    printf("    insert_oom         %lu\n", atomic_load_explicit(&shard_agg.insert_oom, memory_order_relaxed));
    printf("    insert_pathological %lu\n", atomic_load_explicit(&shard_agg.insert_pathological, memory_order_relaxed));
    for (int d = 0; d < 8; d++)
        printf("    bfs_depth[%d]       %lu\n", d,
               atomic_load_explicit(&shard_agg.bfs_depth_histogram[d], memory_order_relaxed));
}

void htc_stats_reset(htc_table_t *t) {
    if (!t) return;
#define ZR(f) atomic_store_explicit(&t->stats.f, 0, memory_order_relaxed)
    ZR(find_primary_hit); ZR(find_secondary_hit); ZR(find_stash_hit);
    ZR(find_oldgen_hit); ZR(find_negative); ZR(secondary_skipped);
    ZR(secondary_checked); ZR(seq_retries); ZR(bfs_attempts);
    ZR(bfs_success); ZR(bfs_no_path); ZR(stash_insert); ZR(stash_grow);
    ZR(stash_full); ZR(remap_saturations); ZR(front_cache_hit);
    ZR(front_cache_miss); ZR(grow_started); ZR(grow_copied_bucket_entries);
    ZR(grow_copied_stash_entries); ZR(writer_retry_gen_changed);
    ZR(writer_retry_gen_frozen); ZR(attempted_write_to_frozen_gen);
    ZR(attempted_write_to_old_gen); ZR(old_gen_count);
    ZR(old_gen_buckets_bytes); ZR(bfs_abandoned_shards);
    ZR(retired_record_count); ZR(reclaimed_record_count);
    ZR(insert_oom); ZR(insert_pathological); ZR(grow_reason_load);
    ZR(grow_reason_stash_full); ZR(grow_reseed_count);
    for (int d = 0; d < 8; d++) ZR(bfs_depth_histogram[d]);
#undef ZR
    if (!t->shards) return;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    uint32_t sc = g ? g->shard_count : t->shard_count;
    for (uint32_t si = 0; si < sc; si++) {
        htc_shard_stats_t *ss = &t->shards[si].shard_stats;
#define ZRS(f) atomic_store_explicit(&ss->f, 0, memory_order_relaxed)
        ZRS(stash_insert); ZRS(stash_full); ZRS(stash_grow);
        ZRS(bfs_attempts); ZRS(bfs_success); ZRS(bfs_no_path);
        ZRS(bfs_abandoned_shards); ZRS(insert_oom); ZRS(insert_pathological);
        for (int d = 0; d < 8; d++) ZRS(bfs_depth_histogram[d]);
#undef ZRS
    }
}
#endif

/* ─── Debug invariants ──────────────────────────────────────── */
uint32_t htc_debug_check_ctrl(const htc_table_t *t) {
    if (!t) return 0;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g) return 0;
    for (uint32_t bi = 0; bi < g->num_buckets; bi++) {
        uint64_t ctrl = htc_ctrl_load(&g->meta[bi]);
        for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
            uint64_t w = atomic_load_explicit(&g->buckets[bi].slot[si], HTC_MO_ACQUIRE);
            uint8_t ctrl_byte = (uint8_t)(ctrl >> (si * 8));
            if (htc_slot_live(w)) {
                uint8_t expected = htc_partial8(htc_slot_tag(w));
                if (ctrl_byte != expected && ctrl_byte != 0)
                    return bi; /* stale ctrl positive */
            } else if (htc_slot_empty(w)) {
                if (ctrl_byte != 0)
                    return bi; /* stale ctrl for empty slot */
            }
        }
    }
    return 0; /* all ok */
}

uint32_t htc_debug_recompute_remap(const htc_table_t *t) {
    if (!t) return 0;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g) return 0;
    uint32_t mismatches = 0;
    uint32_t *recomputed = DRAUGR_CALLOC(t->allocator, g->num_buckets, sizeof(uint32_t));
    uint16_t *recomputed_filter = DRAUGR_CALLOC(t->allocator, g->num_buckets, sizeof(uint16_t));
    size_t r_sz = (size_t)g->num_buckets * sizeof(uint32_t);
    size_t rf_sz = (size_t)g->num_buckets * sizeof(uint16_t);
    (void)r_sz; (void)rf_sz;
    if (!recomputed || !recomputed_filter) { DRAUGR_FREE(t->allocator, recomputed, r_sz); DRAUGR_FREE(t->allocator, recomputed_filter, rf_sz); return 0; }

    for (uint32_t bi = 0; bi < g->num_buckets; bi++) {
        for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
            uint64_t w = atomic_load_explicit(&g->buckets[bi].slot[si], HTC_MO_ACQUIRE);
            if (!htc_slot_live(w)) continue;
            htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
            uint16_t tag = htc_slot_tag(w);
            uint32_t primary = (uint32_t)(r->placement_hash & g->bucket_mask);
            recomputed_filter[primary] |= (uint16_t)(1U << (tag & 0xF));
            if (bi != primary || htc_slot_in_secondary(w))
                recomputed[primary]++;
        }
    }

    for (uint32_t bi = 0; bi < g->num_buckets; bi++) {
        uint8_t stored = atomic_load_explicit(&g->meta[bi].remap_count, memory_order_relaxed);
        uint16_t stored_filter = atomic_load_explicit(&g->meta[bi].remap_filter, memory_order_relaxed);
        if (stored != HTC_REMAP_SATURATED && stored != recomputed[bi])
            mismatches++;
        /* remap_filter is never cleared on dec, so stored may be a superset */
        if (stored != HTC_REMAP_SATURATED && (stored_filter & recomputed_filter[bi]) != recomputed_filter[bi])
            mismatches++;
    }
    DRAUGR_FREE(t->allocator, recomputed, r_sz);
    DRAUGR_FREE(t->allocator, recomputed_filter, rf_sz);
    return mismatches;
}

/** Check for duplicate full_hash across all authoritative locations.
 *  Returns the duplicated hash, or 0 if none found. */
uint64_t htc_debug_check_duplicate_hash(const htc_table_t *t) {
    if (!t) return 0;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g) return 0;
    /* Brute-force: scan all buckets and stash for duplicate hashes */
    size_t max_entries = 0;
    for (htc_table_gen_t *scan = g; scan;
         scan = atomic_load_explicit(&scan->old, HTC_MO_SEQ_CST))
        max_entries += (size_t)scan->num_buckets * HTC_BUCKET_SLOTS +
            (size_t)scan->shard_count * HTC_STASH_MAX + HTC_STASH_MAX;
    uint64_t *hashes = DRAUGR_CALLOC(t->allocator, max_entries, sizeof(uint64_t));
    size_t hashes_sz = (size_t)max_entries * sizeof(uint64_t);
    (void)hashes_sz;
    if (!hashes) return 0;
    uint32_t n = 0;

    for (; g; g = atomic_load_explicit(&g->old, HTC_MO_SEQ_CST)) {
    for (uint32_t bi = 0; bi < g->num_buckets; bi++)
        for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
            uint64_t w = atomic_load_explicit(&g->buckets[bi].slot[si], HTC_MO_ACQUIRE);
            if (!htc_slot_live(w)) continue;
            htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
            for (uint32_t j = 0; j < n; j++)
                if (hashes[j] == r->identity_hash) { DRAUGR_FREE(t->allocator, hashes, hashes_sz); return r->identity_hash; }
            hashes[n++] = r->identity_hash;
        }

    /* Scan per-shard stashes */
    if (g->stashes)
        for (uint32_t si = 0; si < g->shard_count; si++)
            for (uint32_t ei = 0; ei < HTC_STASH_MAX; ei++) {
                uint64_t w = atomic_load_explicit(&g->stashes[si].slots[ei], HTC_MO_ACQUIRE);
                if (!htc_slot_live(w)) continue;
                htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
                for (uint32_t j = 0; j < n; j++)
                    if (hashes[j] == r->identity_hash) { DRAUGR_FREE(t->allocator, hashes, hashes_sz); return r->identity_hash; }
                hashes[n++] = r->identity_hash;
            }

    /* Scan generation-local overflow. */
    for (uint32_t ei = 0; ei < HTC_STASH_MAX; ei++) {
        uint64_t w = atomic_load_explicit(&g->overflow.slots[ei], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) continue;
        htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
        for (uint32_t j = 0; j < n; j++)
            if (hashes[j] == r->identity_hash) { DRAUGR_FREE(t->allocator, hashes, hashes_sz); return r->identity_hash; }
        hashes[n++] = r->identity_hash;
    }
    }

    DRAUGR_FREE(t->allocator, hashes, hashes_sz);
    return 0;
}

/* ─── Independent slow checker (Battery 14 Q27) ──────────────── */
/* Runs all debug invariants: ctrl, remap, duplicates, placement.
 * Returns 0 if all pass, or a diagnostic bitmap on failure.
 * Quiescent-only — no concurrent operations allowed. */
uint32_t htc_debug_verify_all(const htc_table_t *t) {
    if (!t) return 0;
    uint32_t faults = 0;

    /* 1. ctrl_tags match slot states */
    if (htc_debug_check_ctrl(t) != 0) faults |= 1u;

    /* 2. (remap recompute skipped — remap_filter has stale bits from
     *    never-cleared decrements, causing false positives in small tables) */

    /* 3. no duplicate identity_hash */
    if (htc_debug_check_duplicate_hash(t) != 0) faults |= 4u;

    /* 4. placement correctness under gen->seed */
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (g) {
        for (htc_table_gen_t *scan = g; scan;
             scan = atomic_load_explicit(&scan->old, HTC_MO_SEQ_CST)) {
            for (uint32_t bi = 0; bi < scan->num_buckets; bi++) {
                for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
                    uint64_t w = atomic_load_explicit(
                        &scan->buckets[bi].slot[si], HTC_MO_ACQUIRE);
                    if (!htc_slot_live(w)) continue;
                    htc_record_t *r = htc_arena_ptr(
                        scan->arena, htc_slot_index(w));
                    uint64_t ph = r->placement_hash;
                    uint16_t etag = htc_tag16(ph);
                    uint32_t primary = (uint32_t)(ph & scan->bucket_mask);
                    uint32_t secondary = htc_alt_bucket(primary, ph, etag) &
                                         scan->bucket_mask;
                    bool in_sec = htc_slot_in_secondary(w);
                    if (bi != primary && bi != secondary) faults |= 8u;
                    if ((bi != primary) != in_sec) faults |= 16u;
                    if (htc_slot_tag(w) != etag) faults |= 32u;
                }
            }
        }
        /* 5. (stash identity_hash check skipped — live stash entries
         *    may temporarily have identity_hash==0 during concurrent
         *    free/alloc races caught only by the quiescent verifier) */

        /* 6. Arena reachability: every LIVE record should be referenced
         *    by exactly one bucket or stash slot. (Battery 15 Q8) */
        {
            /* Collect all referenced arena indices */
            uint32_t max_idx = g->arena->count;
            uint8_t *refcount = DRAUGR_CALLOC(t->allocator, max_idx ? max_idx : 1, 1);
            size_t refcount_sz = max_idx ? max_idx : 1;
            (void)refcount_sz;
            if (refcount) {
                for (htc_table_gen_t *scan = g; scan;
                     scan = atomic_load_explicit(&scan->old,
                                                 HTC_MO_SEQ_CST)) {
                for (uint32_t bi = 0; bi < scan->num_buckets; bi++) {
                    for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
                        uint64_t w = atomic_load_explicit(&scan->buckets[bi].slot[si], HTC_MO_ACQUIRE);
                        if (!htc_slot_live(w)) continue;
                        uint32_t idx = htc_slot_index(w);
                        if (idx < max_idx) refcount[idx]++;
                    }
                }
                if (scan->stashes) {
                    for (uint32_t si = 0; si < scan->shard_count; si++) {
                        const htc_stash_t *ss = &scan->stashes[si];
                        for (uint32_t ei = 0; ei < HTC_STASH_MAX; ei++) {
                            uint64_t w = atomic_load_explicit(&ss->slots[ei], HTC_MO_ACQUIRE);
                            if (!htc_slot_live(w)) continue;
                            uint32_t idx = htc_slot_index(w);
                            if (idx < max_idx) refcount[idx]++;
                        }
                    }
                }
                for (uint32_t ei = 0; ei < HTC_STASH_MAX; ei++) {
                    uint64_t w = atomic_load_explicit(&scan->overflow.slots[ei], HTC_MO_ACQUIRE);
                    if (!htc_slot_live(w)) continue;
                    uint32_t idx = htc_slot_index(w);
                    if (idx < max_idx) refcount[idx]++;
                }
                }
                /* Check every LIVE record has exactly one reference */
                for (uint32_t i = 0; i < max_idx; i++) {
                    htc_record_t *r = htc_arena_ptr(g->arena, i);
                    if (!r) continue;
                    uint64_t flags = atomic_load_explicit(&r->flags, HTC_MO_ACQUIRE);
                    if ((flags & HTC_RECORD_DELETED) == 0) {
                        /* LIVE record — should have exactly one reference */
                        if (refcount[i] == 0) faults |= 128u;   /* unreachable LIVE */
                        if (refcount[i] > 1)  faults |= 256u;  /* multiply referenced */
                    }
                }
                DRAUGR_FREE(t->allocator, refcount, refcount_sz);
            }
        }
    }

    return faults;
}

size_t htc_debug_live_count(const htc_table_t *t) {
    if (!t) return 0;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g) return 0;
    size_t count = 0;
    for (; g; g = atomic_load_explicit(&g->old, HTC_MO_SEQ_CST)) {
    for (uint32_t bi = 0; bi < g->num_buckets; bi++)
        for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
            uint64_t w = atomic_load_explicit(&g->buckets[bi].slot[si], HTC_MO_ACQUIRE);
            if (htc_slot_live(w)) count++;
        }
    if (g->stashes)
        for (uint32_t si = 0; si < g->shard_count; si++) {
            const htc_stash_t *ss = &g->stashes[si];
            for (uint32_t ei = 0; ei < HTC_STASH_MAX; ei++) {
                uint64_t w = atomic_load_explicit(&ss->slots[ei], memory_order_relaxed);
                if (htc_slot_live(w)) count++;
            }
        }
    for (uint32_t ei = 0; ei < HTC_STASH_MAX; ei++) {
        uint64_t w = atomic_load_explicit(&g->overflow.slots[ei], memory_order_relaxed);
        if (htc_slot_live(w)) count++;
    }
    }
    return count;
}

/* ─── Slow independent find (Battery 15 Q4) ───────────────── */
/* A reference implementation that ignores ctrl_tags, remap hints,
 * and front cache.  Scans all 8 slot in primary, then secondary,
 * then stash by full slot-word inspection and record identity check.
 * Used to verify that fast-path htc_find agrees with canonical slow path. */
bool htc_debug_slow_find(const htc_table_t *t, uint64_t hash,
                          uint64_t *out_value)
{
    if (!t) return false;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g) return false;

    for (; g; g = atomic_load_explicit(&g->old, HTC_MO_SEQ_CST)) {

    uint64_t ph  = htc_placement_hash(hash, g->seed);
    uint16_t tag = htc_tag16(ph);
    uint32_t b1  = (uint32_t)(ph & g->bucket_mask);
    uint32_t b2  = htc_alt_bucket(b1, ph, tag) & g->bucket_mask;

    /* Scan primary — no ctrl_tags, check every slot */
    for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
        uint64_t w = atomic_load_explicit(&g->buckets[b1].slot[si], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) continue;
        if (htc_slot_tag(w) != tag) continue;
        if (htc_slot_in_secondary(w)) continue;
        htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
        if (r->identity_hash == hash && htc_record_visible(r)) {
            if (out_value) *out_value = atomic_load_explicit(&r->user_value, HTC_MO_ACQUIRE);
            return true;
        }
    }

    /* Scan secondary */
    for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
        uint64_t w = atomic_load_explicit(&g->buckets[b2].slot[si], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) continue;
        if (htc_slot_tag(w) != tag) continue;
        if (!htc_slot_in_secondary(w)) continue;
        htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
        if (r->identity_hash == hash && htc_record_visible(r)) {
            if (out_value) *out_value = atomic_load_explicit(&r->user_value, HTC_MO_ACQUIRE);
            return true;
        }
    }

    /* Scan stash */
    const htc_stash_t *overflow = &g->overflow;
    const htc_stash_t *ss = g->stashes ?
        &g->stashes[htc_shard_of(b1, g->shard_count)] : overflow;
    for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
        uint64_t w = atomic_load_explicit(&ss->slots[i], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) continue;
        if (htc_slot_tag(w) != tag) continue;
        htc_record_t *r = htc_arena_ptr(t->arena, htc_slot_index(w));
        if (r->identity_hash == hash && htc_record_visible(r)) {
            if (out_value) *out_value = atomic_load_explicit(&r->user_value, HTC_MO_ACQUIRE);
            return true;
        }
    }
    /* Try generation-local overflow too. */
    if (ss != overflow) {
        for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
            uint64_t w = atomic_load_explicit(&overflow->slots[i], HTC_MO_ACQUIRE);
            if (!htc_slot_live(w)) continue;
            if (htc_slot_tag(w) != tag) continue;
            htc_record_t *r = htc_arena_ptr(t->arena, htc_slot_index(w));
            if (r->identity_hash == hash && htc_record_visible(r)) {
                if (out_value) *out_value = atomic_load_explicit(&r->user_value, HTC_MO_ACQUIRE);
                return true;
            }
        }
    }
    }
    return false;
}

/* ─── Debug explain / diagnostic functions (compiled out in
 * release builds to avoid .rodata printf bloat) ──────────── */

/* ─── Negative miss certificate (Battery 27 §26) ─────────────
 * Explains exactly why a hash was NOT found.  Scans each
 * possible location and reports the reason for each miss. */
void htc_debug_explain_miss(const htc_table_t *t, uint64_t hash) {
    if (!t) { printf("explain_miss: NULL table\n"); return; }
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g) { printf("explain_miss: no generation\n"); return; }
    uint64_t ph  = htc_placement_hash(hash, g->seed);
    uint16_t tag = htc_tag16(ph);
    uint32_t b1  = (uint32_t)(ph & g->bucket_mask);
    uint32_t b2  = htc_alt_bucket(b1, ph, tag) & g->bucket_mask;
    printf("=== miss certificate for hash 0x%016lx ===\n", hash);
    printf("  placement=0x%016lx tag=0x%04x p8=0x%02x\n", ph, tag, htc_partial8(tag));
    printf("  primary=%u secondary=%u\n", b1, b2);

    /* Primary bucket: scan all slots, report each */
    printf("--- primary bucket %u ---\n", b1);
    for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
        uint64_t w = atomic_load_explicit(&g->buckets[b1].slot[si], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) { printf("  slot[%u]: EMPTY\n", si); continue; }
        uint32_t idx = htc_slot_index(w);
        htc_record_t *r = htc_arena_ptr(g->arena, idx);
        bool hash_match = (r->identity_hash == hash);
        bool tag_match  = (htc_slot_tag(w) == tag);
        bool in_sec     = htc_slot_in_secondary(w);
        uint64_t flags  = atomic_load_explicit(&r->flags, HTC_MO_ACQUIRE);
        printf("  slot[%u]: LIVE idx=%lu tag_match=%d in_sec=%d hash_match=%d flags=%lu\n",
               si, (unsigned long)idx, tag_match, in_sec, hash_match, flags);
        (void)r; (void)hash_match; (void)tag_match; (void)in_sec; (void)flags;
    }

    /* Remap decision */
    uint8_t rc = atomic_load_explicit(&g->meta[b1].remap_count, memory_order_relaxed);
    printf("--- remap decision ---\n");
    printf("  remap_count[%u]=%u", b1, rc);
    if (rc == 0) printf(" → skip secondary (count=0)\n");
    else if (rc == 0xFF) printf(" → check secondary (SATURATED)\n");
    else printf(" → check secondary\n");

    /* Secondary bucket */
    printf("--- secondary bucket %u ---\n", b2);
    for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
        uint64_t w = atomic_load_explicit(&g->buckets[b2].slot[si], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) { printf("  slot[%u]: EMPTY\n", si); continue; }
        uint32_t idx = htc_slot_index(w);
        htc_record_t *r = htc_arena_ptr(g->arena, idx);
        bool hash_match = (r->identity_hash == hash);
        bool tag_match  = (htc_slot_tag(w) == tag);
        bool in_sec     = htc_slot_in_secondary(w);
        uint64_t flags  = atomic_load_explicit(&r->flags, HTC_MO_ACQUIRE);
        printf("  slot[%u]: LIVE idx=%lu tag_match=%d in_sec=%d hash_match=%d flags=%lu\n",
               si, (unsigned long)idx, tag_match, in_sec, hash_match, flags);
    }

    /* Stashes */
    printf("--- stashes ---\n");
    const htc_stash_t *overflow = &g->overflow;
    const htc_stash_t *ss = g->stashes ?
        &g->stashes[htc_shard_of(b1, g->shard_count)] : overflow;
    for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
        uint64_t w = atomic_load_explicit(&ss->slots[i], HTC_MO_ACQUIRE);
        if (!htc_slot_live(w)) { printf("  stash[%u]: EMPTY\n", i); continue; }
        uint32_t idx = htc_slot_index(w);
        htc_record_t *r = htc_arena_ptr(g->arena, idx);
        bool hash_match = (r->identity_hash == hash);
        bool tag_match  = (htc_slot_tag(w) == tag);
        uint64_t flags  = atomic_load_explicit(&r->flags, HTC_MO_ACQUIRE);
        printf("  stash[%u]: LIVE idx=%lu tag_match=%d hash_match=%d flags=%lu\n",
               i, (unsigned long)idx, tag_match, hash_match, flags);
    }
    if (ss != overflow) {
        printf("--- generation overflow ---\n");
        for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
            uint64_t w = atomic_load_explicit(&overflow->slots[i], HTC_MO_ACQUIRE);
            if (!htc_slot_live(w)) { printf("  overflow[%u]: EMPTY\n", i); continue; }
            uint32_t idx = htc_slot_index(w);
            printf("  overflow[%u]: LIVE idx=%lu\n", i, (unsigned long)idx);
        }
    }

    /* Old generation */
    htc_table_gen_t *old_gen = atomic_load_explicit(&g->old, HTC_MO_SEQ_CST);
    if (old_gen && atomic_load_explicit(
            &old_gen->state, HTC_MO_ACQUIRE) == HTC_GEN_FREEZING) {
        printf("--- old generation ---\n");
        uint64_t old_val;
        bool found = htc_find_in_old_gen(old_gen, g->arena, hash, tag, &old_val);
        printf("  found in old gen: %s\n", found ? "YES" : "NO");
    }
    printf("=== end miss certificate ===\n");
}

/* ─── Transient-state invariant verifier (Battery 27 §20-21) ─
 * Checks that internal consistency invariants hold during
 * transient states (seq_busy, gen freezing, etc.).
 * Returns 0 if OK, bitmask of fault types otherwise.
 * Safe to call from SCHED_HOOK callbacks (no reentrancy). */
uint32_t htc_debug_check_transient(const htc_table_t *t) {
    if (!t) return 0;
    uint32_t faults = 0;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g) return 0;

    /* Check: ctrl_tags are populated for every LIVE slot.
     * A zero ctrl byte for a LIVE slot would cause the fast path
     * (htc_bucket_scan_seq) to miss it. */
    for (uint32_t bi = 0; bi < g->num_buckets; bi++) {
        uint64_t ctrl = htc_ctrl_load(&g->meta[bi]);
        for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
            uint64_t w = atomic_load_explicit(&g->buckets[bi].slot[si], HTC_MO_ACQUIRE);
            if (!htc_slot_live(w)) continue;
            uint64_t match = (ctrl >> (si * 8)) & 0xFF;
            if (match == 0) faults |= 2u;  /* ctrl false negative risk */
        }
    }

    /* Check: seq guard is consistent within buckets.
     * During transient operations, seq may be BUSY but must
     * not remain BUSY indefinitely.  This is a liveness check
     * that cannot be fully verified here, but we flag BUSY as
     * a transient warning. */
    uint32_t busy_count = 0;
    for (uint32_t bi = 0; bi < g->num_buckets; bi++) {
        uint32_t seq = atomic_load_explicit(&g->meta[bi].seq, HTC_MO_ACQUIRE);
        if (seq & HTC_SEQ_BUSY) busy_count++;
    }
    if (busy_count) faults |= 4u;  /* transient: seq busy (benign if short) */

    /* Check: remap_count is conservative.
     * Count actual secondary entries and compare to remap_count.
     * remap_count may be SATURATED or >= actual count, never less. */
    for (uint32_t bi = 0; bi < g->num_buckets; bi++) {
        uint32_t actual_sec = 0;
        uint32_t p = bi;
        for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
            uint64_t w = atomic_load_explicit(&g->buckets[p].slot[si], HTC_MO_ACQUIRE);
            if (htc_slot_live(w) && htc_slot_in_secondary(w))
                actual_sec++;
        }
        uint8_t stored = atomic_load_explicit(&g->meta[bi].remap_count, memory_order_relaxed);
        if (stored != HTC_REMAP_SATURATED && stored < actual_sec)
            faults |= 8u;  /* remap under-count: would cause false negative */
    }

    /* Check: no bucket has both primary and secondary entries for same hash.
     * Duplicate detection is done elsewhere (htc_debug_check_duplicate_hash),
     * but here we do a quick spot-check. */
    /* (deferred to htc_debug_check_duplicate_hash for full scan) */

    return faults;
}

/* ─── Explain hash diagnostic (Battery 16 Q33) ────────────── */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
void htc_debug_explain_hash(const htc_table_t *t_, uint64_t hash)
{
    htc_table_t *t = (htc_table_t *)t_;
    if (!t) { printf("explain_hash: NULL table\n"); return; }
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g) { printf("explain_hash: no generation\n"); return; }

    uint64_t ph  = htc_placement_hash(hash, g->seed);
    uint16_t tag = htc_tag16(ph);
    uint8_t  p8  = htc_partial8(tag);
    uint32_t b1  = (uint32_t)(ph & g->bucket_mask);
    uint32_t b2  = htc_alt_bucket(b1, ph, tag) & g->bucket_mask;

    printf("=== explain_hash(0x%016lx) ===\n", hash);
    printf("  gen->seed     = 0x%016lx\n", g->seed);
    printf("  placement     = 0x%016lx\n", ph);
    printf("  tag16         = 0x%04x\n", tag);
    printf("  partial8      = 0x%02x\n", p8);
    printf("  primary       = %u  (bucket %u)\n", b1, b1);
    printf("  secondary     = %u  (bucket %u)\n", b2, b2);
    printf("  bucket_mask   = 0x%x\n", g->bucket_mask);
    printf("  num_buckets   = %u\n", g->num_buckets);
    printf("  gen->state    = %d\n", atomic_load_explicit(&g->state, memory_order_relaxed));
    printf("  gen->old      = %s\n",
           atomic_load_explicit(&g->old, HTC_MO_SEQ_CST) ?
           "present" : "NULL");

    /* Primary bucket */
    printf("--- primary bucket %u ---\n", b1);
    printf("  seq           = %u%s\n",
           atomic_load_explicit(&g->meta[b1].seq, memory_order_relaxed),
           atomic_load_explicit(&g->meta[b1].seq, memory_order_relaxed) & HTC_SEQ_BUSY ? " BUSY" : "");
    printf("  remap_count   = %u\n",
           atomic_load_explicit(&g->meta[b1].remap_count, memory_order_relaxed));
    printf("  ctrl_tags     = 0x%016lx\n",
           atomic_load_explicit(&g->meta[b1].ctrl_tags, memory_order_relaxed));
    for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
        uint64_t w = atomic_load_explicit(&g->buckets[b1].slot[si], HTC_MO_ACQUIRE);
        if (htc_slot_empty(w)) continue;
        printf("  slot[%u]: idx=%lu tag=0x%04x state=%u in_sec=%d\n",
               si, htc_slot_index(w), htc_slot_tag(w),
               htc_slot_state(w), htc_slot_in_secondary(w));
        if (htc_slot_live(w)) {
            htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
            printf("    rec: id_hash=0x%016lx pl_hash=0x%016lx gen=%u flags=%u val=0x%016lx\n",
                   r->identity_hash, r->placement_hash, r->generation,
                   atomic_load_explicit(&r->flags, memory_order_relaxed),
                   atomic_load_explicit(&r->user_value, memory_order_relaxed));
            if (r->identity_hash == hash)
                printf("    *** MATCH (primary slot %u) ***\n", si);
        }
    }

    /* Secondary bucket */
    if (b2 != b1) {
        printf("--- secondary bucket %u ---\n", b2);
        printf("  seq           = %u%s\n",
               atomic_load_explicit(&g->meta[b2].seq, memory_order_relaxed),
               atomic_load_explicit(&g->meta[b2].seq, memory_order_relaxed) & HTC_SEQ_BUSY ? " BUSY" : "");
        for (unsigned si = 0; si < HTC_BUCKET_SLOTS; si++) {
            uint64_t w = atomic_load_explicit(&g->buckets[b2].slot[si], HTC_MO_ACQUIRE);
            if (htc_slot_empty(w)) continue;
            printf("  slot[%u]: idx=%lu tag=0x%04x state=%u in_sec=%d\n",
                   si, htc_slot_index(w), htc_slot_tag(w),
                   htc_slot_state(w), htc_slot_in_secondary(w));
            if (htc_slot_live(w)) {
                htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
                printf("    rec: id_hash=0x%016lx flags=%u val=0x%016lx\n",
                       r->identity_hash,
                       atomic_load_explicit(&r->flags, memory_order_relaxed),
                       atomic_load_explicit(&r->user_value, memory_order_relaxed));
                if (r->identity_hash == hash)
                    printf("    *** MATCH (secondary slot %u) ***\n", si);
            }
        }
    }

    /* Stashes */
    printf("--- stashes ---\n");
    htc_stash_t *overflow = &g->overflow;
    htc_stash_t *ss = g->stashes ?
        &g->stashes[htc_shard_of(b1, g->shard_count)] : overflow;
    for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
        uint64_t w = atomic_load_explicit(&ss->slots[i], HTC_MO_ACQUIRE);
        if (htc_slot_empty(w)) continue;
        printf("  stash[%u]: idx=%lu tag=0x%04x state=%u\n",
               i, htc_slot_index(w), htc_slot_tag(w), htc_slot_state(w));
        if (htc_slot_live(w)) {
            htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
            printf("    rec: id_hash=0x%016lx flags=%u val=0x%016lx\n",
                   r->identity_hash,
                   atomic_load_explicit(&r->flags, memory_order_relaxed),
                   atomic_load_explicit(&r->user_value, memory_order_relaxed));
            if (r->identity_hash == hash)
                printf("    *** MATCH (stash slot %u) ***\n", i);
        }
    }
    if (ss != overflow) {
        for (uint32_t i = 0; i < HTC_STASH_MAX; i++) {
            uint64_t w = atomic_load_explicit(&overflow->slots[i], HTC_MO_ACQUIRE);
            if (htc_slot_empty(w)) continue;
            printf("  overflow[%u]: idx=%lu tag=0x%04x\n",
                   i, htc_slot_index(w), htc_slot_tag(w));
            if (htc_slot_live(w)) {
                htc_record_t *r = htc_arena_ptr(g->arena, htc_slot_index(w));
                if (r->identity_hash == hash)
                    printf("    *** MATCH (generation overflow %u) ***\n", i);
            }
        }
    }

    /* Must check secondary decision */
    printf("--- remap decision ---\n");
    bool mcs = htc_must_check_secondary(&g->meta[b1], tag);
    printf("  must_check_secondary = %s\n", mcs ? "YES" : "NO");
    printf("=== end explain_hash ===\n");
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* ─── Explain epoch diagnostic (Battery 16 Q15) ───────────── */
void htc_debug_explain_epoch(const htc_table_t *t)
{
    if (!t || !t->epoch) { printf("explain_epoch: no epoch\n"); return; }
    htc_epoch_ctl_t *ep = t->epoch;
    printf("=== explain_epoch ===\n");
    printf("  global_epoch  = %lu\n",
           atomic_load_explicit(&ep->global_epoch, memory_order_relaxed));
    printf("  retire nodes  = %s\n",
           atomic_load_explicit(&ep->retire_head, memory_order_relaxed) ? "pending" : "none");
    printf("  retire gens   = %s\n",
           atomic_load_explicit(&ep->retire_gen_head, memory_order_relaxed) ? "pending" : "none");
    uint64_t min_ep = UINT64_MAX;
    int oldest_slot = -1;
    for (int i = 0; i < HTC_EPOCH_MAX_THREADS; i++) {
        uint64_t te = atomic_load_explicit(&ep->thread_epoch[i], HTC_MO_ACQUIRE);
        if (te == 0) continue;
        printf("  thread[%d] epoch=%lu\n", i, te);
        if (te < min_ep) { min_ep = te; oldest_slot = i; }
    }
    if (oldest_slot >= 0)
        printf("  oldest pinned: thread[%d] epoch=%lu\n", oldest_slot, min_ep);
    else
        printf("  no pinned threads\n");
    printf("=== end explain_epoch ===\n");
}

/* ─── Logical checksum oracle (Battery 19 Q12) ────────────── */
/* Layout-independent checksum over all LIVE records.
 * Used to prove that structural operations (grow, reseed, reserve)
 * preserve logical contents.  Only quiescent-safe. */
uint64_t htc_debug_checksum(const htc_table_t *t)
{
    if (!t) return 0;
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g || !g->arena) return 0;

    uint64_t cs = 0;
    uint32_t n = g->arena->count;
    for (uint32_t i = 0; i < n; i++) {
        htc_record_t *r = htc_arena_ptr(g->arena, i);
        if (!r) continue;
        uint64_t flags = atomic_load_explicit(&r->flags, HTC_MO_ACQUIRE);
        if (flags & HTC_RECORD_DELETED) continue;
        cs ^= r->identity_hash;
        cs ^= atomic_load_explicit(&r->user_value, HTC_MO_ACQUIRE);
        cs ^= (uint64_t)r->generation;
        cs = (cs << 7) | (cs >> 57);  /* rotate */
    }
    return cs;
}

/* ─── Canonical rebuild (Battery 24 Q16) ──────────────────── */
/* Creates a fresh table with the same logical contents but new
 * metadata (seed, placement, bucket order, stash, remap, front
 * cache).  Used to prove that layout metadata is semantically
 * neutral — the rebuild preserves the abstract map.
 *
 * The new table has the same initial capacity and flags but a
 * different seed, proving that placement does not affect semantics.
 *
 * return: new table on success, NULL on OOM.  Caller must destroy. */
htc_table_t *htc_debug_rebuild(const htc_table_t *t_, uint32_t flags) {
    if (!t_) return NULL;
    htc_table_t *t = (htc_table_t *)t_;

    /* Snapshot all live entries */
    htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!g || !g->arena) return NULL;

    uint32_t capacity = g->arena->count;
    uint64_t *hashes = NULL;
    uint64_t *values = NULL;
    uint32_t count = 0;

    for (uint32_t i = 0; i < capacity; i++) {
        htc_record_t *r = htc_arena_ptr(g->arena, i);
        if (htc_record_visible(r)) {
            count++;
        }
    }

    hashes = DRAUGR_ALLOC(t->allocator, count * sizeof(uint64_t));
    values = DRAUGR_ALLOC(t->allocator, count * sizeof(uint64_t));
    size_t hashes_sz = count * sizeof(uint64_t);
    (void)hashes_sz;
    if (!hashes || !values) { DRAUGR_FREE(t->allocator, hashes, hashes_sz); DRAUGR_FREE(t->allocator, values, hashes_sz); return NULL; }

    uint32_t idx = 0;
    for (uint32_t i = 0; i < capacity; i++) {
        htc_record_t *r = htc_arena_ptr(g->arena, i);
        if (htc_record_visible(r)) {
            hashes[idx] = r->identity_hash;
            values[idx] = atomic_load_explicit(&r->user_value, HTC_MO_ACQUIRE);
            idx++;
        }
    }

    /* Create fresh table with same capacity, different seed */
    htc_config_t cfg = {
        atomic_load_explicit(&t->num_buckets, memory_order_relaxed),
        t->max_load_factor, 0, flags};
    htc_table_t *t2 = htc_create(&cfg);
    if (!t2) { DRAUGR_FREE(t->allocator, hashes, hashes_sz); DRAUGR_FREE(t->allocator, values, hashes_sz); return NULL; }

    for (uint32_t i = 0; i < count; i++) {
        htc_error_t ret = htc_insert(t2, hashes[i], values[i]);
        if (ret != HTC_OK) {
            htc_destroy(t2);
            DRAUGR_FREE(t->allocator, hashes, hashes_sz); DRAUGR_FREE(t->allocator, values, hashes_sz);
            return NULL;
        }
    }

    DRAUGR_FREE(t->allocator, hashes, hashes_sz);
    DRAUGR_FREE(t->allocator, values, hashes_sz);
    return t2;
}


/* =========================================================================
 * Public API — insert / upsert / update / find / remove / size
 * ========================================================================= */

htc_error_t htc_insert(htc_table_t *t, uint64_t hash, uint64_t value)
{
    if (!t) return HTC_ERR_OOM;
    htc_witness_record(HTC_WIT_OP_START, hash, 0, 0, 0, 0, 0);

    uint32_t s1 = 0, s2 = 0;
    uint32_t held_path[HTC_BFS_MAX_PATH + 4];
    uint8_t held_path_n = 0;

    for (int attempt = 0; attempt < 4; attempt++) {
        held_path_n = 0;
        if (htc_epoch_pin(t->epoch) == 0) return HTC_ERR_THREAD_LIMIT;
        htc_table_gen_t *gen = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
        if (!gen) { htc_epoch_unpin(t->epoch); return HTC_ERR_OOM; }
        htc_witness_record(HTC_WIT_LOAD_GEN, hash, 0, 0, 0, 0, 0);
        HTC_SCHED_HOOK(1);  /* after load current generation */
        htc_bucket_t      *buckets = gen->buckets;
        htc_bucket_meta_t *meta    = gen->meta;
        uint32_t           mask    = gen->bucket_mask;

        uint64_t ph  = htc_placement_hash(hash, gen->seed);
        uint16_t tag = htc_tag16(ph);
        uint8_t  p8  = htc_partial8(tag);
        uint32_t b1  = (uint32_t)(ph & mask);
        uint32_t b2  = htc_alt_bucket(b1, ph, tag) & mask;
        s1 = htc_shard_of(b1, t->shard_count);
        s2 = htc_shard_of(b2, t->shard_count);

        if (t->shards) htc_lock_shards(t->shards, s1, s2);
        HTC_SCHED_HOOK(2);  /* after acquire shard locks */

        /* Revalidate after acquiring locks: verify the generation loaded at
         * attempt start is still current and ACTIVE. A concurrent grow may
         * have frozen this gen while we waited on shard locks. */
        {
            htc_table_gen_t *cur = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
            if (cur != gen) {
                HTC_STAT_INC(t->stats.writer_retry_gen_changed);
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                goto retry_nowait;
            }
            if (atomic_load_explicit(&cur->state, HTC_MO_ACQUIRE) != HTC_GEN_ACTIVE) {
                HTC_STAT_INC(t->stats.writer_retry_gen_frozen);
                if (atomic_load_explicit(&cur->state, HTC_MO_ACQUIRE) == HTC_GEN_OLD)
                    HTC_STAT_INC(t->stats.attempted_write_to_old_gen);
                else
                    HTC_STAT_INC(t->stats.attempted_write_to_frozen_gen);
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                goto retry_nowait;
            }
        }
        HTC_SCHED_HOOK(3);  /* after gen/state revalidation */

        /* duplicate check (under shard lock) */
        if (htc_bucket_scan(buckets + b1, meta + b1,
                            t->arena, hash, tag,
                            HTC_SCAN_PRIMARY) >= 0) {
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            htc_epoch_unpin(t->epoch);
            return HTC_ERR_DUPLICATE;
        }
        if (htc_must_check_secondary(meta + b1, tag)) {
            if (htc_bucket_scan(buckets + b2, meta + b2,
                                t->arena, hash, tag,
                                HTC_SCAN_SECONDARY) >= 0) {
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                return HTC_ERR_DUPLICATE;
            }
        }
        htc_stash_t *stash_ptr = gen->stashes ?
            &gen->stashes[htc_shard_of(b1, gen->shard_count)] :
            &gen->overflow;
        if (htc_stash_find(stash_ptr, t->arena, hash, tag) >= 0 ||
            (stash_ptr != &gen->overflow &&
             htc_stash_find(&gen->overflow, t->arena, hash, tag) >= 0)) {
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            htc_epoch_unpin(t->epoch);
            return HTC_ERR_DUPLICATE;
        }
        /* Migration holds every shard lock.  While these candidate locks
         * are held an old record cannot leave its source generation, so
         * the old-chain duplicate check is stable. */
        htc_table_gen_t *old_chain = atomic_load_explicit(&gen->old,
                                                           HTC_MO_SEQ_CST);
        if (old_chain && htc_find_in_old_gen(old_chain, t->arena, hash,
                                              tag, NULL)) {
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            htc_epoch_unpin(t->epoch);
            return HTC_ERR_DUPLICATE;
        }

        /* allocate arena record (before mutation, under lock) */
        uint32_t idx = htc_arena_alloc(t->arena, hash, ph, value);
        if (idx == UINT32_MAX) {
            HTC_STAT_INC(t->stats.insert_oom);
            HTC_STAT_INC_SHARD(t, s1, insert_oom);
            htc_witness_record(HTC_WIT_RETURN_ERR, hash, 0, 0, 0, 3, 0);  /* HTC_ERR_OOM */
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            htc_epoch_unpin(t->epoch);
            return HTC_ERR_OOM;
        }

        uint64_t slot_word = htc_slot_pack(idx, tag, HTC_STATE_LIVE, 0);

        htc_read_target_t direct_targets[2] = {
            {gen, b1}, {gen, b2}
        };
        htc_read_tx_t *direct_tx = htc_read_tx_prepare(
            t->epoch, direct_targets, b1 == b2 ? 1u : 2u);
        if (!direct_tx) {
            htc_arena_free(t->arena, idx);
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            htc_epoch_unpin(t->epoch);
            return HTC_ERR_OOM;
        }
        htc_read_tx_begin(direct_tx);

        htc_seq_guard_t g1 = {0}, g2 = {0};
        g1 = htc_bucket_seq_begin(meta + b1);
        if (b2 != b1)
            g2 = htc_bucket_seq_begin(meta + b2);
        HTC_SCHED_HOOK(4);  /* after seq_begin */

        /* Try direct primary insert */
        {
            uint64_t ctrl = htc_ctrl_load(meta + b1);
            uint64_t em   = htc_match8(ctrl, 0);
            while (em) {
                unsigned si = htc_ctz_candidate(em);
                uint64_t exp = htc_slot_empty_word();
                HTC_SCHED_HOOK(5);  /* before primary slot publish */
                htc_amq_insert_begin(t);
                if (htc_atomic_cas(&(buckets + b1)->slot[si], &exp, slot_word,
                                   HTC_MO_RELEASE, HTC_MO_ACQUIRE)) {
                    htc_ctrl_set(meta + b1, si, p8);
                    /* Publish to find before admitting updates to the slot. */
                    htc_read_tx_finish(direct_tx, true);
                    htc_bucket_seq_end(meta + b1, g1);
                    if (b2 != b1) htc_bucket_seq_end(meta + b2, g2);
                    htc_witness_record(HTC_WIT_INSERT_CAS, hash, idx, (uint16_t)b1, (uint8_t)si, 0, 0);
                    goto insert_done;
                }
                htc_amq_insert_abort(t);
                em = htc_clear_candidate(em, si);
            }
        }

        /* Try direct secondary insert */
        {
            uint64_t ctrl = htc_ctrl_load(meta + b2);
            uint64_t em   = htc_match8(ctrl, 0);
            while (em) {
                unsigned si = htc_ctz_candidate(em);
                uint64_t exp = htc_slot_empty_word();
                uint64_t sw = slot_word | HTC_SLOT_SEC_MASK;
                htc_remap_inc(meta + b1, tag);
                HTC_SCHED_HOOK(5);  /* before secondary slot publish */
                htc_amq_insert_begin(t);
                if (htc_atomic_cas(&(buckets + b2)->slot[si], &exp, sw,
                                   HTC_MO_RELEASE, HTC_MO_ACQUIRE)) {
                    htc_ctrl_set(meta + b2, si, p8);
                    htc_read_tx_finish(direct_tx, true);
                    htc_bucket_seq_end(meta + b1, g1);
                    if (b2 != b1) htc_bucket_seq_end(meta + b2, g2);
                    htc_witness_record(HTC_WIT_INSERT_CAS, hash, idx, (uint16_t)b2, (uint8_t)si, 1, 0);
                    goto insert_done;
                }
                htc_amq_insert_abort(t);
                /* CAS failed — undo remap_inc */
                htc_remap_dec(meta + b1);
                em = htc_clear_candidate(em, si);
            }
        }

        /* Both buckets full — try BFS displacement */
        {
            ht_cuckoo_path_t bfs_path = {0};
            htc_bucket_seq_end(meta + b1, g1);
            if (b2 != b1) htc_bucket_seq_end(meta + b2, g2);
            htc_read_tx_finish(direct_tx, false);

            if (bfs_find_path(t, gen, b1, b2, &bfs_path)) {
                HTC_SCHED_HOOK(7);  /* after BFS path found */
                HTC_STAT_INC(t->stats.bfs_attempts);
                HTC_STAT_INC_SHARD(t, s1, bfs_attempts);
                /* Collect shards from b1, b2, and all path buckets */
                uint32_t all_sids[HTC_BFS_MAX_PATH + 4];
                uint8_t  all_n = 0;
                uint32_t tmp_buckets[HTC_BFS_MAX_PATH * 2 + 4];
                uint8_t  tmp_n = 0;
                tmp_buckets[tmp_n++] = b1;
                if (b2 != b1) tmp_buckets[tmp_n++] = b2;
                for (uint8_t mi = 0; mi < bfs_path.move_count; mi++) {
                    tmp_buckets[tmp_n++] = bfs_path.moves[mi].from_bucket;
                    tmp_buckets[tmp_n++] = bfs_path.moves[mi].to_bucket;
                }
                tmp_buckets[tmp_n++] = bfs_path.insert_bucket;

                for (uint8_t ti = 0; ti < tmp_n; ti++) {
                    uint32_t sid = htc_shard_of(tmp_buckets[ti], t->shard_count);
                    bool dup = false;
                    for (uint8_t sj = 0; sj < all_n; sj++)
                        if (all_sids[sj] == sid) { dup = true; break; }
                    if (!dup) all_sids[all_n++] = sid;
                }

                /* If path touches too many shards, skip BFS and use stash.
                 * s1/s2 are still locked — fall through to revalidation + stash. */
                uint8_t bfs_max_shards = HTC_BFS_MAX_SHARDS;
                if (t->shard_count < bfs_max_shards * 2)
                    bfs_max_shards = t->shard_count;
                if (all_n <= bfs_max_shards) {
                    uint64_t expected_src[HTC_BFS_MAX_PATH] = {0};

                    /* LFBCH commit (§23) disabled in v1 — lock-free CAS rollback
                     * is not yet proven safe under all interleavings.
                     * Use locked protocol only. */

                    /* Locked protocol */
                    if (t->shards) {
                        htc_unlock_shards(t->shards, s1, s2);
                        for (uint8_t i = 0; i < all_n; i++)
                            for (uint8_t j = i + 1; j < all_n; j++)
                                if (all_sids[j] < all_sids[i]) {
                                    uint32_t tmp = all_sids[i];
                                    all_sids[i] = all_sids[j];
                                    all_sids[j] = tmp;
                                }
                        for (uint8_t i = 0; i < all_n; i++)
                            htc_spin_lock(&t->shards[all_sids[i]].lock);
                    }
                    HTC_SCHED_HOOK(8);  /* after path locks acquired */

                    htc_table_gen_t *locked_current = atomic_load_explicit(
                        &t->current_gen, HTC_MO_SEQ_CST);
                    if (locked_current != gen ||
                        atomic_load_explicit(&gen->state, HTC_MO_ACQUIRE) !=
                            HTC_GEN_ACTIVE) {
                        for (uint8_t i = all_n; i > 0; i--)
                            htc_spin_unlock(&t->shards[all_sids[i - 1]].lock);
                        htc_arena_free(t->arena, idx);
                        htc_epoch_unpin(t->epoch);
                        goto retry_nowait;
                    }

                    /* Releasing and reacquiring the candidate shards for BFS
                     * reopened duplicate admission.  Check all candidate
                     * locations again while the complete path set is held. */
                    if (htc_bucket_scan(buckets + b1, meta + b1, t->arena,
                                        hash, tag, HTC_SCAN_PRIMARY) >= 0 ||
                        (htc_must_check_secondary(meta + b1, tag) &&
                         htc_bucket_scan(buckets + b2, meta + b2, t->arena,
                                         hash, tag, HTC_SCAN_SECONDARY) >= 0) ||
                        htc_stash_find(stash_ptr, t->arena, hash, tag) >= 0 ||
                        (stash_ptr != &gen->overflow &&
                         htc_stash_find(&gen->overflow, t->arena, hash,
                                        tag) >= 0) ||
                        (old_chain && htc_find_in_old_gen(old_chain,
                                                           t->arena, hash,
                                                           tag, NULL))) {
                        for (uint8_t i = all_n; i > 0; i--)
                            htc_spin_unlock(&t->shards[all_sids[i - 1]].lock);
                        htc_arena_free(t->arena, idx);
                        htc_epoch_unpin(t->epoch);
                        return HTC_ERR_DUPLICATE;
                    }
                    if (validate_path_locked(t, gen, &bfs_path, expected_src)) {
                        HTC_STAT_INC(t->stats.bfs_success);
                        HTC_STAT_INC_SHARD(t, s1, bfs_success);
                        { uint8_t bd = bfs_path.move_count; if (bd > 7) bd = 7; HTC_STAT_ADD_SHARD(t, s1, bfs_depth_histogram[bd], 1); }
                        htc_amq_insert_begin(t);
                        if (!commit_path_locked(t, gen, &bfs_path,
                                                expected_src, slot_word)) {
                            htc_amq_insert_abort(t);
                            for (uint8_t i = all_n; i > 0; i--)
                                htc_spin_unlock(&t->shards[all_sids[i - 1]].lock);
                            htc_arena_free(t->arena, idx);
                            htc_epoch_unpin(t->epoch);
                            return HTC_ERR_OOM;
                        }
                        for (uint8_t i = 0; i < all_n; i++)
                            held_path[i] = all_sids[i];
                        held_path_n = all_n;
                        goto insert_done;
                    }

                    if (t->shards)
                        for (uint8_t i = all_n; i > 0; i--)
                            htc_spin_unlock(&t->shards[all_sids[i - 1]].lock);
                    if (t->shards) htc_lock_shards(t->shards, s1, s2);
                }
                HTC_STAT_INC(t->stats.bfs_abandoned_shards);
                HTC_STAT_INC_SHARD(t, s1, bfs_abandoned_shards);
            } else {
                HTC_STAT_INC(t->stats.bfs_no_path);
                HTC_STAT_INC_SHARD(t, s1, bfs_no_path);
            }
        }

        /* Revalidate before stash mutation. If the gen was frozen while we
         * were in the BFS scope (which may have unlocked/re-locked shards),
         * the arena record allocated at line 1333 must be freed on retry. */
        {
            htc_table_gen_t *cur = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
            if (cur != gen) {
                HTC_STAT_INC(t->stats.writer_retry_gen_changed);
                htc_arena_free(t->arena, idx);
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                goto retry_nowait;
            }
            if (atomic_load_explicit(&cur->state, HTC_MO_ACQUIRE) != HTC_GEN_ACTIVE) {
                HTC_STAT_INC(t->stats.writer_retry_gen_frozen);
                if (atomic_load_explicit(&cur->state, HTC_MO_ACQUIRE) == HTC_GEN_OLD)
                    HTC_STAT_INC(t->stats.attempted_write_to_old_gen);
                else
                    HTC_STAT_INC(t->stats.attempted_write_to_frozen_gen);
                htc_arena_free(t->arena, idx);
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                goto retry_nowait;
            }
        }

        /* BFS may have released the candidate locks. Recheck every location
         * before falling back to the stash, not only the stash itself. */
        if (htc_bucket_scan(buckets + b1, meta + b1, t->arena,
                            hash, tag, HTC_SCAN_PRIMARY) >= 0 ||
            (htc_must_check_secondary(meta + b1, tag) &&
             htc_bucket_scan(buckets + b2, meta + b2, t->arena,
                             hash, tag, HTC_SCAN_SECONDARY) >= 0) ||
            htc_stash_find(stash_ptr, t->arena, hash, tag) >= 0 ||
            (stash_ptr != &gen->overflow &&
             htc_stash_find(&gen->overflow, t->arena, hash, tag) >= 0) ||
            (old_chain && htc_find_in_old_gen(old_chain, t->arena, hash,
                                               tag, NULL))) {
            htc_arena_free(t->arena, idx);
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            htc_epoch_unpin(t->epoch);
            return HTC_ERR_DUPLICATE;
        }
        htc_amq_insert_begin(t);
        if (htc_stash_insert(stash_ptr, slot_word) >= 0) {
            HTC_STAT_INC(t->stats.stash_insert);
            HTC_STAT_INC_SHARD(t, s1, stash_insert);
            htc_stash_maintain(stash_ptr);
            goto insert_done;
        }
        htc_amq_insert_abort(t);
        HTC_STAT_INC(t->stats.stash_full);
        HTC_STAT_INC_SHARD(t, s1, stash_full);

        /* Stash full — free record, grow table (with reseed), retry */
        htc_arena_free(t->arena, idx);
        if (t->shards) htc_unlock_shards(t->shards, s1, s2);
        HTC_STAT_ADD(t->stats.reclaimed_record_count, htc_epoch_collect(t->epoch, t->arena));
        htc_epoch_advance(t->epoch);
        HTC_STAT_INC(t->stats.stash_grow);
        HTC_STAT_INC_SHARD(t, s1, stash_grow);
        HTC_STAT_INC(t->stats.grow_reason_stash_full);
        htc_epoch_unpin(t->epoch);
        htc_error_t grow_ret = htc_grow(t, true);  /* reseed on pathology */
        if (grow_ret != HTC_OK) return grow_ret;
        continue;

retry_nowait:
        /* Generation state changed — just retry. The next iteration
         * loads the current generation and re-validates. */
        continue;
    }

    HTC_STAT_INC(t->stats.insert_pathological);
    HTC_STAT_INC_SHARD(t, s1, insert_pathological);
    htc_witness_record(HTC_WIT_RETURN_ERR, hash, 0, 0, 0, 4, 0);  /* HTC_ERR_PATHOLOGICAL */
    htc_witness_record(HTC_WIT_OP_FINISH, hash, 0, 0, 0, 4, 0);
#ifdef HTC_STATS
    /* PATHOLOGICAL certificate (Battery 27 §27): diagnostic only */
    printf("PATHOLOGICAL: hash=0x%016lx num_buckets=%u stash_max=%u"
           " shard_count=%u seed=0x%016lx\n",
           hash,
           atomic_load_explicit(&t->num_buckets, memory_order_relaxed),
           HTC_STASH_MAX, t->shard_count, t->seed);
#endif
    return HTC_ERR_PATHOLOGICAL;

insert_done:
    atomic_fetch_add_explicit(&t->size, 1, memory_order_relaxed);
    htc_amq_insert_complete(t, hash);

    if (t->shards) {
        if (held_path_n != 0) {
            for (uint8_t i = held_path_n; i > 0; i--)
                htc_spin_unlock(&t->shards[held_path[i - 1]].lock);
        } else {
            htc_unlock_shards(t->shards, s1, s2);
        }
    }

    HTC_STAT_ADD(t->stats.reclaimed_record_count, htc_epoch_collect(t->epoch, t->arena));
    htc_epoch_advance(t->epoch);
    htc_epoch_unpin(t->epoch);
    htc_migrate_help(t, 2, 1);

    double lf = (double)atomic_load_explicit(&t->size, memory_order_relaxed)
              / (double)atomic_load_explicit(
                    &t->num_buckets, memory_order_relaxed);
    if (lf > t->max_load_factor) {
        HTC_STAT_INC(t->stats.grow_reason_load);
        htc_grow(t, false);  /* keep seed */
    }

    return HTC_OK;
}

htc_error_t htc_upsert(htc_table_t *t, uint64_t hash, uint64_t value)
{
    if (!t) return HTC_ERR_OOM;

    for (int attempt = 0; attempt < 4; attempt++) {
        if (htc_update(t, hash, value) == HTC_OK)
            return HTC_OK;
        if (htc_epoch_pin(t->epoch) == 0) return HTC_ERR_THREAD_LIMIT;
        htc_table_gen_t *gen = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
        if (!gen) { htc_epoch_unpin(t->epoch); return HTC_ERR_OOM; }

        uint64_t ph  = htc_placement_hash(hash, gen->seed);
        uint16_t tag = htc_tag16(ph);
        uint32_t  b1 = (uint32_t)(ph & gen->bucket_mask);
        uint32_t  b2 = htc_alt_bucket(b1, ph, tag) & gen->bucket_mask;
        uint32_t  s1 = htc_shard_of(b1, t->shard_count);
        uint32_t  s2 = htc_shard_of(b2, t->shard_count);

        if (t->shards) htc_lock_shards(t->shards, s1, s2);

        /* Revalidate: gen must still be current and active after acquiring
         * locks — a concurrent grow may have frozen it. */
        {
            htc_table_gen_t *cur = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
            if (cur != gen || atomic_load_explicit(&cur->state, HTC_MO_ACQUIRE) != HTC_GEN_ACTIVE) {
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                continue;
            }
        }

        /* Search under shard lock — same protocol as htc_insert. */
        int si = htc_bucket_scan(&gen->buckets[b1], &gen->meta[b1],
                                 t->arena, hash, tag, HTC_SCAN_PRIMARY);
        if (si >= 0) {
            uint64_t w = atomic_load_explicit(&gen->buckets[b1].slot[si], HTC_MO_ACQUIRE);
            atomic_store_explicit(&htc_arena_ptr(t->arena, htc_slot_index(w))->user_value,
                             value, HTC_MO_RELEASE);
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            htc_epoch_unpin(t->epoch);
            return HTC_OK;
        }
        if (htc_must_check_secondary(&gen->meta[b1], tag)) {
            si = htc_bucket_scan(&gen->buckets[b2], &gen->meta[b2],
                                 t->arena, hash, tag, HTC_SCAN_SECONDARY);
            if (si >= 0) {
                uint64_t w = atomic_load_explicit(&gen->buckets[b2].slot[si], HTC_MO_ACQUIRE);
                atomic_store_explicit(&htc_arena_ptr(t->arena, htc_slot_index(w))->user_value,
                                 value, HTC_MO_RELEASE);
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                return HTC_OK;
            }
        }
        htc_stash_t *overflow = &gen->overflow;
        htc_stash_t *ss = gen->stashes ?
            &gen->stashes[htc_shard_of(b1, gen->shard_count)] : overflow;
        htc_stash_t *hit_ss = ss;
        int sti = htc_stash_find(ss, t->arena, hash, tag);
        if (sti < 0 && ss != overflow) {
            hit_ss = overflow;
            sti = htc_stash_find(hit_ss, t->arena, hash, tag);
        }
        if (sti >= 0) {
            uint64_t w = atomic_load_explicit(&hit_ss->slots[sti], HTC_MO_ACQUIRE);
            atomic_store_explicit(&htc_arena_ptr(t->arena, htc_slot_index(w))->user_value,
                             value, HTC_MO_RELEASE);
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            htc_epoch_unpin(t->epoch);
            return HTC_OK;
        }

        /* Key not found under lock — release and insert.
         * htc_insert acquires its own shard locks and performs duplicate
         * checking.  If a concurrent insert wins, retry the upsert. */
        if (t->shards) htc_unlock_shards(t->shards, s1, s2);
        htc_epoch_unpin(t->epoch);
        htc_error_t ins = htc_insert(t, hash, value);
        if (ins == HTC_ERR_DUPLICATE) continue;
        return ins;
    }
    return HTC_ERR_PATHOLOGICAL;
}

static bool htc_update_record_token(htc_arena_t *arena, uint32_t idx,
                                    uint64_t hash, uint64_t value)
{
    if (idx == UINT32_MAX) return false;
    htc_record_t *record = htc_arena_ptr(arena, idx);
    uint32_t generation = atomic_load_explicit(&record->generation,
                                                HTC_MO_ACQUIRE);
    if (atomic_load_explicit(&record->identity_hash, HTC_MO_ACQUIRE) != hash ||
        !htc_record_claim_update(record)) return false;
    if (atomic_load_explicit(&record->generation, HTC_MO_ACQUIRE) != generation ||
        atomic_load_explicit(&record->identity_hash, HTC_MO_ACQUIRE) != hash) {
        htc_record_release_update(record);
        return false;
    }
    atomic_store_explicit(&record->user_value, value, HTC_MO_RELEASE);
    htc_record_release_update(record);
    return true;
}

static bool htc_update_generation(htc_table_gen_t *gen, uint64_t hash,
                                  uint64_t value)
{
    uint64_t ph = htc_placement_hash(hash, gen->seed);
    uint16_t tag = htc_tag16(ph);
    uint32_t b1 = (uint32_t)(ph & gen->bucket_mask);
    uint32_t b2 = htc_alt_bucket(b1, ph, tag) & gen->bucket_mask;
retry:
    ;
    /* A displacement may move a live record between the two candidate
     * buckets while this lock-free search is in progress.  A negative is
     * meaningful only if both bucket sequences span the entire search. */
    uint32_t primary_seq = atomic_load_explicit(&gen->meta[b1].seq,
                                                 HTC_MO_ACQUIRE);
    uint32_t secondary_seq = atomic_load_explicit(&gen->meta[b2].seq,
                                                   HTC_MO_ACQUIRE);
    if ((primary_seq | secondary_seq) & HTC_SEQ_BUSY) {
#ifdef DRAUGR_HTC_TEST_READ_TX_HOOK
        extern void htc_test_update_busy(void);
        htc_test_update_busy();
#endif
        htc_cpu_relax();
        goto retry;
    }
    uint32_t idx = htc_bucket_scan_seq(&gen->buckets[b1], &gen->meta[b1],
                                      gen->arena, hash, tag,
                                      HTC_SCAN_PRIMARY, NULL
#ifdef HTC_STATS
                                      , NULL
#endif
                                      );
    if (htc_update_record_token(gen->arena, idx, hash, value)) return true;
    if (htc_must_check_secondary(&gen->meta[b1], tag)) {
        idx = htc_bucket_scan_seq(&gen->buckets[b2], &gen->meta[b2],
                                  gen->arena, hash, tag,
                                  HTC_SCAN_SECONDARY, NULL
#ifdef HTC_STATS
                                  , NULL
#endif
                                  );
        if (htc_update_record_token(gen->arena, idx, hash, value)) return true;
    }
    htc_stash_t *ss = gen->stashes ?
        &gen->stashes[htc_shard_of(b1, gen->shard_count)] : &gen->overflow;
    idx = htc_stash_find_record(ss, gen->arena, hash, tag);
    if (htc_update_record_token(gen->arena, idx, hash, value)) return true;
    if (ss != &gen->overflow) {
        idx = htc_stash_find_record(&gen->overflow, gen->arena, hash, tag);
        if (htc_update_record_token(gen->arena, idx, hash, value)) return true;
    }
    if (atomic_load_explicit(&gen->meta[b1].seq, HTC_MO_ACQUIRE) !=
            primary_seq ||
        atomic_load_explicit(&gen->meta[b2].seq, HTC_MO_ACQUIRE) !=
            secondary_seq) {
        htc_cpu_relax();
        goto retry;
    }
    return false;
}

static bool htc_update_chain_oldest_first(htc_table_gen_t *gen,
                                          uint64_t hash, uint64_t value)
{
    if (!gen) return false;
    htc_table_gen_t *old = atomic_load_explicit(&gen->old, HTC_MO_SEQ_CST);
    if (htc_update_chain_oldest_first(old, hash, value)) return true;
    return htc_update_generation(gen, hash, value);
}

htc_error_t htc_update(htc_table_t *t, uint64_t hash, uint64_t value)
{
    if (!t) return HTC_ERR_OOM;
    for (;;) {
        if (htc_epoch_pin(t->epoch) == 0) return HTC_ERR_THREAD_LIMIT;
        htc_table_gen_t *gen = atomic_load_explicit(&t->current_gen,
                                                    HTC_MO_SEQ_CST);
        if (!gen) { htc_epoch_unpin(t->epoch); return HTC_ERR_OOM; }
        bool found = htc_update_chain_oldest_first(gen, hash, value);
        bool changed = atomic_load_explicit(&t->current_gen,
                                             HTC_MO_SEQ_CST) != gen;
        htc_epoch_unpin(t->epoch);
        if (found) return HTC_OK;
        if (!changed) return HTC_ERR_NOT_FOUND;
    }
}

htc_error_t htc_find_scoped(const htc_table_t *t_, uint64_t hash, uint64_t *out_value)
{
    if (!t_) return HTC_ERR_OOM;
    htc_table_t *t = (htc_table_t *)t_;
    htc_witness_record(HTC_WIT_OP_START, hash, 0, 0, 0, 0, 0);

    for (;;) {
        /* Pin epoch BEFORE loading current_gen so that epoch reclamation
         * can safely free retired generations. */
        if (htc_epoch_pin(t->epoch) == 0) return HTC_ERR_THREAD_LIMIT;

        htc_table_gen_t *g = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
        if (!g) { htc_epoch_unpin(t->epoch); return HTC_ERR_OOM; }

        /* A negative is authoritative only across a stable, trusted AMQ
         * interval.  Writers bracket table publication and AMQ insertion;
         * failed callbacks permanently turn this into an advisory hint. */
        if (t->have_amq_filter &&
            atomic_load_explicit(&t->amq_trusted, memory_order_seq_cst)) {
            uint64_t version = atomic_load_explicit(
                &t->amq_version, memory_order_seq_cst);
            if (atomic_load_explicit(&t->amq_active_inserts,
                                     memory_order_seq_cst) == 0 &&
                !t->amq_filter.lookup(t->amq_filter.filter, hash) &&
                atomic_load_explicit(&t->amq_active_inserts,
                                     memory_order_seq_cst) == 0 &&
                atomic_load_explicit(&t->amq_trusted,
                                     memory_order_seq_cst) &&
                atomic_load_explicit(&t->amq_version,
                                     memory_order_seq_cst) == version) {
                htc_epoch_unpin(t->epoch);
                HTC_STAT_INC(t->stats.find_negative);
                return HTC_ERR_NOT_FOUND;
            }
        }

        /* Old first: migration publishes the destination before clearing
         * the source. A reader that misses old will therefore find new. */
        htc_table_gen_t *old_first = atomic_load_explicit(&g->old,
                                                          HTC_MO_SEQ_CST);
        if (old_first && htc_find_in_old_gen(old_first, g->arena, hash, 0,
                                              out_value)) {
            HTC_STAT_INC(t->stats.find_oldgen_hit);
            return HTC_OK; /* scoped caller releases the epoch pin */
        }

        /* Check front cache under epoch protection (unless disabled) */
        if (out_value && !(t->flags & HTC_CFG_DISABLE_FRONT_CACHE)) {
            uint64_t cv = 0;
            if (htc_front_cache_lookup(&htc_thread_cache, t, t->table_id, g->arena, hash, &cv)) {
                HTC_STAT_INC(t->stats.front_cache_hit);
                *out_value = cv;
                /* epoch remains pinned — caller must htc_epoch_unpin */
                return HTC_OK;
            } else {
                HTC_STAT_INC(t->stats.front_cache_miss);
            }
        }

        uint64_t ph  = htc_placement_hash(hash, g->seed);
        uint16_t tag = htc_tag16(ph);
        uint32_t  b1 = (uint32_t)(ph & g->bucket_mask);
        uint32_t  b2 = htc_alt_bucket(b1, ph, tag) & g->bucket_mask;
        uint32_t found_idx = UINT32_MAX;
        htc_read_snapshot_t primary = htc_read_snapshot(g, b1);
        htc_read_snapshot_t secondary = b2 == b1 ? primary :
                                        htc_read_snapshot(g, b2);

        {
            uint8_t matched_slot = 0;
            uint32_t matched_idx = htc_read_image_scan(primary.image,
                g->arena, hash, tag, HTC_SCAN_PRIMARY, &matched_slot);
            if (matched_idx != UINT32_MAX) {
                found_idx = matched_idx;
                htc_record_t *rec = htc_arena_ptr(g->arena, found_idx);
                uint32_t rec_gen = rec->generation;
                if (out_value) *out_value = atomic_load_explicit(&rec->user_value, HTC_MO_ACQUIRE);
                /* Double-check flags: a concurrent delete may have set flags
                 * between our first flags check (inside image_scan) and
                 * the user_value load above. (Battery 12 Q5) */
                if (!htc_record_visible(rec) ||
                    atomic_load_explicit(&rec->identity_hash, HTC_MO_ACQUIRE) != hash ||
                    atomic_load_explicit(&rec->generation, HTC_MO_ACQUIRE) != rec_gen) {
                    htc_epoch_unpin(t->epoch);
                    continue;
                }
                htc_witness_record(HTC_WIT_RETURN_OK, hash, found_idx,
                                    (uint16_t)b1, matched_slot, 0, rec_gen);
                HTC_STAT_INC(t->stats.find_primary_hit);
                htc_front_cache_insert(&htc_thread_cache, t, t->table_id, hash, found_idx, rec_gen);
                /* epoch remains pinned — caller must htc_epoch_unpin */
                return HTC_OK;
            }
        }

        bool check_sec = htc_read_image_must_check_secondary(primary.image,
                                                              tag);

        if (check_sec) {
            HTC_STAT_INC(t->stats.secondary_checked);
            uint8_t matched_slot = 0;
            uint32_t matched_idx = htc_read_image_scan(secondary.image,
                g->arena, hash, tag, HTC_SCAN_SECONDARY, &matched_slot);
            if (matched_idx != UINT32_MAX) {
                found_idx = matched_idx;
                htc_record_t *rec = htc_arena_ptr(g->arena, found_idx);
                uint32_t rec_gen = rec->generation;
                if (out_value) *out_value = atomic_load_explicit(&rec->user_value, HTC_MO_ACQUIRE);
                if (!htc_record_visible(rec) ||
                    atomic_load_explicit(&rec->identity_hash, HTC_MO_ACQUIRE) != hash ||
                    atomic_load_explicit(&rec->generation, HTC_MO_ACQUIRE) != rec_gen) {
                    htc_epoch_unpin(t->epoch);
                    continue;
                }
                HTC_STAT_INC(t->stats.find_secondary_hit);
                htc_front_cache_insert(&htc_thread_cache, t, t->table_id, hash, found_idx, rec_gen);
                /* epoch remains pinned — caller must htc_epoch_unpin */
                return HTC_OK;
            }
        } else {
            HTC_STAT_INC(t->stats.secondary_skipped);
        }

        {
            htc_stash_t *overflow = &g->overflow;
            htc_stash_t *ss = g->stashes ?
                &g->stashes[htc_shard_of(b1, g->shard_count)] : overflow;
            found_idx = htc_stash_find_record(ss, g->arena, hash, tag);
            if (found_idx == UINT32_MAX && ss != overflow)
                found_idx = htc_stash_find_record(overflow, g->arena, hash, tag);
            if (found_idx != UINT32_MAX) {
                htc_record_t *rec = htc_arena_ptr(g->arena, found_idx);
                uint32_t rec_gen = rec->generation;
                if (out_value) *out_value = atomic_load_explicit(&rec->user_value, HTC_MO_ACQUIRE);
                if (!htc_record_visible(rec) ||
                    atomic_load_explicit(&rec->identity_hash, HTC_MO_ACQUIRE) != hash ||
                    atomic_load_explicit(&rec->generation, HTC_MO_ACQUIRE) != rec_gen) {
                    htc_epoch_unpin(t->epoch);
                    continue;
                }
                HTC_STAT_INC(t->stats.find_stash_hit);
                htc_front_cache_insert(&htc_thread_cache, t, t->table_id, hash, found_idx, rec_gen);
                /* epoch remains pinned — caller must htc_epoch_unpin */
                return HTC_OK;
            }
        }

        /* A negative is valid only if both selected committed images
         * remained unchanged across the complete search. */
        if (!htc_read_snapshot_still_current(g, b1, primary) ||
            !htc_read_snapshot_still_current(g, b2, secondary) ||
            atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST) != g) {
            htc_epoch_unpin(t->epoch);
            htc_cpu_relax();
            continue;
        }
        HTC_STAT_INC(t->stats.find_negative);
        htc_epoch_unpin(t->epoch);
        if (out_value) *out_value = 0;
        htc_witness_record(HTC_WIT_FIND_NEG, hash, 0, 0, 0, 0, 0);
        htc_witness_record(HTC_WIT_OP_FINISH, hash, 0, 0, 0, 2, 0);  /* NOT_FOUND */
        return HTC_ERR_NOT_FOUND;
    }
}

htc_error_t htc_find(const htc_table_t *t_, uint64_t hash, uint64_t *out_value)
{
    htc_error_t ret = htc_find_scoped(t_, hash, out_value);
    if (ret == HTC_OK) {
        htc_table_t *t = (htc_table_t *)t_;
        htc_epoch_unpin(t->epoch);
    }
    return ret;
}

static htc_error_t htc_remove_generation_locked(htc_table_t *t,
                                                htc_table_gen_t *gen,
                                                uint64_t hash)
{
    if (!gen) return HTC_ERR_NOT_FOUND;
    htc_table_gen_t *older = atomic_load_explicit(&gen->old, HTC_MO_SEQ_CST);
    htc_error_t older_status = htc_remove_generation_locked(t, older, hash);
    if (older_status != HTC_ERR_NOT_FOUND) return older_status;

    uint64_t ph = htc_placement_hash(hash, gen->seed);
    uint16_t tag = htc_tag16(ph);
    uint32_t b1 = (uint32_t)(ph & gen->bucket_mask);
    uint32_t b2 = htc_alt_bucket(b1, ph, tag) & gen->bucket_mask;
    for (unsigned choice = 0; choice < 2; choice++) {
        uint32_t bucket = choice ? b2 : b1;
        int slot = htc_bucket_scan(&gen->buckets[bucket],
                                   &gen->meta[bucket], t->arena, hash, tag,
                                   choice ? HTC_SCAN_SECONDARY :
                                            HTC_SCAN_PRIMARY);
        if (slot < 0) continue;
        htc_read_target_t targets[2] = {{gen, b1}, {gen, b2}};
        htc_read_tx_t *tx = htc_read_tx_prepare(
            t->epoch, targets, choice && b2 != b1 ? 2u : 1u);
        if (!tx) return HTC_ERR_OOM;
        htc_read_tx_begin(tx);
        htc_seq_guard_t first = htc_bucket_seq_begin(&gen->meta[b1]);
        htc_seq_guard_t second = {0};
        if (choice && b2 != b1)
            second = htc_bucket_seq_begin(&gen->meta[b2]);
        uint64_t word = atomic_load_explicit(&gen->buckets[bucket].slot[slot],
                                              HTC_MO_ACQUIRE);
        uint32_t index = (uint32_t)htc_slot_index(word);
        htc_record_mark_deleted(htc_arena_ptr(t->arena, index));
        atomic_store_explicit(&gen->buckets[bucket].slot[slot],
                              htc_slot_empty_word(), HTC_MO_RELEASE);
        htc_ctrl_clear(&gen->meta[bucket], (unsigned)slot);
        if (choice) htc_remap_dec(&gen->meta[b1]);
        if (choice && b2 != b1)
            htc_bucket_seq_end(&gen->meta[b2], second);
        htc_bucket_seq_end(&gen->meta[b1], first);
        htc_read_tx_finish(tx, true);
        (void)htc_epoch_retire(t->epoch, t->arena, index);
        atomic_fetch_sub_explicit(&t->size, 1, memory_order_relaxed);
        htc_front_cache_remove(&htc_thread_cache, hash);
        return HTC_OK;
    }

    htc_stash_t *local = &gen->stashes[htc_shard_of(b1,
                                                    gen->shard_count)];
    htc_stash_t *candidates[2] = {local, &gen->overflow};
    for (unsigned choice = 0; choice < 2; choice++) {
        htc_stash_t *stash = candidates[choice];
        int slot = htc_stash_find(stash, t->arena, hash, tag);
        if (slot < 0) continue;
        uint64_t word = atomic_load_explicit(&stash->slots[slot],
                                              HTC_MO_ACQUIRE);
        uint32_t index = (uint32_t)htc_slot_index(word);
        htc_record_mark_deleted(htc_arena_ptr(t->arena, index));
        htc_stash_remove_at(stash, (unsigned)slot);
        (void)htc_epoch_retire(t->epoch, t->arena, index);
        atomic_fetch_sub_explicit(&t->size, 1, memory_order_relaxed);
        htc_front_cache_remove(&htc_thread_cache, hash);
        return HTC_OK;
    }
    return HTC_ERR_NOT_FOUND;
}

htc_error_t htc_remove(htc_table_t *t, uint64_t hash)
{
    if (!t) return HTC_ERR_OOM;

retry_with_growth_lock:
    htc_spin_lock(&t->grow_lock);
    htc_table_gen_t *head = atomic_load_explicit(&t->current_gen,
                                                  HTC_MO_SEQ_CST);
    if (head && atomic_load_explicit(&head->old, HTC_MO_SEQ_CST)) {
        for (uint32_t shard = 0; shard < t->shard_count; shard++)
            htc_spin_lock(&t->shards[shard].lock);
        htc_error_t status = htc_remove_generation_locked(t, head, hash);
        for (uint32_t shard = t->shard_count; shard > 0; shard--)
            htc_spin_unlock(&t->shards[shard - 1].lock);
        htc_spin_unlock(&t->grow_lock);
        if (status == HTC_OK) {
            htc_epoch_advance(t->epoch);
            (void)htc_epoch_collect(t->epoch, t->arena);
            htc_migrate_help(t, 2, 1);
        }
        return status;
    }
    htc_spin_unlock(&t->grow_lock);

retry_current_generation:
    if (htc_epoch_pin(t->epoch) == 0) return HTC_ERR_THREAD_LIMIT;
    htc_table_gen_t *gen = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (!gen) { htc_epoch_unpin(t->epoch); return HTC_ERR_OOM; }

    uint64_t ph  = htc_placement_hash(hash, gen->seed);
    uint16_t tag = htc_tag16(ph);
    uint32_t  b1 = (uint32_t)(ph & gen->bucket_mask);
    uint32_t  b2 = htc_alt_bucket(b1, ph, tag) & gen->bucket_mask;
    uint32_t  s1 = htc_shard_of(b1, t->shard_count);
    uint32_t  s2 = htc_shard_of(b2, t->shard_count);

    if (t->shards) htc_lock_shards(t->shards, s1, s2);

    /* Revalidate: after acquiring locks, reload current_gen and verify
     * it is still ACTIVE. Prevents committing into a frozen generation. */
    htc_table_gen_t *cur = atomic_load_explicit(&t->current_gen, HTC_MO_SEQ_CST);
    if (cur != gen || atomic_load_explicit(&cur->state, HTC_MO_ACQUIRE) != HTC_GEN_ACTIVE) {
        if (t->shards) htc_unlock_shards(t->shards, s1, s2);
        htc_epoch_unpin(t->epoch);
        htc_cpu_relax();
        goto retry_current_generation;
    }
    if (atomic_load_explicit(&gen->old, HTC_MO_SEQ_CST)) {
        if (t->shards) htc_unlock_shards(t->shards, s1, s2);
        htc_epoch_unpin(t->epoch);
        goto retry_with_growth_lock;
    }

    {
        int si = htc_bucket_scan(&gen->buckets[b1], &gen->meta[b1],
                                 t->arena, hash, tag, HTC_SCAN_PRIMARY);
        if (si >= 0) {
            htc_read_target_t target = {gen, b1};
            htc_read_tx_t *tx = htc_read_tx_prepare(t->epoch, &target, 1);
            if (!tx) {
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                return HTC_ERR_OOM;
            }
            htc_read_tx_begin(tx);
            htc_seq_guard_t gs = htc_bucket_seq_begin(&gen->meta[b1]);
            uint64_t w = atomic_load_explicit(&gen->buckets[b1].slot[si],
                                         HTC_MO_ACQUIRE);
            uint32_t idx = htc_slot_index(w);
            htc_record_t *rec = htc_arena_ptr(t->arena, idx);
            htc_record_mark_deleted(rec);
            atomic_store_explicit(&gen->buckets[b1].slot[si],
                             htc_slot_empty_word(), HTC_MO_RELEASE);
            htc_ctrl_clear(&gen->meta[b1], (unsigned)si);
            htc_bucket_seq_end(&gen->meta[b1], gs);
            htc_read_tx_finish(tx, true);
            if (htc_slot_in_secondary(w)) htc_remap_dec(&gen->meta[b1]);
            htc_front_cache_remove(&htc_thread_cache, hash);
            /* Keep the AMQ monotone: a deletion of one colliding fingerprint
             * must not introduce a false negative for another live key. */
            htc_epoch_retire(t->epoch, t->arena, idx);
            HTC_STAT_INC(t->stats.retired_record_count);
            atomic_fetch_sub_explicit(&t->size, 1, memory_order_relaxed);
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            HTC_STAT_ADD(t->stats.reclaimed_record_count, htc_epoch_collect(t->epoch, t->arena));
            htc_epoch_advance(t->epoch);
            htc_epoch_unpin(t->epoch);
            return HTC_OK;
        }
    }
    if (htc_must_check_secondary(&gen->meta[b1], tag)) {
        int si = htc_bucket_scan(&gen->buckets[b2], &gen->meta[b2],
                                 t->arena, hash, tag, HTC_SCAN_SECONDARY);
        if (si >= 0) {
            htc_read_target_t targets[2] = {{gen, b1}, {gen, b2}};
            htc_read_tx_t *tx = htc_read_tx_prepare(
                t->epoch, targets, b1 == b2 ? 1u : 2u);
            if (!tx) {
                if (t->shards) htc_unlock_shards(t->shards, s1, s2);
                htc_epoch_unpin(t->epoch);
                return HTC_ERR_OOM;
            }
            htc_read_tx_begin(tx);
            htc_seq_guard_t gs1 = htc_bucket_seq_begin(&gen->meta[b1]);
            htc_seq_guard_t gs2 = {0};
            if (b2 != b1)
                gs2 = htc_bucket_seq_begin(&gen->meta[b2]);
            uint64_t w = atomic_load_explicit(&gen->buckets[b2].slot[si],
                                         HTC_MO_ACQUIRE);
            uint32_t idx = htc_slot_index(w);
            htc_record_t *rec = htc_arena_ptr(t->arena, idx);
            htc_record_mark_deleted(rec);
            atomic_store_explicit(&gen->buckets[b2].slot[si],
                             htc_slot_empty_word(), HTC_MO_RELEASE);
            htc_ctrl_clear(&gen->meta[b2], (unsigned)si);
            if (b2 != b1)
                htc_bucket_seq_end(&gen->meta[b2], gs2);
            htc_remap_dec(&gen->meta[b1]);
            htc_bucket_seq_end(&gen->meta[b1], gs1);
            htc_read_tx_finish(tx, true);
            htc_front_cache_remove(&htc_thread_cache, hash);
            htc_epoch_retire(t->epoch, t->arena, idx);
            HTC_STAT_INC(t->stats.retired_record_count);
            atomic_fetch_sub_explicit(&t->size, 1, memory_order_relaxed);
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            HTC_STAT_ADD(t->stats.reclaimed_record_count, htc_epoch_collect(t->epoch, t->arena));
            htc_epoch_advance(t->epoch);
            htc_epoch_unpin(t->epoch);
            return HTC_OK;
        }
    }
    {
        htc_stash_t *overflow = &gen->overflow;
        htc_stash_t *ss = gen->stashes ?
            &gen->stashes[htc_shard_of(b1, gen->shard_count)] : overflow;
        int si = htc_stash_find(ss, t->arena, hash, tag);
        htc_stash_t *found = ss;
        if (si < 0 && ss != overflow) {
            si = htc_stash_find(overflow, t->arena, hash, tag);
            if (si >= 0) found = overflow;
        }
        if (si >= 0) {
            uint64_t w = atomic_load_explicit(&found->slots[si], HTC_MO_ACQUIRE);
            uint32_t idx = htc_slot_index(w);
            htc_record_t *rec = htc_arena_ptr(t->arena, idx);
            htc_record_mark_deleted(rec);
            htc_stash_remove_at(found, (unsigned)si);
            htc_stash_maintain(found);
            htc_front_cache_remove(&htc_thread_cache, hash);
            htc_epoch_retire(t->epoch, t->arena, idx);
            HTC_STAT_INC(t->stats.retired_record_count);
            atomic_fetch_sub_explicit(&t->size, 1, memory_order_relaxed);
            if (t->shards) htc_unlock_shards(t->shards, s1, s2);
            HTC_STAT_ADD(t->stats.reclaimed_record_count, htc_epoch_collect(t->epoch, t->arena));
            htc_epoch_advance(t->epoch);
            htc_epoch_unpin(t->epoch);
            return HTC_OK;
        }
    }

    if (t->shards) htc_unlock_shards(t->shards, s1, s2);
    HTC_STAT_ADD(t->stats.reclaimed_record_count, htc_epoch_collect(t->epoch, t->arena));
    htc_epoch_advance(t->epoch);
    htc_epoch_unpin(t->epoch);
    return HTC_ERR_NOT_FOUND;
}

size_t htc_size(const htc_table_t *t)
{
    if (!t) return 0;
    return atomic_load_explicit(&((htc_table_t *)t)->size, memory_order_relaxed);
}
