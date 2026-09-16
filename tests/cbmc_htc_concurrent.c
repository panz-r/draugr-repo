/**
 * cbmc_htc_concurrent.c — Tiny two-thread concurrency CBMC model (Battery 26 Q20).
 *
 * Insert and find each take one model step. Removal marks a record deleted
 * and clears its saved slot in separate steps. A reader can run before,
 * between or after these steps. The model omits migration and remap metadata.
 *
 * Verification properties:
 *   - insert(H) || find(H): every possible outcome has legal linearization
 *   - remove(H) || find(H): find never returns DELETED
 *   - insert(H) || insert(H): never two live copies
 *
 * Run through CTest with -R '^cbmc_htc_concurrent$'.
 */

#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#ifdef __CBMC__
extern unsigned nondet_uint(void);
#else
#include <stdatomic.h>
#endif

/* ─── Tiny config ─────────────────────────────────────────────── */
#define BUCKET_SLOTS   2
#define NUM_BUCKETS    2
#define STASH_MAX      1
#define MAX_RECORDS    5

#define ST_EMPTY   0
#define ST_LIVE    3

#define SLOT_INDEX_MASK  0x000000FFFFFFFFFFULL
#define SLOT_TAG_SHIFT   40
#define SLOT_STATE_SHIFT 56
#define SLOT_SEC_MASK    0x0800000000000000ULL

/* ─── Shared state ────────────────────────────────────────────── */
typedef struct {
    uint64_t slots[BUCKET_SLOTS];
} bucket_t;

static bucket_t buckets[NUM_BUCKETS];
static uint64_t stash[STASH_MAX];
static uint64_t id_hash[MAX_RECORDS];  /* 0 = unused */
static uint64_t rec_flags[MAX_RECORDS]; /* 0 = LIVE, 1 = DELETED */
static int used = 0;

static uint32_t primary(uint64_t h) { return (uint32_t)(h % NUM_BUCKETS); }
static uint32_t alt_bucket(uint32_t b, uint64_t h) {
    return (b ^ (uint32_t)(h >> 16)) % NUM_BUCKETS;
}
static uint16_t tag16(uint64_t h) { return (uint16_t)((h >> 32) ^ (h >> 48)); }

static bool slot_empty(uint64_t w) { return (w >> SLOT_STATE_SHIFT) == ST_EMPTY; }
static bool slot_live(uint64_t w) { return (w >> SLOT_STATE_SHIFT) == ST_LIVE; }
static uint64_t slot_idx(uint64_t w) { return w & SLOT_INDEX_MASK; }
static uint16_t slot_tag(uint64_t w) { return (uint16_t)((w >> SLOT_TAG_SHIFT) & 0xFFFF); }
static bool slot_in_sec(uint64_t w) { return (w & SLOT_SEC_MASK) != 0; }
static uint64_t make_slot(uint64_t idx, uint16_t tag, bool sec) {
    return (idx & SLOT_INDEX_MASK)
         | ((uint64_t)tag << SLOT_TAG_SHIFT)
         | ((uint64_t)ST_LIVE << SLOT_STATE_SHIFT)
         | (sec ? SLOT_SEC_MASK : 0);
}

static int alloc_rec(uint64_t h) {
    if (used >= MAX_RECORDS) return -1;
    int i = used++;
    id_hash[i] = h;
    rec_flags[i] = 0;
    return i;
}

/* ─── Sequential full scan find ───────────────────────────────── */
static int scan_find(uint64_t h, uint64_t *v) {
    uint16_t tag = tag16(h);
    uint32_t p = primary(h), s = alt_bucket(p, h);
    for (unsigned i = 0; i < BUCKET_SLOTS; i++) {
        uint64_t w = buckets[p].slots[i];
        if (!slot_live(w) || slot_tag(w) != tag || slot_in_sec(w)) continue;
        int idx = slot_idx(w);
        if (idx < MAX_RECORDS && id_hash[idx] == h && rec_flags[idx] == 0) {
            *v = h; return 0;
        }
    }
    for (unsigned i = 0; i < BUCKET_SLOTS; i++) {
        uint64_t w = buckets[s].slots[i];
        if (!slot_live(w) || slot_tag(w) != tag || !slot_in_sec(w)) continue;
        int idx = slot_idx(w);
        if (idx < MAX_RECORDS && id_hash[idx] == h && rec_flags[idx] == 0) {
            *v = h; return 0;
        }
    }
    for (unsigned i = 0; i < STASH_MAX; i++) {
        uint64_t w = stash[i];
        if (!slot_live(w) || slot_tag(w) != tag) continue;
        int idx = slot_idx(w);
        if (idx < MAX_RECORDS && id_hash[idx] == h && rec_flags[idx] == 0) {
            *v = h; return 0;
        }
    }
    return 2; /* NOT_FOUND */
}

static void lock_acquire(void);
static void lock_release(void);

/* Thread states */
#define T_IDLE   0
#define T_INSERT 1
#define T_REMOVE 2
#define T_FIND   3

/* The only removal race pairs one writer with a read-only find. */
static uint64_t *pending_slot;

/* Per-thread state */
static int op[2];        /* operation type (T_INSERT/T_REMOVE/T_FIND) */
static uint64_t op_h[2]; /* hash for current operation */
static int op_r[2];      /* result of current operation */

/* Non-interleaved atomic helper: run one step of thread tid.
 * Returns 1 if thread has more work, 0 if done. */
static int thread_step(int tid) {
    if (op[tid] == T_IDLE) return 0;

    if (op[tid] == T_INSERT) {
        uint64_t h = op_h[tid];
        /* Lock and check for duplicate */
        lock_acquire();
        /* A concurrent thread may have published the same hash */
        uint64_t out;
        if (scan_find(h, &out) == 0) {
            lock_release();
            op_r[tid] = 1; /* DUPLICATE */
            op[tid] = T_IDLE;
            return 0;
        }
        /* Allocate record */
        uint16_t tag = tag16(h);
        uint32_t p = primary(h), s = alt_bucket(p, h);
        int idx = alloc_rec(h);
        if (idx < 0) { lock_release(); op_r[tid] = 3; op[tid] = T_IDLE; return 0; }
        /* Try primary */
        for (unsigned i = 0; i < BUCKET_SLOTS; i++) {
            if (slot_empty(buckets[p].slots[i])) {
                buckets[p].slots[i] = make_slot(idx, tag, false);
                lock_release();
                op_r[tid] = 0; op[tid] = T_IDLE; return 0;
            }
        }
        /* Try secondary */
        for (unsigned i = 0; i < BUCKET_SLOTS; i++) {
            if (slot_empty(buckets[s].slots[i])) {
                buckets[s].slots[i] = make_slot(idx, tag, true);
                lock_release();
                op_r[tid] = 0; op[tid] = T_IDLE; return 0;
            }
        }
        /* Try stash */
        for (unsigned i = 0; i < STASH_MAX; i++) {
            if (slot_empty(stash[i])) {
                stash[i] = make_slot(idx, tag, false);
                lock_release();
                op_r[tid] = 0; op[tid] = T_IDLE; return 0;
            }
        }
        /* All slots full — clean up the allocated record and return PATHOLOGICAL */
        rec_flags[idx] = 1;  /* mark allocated-but-unpublished record as dead */
        lock_release();
        op_r[tid] = 4; op[tid] = T_IDLE; return 0;
    }

    if (op[tid] == T_REMOVE) {
        if (pending_slot) {
            /* The live-record search must not be repeated after deletion. */
            assert(slot_live(*pending_slot));
            assert(rec_flags[slot_idx(*pending_slot)] == 1);
            *pending_slot = 0;
            pending_slot = NULL;
            lock_release();
            op_r[tid] = 0;
            op[tid] = T_IDLE;
            return 0;
        }
        lock_acquire();
        uint64_t h = op_h[tid];
        uint16_t tag = tag16(h);
        uint32_t p = primary(h), s = alt_bucket(p, h);
        int found_idx = -1;
        int found_slot_type = -1; /* 0=primary, 1=secondary, 2=stash */
        unsigned found_i = 0;

        /* Locate the live record once while holding the writer lock. */
        for (unsigned i = 0; i < BUCKET_SLOTS && found_idx < 0; i++) {
            uint64_t w = buckets[p].slots[i];
            if (!slot_live(w) || slot_tag(w) != tag || slot_in_sec(w)) continue;
            int idx = slot_idx(w);
            if (idx < MAX_RECORDS && id_hash[idx] == h && rec_flags[idx] == 0) {
                found_idx = idx; found_slot_type = 0; found_i = i;
            }
        }
        for (unsigned i = 0; i < BUCKET_SLOTS && found_idx < 0; i++) {
            uint64_t w = buckets[s].slots[i];
            if (!slot_live(w) || slot_tag(w) != tag || !slot_in_sec(w)) continue;
            int idx = slot_idx(w);
            if (idx < MAX_RECORDS && id_hash[idx] == h && rec_flags[idx] == 0) {
                found_idx = idx; found_slot_type = 1; found_i = i;
            }
        }
        for (unsigned i = 0; i < STASH_MAX && found_idx < 0; i++) {
            uint64_t w = stash[i];
            if (!slot_live(w) || slot_tag(w) != tag) continue;
            int idx = slot_idx(w);
            if (idx < MAX_RECORDS && id_hash[idx] == h && rec_flags[idx] == 0) {
                found_idx = idx; found_slot_type = 2; found_i = i;
            }
        }

        if (found_idx < 0) {
            lock_release();
            op_r[tid] = 2; op[tid] = T_IDLE; return 0; /* NOT_FOUND */
        }

        pending_slot = found_slot_type == 0 ? &buckets[p].slots[found_i] :
                       found_slot_type == 1 ? &buckets[s].slots[found_i] :
                                              &stash[found_i];
        rec_flags[found_idx] = 1;
        return 1;
    }

    if (op[tid] == T_FIND) {
        uint64_t out = 0;
        op_r[tid] = scan_find(op_h[tid], &out);
        op[tid] = T_IDLE;
        return 0;
    }

    return 0;
}

/* ─── Simple spinlock using CBMC-compatible atomics ───────────── */
#ifdef __CBMC__
static int global_lock = 0;
#else
static _Atomic int global_lock = 0;
#endif

static void lock_acquire(void) {
#ifdef __CBMC__
    /* Model steps are indivisible and no second writer races a removal. */
    assert(global_lock == 0);
    global_lock = 1;
#else
    while (atomic_exchange_explicit(&global_lock, 1, memory_order_acquire))
        ;
#endif
}

static void lock_release(void) {
#ifdef __CBMC__
    global_lock = 0;
#else
    atomic_store_explicit(&global_lock, 0, memory_order_release);
#endif
}

#ifdef __CBMC__
/* Skipping idle picks preserves every order of observable steps. Each race
 * needs at most three active steps (two for removal, one for find). Check
 * the abstract state independently of the physical scan at each find. */
static void schedule(bool present) {
    op_r[0] = op_r[1] = -1;
    for (int step = 0; step < 3; step++) {
        if (op[0] == T_IDLE && op[1] == T_IDLE) break;
        unsigned tid = op[0] == T_IDLE ? 1u :
                       op[1] == T_IDLE ? 0u : nondet_uint() % 2u;
        int action = op[tid];
        thread_step(tid);
        if (action == T_FIND) {
            __CPROVER_assert(op_r[tid] == (present ? 0 : 2),
                             "find observes the scheduled membership");
        } else if (action == T_INSERT) {
            present = true;
        } else if (action == T_REMOVE) {
            present = false;
        }
    }
    assert(op[0] == T_IDLE && op[1] == T_IDLE);
    assert(!pending_slot && !global_lock);
}

/* ─── Utility: count live copies of a hash ────────────────────── */
static int count_live(uint64_t h) {
    int n = 0;
    for (int i = 0; i < used; i++)
        if (id_hash[i] == h && rec_flags[i] == 0) n++;
    return n;
}

static void reset_model(void) {
    memset(buckets, 0, sizeof(buckets));
    memset(stash, 0, sizeof(stash));
    memset(id_hash, 0, sizeof(id_hash));
    memset(rec_flags, 0, sizeof(rec_flags));
    used = 0;
    op[0] = op[1] = T_IDLE;
}

int main(void) {
    const uint64_t h1 = 10, h2 = 20;
    reset_model();
    op[0] = T_INSERT; op_h[0] = h1;
    op[1] = T_FIND;   op_h[1] = h1;
    schedule(false);
    assert(op_r[0] == 0 && used == 1 && count_live(h1) == 1);

    /* Reuse the completed insert. Find has no side effects on the table. */
    op[0] = T_REMOVE; op_h[0] = h1;
    op[1] = T_FIND;   op_h[1] = h1;
    schedule(true);
    assert(op_r[0] == 0 && count_live(h1) == 0);
    for (unsigned b = 0; b < NUM_BUCKETS; b++)
        for (unsigned i = 0; i < BUCKET_SLOTS; i++)
            assert(slot_empty(buckets[b].slots[i]));
    for (unsigned i = 0; i < STASH_MAX; i++) assert(slot_empty(stash[i]));

    reset_model();
    op[0] = T_INSERT; op_h[0] = h1;
    op[1] = T_INSERT; op_h[1] = h1;
    schedule(false);
    assert((op_r[0] == 0 && op_r[1] == 1) ||
           (op_r[0] == 1 && op_r[1] == 0));
    assert(count_live(h1) == 1);

    reset_model();
    op[0] = T_INSERT; op_h[0] = h1;
    op[1] = T_INSERT; op_h[1] = h2;
    schedule(false);
    assert(op_r[0] == 0 && op_r[1] == 0);
    assert(count_live(h1) == 1 && count_live(h2) == 1);
    return 0;
}
#else
int main(void) { return 0; }
#endif
