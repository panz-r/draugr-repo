/**
 * cbmc_htc_harness.c — Minimal CBMC harness for htc.
 *
 * Tests only: create, insert, find, remove, destroy.
 * No nondeterministic inputs — fully deterministic assertions.
 *
 * Compile with:
 *   cbmc -D__CBMC__ --unwind 6 --bounds-check --pointer-check \
 *         -I ../include -DHTC_CFG_DISABLE_FRONT_CACHE \
 *         cbmc_htc_harness.c ../src/htc.c ../src/arena.c ../src/util.c
 */

#include "draugr/htc.h"
#include <assert.h>
#include <stdlib.h>

int main(void) {
    htc_config_t cfg = {2, 0.99, 0, HTC_CFG_DISABLE_FRONT_CACHE};
    htc_table_t *t = htc_create(&cfg);
    assert(t != NULL);

    /* Basic invariant: empty table */
    assert(htc_size(t) == 0);
    assert(htc_find(t, 0, NULL) == HTC_ERR_NOT_FOUND);
    assert(htc_find(t, 1, NULL) == HTC_ERR_NOT_FOUND);

    /* Insert hash 0 */
    htc_error_t r1 = htc_insert(t, 0, 100);
    assert(r1 == HTC_OK);
    assert(htc_size(t) == 1);

    /* Find must succeed */
    uint64_t out;
    assert(htc_find(t, 0, &out) == HTC_OK);
    assert(out == 100);

    /* Insert hash 1 */
    htc_error_t r2 = htc_insert(t, 1, 200);
    assert(r2 == HTC_OK || r2 == HTC_ERR_DUPLICATE || r2 == HTC_ERR_PATHOLOGICAL);

    /* Remove hash 0 */
    htc_error_t r3 = htc_remove(t, 0);
    assert(r3 == HTC_OK);
    assert(htc_size(t) == (r2 == HTC_OK ? 1 : 0));

    /* Find hash 0 must fail */
    assert(htc_find(t, 0, NULL) == HTC_ERR_NOT_FOUND);

    htc_destroy(t);
    return 0;
}