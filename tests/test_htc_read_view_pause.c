#include "draugr/htc.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

static _Atomic unsigned stop_phase;
static _Atomic bool paused;
static _Atomic bool resume_writer;

/* Called by the production transaction helper in this test target. */
void htc_test_read_tx_hook(unsigned phase)
{
    if (phase != atomic_load_explicit(&stop_phase, memory_order_seq_cst))
        return;
    atomic_store_explicit(&paused, true, memory_order_seq_cst);
    while (!atomic_load_explicit(&resume_writer, memory_order_seq_cst))
        sched_yield();
}

static void *insert_one(void *ctx)
{
    htc_table_t *table = ctx;
    assert(htc_insert(table, 42, 99) == HTC_OK);
    return NULL;
}

int main(void)
{
    for (unsigned phase = 1; phase <= 2; phase++) {
        htc_table_t *table = htc_create(NULL);
        assert(table);
        atomic_store(&paused, false);
        atomic_store(&resume_writer, false);
        atomic_store(&stop_phase, phase);
        pthread_t writer;
        assert(pthread_create(&writer, NULL, insert_one, table) == 0);
        while (!atomic_load_explicit(&paused, memory_order_seq_cst))
            sched_yield();
        uint64_t value = 0;
        htc_error_t status = htc_find(table, 42, &value);
        if (phase == 1) {
            assert(status == HTC_ERR_NOT_FOUND);
        } else {
            assert(status == HTC_OK && value == 99);
        }
        atomic_store(&resume_writer, true);
        assert(pthread_join(writer, NULL) == 0);
        assert(htc_find(table, 42, &value) == HTC_OK && value == 99);
        htc_destroy(table);
    }
    return 0;
}
