#include "ecrd_alloc_tracker.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
void __real_free(void *pointer);

typedef struct {
    void *pointer;
    size_t size;
} tracked_allocation_t;

static struct {
    bool active;
    size_t live_bytes;
    size_t peak_bytes;
    size_t live_allocations;
    tracked_allocation_t allocations[4096];
} tracker;

static void track_add(void *pointer, size_t size) {
    if (!tracker.active || !pointer) return;
    for (size_t i = 0; i < 4096; ++i) {
        if (tracker.allocations[i].pointer) continue;
        assert(tracker.live_bytes <= SIZE_MAX - size);
        tracker.allocations[i] = (tracked_allocation_t){pointer, size};
        tracker.live_bytes += size;
        tracker.live_allocations++;
        if (tracker.live_bytes > tracker.peak_bytes)
            tracker.peak_bytes = tracker.live_bytes;
        return;
    }
    abort();
}

static tracked_allocation_t *track_find(void *pointer) {
    if (!tracker.active || !pointer) return NULL;
    for (size_t i = 0; i < 4096; ++i) {
        if (tracker.allocations[i].pointer == pointer)
            return &tracker.allocations[i];
    }
    return NULL;
}

static void track_remove(tracked_allocation_t *entry) {
    if (!entry) return;
    assert(tracker.live_bytes >= entry->size);
    assert(tracker.live_allocations != 0);
    tracker.live_bytes -= entry->size;
    tracker.live_allocations--;
    *entry = (tracked_allocation_t){0};
}

void ecrd_alloc_tracker_begin(void) {
    assert(!tracker.active);
    memset(&tracker, 0, sizeof(tracker));
    tracker.active = true;
}

void ecrd_alloc_tracker_end(void) {
    assert(tracker.active && tracker.live_allocations == 0);
    tracker.active = false;
}

size_t ecrd_alloc_tracker_peak_bytes(void) {
    return tracker.peak_bytes;
}

void *__wrap_malloc(size_t size) {
    void *pointer = __real_malloc(size);
    track_add(pointer, size);
    return pointer;
}

void *__wrap_calloc(size_t count, size_t size) {
    size_t total = size != 0 && count > SIZE_MAX / size
        ? SIZE_MAX : count * size;
    void *pointer = __real_calloc(count, size);
    track_add(pointer, total);
    return pointer;
}

void *__wrap_realloc(void *pointer, size_t size) {
    /* The tracking slot survives realloc even when the old pointer does not. */
    tracked_allocation_t *entry = track_find(pointer);
    void *replacement = __real_realloc(pointer, size);
    if (replacement || size == 0) {
        track_remove(entry);
        track_add(replacement, size);
    }
    return replacement;
}

void __wrap_free(void *pointer) {
    track_remove(track_find(pointer));
    __real_free(pointer);
}
