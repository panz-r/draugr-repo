/**
 * test_ht_wrap_combined.c — Combined driver for --wrap ht_/htc tests
 *
 * Uses --wrap linker flags to intercept malloc/calloc/realloc/free.
 * All sub-tests share property_utils.c's mock allocator and test counters.
 */

extern int run_ht_oom_tests(void);
extern int run_ht_property_tests(void);
extern int run_ht_property_b_tests(void);
extern int run_ht_property_c_tests(void);
extern int run_htc_fault_injection_tests(void);

extern int tests_passed, tests_failed;

int main(void) {
    int failures = 0;

    tests_passed = tests_failed = 0;
    failures += run_ht_oom_tests();

    tests_passed = tests_failed = 0;
    failures += run_ht_property_tests();

    tests_passed = tests_failed = 0;
    failures += run_ht_property_b_tests();

    tests_passed = tests_failed = 0;
    failures += run_ht_property_c_tests();

    tests_passed = tests_failed = 0;
    failures += run_htc_fault_injection_tests();

    return failures ? 1 : 0;
}
