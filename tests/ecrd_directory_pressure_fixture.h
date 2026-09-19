#ifndef ECRD_DIRECTORY_PRESSURE_FIXTURE_H
#define ECRD_DIRECTORY_PRESSURE_FIXTURE_H

#include "draugr/ht_internal.h"
#include <assert.h>

/* Only selected directory-maintenance fixtures enable this hook. Populate
 * empty slots with correctly ordered tombstones after a real removal, before
 * E-CRD checks maintenance pressure. Zombie remains enabled and telemetry is
 * untouched: the outer maintenance path must process an actual dense index. */
static bool ecrd_directory_pressure_enabled;
static size_t ecrd_directory_pressure_removals;

/* E-CRD owns this fixed policy fraction. Keep this test pressure synchronized
 * with its private maintenance threshold without making it ht_bare state. */
#define ECRD_TEST_DIRECTORY_MAINTENANCE_FRACTION 0.30

static void ecrd_directory_pressure_begin(void) {
    assert(!ecrd_directory_pressure_enabled);
    ecrd_directory_pressure_enabled = true;
    ecrd_directory_pressure_removals = 0;
}

static void ecrd_directory_pressure_end(void) {
    assert(ecrd_directory_pressure_enabled);
    assert(ecrd_directory_pressure_removals != 0);
    ecrd_directory_pressure_enabled = false;
}

static bool ecrd_directory_pressure_after_remove(ht_bare_t *table,
                                                 bool removed) {
    if (!removed || !ecrd_directory_pressure_enabled) return removed;
    ++ecrd_directory_pressure_removals;
    double scaled = (double)table->capacity *
        ECRD_TEST_DIRECTORY_MAINTENANCE_FRACTION;
    size_t threshold = (size_t)scaled;
    if ((double)threshold < scaled) ++threshold;
    if (threshold == 0) threshold = 1;
    size_t main_live = table->size - table->spill_len - table->overflow_len;
    for (size_t i = 0; i < table->capacity && table->tombstone_cnt < threshold; ++i) {
        if (!hpd_empty(table->hash_pd[i])) continue;
        assert(main_live + table->tombstone_cnt < table->capacity - 1);
        bare_set_tomb(table, i, i);
        ++table->tombstone_cnt;
    }
    assert(table->tombstone_cnt >= threshold);
    assert(ht_bare_check_invariants(table) == NULL);
    return true;
}

#endif
