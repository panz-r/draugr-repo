#ifndef TEST_MACROS_H
#define TEST_MACROS_H
#include <stdio.h>

static int tests_passed = 0;
static int tests_total = 0;

#define TEST(name) do { \
    printf("  %s ... ", name); \
    tests_total++; \
} while (0)

#define PASS() do { \
    printf("PASS\n"); \
    tests_passed++; \
} while (0)

#endif
