/* Check production accessors against the allocation for one and two blocks. */
#ifdef __CBMC__
#include "../src/rsqf_filter.c"

extern _Bool nondet_bool(void);

int main(void)
{
    const size_t blocks = nondet_bool() ? 1 : 2;
    const size_t slots = blocks * 64;
    rsqf_filter_t *rf = rsqf_filter_create(slots, 8);
    if (!rf) return 0;

    /* Three bitmaps, two one-based indexes, then one offset byte per
     * block rounded up to a whole word. Each remainder takes one byte. */
    uint64_t *base = (uint64_t *)(rf + 1);
    const size_t offset_word = 5 * blocks + 2;
    const size_t table_word = offset_word + (blocks + 7) / 8;
    __CPROVER_assert(rf->num_slots == slots && rf->num_blocks == blocks &&
                     rf->remainder_bits == 8, "requested geometry");
    __CPROVER_assert(occ_bits(rf) == base, "occupied quotients");
    __CPROVER_assert(run_bits(rf) == base + blocks, "run ends");
    __CPROVER_assert(phys_occ_bits(rf) == base + 2 * blocks, "physical occupancy");
    __CPROVER_assert(occ_prefix(rf) == base + 3 * blocks, "occupied index");
    __CPROVER_assert(run_prefix(rf) == base + 4 * blocks + 1, "run-end index");
    __CPROVER_assert(off_array(rf) == (uint8_t *)(base + offset_word), "offsets");
    __CPROVER_assert(rem_table(rf) == base + table_word, "aligned remainders");
    __CPROVER_assert(__CPROVER_OBJECT_SIZE(rf) ==
                     sizeof(*rf) + table_word * sizeof(*base) + slots,
                     "remainder table ends at the allocation boundary");
    rsqf_filter_destroy(rf);
    return 0;
}
#else
int main(void) { return 0; }
#endif
