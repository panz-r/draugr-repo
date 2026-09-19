#define _POSIX_C_SOURCE 200809L
#include "draugr/ht_cache_internal.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    bool collide;
} benchmark_context_t;

static bool parse_unsigned(const char *text, uintmax_t limit, uintmax_t *value) {
    if (*text < '0' || *text > '9') return false;
    char *end;
    errno = 0;
    uintmax_t n = strtoumax(text, &end, 10);
    if (errno || *end || n > limit) return false;
    *value = n;
    return true;
}

static uint64_t now(clockid_t clock) {
    struct timespec value;
    if (clock_gettime(clock, &value) != 0) abort();
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + (uint64_t)value.tv_nsec;
}
static uint64_t hash_key(const void *key, size_t length, void *context) {
    (void)length;
    if (((const benchmark_context_t *)context)->collide) return 2;
    return *(const uint64_t *)key;
}
static bool equal_key(const void *key, size_t length, const void *entry,
                      size_t size, void *context) {
    (void)length; (void)size; (void)context;
    return *(const uint64_t *)key == *(const uint64_t *)entry;
}

/* Measure the fixed-capacity hot/scan trace with mandatory interval
 * maintenance. Timing includes lookup and replacement, not
 * reference-model verification. */
int main(int argc, char **argv) {
    uintmax_t ops = 1000000, cap = 64;
    if ((argc > 1 && !parse_unsigned(argv[1], SIZE_MAX, &ops)) ||
        (argc > 2 && !parse_unsigned(argv[2], SIZE_MAX, &cap))) return 2;
    size_t operations = (size_t)ops, capacity = (size_t)cap;
    const char *mode = argc > 3 ? argv[3] : "normal";
    if (argc > 4 || (strcmp(mode, "normal") != 0 &&
                     strcmp(mode, "collision") != 0) ||
        capacity < 4 || capacity > 1048576 || operations == 0)
        return 2;
    benchmark_context_t context = {
        .collide = strcmp(mode, "collision") == 0};
    ht_cache_config_t config = {.capacity = capacity, .entry_size = sizeof(uint64_t),
        .hash_fn = hash_key, .eq_fn = equal_key, .user_ctx = &context};
    ht_cache_t *cache = ht_cache_create(&config);
    if (!cache) return 1;
    uint64_t digest = UINT64_C(1469598103934665603), misses = 0;
    uint64_t wall = now(CLOCK_MONOTONIC), cpu = now(CLOCK_PROCESS_CPUTIME_ID);
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = i % 10 == 0 ? capacity + i / 10 : i % (capacity / 2);
        uint64_t *entry = ht_cache_get(cache, &key, sizeof(key));
        bool hit = entry != NULL;
        if (!entry) {
            ++misses;
            entry = ht_cache_put(cache, &key, sizeof(key));
        }
        if (!entry || *entry != key) { ht_cache_destroy(cache); return 1; }
        digest = (digest ^ key ^ (uint64_t)hit) * UINT64_C(1099511628211);
    }
    cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    wall = now(CLOCK_MONOTONIC) - wall;
    printf("%zu,%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu\n",
           operations, capacity, cpu, wall, misses, digest,
           ht_bare_resident_bytes(cache->bare));
    ht_cache_destroy(cache);
    return 0;
}
