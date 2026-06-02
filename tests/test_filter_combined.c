/**
 * test_filter_combined.c — Combined driver for all filter tests
 *
 * Covers: bloom, vacuum, CQF, AMQ (cuckoo+vacuum filters on htc)
 */

extern int run_filter_tests(void);
extern int run_cqf_tests(void);
extern int run_amq_tests(void);

int main(void) {
    int failures = 0;

    failures += run_filter_tests();
    failures += run_cqf_tests();
    failures += run_amq_tests();

    return failures ? 1 : 0;
}
