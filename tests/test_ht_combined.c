/**
 * test_ht_combined.c — Combined driver for all fast ht_ tests
 *
 * Links against draugr (no --wrap). Each sub-test is a separate
 * translation unit with its own static state.
 */

#include <string.h>

extern int run_ht_unit_tests(void);
extern int run_ht_public_api_tests(void);
extern int run_ht_migration_tests(void);
extern int run_ht_grow_shrink_tests(void);
extern int run_ht_cache_tests(void);
extern int run_ht_internal_tests(void);
extern int run_ht_edge_cases_a_tests(void);
extern int run_ht_edge_cases_b_tests(void);
extern int run_ht_arena_tests(void);

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--cache") == 0)
        return run_ht_cache_tests() ? 1 : 0;
    if (argc == 2 && strcmp(argv[1], "--arena") == 0) {
#ifndef DRAUGR_USE_MALLOC
        return run_ht_arena_tests() ? 1 : 0;
#else
        return 0;
#endif
    }
    if (argc != 1) return 2;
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
