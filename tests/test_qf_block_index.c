#include "../src/qf_block_index.h"

#include <stdio.h>
#include <stdlib.h>

static uint64_t random_word(uint64_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

static void check_index(const uint64_t *index, const uint64_t *bits, uint64_t blocks)
{
    uint64_t total = 0;
    for (uint64_t b = 0; b < blocks; ++b) {
        assert(qf_index_prefix(index, b) == total);
        uint64_t local = 0;
        for (unsigned bit = 0; bit < 64; ++bit) {
            assert(qf_index_rank(index, bits, b * 64 + bit) ==
                   total + ((bits[b] >> bit) & 1));
            if (!((bits[b] >> bit) & 1)) continue;
            ++local;
            uint64_t rank = ++total;
            assert(qf_index_select(index, blocks, &rank) == b);
            assert(rank == local);
        }
    }
    assert(qf_index_prefix(index, blocks) == total);
}

int main(void)
{
    const uint64_t sizes[] = {1, 2, 3, 7, 8, 31, 32, 63, 64, 65, 257};
    uint64_t state = 0xbfc19789;
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        uint64_t blocks = sizes[s];
        uint64_t *bits = calloc(blocks, sizeof(*bits));
        uint64_t *index = calloc(blocks + 1, sizeof(*index));
        assert(bits && index);
        check_index(index, bits, blocks);
        for (unsigned trial = 0; trial < 120; ++trial) {
            uint64_t first = random_word(&state) % blocks;
            uint64_t last = first + random_word(&state) % (blocks - first);
            for (uint64_t b = first; b <= last; ++b)
                bits[b] = trial % 3 == 0 ? 0 : trial % 3 == 1 ? UINT64_MAX : random_word(&state);
            qf_index_refresh(index, bits, blocks, first, last);
            check_index(index, bits, blocks);
            qf_index_build(index, bits, blocks);
            check_index(index, bits, blocks);
            /* Refreshing an unchanged range must be idempotent. */
            qf_index_refresh(index, bits, blocks, first, last);
            check_index(index, bits, blocks);
        }
        free(index);
        free(bits);
    }
    puts("Quotient bitmap index: passed");
    return 0;
}
