/**
 * test_htc_combined.c — Combined driver for fast htc tests
 *
 * Links against draugr (no --wrap).
 */

extern int run_htc_phase1_tests(void);
extern int run_htc_reference_model_tests(void);
extern int run_htc_kv_property_tests(int argc, char **argv);

int main(int argc, char **argv) {
    int failures = 0;

    failures += run_htc_phase1_tests();
    failures += run_htc_reference_model_tests();
    failures += run_htc_kv_property_tests(argc, argv);

    return failures ? 1 : 0;
}
