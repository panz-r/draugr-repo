#ifndef DRAUGR_QF_BLOCK_INDEX_H
#define DRAUGR_QF_BLOCK_INDEX_H

#include <assert.h>
#include <stdint.h>

/* One-based Fenwick counts over bitmap words; index[0] is unused. */
static inline uint64_t qf_index_prefix(const uint64_t *index, uint64_t blocks)
{
    uint64_t count = 0;
    for (; blocks; blocks &= blocks - 1)
        count += index[blocks];
    return count;
}

static inline uint64_t qf_index_rank(const uint64_t *index, const uint64_t *bits,
                                     uint64_t position)
{
    uint64_t block = position / 64;
    /* An inclusive word prefix makes the total rank a single tree load for
     * power-of-two filter sizes. Subtract bits strictly after position. */
    return qf_index_prefix(index, block + 1) -
           (uint64_t)__builtin_popcountll((bits[block] >> (position % 64)) >> 1);
}

static inline void qf_index_build(uint64_t *index, const uint64_t *bits,
                                  uint64_t blocks)
{
    index[0] = 0;
    for (uint64_t node = 1; node <= blocks; ++node)
        index[node] = (uint64_t)__builtin_popcountll(bits[node - 1]);
    for (uint64_t node = 1; node <= blocks; ++node) {
        uint64_t parent = node + (node & (~node + 1));
        if (parent <= blocks) index[parent] += index[node];
    }
}

/* Return the word containing rank, and leave its one-based local rank in *rank.
 * The caller has established 0 < *rank <= the total population. */
static inline uint64_t qf_index_select(const uint64_t *index, uint64_t blocks,
                                       uint64_t *rank)
{
    assert(blocks && *rank);
    if (blocks == 1) return 0;
    uint64_t step = UINT64_C(1) << (63 - __builtin_clzll(blocks));
    uint64_t before = 0;
    for (; step; step >>= 1) {
        uint64_t next = before + step;
        if (next <= blocks && index[next] < *rank) {
            *rank -= index[next];
            before = next;
        }
    }
    assert(before < blocks);
    return before;
}

/* Refresh only changed bitmap words. Derive the previous leaf count from its
 * Fenwick node and children, without retaining a second array of leaf counts. */
static inline void qf_index_refresh(uint64_t *index, const uint64_t *bits,
                                    uint64_t blocks, uint64_t first,
                                    uint64_t last)
{
    assert(first <= last && last < blocks);
    if (blocks == 1) {
        index[1] = (uint64_t)__builtin_popcountll(bits[0]);
        return;
    }
    for (uint64_t block = first; block <= last; ++block) {
        uint64_t node = block + 1;
        uint64_t boundary = node & (node - 1);
        uint64_t old_count = index[node];
        for (uint64_t child = node - 1; child != boundary; child &= child - 1)
            old_count -= index[child];
        uint64_t count = (uint64_t)__builtin_popcountll(bits[block]);
        if (count == old_count) continue;
        /* Unsigned subtraction also represents decrements modulo 2^64. */
        uint64_t delta = count - old_count;
        for (; node <= blocks; node += node & (~node + 1))
            index[node] += delta;
    }
}

#endif
