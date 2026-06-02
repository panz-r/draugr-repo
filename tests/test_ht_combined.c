/**
 * test_ht_combined.c — Combined driver for all fast ht_ tests
 *
 * Links against draugr (no --wrap). Each sub-test is a separate
 * translation unit with its own static state.
 */

extern int run_ht_unit_tests(void);
extern int run_ht_public_api_tests(void);
extern int run_ht_migration_tests(void);
extern int run_ht_grow_shrink_tests(void);
extern int run_ht_cache_tests(void);
extern int run_ht_internal_tests(void);
extern int run_ht_edge_cases_a_tests(void);
extern int run_ht_edge_cases_b_tests(void);
extern int run_ht_arena_tests(void);

int main(void) {
    int failures = 0;

    failures += run_ht_unit_tests();
    failures += run_ht_public_api_tests();
    failures += run_ht_migration_tests();
    failures += run_ht_grow_shrink_tests();
    failures += run_ht_cache_tests();
    failures += run_ht_internal_tests();
    failures += run_ht_edge_cases_a_tests();
    failures += run_ht_edge_cases_b_tests();
#ifndef DRAUGR_USE_MALLOC
    failures += run_ht_arena_tests();
#endif

    return failures ? 1 : 0;
}
