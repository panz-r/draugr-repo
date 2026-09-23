#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/* Full-key wrapper for the hash-keyed concurrent table. The stripe lock
 * protects both the core's group pointer and the group's entire lifetime. */
#include "draugr/htc_kv.h"
#include "draugr/htc_internal.h"
#include <pthread.h>
#include <string.h>

#define HTC_KV_STRIPES 64u

typedef struct htc_kv_entry {
    void *key;
    size_t klen;
    void *val;
    size_t vlen;
    bool key_copy;
    bool val_copy;
    struct htc_kv_entry *next;
} htc_kv_entry_t;

typedef struct htc_kv_group {
    uint64_t hash;
    htc_kv_entry_t *entries;
    struct htc_kv_group *next;
} htc_kv_group_t;

typedef struct {
    pthread_rwlock_t lock;
    htc_kv_group_t *groups;
} htc_kv_stripe_t;

struct htc_kv {
    htc_table_t *t;
    _Atomic size_t count;
    htc_kv_stripe_t stripes[HTC_KV_STRIPES];
};

#ifdef DRAUGR_HTC_TEST_FORCE_HASH
htc_table_t *htc_kv_test_core(htc_kv_t *kv) { return kv->t; }
#endif

static uint64_t kv_hash(const void *key, size_t klen)
{
#ifdef DRAUGR_HTC_TEST_FORCE_HASH
    (void)key;
    (void)klen;
    return UINT64_C(42);
#else
    const unsigned char *p = key;
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < klen; i++) {
        h ^= p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
#endif
}

static bool keys_equal(const void *a, size_t alen, const void *b, size_t blen)
{
    return alen == blen && (alen == 0 || memcmp(a, b, alen) == 0);
}

static htc_kv_stripe_t *kv_stripe(htc_kv_t *kv, uint64_t hash)
{
    return &kv->stripes[hash % HTC_KV_STRIPES];
}

static void kv_entry_free(void *alloc, htc_kv_entry_t *e)
{
    if (!e) return;
    (void)alloc;
    if (e->key_copy) DRAUGR_FREE(alloc, e->key, e->klen ? e->klen : 1);
    if (e->val_copy) DRAUGR_FREE(alloc, e->val, e->vlen ? e->vlen : 1);
    DRAUGR_FREE(alloc, e, sizeof(*e));
}

static htc_kv_entry_t *kv_entry_alloc(void *alloc, const void *key, size_t klen,
                                     const void *val, size_t vlen, bool copy)
{
    htc_kv_entry_t *e = DRAUGR_CALLOC(alloc, 1, sizeof(*e));
    if (!e) return NULL;
    e->klen = klen;
    e->vlen = vlen;
    if (!copy) {
        e->key = (void *)key;
        e->val = (void *)val;
        return e;
    }
    e->key = DRAUGR_ALLOC(alloc, klen ? klen : 1);
    if (!e->key) { kv_entry_free(alloc, e); return NULL; }
    e->key_copy = true;
    if (klen) memcpy(e->key, key, klen);
    e->val = DRAUGR_ALLOC(alloc, vlen ? vlen : 1);
    if (!e->val) { kv_entry_free(alloc, e); return NULL; }
    e->val_copy = true;
    if (vlen) memcpy(e->val, val, vlen);
    return e;
}

static htc_error_t kv_find_group(htc_kv_t *kv, uint64_t hash,
                                 htc_kv_group_t **out)
{
    uint64_t ptr = 0;
    htc_error_t status = htc_find(kv->t, hash, &ptr);
    if (status != HTC_OK) return status;
    htc_kv_group_t *group = (htc_kv_group_t *)(uintptr_t)ptr;
    if (!group || group->hash != hash) return HTC_ERR_PATHOLOGICAL;
    *out = group;
    return HTC_OK;
}

htc_kv_t *htc_kv_create(const htc_config_t *cfg)
{
    htc_kv_t *kv = DRAUGR_CALLOC(NULL, 1, sizeof(*kv));
    if (!kv) return NULL;
    for (size_t i = 0; i < HTC_KV_STRIPES; i++) {
        if (pthread_rwlock_init(&kv->stripes[i].lock, NULL) != 0) {
            for (size_t j = 0; j < i; j++)
                pthread_rwlock_destroy(&kv->stripes[j].lock);
            DRAUGR_FREE(NULL, kv, sizeof(*kv));
            return NULL;
        }
    }
    atomic_init(&kv->count, 0);
    kv->t = htc_create(cfg);
    if (!kv->t) {
        for (size_t i = 0; i < HTC_KV_STRIPES; i++)
            pthread_rwlock_destroy(&kv->stripes[i].lock);
        DRAUGR_FREE(NULL, kv, sizeof(*kv));
        return NULL;
    }
    return kv;
}

void htc_kv_destroy(htc_kv_t *kv)
{
    if (!kv) return;
    /* Destroy is quiescent-only. No core reader can still hold a group. */
    void *alloc = kv->t->allocator;
    (void)alloc;
    htc_destroy(kv->t);
    for (size_t i = 0; i < HTC_KV_STRIPES; i++) {
        htc_kv_group_t *group = kv->stripes[i].groups;
        while (group) {
            htc_kv_group_t *next_group = group->next;
            htc_kv_entry_t *e = group->entries;
            while (e) {
                htc_kv_entry_t *next = e->next;
                kv_entry_free(alloc, e);
                e = next;
            }
            DRAUGR_FREE(alloc, group, sizeof(*group));
            group = next_group;
        }
        pthread_rwlock_destroy(&kv->stripes[i].lock);
    }
    DRAUGR_FREE(NULL, kv, sizeof(*kv));
}

static htc_error_t kv_insert(htc_kv_t *kv, const void *key, size_t klen,
                             const void *val, size_t vlen, bool copy)
{
    if (!kv || !key || (vlen && !val)) return HTC_ERR_BAD_CONFIG;
    uint64_t hash = kv_hash(key, klen);
    htc_kv_stripe_t *stripe = kv_stripe(kv, hash);
    if (pthread_rwlock_wrlock(&stripe->lock) != 0) return HTC_ERR_SYNC;

    htc_kv_group_t *group = NULL;
    htc_error_t status = kv_find_group(kv, hash, &group);
    if (status != HTC_OK && status != HTC_ERR_NOT_FOUND) goto done;
    if (group) {
        for (htc_kv_entry_t *e = group->entries; e; e = e->next) {
            if (keys_equal(key, klen, e->key, e->klen)) {
                status = HTC_ERR_DUPLICATE;
                goto done;
            }
        }
    }

    void *alloc = kv->t->allocator;
    htc_kv_entry_t *entry = kv_entry_alloc(alloc, key, klen, val, vlen, copy);
    if (!entry) { status = HTC_ERR_OOM; goto done; }
    if (group) {
        entry->next = group->entries;
        group->entries = entry;
    } else {
        group = DRAUGR_CALLOC(alloc, 1, sizeof(*group));
        if (!group) {
            kv_entry_free(alloc, entry);
            status = HTC_ERR_OOM;
            goto done;
        }
        group->hash = hash;
        group->entries = entry;
        status = htc_insert(kv->t, hash, (uint64_t)(uintptr_t)group);
        if (status != HTC_OK) {
            kv_entry_free(alloc, entry);
            DRAUGR_FREE(alloc, group, sizeof(*group));
            goto done;
        }
        /* Core publication precedes list publication, but this stripe's
         * readers cannot observe the group until the list is complete. */
        group->next = stripe->groups;
        stripe->groups = group;
    }
    atomic_fetch_add_explicit(&kv->count, 1, memory_order_release);
    status = HTC_OK;
done:
    pthread_rwlock_unlock(&stripe->lock);
    return status;
}

htc_error_t htc_kv_insert(htc_kv_t *kv, const void *key, size_t klen,
                          const void *val, size_t vlen)
{
    return kv_insert(kv, key, klen, val, vlen, false);
}

htc_error_t htc_kv_insert_copy(htc_kv_t *kv, const void *key, size_t klen,
                               const void *val, size_t vlen)
{
    return kv_insert(kv, key, klen, val, vlen, true);
}

htc_error_t htc_kv_find(htc_kv_t *kv, const void *key, size_t klen,
                        void *val, size_t *vlen)
{
    if (!kv || !key || (val && !vlen)) return HTC_ERR_BAD_CONFIG;
    uint64_t hash = kv_hash(key, klen);
    htc_kv_stripe_t *stripe = kv_stripe(kv, hash);
    if (pthread_rwlock_rdlock(&stripe->lock) != 0) return HTC_ERR_SYNC;
    htc_kv_group_t *group = NULL;
    htc_error_t status = kv_find_group(kv, hash, &group);
    if (status == HTC_OK) {
        status = HTC_ERR_NOT_FOUND;
        for (htc_kv_entry_t *e = group->entries; e; e = e->next) {
            if (!keys_equal(key, klen, e->key, e->klen)) continue;
            if (vlen) {
                if (val) {
                    size_t n = e->vlen < *vlen ? e->vlen : *vlen;
                    if (n) memcpy(val, e->val, n);
                }
                *vlen = e->vlen;
            }
            status = HTC_OK;
            break;
        }
    }
    pthread_rwlock_unlock(&stripe->lock);
    return status;
}

htc_error_t htc_kv_remove(htc_kv_t *kv, const void *key, size_t klen)
{
    if (!kv || !key) return HTC_ERR_BAD_CONFIG;
    uint64_t hash = kv_hash(key, klen);
    htc_kv_stripe_t *stripe = kv_stripe(kv, hash);
    if (pthread_rwlock_wrlock(&stripe->lock) != 0) return HTC_ERR_SYNC;
    htc_kv_group_t *group = NULL;
    htc_error_t status = kv_find_group(kv, hash, &group);
    if (status != HTC_OK) goto done;
    htc_kv_entry_t **entry_link = &group->entries;
    while (*entry_link && !keys_equal(key, klen, (*entry_link)->key,
                                       (*entry_link)->klen))
        entry_link = &(*entry_link)->next;
    if (!*entry_link) { status = HTC_ERR_NOT_FOUND; goto done; }

    htc_kv_entry_t *entry = *entry_link;
    bool last = group->entries == entry && entry->next == NULL;
    htc_kv_group_t **group_link = NULL;
    if (last) {
        group_link = &stripe->groups;
        while (*group_link && *group_link != group)
            group_link = &(*group_link)->next;
        if (!*group_link) { status = HTC_ERR_PATHOLOGICAL; goto done; }
        status = htc_remove(kv->t, hash);
        if (status != HTC_OK) goto done;
        *group_link = group->next;
    } else {
        *entry_link = entry->next;
    }
    void *alloc = kv->t->allocator;
    (void)alloc;
    kv_entry_free(alloc, entry);
    if (last) DRAUGR_FREE(alloc, group, sizeof(*group));
    atomic_fetch_sub_explicit(&kv->count, 1, memory_order_release);
    status = HTC_OK;
done:
    pthread_rwlock_unlock(&stripe->lock);
    return status;
}

void htc_kv_set_filter(htc_kv_t *kv, const htc_amq_filter_t *amq)
{
    if (kv) htc_set_filter(kv->t, amq);
}

void htc_kv_iter_init(htc_kv_iter_t *it, const htc_kv_t *kv)
{
    if (!it) return;
    *it = (htc_kv_iter_t){0};
    it->kv = kv;
}

bool htc_kv_iter_next(htc_kv_iter_t *it)
{
    if (!it || !it->kv) return false;
    const htc_kv_group_t *group = it->group;
    const htc_kv_entry_t *entry = it->entry;
    if (entry) entry = entry->next;
    if (!entry && group) group = group->next;
    while (!group && it->stripe < HTC_KV_STRIPES)
        group = it->kv->stripes[it->stripe++].groups;
    if (!group) {
        it->group = NULL;
        it->entry = NULL;
        return false;
    }
    if (!entry) entry = group->entries;
    it->group = group;
    it->entry = entry;
    it->key = entry->key;
    it->klen = entry->klen;
    it->val = entry->val;
    it->vlen = entry->vlen;
    return true;
}

size_t htc_kv_count(const htc_kv_t *kv)
{
    return kv ? atomic_load_explicit(&kv->count, memory_order_acquire) : 0;
}

size_t htc_kv_memory_bytes(const htc_kv_t *kv)
{
    if (!kv) return 0;
    htc_kv_t *mutable_kv = (htc_kv_t *)kv;
    size_t locked = 0;
    for (; locked < HTC_KV_STRIPES; locked++) {
        if (pthread_rwlock_wrlock(&mutable_kv->stripes[locked].lock) != 0) {
            while (locked) pthread_rwlock_unlock(&mutable_kv->stripes[--locked].lock);
            return 0;
        }
    }

    size_t total = htc_owned_bytes_quiescent(kv->t);
#define KV_ACCOUNT(bytes) do { \
    size_t amount = (bytes); \
    if (total > SIZE_MAX - amount) { total = SIZE_MAX; goto done; } \
    total += amount; \
} while (0)
    if (total == SIZE_MAX) goto done;
    KV_ACCOUNT(sizeof(*kv));
    for (size_t i = 0; i < HTC_KV_STRIPES; i++) {
        for (htc_kv_group_t *group = kv->stripes[i].groups; group;
             group = group->next) {
            KV_ACCOUNT(sizeof(*group));
            for (htc_kv_entry_t *e = group->entries; e; e = e->next) {
                KV_ACCOUNT(sizeof(*e));
                if (e->key_copy) KV_ACCOUNT(e->klen ? e->klen : 1);
                if (e->val_copy) KV_ACCOUNT(e->vlen ? e->vlen : 1);
            }
        }
    }
done:
#undef KV_ACCOUNT
    while (locked) pthread_rwlock_unlock(&mutable_kv->stripes[--locked].lock);
    return total;
}
