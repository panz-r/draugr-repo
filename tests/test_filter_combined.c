/**
 * test_filter_combined.c — Combined driver for all filter tests
 *
 * Covers: bloom, vacuum, CQF, AMQ (cuckoo+vacuum filters on htc)
 */

#include <string.h>

extern int run_filter_tests(void);
extern int run_vacuum_tests(void);
extern int run_cqf_tests(void);
extern int run_amq_tests(void);

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--cqf") == 0) return run_cqf_tests() ? 1 : 0;
    if (argc == 2 && strcmp(argv[1], "--vacuum") == 0) return run_vacuum_tests() ? 1 : 0;
    if (argc == 2 && strcmp(argv[1], "--amq") == 0) return run_amq_tests() ? 1 : 0;
    if (argc != 1) return 2;
    int failures = 0;

    failures += run_filter_tests();
    failures += run_cqf_tests();
    failures += run_amq_tests();

    return failures ? 1 : 0;
}
