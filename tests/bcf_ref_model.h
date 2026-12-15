/**
 * bcf_ref_model.h — Exact fingerprint-multiset oracle for BCF tests.
 *
 * Models the paper's definition of a filter's contents: the multiset
 * h(S) = {h(x) | x ∈ S}. Unlike ref_multiset.h (linear scan, fixed 4096
 * entries), this is an open-addressing hash table with linear probing and
 * automatic growth, suitable for churn workloads with tens of thousands of
 * live keys.
 *
 * Header-only; deterministic; no allocation after init except growth.
 */
#ifndef BCF_REF_MODEL_H
#define BCF_REF_MODEL_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdbool.h>

typedef struct {
    uint64_t key;    /* every uint64_t value is a valid fingerprint */
    uint64_t count;  /* multiplicity; always >= 1 in occupied slots */
    bool occupied;
} bcrm_slot_t;

typedef struct {
    bcrm_slot_t *slots;
    size_t       cap;     /* power of two */
    size_t       used;    /* occupied slots (= number of distinct keys) */
    uint64_t     total;   /* multiset cardinality |h(S)| */
} bcf_ref_model_t;

static inline uint64_t bcrm_hash(uint64_t x) {
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDULL;
    x ^= x >> 33;
    x *= 0xC4CEB9FE1A85EC53ULL;
    x ^= x >> 33;
    return x;
}

static inline void bcrm_init(bcf_ref_model_t *m, size_t hint) {
    size_t cap = 16;
    while (cap < hint * 2) cap <<= 1;
    m->slots = (bcrm_slot_t *)calloc(cap, sizeof(bcrm_slot_t));
    assert(m->slots != NULL);
    m->cap = cap;
    m->used = 0;
    m->total = 0;
}

static inline void bcrm_destroy(bcf_ref_model_t *m) {
    free(m->slots);
    m->slots = NULL;
    m->cap = m->used = 0;
    m->total = 0;
}

static inline void bcrm_rehash(bcf_ref_model_t *m) {
    size_t new_cap = m->cap * 2;
    bcrm_slot_t *ns = (bcrm_slot_t *)calloc(new_cap, sizeof(bcrm_slot_t));
    assert(ns != NULL);
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->slots[i].occupied) continue;
        size_t j = (size_t)bcrm_hash(m->slots[i].key) & mask;
        while (ns[j].occupied) j = (j + 1) & mask;
        ns[j] = m->slots[i];
    }
    free(m->slots);
    m->slots = ns;
    m->cap = new_cap;
}

/* Add one copy of key. Returns new multiplicity. */
static inline uint64_t bcrm_insert(bcf_ref_model_t *m, uint64_t key) {
    if ((m->used + 1) * 10 >= m->cap * 7) bcrm_rehash(m);
    size_t mask = m->cap - 1;
    size_t j = (size_t)bcrm_hash(key) & mask;
    while (m->slots[j].occupied) {
        if (m->slots[j].key == key) {
            m->slots[j].count++;
            m->total++;
            return m->slots[j].count;
        }
        j = (j + 1) & mask;
    }
    m->slots[j].key = key;
    m->slots[j].count = 1;
    m->slots[j].occupied = true;
    m->used++;
    m->total++;
    return 1;
}

/* Remove one copy. Returns true if a copy was present. */
static inline bool bcrm_delete(bcf_ref_model_t *m, uint64_t key) {
    size_t mask = m->cap - 1;
    size_t j = (size_t)bcrm_hash(key) & mask;
    while (m->slots[j].occupied) {
        if (m->slots[j].key == key) {
            if (--m->slots[j].count == 0) {
                /* Remove with backward-shift so probing stays correct. */
                size_t hole = j;
                for (;;) {
                    j = (j + 1) & mask;
                    if (!m->slots[j].occupied) break;
                    size_t nat = (size_t)bcrm_hash(m->slots[j].key) & mask;
                    /* Can we move slot j into the hole? */
                    if ((j > hole && (nat <= hole || nat > j)) ||
                        (j < hole && (nat <= hole && nat > j))) {
                        m->slots[hole] = m->slots[j];
                        hole = j;
                    }
                }
                m->slots[hole].occupied = false;
                m->slots[hole].count = 0;
                m->used--;
            }
            m->total--;
            return true;
        }
        j = (j + 1) & mask;
    }
    return false;
}

static inline bool bcrm_contains(const bcf_ref_model_t *m, uint64_t key) {
    size_t mask = m->cap - 1;
    size_t j = (size_t)bcrm_hash(key) & mask;
    while (m->slots[j].occupied) {
        if (m->slots[j].key == key) return m->slots[j].count > 0;
        j = (j + 1) & mask;
    }
    return false;
}

static inline uint64_t bcrm_count(const bcf_ref_model_t *m, uint64_t key) {
    size_t mask = m->cap - 1;
    size_t j = (size_t)bcrm_hash(key) & mask;
    while (m->slots[j].occupied) {
        if (m->slots[j].key == key) return m->slots[j].count;
        j = (j + 1) & mask;
    }
    return 0;
}

static inline void bcrm_reset(bcf_ref_model_t *m) {
    for (size_t i = 0; i < m->cap; i++) {
        m->slots[i].occupied = false;
        m->slots[i].count = 0;
    }
    m->used = 0;
    m->total = 0;
}

#endif /* BCF_REF_MODEL_H */
