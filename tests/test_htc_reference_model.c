/* Independent mathematical map oracle for the public hash-keyed API.
 * No production placement, bucket, or epoch helpers are used here. */
#include "draugr/htc.h"
#include "draugr/htc_internal.h" /* Declares the grow/reseed test operation. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#define MODEL_KEYS 96u

typedef struct {
    bool present;
    uint64_t value;
} model_entry_t;

static uint64_t next_random(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static uint64_t model_hash(unsigned key)
{
    return key == 0 ? 0 : (uint64_t)key * UINT64_C(0x9e3779b97f4a7c15);
}

static void check_all(htc_table_t *table, const model_entry_t *model,
                      size_t expected_count)
{
    assert(htc_size(table) == expected_count);
    for (unsigned i = 0; i < MODEL_KEYS; i++) {
        uint64_t value = UINT64_MAX;
        htc_error_t status = htc_find(table, model_hash(i), &value);
        if (model[i].present) {
            assert(status == HTC_OK);
            assert(value == model[i].value);
        } else {
            assert(status == HTC_ERR_NOT_FOUND);
        }
    }
}

int run_htc_reference_model_tests(void)
{
    htc_config_t cfg = {
        .initial_buckets = 128,
        .max_load_factor = 0.75,
        .shard_count = 4,
    };
    htc_table_t *table = htc_create(&cfg);
    assert(table);
    model_entry_t model[MODEL_KEYS] = {{0}};
    size_t count = 0;
    uint64_t random_state = UINT64_C(0x523a734d52b1e839);

    for (unsigned step = 0; step < 6000; step++) {
        unsigned key = (unsigned)(next_random(&random_state) % MODEL_KEYS);
        uint64_t hash = model_hash(key);
        uint64_t value = next_random(&random_state);
        unsigned op = (unsigned)(next_random(&random_state) % 5u);
        htc_error_t status;
        if (op == 0) {
            status = htc_insert(table, hash, value);
            assert(status == (model[key].present ? HTC_ERR_DUPLICATE : HTC_OK));
            if (status == HTC_OK) {
                model[key] = (model_entry_t){true, value};
                count++;
            }
        } else if (op == 1) {
            status = htc_remove(table, hash);
            assert(status == (model[key].present ? HTC_OK : HTC_ERR_NOT_FOUND));
            if (status == HTC_OK) {
                model[key].present = false;
                count--;
            }
        } else if (op == 2) {
            status = htc_update(table, hash, value);
            assert(status == (model[key].present ? HTC_OK : HTC_ERR_NOT_FOUND));
            if (status == HTC_OK) model[key].value = value;
        } else if (op == 3) {
            status = htc_upsert(table, hash, value);
            assert(status == HTC_OK);
            if (!model[key].present) count++;
            model[key] = (model_entry_t){true, value};
        } else {
            uint64_t observed = UINT64_MAX;
            status = htc_find(table, hash, &observed);
            assert(status == (model[key].present ? HTC_OK : HTC_ERR_NOT_FOUND));
            if (status == HTC_OK) assert(observed == model[key].value);
        }
        if ((step % 113u) == 0) check_all(table, model, count);
        if (step == 1000u || step == 3000u) {
            assert(htc_grow(table, step == 3000u) == HTC_OK);
            check_all(table, model, count);
        }
    }
    check_all(table, model, count);
    htc_destroy(table);
    return 0;
}
