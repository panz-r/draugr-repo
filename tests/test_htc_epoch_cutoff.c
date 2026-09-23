#include "draugr/htc_internal.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>

static _Atomic bool pause_once;
static _Atomic bool at_cutoff;
static _Atomic bool release_collector;
static _Atomic unsigned reclaimed;

/* Called only in this target's production htc.c translation unit. */
void htc_test_epoch_cutoff(void)
{
    if (!atomic_exchange_explicit(&pause_once, false, memory_order_seq_cst))
        return;
    atomic_store_explicit(&at_cutoff, true, memory_order_seq_cst);
    while (!atomic_load_explicit(&release_collector, memory_order_seq_cst))
        sched_yield();
}

static void count_reclaim(void *ctx)
{
    (void)ctx;
    atomic_fetch_add_explicit(&reclaimed, 1, memory_order_seq_cst);
}

static void *collect_once(void *ctx)
{
    htc_table_t *table = ctx;
    (void)htc_epoch_collect(table->epoch, table->arena);
    return NULL;
}

int main(void)
{
    htc_table_t *table = htc_create(NULL);
    assert(table);
    for (unsigned trial = 0; trial < 100; trial++) {
        atomic_store(&pause_once, true);
        atomic_store(&at_cutoff, false);
        atomic_store(&release_collector, false);
        pthread_t collector;
        assert(pthread_create(&collector, NULL, collect_once, table) == 0);
        while (!atomic_load_explicit(&at_cutoff, memory_order_seq_cst))
            sched_yield();

        /* This reader becomes visible after the collector's cutoff. Its
         * object is retired after that cutoff, so the current collection
         * must never run the callback. */
        assert(htc_epoch_pin(table->epoch) != 0);
        unsigned before = atomic_load_explicit(&reclaimed, memory_order_seq_cst);
        assert(htc_epoch_retire_custom(table->epoch, count_reclaim, NULL));
        for (unsigned i = 0; i < 4; i++) htc_epoch_advance(table->epoch);
        atomic_store_explicit(&release_collector, true, memory_order_seq_cst);
        assert(pthread_join(collector, NULL) == 0);
        assert(atomic_load_explicit(&reclaimed, memory_order_seq_cst) == before);

        htc_epoch_unpin(table->epoch);
        (void)htc_epoch_collect(table->epoch, table->arena);
        assert(atomic_load_explicit(&reclaimed, memory_order_seq_cst) == before + 1);
    }
    htc_destroy(table);
    return 0;
}
