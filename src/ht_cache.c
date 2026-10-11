#include "draugr/ht_cache_internal.h"
#ifndef DRAUGR_USE_MALLOC
#include "draugr/arena.h"
#endif
#include <stdlib.h>
#include <string.h>

/* LRU helpers */
void lru_add_head(ht_cache_t *c, uint32_t idx) {
    c->lru_prev[idx] = NONE;
    c->lru_next[idx] = c->lru_head;
    if (c->lru_head != NONE)
        c->lru_prev[c->lru_head] = idx;
    c->lru_head = idx;
    if (c->lru_tail == NONE)
        c->lru_tail = idx;
}

void lru_remove(ht_cache_t *c, uint32_t idx) {
    uint32_t prev = c->lru_prev[idx];
    uint32_t next = c->lru_next[idx];
    if (prev != NONE) c->lru_next[prev] = next;
    else              c->lru_head = next;
    if (next != NONE) c->lru_prev[next] = prev;
    else              c->lru_tail = prev;
    c->lru_prev[idx] = NONE;
    c->lru_next[idx] = NONE;
}

void lru_promote(ht_cache_t *c, uint32_t idx) {
    if (c->lru_head == idx) return;
    lru_remove(c, idx);
    lru_add_head(c, idx);
}

/* Get entry pointer from index */
static void *entry_at(const ht_cache_t *c, uint32_t idx) {
    return c->entries + (size_t)idx * c->entry_size;
}

/* Get index from entry pointer */
static uint32_t entry_index(const ht_cache_t *c, const void *entry) {
    const uint8_t *p = (const uint8_t *)entry;
    const uint8_t *end = c->entries + c->capacity * c->entry_size;
    if (p < c->entries || p >= end) return NONE;
    size_t offset = p - c->entries;
    size_t idx = offset / c->entry_size;
    if (idx >= c->capacity) return NONE;
    return (uint32_t)idx;
}

/* Internal scan context for ht_cache_get */
typedef struct {
    ht_cache_t    *cache;
    const void    *key;
    size_t         key_len;
    uint32_t       matched_idx;
} get_scan_ctx_t;

/* Bare callback for ht_cache_get: uses eq_fn to match */
static bool get_scan_cb(uint32_t val, void *ctx) {
    get_scan_ctx_t *s = ctx;
    ht_cache_t *c = s->cache;
    if (val >= c->capacity) return true;
    void *entry = entry_at(c, val);
    if (!c->live[val]) return true;
    if (c->eq_fn) {
        if (c->eq_fn(s->key, s->key_len, entry, c->entry_size, c->user_ctx)) {
            s->matched_idx = val;
            return false;
        }
    } else {
        /* No eq_fn: first hash match wins */
        s->matched_idx = val;
        return false;
    }
    return true;
}

/* Internal scan context for ht_cache_find */
typedef struct {
    ht_cache_t     *cache;
    ht_cache_scan_fn user_scan;
    void           *user_ctx;
    uint32_t        matched_idx;
    bool            found;
} find_scan_ctx_t;

/* Bare callback for ht_cache_find: wraps user's scan_fn */
static bool find_scan_cb(uint32_t val, void *ctx) {
    find_scan_ctx_t *s = ctx;
    ht_cache_t *c = s->cache;
    if (val >= c->capacity) return true;
    if (!c->live[val]) return true;
    void *entry = entry_at(c, val);
    if (!s->user_scan(entry, s->user_ctx)) {
        s->matched_idx = val;
        s->found = true;
        return false;
    }
    return true;
}

/* Internal scan context for ht_cache_remove */
typedef struct {
    ht_cache_t    *cache;
    const void    *key;
    size_t         key_len;
    uint32_t       matched_idx;
} remove_scan_ctx_t;

static bool remove_scan_cb(uint32_t val, void *ctx) {
    remove_scan_ctx_t *s = ctx;
    ht_cache_t *c = s->cache;
    if (val >= c->capacity) return true;
    void *entry = entry_at(c, val);
    if (!c->live[val]) return true;
    if (c->eq_fn) {
        if (c->eq_fn(s->key, s->key_len, entry, c->entry_size, c->user_ctx)) {
            s->matched_idx = val;
            return false;
        }
    } else {
        s->matched_idx = val;
        return false;
    }
    return true;
}

static bool cache_region(size_t *total, size_t count, size_t width,
                         size_t alignment, size_t *offset) {
    if (count > SIZE_MAX / width || *total > SIZE_MAX - (alignment - 1))
        return false;
    size_t start = (*total + alignment - 1) & ~(alignment - 1);
    size_t bytes = count * width;
    if (bytes > SIZE_MAX - start) return false;
    *offset = start;
    *total = start + bytes;
    return true;
}

ht_cache_t *ht_cache_create(const ht_cache_config_t *cfg) {
    return ht_cache_create_with_arena(cfg, NULL);
}

ht_cache_t *ht_cache_create_with_arena(const ht_cache_config_t *cfg, struct arena *arena) {
 if (!cfg || cfg->capacity == 0 || cfg->entry_size == 0 || !cfg->hash_fn ||
     cfg->capacity > (size_t)HT_BARE_MAX_CAPACITY / 2)
  return NULL;

 void *alloc = (void *)arena;

 ht_cache_t *c = calloc(1, sizeof(*c));
 if (!c) return NULL;
 c->allocator = alloc;

 c->capacity = cfg->capacity;
 c->entry_size = cfg->entry_size;
 c->hash_fn = cfg->hash_fn;
 c->eq_fn = cfg->eq_fn;
 c->user_ctx = cfg->user_ctx;
 c->lru_head = NONE;
 c->lru_tail = NONE;

 size_t cap = cfg->capacity;
 size_t block_sz = 0;
 size_t off_entries, off_hashes, off_live, off_lru_prev, off_lru_next, off_free_stack;
 if (!cache_region(&block_sz, cap, cfg->entry_size, 1, &off_entries) ||
     !cache_region(&block_sz, cap, sizeof(uint64_t), 8, &off_hashes) ||
     !cache_region(&block_sz, cap, 1, 8, &off_live) ||
     !cache_region(&block_sz, cap, sizeof(uint32_t), 4, &off_lru_prev) ||
     !cache_region(&block_sz, cap, sizeof(uint32_t), 4, &off_lru_next) ||
     !cache_region(&block_sz, cap, sizeof(uint32_t), 4, &off_free_stack)) {
     free(c);
     return NULL;
 }

 c->cache_block = DRAUGR_CALLOC(alloc, 1, block_sz);
 if (!c->cache_block) { free(c); return NULL; }
 c->block_sz = block_sz;

 c->entries    = c->cache_block + off_entries;
 c->hashes     = (uint64_t *)(c->cache_block + off_hashes);
 c->live       = c->cache_block + off_live;
 c->lru_prev   = (uint32_t *)(c->cache_block + off_lru_prev);
 c->lru_next   = (uint32_t *)(c->cache_block + off_lru_next);
 c->free_stack = (uint32_t *)(c->cache_block + off_free_stack);

 for (size_t i = 0; i < cap; i++) {
  c->lru_prev[i] = NONE;
  c->lru_next[i] = NONE;
  c->free_stack[i] = (uint32_t)(cap - 1 - i);
 }
 c->free_top = cap;

 /* Bare table at ~2x capacity for tombstone headroom */
 size_t bare_cap;
 if (cap > SIZE_MAX / 2) bare_cap = SIZE_MAX;
 else bare_cap = next_pow2(cap * 2);
 if (bare_cap < 64) bare_cap = 64;

 ht_config_t bare_cfg = {
 .initial_capacity = bare_cap,
 .max_load_factor = 0.75,
 .min_load_factor = 0,
 };
 c->bare = ht_bare_create(&bare_cfg, arena);
 if (!c->bare) { DRAUGR_FREE(alloc, c->cache_block, block_sz); free(c); return NULL; }

 return c;
}

void ht_cache_destroy(ht_cache_t *c) {
 if (!c) return;
 ht_bare_destroy(c->bare);
 DRAUGR_FREE(c->allocator, c->cache_block, c->block_sz);
 free(c);
}

void ht_cache_clear(ht_cache_t *c) {
    if (!c) return;
    ht_bare_clear(c->bare);
    size_t cap = c->capacity;
    memset(c->live, 0, cap);
    memset(c->hashes, 0, cap * sizeof(uint64_t));
    c->size = 0;
    c->lru_head = NONE;
    c->lru_tail = NONE;
    for (size_t i = 0; i < cap; i++) {
        c->lru_prev[i] = NONE;
        c->lru_next[i] = NONE;
        c->free_stack[i] = (uint32_t)(cap - 1 - i);
    }
    c->free_top = cap;
}

void *ht_cache_put(ht_cache_t *c, const void *entry_data, size_t entry_size) {
    if (!c || !entry_data) return NULL;
    if (entry_size != c->entry_size) return NULL;

    uint64_t hash = c->hash_fn(entry_data, entry_size, c->user_ctx);
    if (c->free_top == 0) {
        uint32_t slot = c->lru_tail;
        /* Keep the incumbent and LRU links until the new mapping is secured.
         * Insertion does not inspect payloads, so a transient second mapping
         * may name the same slot under the cache's external synchronization. */
        if (!ht_bare_insert(c->bare, hash, slot)) return NULL;
        if (!ht_bare_remove_val(c->bare, c->hashes[slot], slot)) {
            (void)ht_bare_remove_val(c->bare, hash, slot);
            return NULL;
        }
        void *dst = entry_at(c, slot);
        memmove(dst, entry_data, entry_size);
        c->hashes[slot] = hash;
        lru_remove(c, slot);
        lru_add_head(c, slot);
        return dst;
    }

    uint32_t slot = c->free_stack[--c->free_top];
    void *dst = entry_at(c, slot);
    memcpy(dst, entry_data, entry_size);

    c->hashes[slot] = hash;

    if (!ht_bare_insert(c->bare, hash, slot)) {
        c->hashes[slot] = 0;
        c->free_stack[c->free_top++] = slot;
        return NULL;
    }

    c->live[slot] = 1;
    lru_add_head(c, slot);
    c->size++;
    return dst;
}

void *ht_cache_get(ht_cache_t *c, const void *key, size_t key_len) {
    if (!c || !key) return NULL;

    uint64_t hash = c->hash_fn(key, key_len, c->user_ctx);

    get_scan_ctx_t ctx = {
        .cache = c,
        .key = key,
        .key_len = key_len,
        .matched_idx = NONE,
    };
    ht_bare_find_all(c->bare, hash, get_scan_cb, &ctx);

    if (ctx.matched_idx == NONE) return NULL;
    lru_promote(c, ctx.matched_idx);
    return entry_at(c, ctx.matched_idx);
}

void *ht_cache_find(ht_cache_t *c, uint64_t hash,
                    ht_cache_scan_fn scan_fn, void *scan_ctx) {
    if (!c || !scan_fn) return NULL;
    (void)scan_ctx;

    find_scan_ctx_t ctx = {
        .cache = c,
        .user_scan = scan_fn,
        .user_ctx = scan_ctx,
        .matched_idx = NONE,
        .found = false,
    };
    ht_bare_find_all(c->bare, hash, find_scan_cb, &ctx);

    if (!ctx.found) return NULL;
    return entry_at(c, ctx.matched_idx);
}

void ht_cache_promote(ht_cache_t *c, void *entry) {
    if (!c || !entry) return;
    uint32_t idx = entry_index(c, entry);
    if (idx >= c->capacity || !c->live[idx]) return;
    lru_promote(c, idx);
}

bool ht_cache_remove(ht_cache_t *c, const void *key, size_t key_len) {
    if (!c || !key) return false;

    uint64_t hash = c->hash_fn(key, key_len, c->user_ctx);

    remove_scan_ctx_t ctx = {
        .cache = c,
        .key = key,
        .key_len = key_len,
        .matched_idx = NONE,
    };
    ht_bare_find_all(c->bare, hash, remove_scan_cb, &ctx);

    if (ctx.matched_idx == NONE) return false;

    c->live[ctx.matched_idx] = 0;
    if (!ht_bare_remove_val(c->bare, hash, ctx.matched_idx)) {
        c->live[ctx.matched_idx] = 1;
        return false;
    }
    lru_remove(c, ctx.matched_idx);
    c->live[ctx.matched_idx] = 0;
    c->free_stack[c->free_top++] = ctx.matched_idx;
    c->size--;
    return true;
}

bool ht_cache_evict(ht_cache_t *c) {
    if (!c || c->size == 0) return false;

    uint32_t tail = c->lru_tail;
    if (tail == NONE) return false;

    if (!ht_bare_remove_val(c->bare, c->hashes[tail], tail)) return false;
    lru_remove(c, tail);
    c->live[tail] = 0;
    c->free_stack[c->free_top++] = tail;
    c->size--;
    return true;
}

size_t ht_cache_size(const ht_cache_t *c) {
    return c ? c->size : 0;
}

size_t ht_cache_capacity(const ht_cache_t *c) {
    return c ? c->capacity : 0;
}

ht_cache_iter_t ht_cache_iter_begin(const ht_cache_t *c) {
    ht_cache_iter_t it = {0, false};
    (void)c;
    return it;
}

bool ht_cache_iter_next(ht_cache_t *c, ht_cache_iter_t *iter, void **out_entry) {
    if (!c || !iter || !out_entry) return false;
    if (!iter->started) {
        iter->started = true;
        iter->idx = 0;
    } else {
        iter->idx++;
    }
    while (iter->idx < c->capacity) {
        if (c->live[iter->idx]) {
            *out_entry = entry_at(c, (uint32_t)iter->idx);
            return true;
        }
        iter->idx++;
    }
    return false;
}
