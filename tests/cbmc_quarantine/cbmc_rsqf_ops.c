/**
 * cbmc_rsqf_ops.c — Minimal CBMC harness for RSQF insert/lookup.
 *
 * Deterministic test: insert one hash, verify lookup, delete, verify absent.
 * No nondeterministic inputs — avoids exponential state explosion.
 *
 * CBMC: cbmc --unwind 6 --bounds-check --pointer-check \
 *             -I ../include cbmc_rsqf_ops.c ../src/rsqf_filter.c
 */

#ifdef __CBMC__
#include <assert.h>
#include <stdlib.h>
#include <stdbool.h>
#include "draugr/rsqf_filter.h"

void main(void) {
    rsqf_filter_t *rf = rsqf_filter_create(64, 8);
    if (!rf) return;

    /* Insert hash 0x12345678 */
    rsqf_err_t e1 = rsqf_filter_insert(rf, 0x12345678ULL);
    assert(e1 == RSQF_OK);
    assert(rsqf_filter_lookup(rf, 0x12345678ULL));
    assert(rsqf_filter_validate(rf));

    /* Delete it */
    rsqf_err_t e2 = rsqf_filter_delete(rf, 0x12345678ULL);
    assert(e2 == RSQF_OK);
    assert(!rsqf_filter_lookup(rf, 0x12345678ULL));
    assert(rsqf_filter_validate(rf));

    /* Insert another hash */
    rsqf_err_t e3 = rsqf_filter_insert(rf, 0xABCDEFULL);
    assert(e3 == RSQF_OK);
    assert(rsqf_filter_lookup(rf, 0xABCDEFULL));
    assert(rsqf_filter_validate(rf));

    rsqf_filter_destroy(rf);
}
#else
int main(void) { return 0; }
#endif