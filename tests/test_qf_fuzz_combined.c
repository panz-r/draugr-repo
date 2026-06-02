/**
 * test_qf_fuzz_combined.c — Combined driver for quotient filter fuzz tests
 *
 * Covers: RSQF fuzz (reference multiset) + CQF fuzz (reference multiset)
 * Both share ref_multiset.h for correctness checking.
 */

extern int run_rsqf_fuzz_tests(int argc, char **argv);
extern int run_cqf_fuzz_tests(int argc, char **argv);

int main(int argc, char **argv) {
    int failures = 0;

    failures += run_rsqf_fuzz_tests(argc, argv);
    failures += run_cqf_fuzz_tests(argc, argv);

    return failures ? 1 : 0;
}
