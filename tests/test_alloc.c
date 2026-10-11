#include "draugr/alloc.h"
#include "draugr/arena.h"
#include <assert.h>

int main(void) {
    struct arena *arena = arena_create(0);
    assert(arena);
    volatile size_t max_width = SIZE_MAX;
    volatile size_t huge = SIZE_MAX / 2 + 1;
    assert(DRAUGR_CALLOC(NULL, 2, huge) == NULL);
    assert(DRAUGR_CALLOC(arena, huge, 2) == NULL);
    for (unsigned with_arena = 0; with_arena < 2; ++with_arena) {
        void *context = with_arena ? arena : NULL;
        (void)context;
        for (unsigned cycle = 0; cycle < 2; ++cycle) {
            unsigned char *p = DRAUGR_CALLOC(context, 3, 8);
            assert(p);
            for (unsigned i = 0; i < 24; ++i) assert(p[i] == 0);
            memset(p, 0xa5, 24);
            DRAUGR_FREE(context, p, 24);
        }
        void *zero = DRAUGR_CALLOC(context, 0, max_width);
#ifndef DRAUGR_USE_MALLOC
        if (context) {
            assert(zero);
            assert(*(unsigned char *)zero == 0);
        }
#endif
        DRAUGR_FREE(context, zero, 0);
    }
    arena_destroy(arena);
    return 0;
}
