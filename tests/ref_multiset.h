#ifndef REF_MULTISET_H
#define REF_MULTISET_H

#include <stdint.h>
#include <assert.h>

#define REF_MAX_FPS 4096

typedef struct {
    uint64_t fp;
    uint64_t count;
} ref_entry_t;

typedef struct {
    ref_entry_t entries[REF_MAX_FPS];
    int n;
} ref_t;

static inline ref_entry_t *ref_find(ref_t *r, uint64_t fp) {
    for (int i = 0; i < r->n; i++)
        if (r->entries[i].fp == fp) return &r->entries[i];
    return NULL;
}

/* Alias used by some consumers */
#define ref_lookup ref_find

static inline void ref_insert(ref_t *r, uint64_t fp) {
    ref_entry_t *e = ref_find(r, fp);
    if (e) { e->count++; return; }
    assert(r->n < REF_MAX_FPS);
    r->entries[r->n].fp = fp;
    r->entries[r->n].count = 1;
    r->n++;
}

static inline int ref_delete(ref_t *r, uint64_t fp) {
    ref_entry_t *e = ref_find(r, fp);
    if (!e || e->count == 0) return 0;
    e->count--;
    if (e->count == 0) {
        *e = r->entries[--r->n];
    }
    return 1;
}

static inline int ref_contains(ref_t *r, uint64_t fp) {
    ref_entry_t *e = ref_find(r, fp);
    return e ? (e->count > 0) : 0;
}

static inline uint64_t ref_count(ref_t *r, uint64_t fp) {
    ref_entry_t *e = ref_find(r, fp);
    return e ? e->count : 0;
}

#endif
