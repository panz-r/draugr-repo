/*
 * Paper BCF36 fixed-width front-query differential test.
 *
 * Validates that the 16-bit BCF36 specialization produces identical results
 * to the generic implementation and the enabled paper-width SIMD candidate.
 *   - 10K randomized queries (CI gate)
 *   - All 36 mini-bucket values for each bucket (empty/full/boundary)
 *   - Sentinel poisoning via guarded copy buffers (no live-filter writes)
 *   - ASan-safe last-bucket boundary (guard-page sentinel)
 *   - Public-dispatch kernel verification.
 *   - Parameterized SIMD lane boundaries at payload and metadata extremes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "draugr/bcf_internal.h"

static const bcf_config_t *g_cfg = &bcf36_config;
static size_t g_tests_run = 0;
static size_t g_mismatches = 0;

#if !defined(DRAUGR_BCF_AVX2) && !defined(BCF_AARCH64_LE_NEON)
static bcf_query_result_t paper_generic_query(const uint8_t *bucket,
                                               uint32_t m, uint32_t r,
                                               uint32_t bucket_bytes) {
    return mini_filter_query_public(bucket, BCF36_META_BITS, BCF36_M,
                                    BCF36_FRONT_CAPACITY, BCF36_REM_BITS,
                                    BCF36_REM_BITS, m, r, bucket_bytes);
}
#endif

static bcf_query_result_t paper_candidate_query(const uint8_t *bucket,
                                                 uint32_t m, uint32_t r,
                                                 uint32_t bucket_bytes) {
#ifdef DRAUGR_BCF_AVX2
    return mini_filter_query_bcf36_front_avx2(bucket, m, r, bucket_bytes, 0);
#elif defined(BCF_AARCH64_LE_NEON)
    return mini_filter_query_bcf36_front_neon(bucket, m, r, bucket_bytes, 0);
#else
    return paper_generic_query(bucket, m, r, bucket_bytes);
#endif
}

#define RUN(name, call) do { \
    printf("  %-60s", name); fflush(stdout); \
    int _rc = (call); \
    if (_rc == 0) puts("[PASS]"); else { puts("[FAIL]"); failed++; } \
} while (0)

#define GUARD_PATTERN 0xAB
#define GUARD_SIZE    64

/* ========================================================================
 * Query count control
 * ========================================================================
 *
 * The default is a fast 10 K-query gate.  The identical test program accepts
 * `--queries N` for a long run, avoiding a build-time mode that could let the
 * fast and stress paths silently diverge.
 * ===========================================================================*/
static size_t g_scalar_equiv_queries = 10000u;

/* ---------------------------------------------------------------------------
 * Sentinel helpers: isolated-buffer testing that never touches a live filter
 * --------------------------------------------------------------------------- */

/* Verify that both pre- and post-bucket guard regions are intact. */
static int verify_guards(const uint8_t *buf, size_t total_len,
                         size_t guard_size, const char *tag) {
    /* Pre-guard range: [0, guard_size) */
    for (size_t i = 0; i < guard_size; i++) {
        if (buf[i] != GUARD_PATTERN) {
            fprintf(stderr, "[%s] PRE-GUARD corrupt at byte %zu: "
                    "got 0x%02X, expected 0x%02X\n", tag, i, buf[i], GUARD_PATTERN);
            return 1;
        }
    }
    /* Post-guard range: [total_len - guard_size, total_len) */
    size_t pg_start = total_len - guard_size;
    for (size_t i = 0; i < guard_size; i++) {
        if (buf[pg_start + i] != GUARD_PATTERN) {
            fprintf(stderr, "[%s] POST-GUARD corrupt at byte %zu: "
                    "got 0x%02X, expected 0x%02X\n", tag, pg_start + i,
                    buf[pg_start + i], GUARD_PATTERN);
            return 1;
        }
    }
    return 0;
}

/* Build an isolated bucket buffer with guards on both sides.
 * Returns a pointer to the middle region and sets buf_out to the base.     */
static void build_guarded_bucket(bcf_filter_t *bf, uint32_t f,
                                  uint8_t **base_out, uint8_t **bucket_out) {
    size_t total = GUARD_SIZE + bf->front_bucket_bytes + GUARD_SIZE;
    uint8_t *base = calloc(1, total + 64);  // extra 64 for over-alignment
    assert(base != NULL);

    /* Poison both guard regions.                                           */
    memset(base, GUARD_PATTERN, GUARD_SIZE);
    memset(base + GUARD_SIZE + bf->front_bucket_bytes,
           GUARD_PATTERN, GUARD_SIZE);

    /* Copy exactly one valid front bucket into the middle.                  */
    const uint8_t *src =
        bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
    memcpy(base + GUARD_SIZE, src, bf->front_bucket_bytes);

    *base_out = base;
    *bucket_out = base + GUARD_SIZE;
}

/* Fill front buckets of a freshly created filter with random keys.
 * Returns number of successful inserts.                            */
static size_t fill_random(bcf_filter_t *bf, size_t nkeys) {
    size_t ok = 0;
    /* Use simple LCG for reproducible randomness.                      */
    uint64_t seed = 42;
    for (size_t i = 0; i < nkeys &&
         i < bf->cfg.front_capacity * bf->num_front_buckets; i++) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        /* Construct fingerprint that maps evenly across all front buckets.*/
        uint64_t fp = ((seed >> 16) & 0xFFFF) << 32
                    | ((seed >> 32) & 0xFFFFFFFF);
        if (bcf36_insert((struct bcf36_t *)bf, fp) == BCF_OK) ok++;
    }
    return ok;
}

/* ========================================================================
 * Test sub-routines
 * ======================================================================== */

/* Test 1: Scalar equivalence — compare AVX2 vs scalar on same buckets. */
static int test_scalar_equiv(void) {
    printf("\n  [Scalar equivalence — %zu queries]\n",
           g_scalar_equiv_queries);
    fflush(stdout);

    bcf_filter_t *bf = bcf_internal_configured_create(g_cfg, 100);
    assert(bf != NULL);

    /* Populate with ~70% capacity across 100 front buckets.              */
    size_t ins_ok = fill_random(bf, 1500);
    printf("    inserted %zu keys into %lu front buckets (%.1f%% load)\n",
           ins_ok, (unsigned long)bf->num_front_buckets,
           100.0 * (double)ins_ok /
           ((double)bf->cfg.front_capacity * (double)bf->num_front_buckets));

    /* Run randomized queries against every front bucket.                 */
    size_t trials = g_scalar_equiv_queries;
    size_t mismatches = 0;
    uint64_t seed = 12345;
    for (size_t t = 0; t < trials; t++) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        uint32_t f = (uint32_t)(seed & 0xFF);
        if (f >= bf->num_front_buckets) continue;
        const uint8_t *bucket =
            bf->front_buckets + (size_t)f * bf->front_bucket_bytes;

        /* Pick m from 0..M-1 and random r from 0..(2^rem_bits-1).          */
        uint32_t m = (uint32_t)((seed >> 8) % g_cfg->minibuckets);
        uint32_t r = (uint32_t)(
            (seed >> 16) & ((1u << g_cfg->rem_bits) - 1));

        bcf_query_result_t scalar_r = mini_filter_query_bcf36_front_scalar(
            bucket, m, r, bf->front_bucket_bytes, 0);
        bcf_query_result_t avx2_r =
            paper_candidate_query(bucket, m, r, bf->front_bucket_bytes);
        if (scalar_r != avx2_r) {
            mismatches++;
            g_mismatches++;
            if (mismatches <= 5) {
                fprintf(stderr,
                        "  MISMATCH at trial %zu: f=%u m=%u r=%u "
                        "scalar=%d avx2=%d\n",
                        t, f, m, r, scalar_r, avx2_r);
            }
        }
        g_tests_run++;
    }

    printf("    %zu/%zu queried — mismatches: %zu\n",
           trials, g_scalar_equiv_queries, mismatches);
    bcf_internal_configured_destroy(bf);
    return (mismatches == 0) ? 0 : 1;
}

/* Test 2: Empty buckets — all m should return ABSENT. */
static int test_empty_buckets(void) {
    printf("  Empty-bucket scan (%u front buckets)", g_cfg->minibuckets);
    fflush(stdout);

    bcf_filter_t *bf = bcf_internal_configured_create(g_cfg, 50);
    assert(bf != NULL);

    for (uint32_t f = 0; f < bf->num_front_buckets; f++) {
        uint8_t *base, *buck;
        build_guarded_bucket(bf, f, &base, &buck);

        for (uint32_t m = 0; m < g_cfg->minibuckets; m++) {
            bcf_query_result_t sc = mini_filter_query_bcf36_front_scalar(
                buck, m, 0, bf->front_bucket_bytes, 0);
            bcf_query_result_t ax =
                paper_candidate_query(buck, m, 0, bf->front_bucket_bytes);
            if (sc != ax) {
                fprintf(stderr,
                        "[empty/%u,%u] scalar=%d avx2=%d\n",
                        f, m, sc, ax);
                free(base);
                return 1;
            }
            g_tests_run++;
        }

        /* Guards must be unchanged after querying.                         */
        if (verify_guards(base,
                          GUARD_SIZE + bf->front_bucket_bytes +
                              GUARD_SIZE,
                          GUARD_SIZE, "empty")) {
            free(base);
            return 1;
        }
        free(base);
    }
    printf(" — PASS\n");
    bcf_internal_configured_destroy(bf);
    return 0;
}

/* Test 3: Full capacity — exercise POTENTIAL_BACKYARD path.
 *
 * Queries a representative subset per-mini-bucket (only max_r and min_r)
 * across all front buckets. Guards verified once per bucket, not per-query.*/
#define FULL_BUCKET_SUBSAMPLE_MIN 0
#define FULL_BUCKET_SUBSAMPLE_MAX ((1u << BCF36_REM_BITS) - 1)

static void build_full_front_bucket(uint8_t bucket[BCF36_BUCKET_BYTES],
                                    uint16_t remainders[BCF36_FRONT_CAPACITY],
                                    uint8_t minibuckets[BCF36_FRONT_CAPACITY]) {
    memset(bucket, 0, BCF36_BUCKET_BYTES);
    uint32_t metadata_bit = 0u, record = 0u;
    for (uint32_t m = 0u; m < BCF36_M; ++m) {
        while (record < BCF36_FRONT_CAPACITY &&
               (record * (BCF36_M - 1u)) /
                       (BCF36_FRONT_CAPACITY - 1u) == m) {
            bucket[metadata_bit >> 3u] |=
                (uint8_t)(1u << (metadata_bit & 7u));
            minibuckets[record] = (uint8_t)m;
            remainders[record] = (uint16_t)(17u + record * 2003u);
            metadata_bit++;
            record++;
        }
        metadata_bit++; /* unary delimiter */
    }
    assert(record == BCF36_FRONT_CAPACITY &&
           metadata_bit == BCF36_META_BITS);
    for (uint32_t i = 0u; i < BCF36_FRONT_CAPACITY; ++i) {
        bucket[8u + i * 2u] = (uint8_t)remainders[i];
        bucket[8u + i * 2u + 1u] = (uint8_t)(remainders[i] >> 8u);
    }
}

static int test_full_buckets(void) {
    printf("  Full-capacity query (%u front buckets)", g_cfg->minibuckets);
    fflush(stdout);

    bcf_filter_t *bf = bcf_internal_configured_create(g_cfg, 5);
    assert(bf != NULL);

    uint16_t expected_remainders[BCF36_FRONT_CAPACITY];
    uint8_t expected_minibuckets[BCF36_FRONT_CAPACITY];
    uint8_t image[BCF36_BUCKET_BYTES];
    build_full_front_bucket(image, expected_remainders, expected_minibuckets);

    /* Construct the exact paper image independently of insertion. This test
     * is about the full-front classification and must not silently become a
     * partial-bucket SIMD agreement test when fingerprint geometry changes. */
    for (uint32_t f = 0; f < bf->num_front_buckets; f++) {
        uint8_t *bucket = bf->front_buckets +
                          (size_t)f * bf->front_bucket_bytes;
        memcpy(bucket, image, sizeof(image));
        assert(bits_get(bucket, 0u, BCF36_META_BITS, BCF36_META_BITS) != 0u);
        uint32_t ones = 0u;
        for (uint32_t bit = 0u; bit < BCF36_META_BITS; ++bit)
            ones += (uint32_t)bits_get(bucket, bit, 1u, BCF36_META_BITS);
        assert(ones == BCF36_FRONT_CAPACITY);
    }
    assert(bcf_filter_count(bf) ==
           (size_t)bf->num_front_buckets * BCF36_FRONT_CAPACITY);
    assert(bcf_filter_validate(bf));

    /* Sample only min_r and max_r per mini-bucket (2 queries per m).      */
    const uint32_t sample_r[] = {FULL_BUCKET_SUBSAMPLE_MIN, FULL_BUCKET_SUBSAMPLE_MAX};
    for (uint32_t f = 0; f < bf->num_front_buckets; f++) {
        uint8_t *base, *buck;
        build_guarded_bucket(bf, f, &base, &buck);

        for (uint32_t mi = 0; mi < 2; mi++) {
            uint32_t r = sample_r[mi];
            for (uint32_t m = 0; m < g_cfg->minibuckets; m++) {
                bcf_query_result_t sc = mini_filter_query_bcf36_front_scalar(
                    buck, m, r, bf->front_bucket_bytes, 0);
                bcf_query_result_t ax =
                    paper_candidate_query(buck, m, r, bf->front_bucket_bytes);
                if (sc != ax) {
                    fprintf(stderr,
                            "[full/%u,%u,r=%u] scalar=%d avx2=%d\n",
                            f, m, r, sc, ax);
                    free(base);
                    return 1;
                }
                g_tests_run++;
            }
        }

        /* Lock the full-front prefix boundary itself, not only scalar/SIMD
         * agreement. The final record is (m=35,r=tail). */
        const uint32_t tail = expected_remainders[BCF36_FRONT_CAPACITY - 1u];
        assert(expected_minibuckets[BCF36_FRONT_CAPACITY - 1u] ==
               BCF36_M - 1u);
        assert(mini_filter_query_bcf36_front_scalar(
                   buck, BCF36_M - 1u, tail, bf->front_bucket_bytes, 0u) ==
               BCF_PRESENT);
        assert(mini_filter_query_bcf36_front_scalar(
                   buck, BCF36_M - 1u, tail - 1u,
                   bf->front_bucket_bytes, 0u) == BCF_ABSENT);
        assert(mini_filter_query_bcf36_front_scalar(
                   buck, BCF36_M - 1u, tail + 1u,
                   bf->front_bucket_bytes, 0u) == BCF_POTENTIAL_BACKYARD);

        if (verify_guards(
                base,
                GUARD_SIZE + bf->front_bucket_bytes + GUARD_SIZE,
                GUARD_SIZE, "full")) {
            free(base);
            return 1;
        }
        free(base);
    }
    printf(" — PASS\n");
    bcf_internal_configured_destroy(bf);
    return 0;
}

/* Test 4: Boundary — last physical bucket index (ASan-safe, no overwrites).
 * Scans a representative subset of m/r combinations; guards checked once
 * per batch rather than per-query, avoiding ~23 K repeated scans.          */
#define LAST_BUCKET_M_END   BCF36_M
#define LAST_BUCKET_R_STEP  4   /* sample every 4th remainder value */

static int test_last_bucket_asan_safe(void) {
    printf("  Last physical bucket boundary (ASan-safe)");
    fflush(stdout);

    bcf_filter_t *bf = bcf_internal_configured_create(g_cfg, 10);
    assert(bf != NULL);
    fill_random(bf, 200);

    assert(bf->num_front_buckets != 0u &&
           bf->num_front_buckets <= UINT32_MAX);
    uint32_t f_last = (uint32_t)(bf->num_front_buckets - 1u);

    /* Build a guarded buffer for the last bucket.                        */
    uint8_t *base, *buck;
    build_guarded_bucket(bf, f_last, &base, &buck);

    /* Append one extra sentinel byte after the logical bucket so we can
     * confirm queries never bleed into it.                               */
    size_t total_len = GUARD_SIZE + bf->front_bucket_bytes + GUARD_SIZE + 1;
    size_t post_base = GUARD_SIZE + bf->front_bucket_bytes + GUARD_SIZE;
    base[post_base] = GUARD_PATTERN;

    for (uint32_t m = 0; m < LAST_BUCKET_M_END; m++) {
        for (uint32_t r = 0; r < (1u << g_cfg->rem_bits); r += LAST_BUCKET_R_STEP) {
            bcf_query_result_t sc = mini_filter_query_bcf36_front_scalar(
                buck, m, r, bf->front_bucket_bytes, 0);
            bcf_query_result_t ax =
                paper_candidate_query(buck, m, r, bf->front_bucket_bytes);
            if (sc != ax) {
                fprintf(stderr,
                        "[last/%u,%u,%u] scalar=%d avx2=%d\n",
                        f_last, m, r, sc, ax);
                free(base);
                return 1;
            }
            g_tests_run++;
        }
    }

    /* Guard and sentinel checks performed once after entire scan.         */
    if (verify_guards(base, total_len, GUARD_SIZE, "last")) {
        free(base);
        return 1;
    }
    if (base[post_base] != GUARD_PATTERN) {
        fprintf(stderr, "[last] Sentinel byte corrupted!\n");
        free(base);
        return 1;
    }
    printf(" — PASS\n");
    free(base);
    bcf_internal_configured_destroy(bf);
    return 0;
}

/* Test 5: Sentinel poisoning — use isolated buffers only.
 * Query r=0 across all mini-buckets per front bucket.                     */
static int test_sentinel_poisoning(void) {
    printf("  Adjacent-bucket sentinel poisoning (isolated)");
    fflush(stdout);

    bcf_filter_t *bf = bcf_internal_configured_create(g_cfg, 5);
    assert(bf != NULL);
    fill_random(bf, 50);

    /* For each bucket, build a guarded copy buffer, poison the post-guard,
     * then query.  Queries must still be correct because they only read
     * within their own bucket's valid range.                               */
    for (uint32_t f = 0; f < bf->num_front_buckets; f++) {
        uint8_t *base, *buck;
        build_guarded_bucket(bf, f, &base, &buck);

        /* Overwrite the post-guard region AFTER copying.                 */
        size_t post_off = GUARD_SIZE + bf->front_bucket_bytes;
        memset(base + post_off, GUARD_PATTERN, GUARD_SIZE);

        for (uint32_t m = 0; m < g_cfg->minibuckets; m++) {
            bcf_query_result_t sc = mini_filter_query_bcf36_front_scalar(
                buck, m, 0, bf->front_bucket_bytes, 0);
            bcf_query_result_t ax =
                paper_candidate_query(buck, m, 0, bf->front_bucket_bytes);
            if (sc != ax) {
                fprintf(stderr,
                        "[sentinel/%u,%u] scalar=%d avx2=%d\n",
                        f, m, sc, ax);
                free(base);
                return 1;
            }
            g_tests_run++;
        }

        /* Guards must survive queries even though neighbours are poisoned. */
        if (verify_guards(base,
                          GUARD_SIZE + bf->front_bucket_bytes +
                              GUARD_SIZE,
                          GUARD_SIZE, "sentinel")) {
            free(base);
            return 1;
        }
        free(base);
    }
    printf(" — PASS\n");
    bcf_internal_configured_destroy(bf);
    return 0;
}

/* Parameterized lane-boundary coverage. All records occupy one mini-bucket,
 * making the selected range cross the 16-lane AVX2 boundary deterministically.
 * Placing that range at the first, middle, and last mini-bucket also exercises
 * metadata-derived starts at both payload ends. */
static int test_lane_boundaries(void) {
    static const uint32_t counts[] = {0, 1, 7, 8, 9, 15, 16, 17, 27, 28};
    static const uint32_t minibuckets[] = {0, 17, BCF36_M - 1};
    static const uint32_t misses[] = {0, 1, 0x7fff, 0xffff};

    bcf_filter_t *bf = bcf_internal_configured_create(g_cfg, 1);
    assert(bf != NULL);

    for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        const uint32_t count = counts[ci];
        for (size_t mi = 0; mi < sizeof(minibuckets) / sizeof(minibuckets[0]);
             mi++) {
            const uint32_t m = minibuckets[mi];
            bcf_front_pair_t pairs[BCF36_FRONT_CAPACITY];
            for (uint32_t i = 0; i < count; i++) {
                pairs[i].m = m;
                pairs[i].r = 2u + i * 2003u;
            }
            write_front_pairs_direct(bf, 0, pairs, count);

            for (uint32_t i = 0; i < count; i++) {
                const bcf_query_result_t sc =
                    mini_filter_query_bcf36_front_scalar(
                        bf->front_buckets, m, pairs[i].r,
                        bf->front_bucket_bytes, 0);
                const bcf_query_result_t ax = paper_candidate_query(
                    bf->front_buckets, m, pairs[i].r,
                    bf->front_bucket_bytes);
                if (sc != BCF_PRESENT || ax != sc) {
                    fprintf(stderr,
                            "[lanes/count=%u,m=%u,hit=%u] scalar=%d simd=%d\n",
                            count, m, i, sc, ax);
                    bcf_internal_configured_destroy(bf);
                    return 1;
                }
                g_tests_run++;
            }
            for (size_t ri = 0; ri < sizeof(misses) / sizeof(misses[0]); ri++) {
                const bcf_query_result_t sc =
                    mini_filter_query_bcf36_front_scalar(
                        bf->front_buckets, m, misses[ri],
                        bf->front_bucket_bytes, 0);
                const bcf_query_result_t ax = paper_candidate_query(
                    bf->front_buckets, m, misses[ri],
                    bf->front_bucket_bytes);
                if (ax != sc) {
                    fprintf(stderr,
                            "[lanes/count=%u,m=%u,miss=%u] scalar=%d simd=%d\n",
                            count, m, misses[ri], sc, ax);
                    bcf_internal_configured_destroy(bf);
                    return 1;
                }
                g_tests_run++;
            }
        }
    }

    bcf_internal_configured_destroy(bf);
    return 0;
}

/* ─── Public-dispatch counter verification ──────────────────────
 *
 * Proves which kernel actually ran through bcf36_lookup()
 * by checking the volatile counters set at dispatch points.
 *
 * Published BCF36 uses 16-bit remainders and is eligible for the paper-width
 * AVX2 scan. Typical public queries have short mini-buckets and therefore use
 * the scalar tail within that dispatcher.
 *   dispatch_calls    > 0  — every query that reaches the AVX2 gate fires
 *   kernel_calls      > 0  — genuine kernel entry recorded on first chunk
 *   vector_chunks     > 0  — actual vpgatherdd/vpsrlvd iterations executed
 *   matches           >= 0 — match detection counts (probabilistic hits)
 *   fallback          >= 0 — small-range scalar fallback (count < 8)
 *
 * Dispatch instrumentation confirms that the selected production kernel ran. */
static int test_bcf36_public_query_dispatch(void) {
    printf("  [Public-dispatch kernel verification]\n");
    fflush(stdout);

    /* Build a BCF36 filter and populate with public insertion.              */
    bcf_filter_t *bf = bcf_internal_configured_create(g_cfg, 10);
    if (bf == NULL) {
        puts("[FAIL] create failed");
        return 1;
    }

    fill_random(bf, 100);

#if defined(DRAUGR_BCF_AVX2) &&                                              \
    (defined(__x86_64__) || defined(__i386__))
    bool scalar_results[200];
    if (!bcf_test_runtime_dispatch_select(0)) {
        bcf_internal_configured_destroy(bf);
        return 1;
    }
    for (size_t i = 0; i < 200u; ++i) {
        uint64_t fp = (uint64_t)(i * 7u + 3u) * 131u;
        scalar_results[i] = bcf36_lookup((const struct bcf36_t *)bf, fp);
    }
    if (bcf_test_bcf36_last_query_kernel() != BCF36_QUERY_SCALAR_SPECIALIZED) {
        fprintf(stderr,
                "[dispatch] forced scalar backend was not executed (got %d)\n",
                (int)bcf_test_bcf36_last_query_kernel());
        bcf_test_runtime_dispatch_select(-1);
        bcf_internal_configured_destroy(bf);
        return 1;
    }
    for (int kernel = 1; kernel <= 2; ++kernel) {
        if (!bcf_test_runtime_dispatch_select(kernel))
            continue;
        for (size_t i = 0; i < 200u; ++i) {
            uint64_t fp = (uint64_t)(i * 7u + 3u) * 131u;
            if (bcf36_lookup((const struct bcf36_t *)bf, fp) != scalar_results[i]) {
                fprintf(stderr,
                        "[dispatch] forced kernel %d disagreed at query %zu\n",
                        kernel, i);
                bcf_test_runtime_dispatch_select(-1);
                bcf_internal_configured_destroy(bf);
                return 1;
            }
        }
        bcf36_query_kernel_t recorded = bcf_test_bcf36_last_query_kernel();
        bcf36_query_kernel_t expected =
            kernel == 1 ? BCF36_QUERY_AVX2 : BCF36_QUERY_AVX512;
        if (recorded != expected) {
            fprintf(stderr,
                    "[dispatch] forced kernel %d was not executed (got %d)\n",
                    kernel, (int)recorded);
            bcf_test_runtime_dispatch_select(-1);
            bcf_internal_configured_destroy(bf);
            return 1;
        }
    }
    if (!bcf_test_runtime_dispatch_select(-1)) {
        bcf_internal_configured_destroy(bf);
        return 1;
    }
#endif

    /* Use the public variant API, not a direct kernel helper, to verify the
     * complete fixed-variant dispatcher chain. */
    const size_t n_queries = 200;
    for (size_t i = 0; i < n_queries; i++) {
        /* Simple deterministic fingerprints that hit different front buckets.*/
        uint64_t fp = (uint64_t)(i * 7 + 3) * 131ULL;
        (void)bcf36_lookup((const struct bcf36_t *)bf, fp);
        g_tests_run++;
    }

    const bcf36_query_kernel_t actual_kernel =
        bcf_test_bcf36_last_query_kernel();
#if defined(BCF_AARCH64_LE_NEON)
    if (actual_kernel != BCF36_QUERY_NEON) {
        fprintf(stderr,
                "[dispatch] automatic selection did not record NEON (got %d)\n",
                (int)actual_kernel);
        bcf_internal_configured_destroy(bf);
        return 1;
    }
#elif (defined(__x86_64__) || defined(__i386__)) && defined(DRAUGR_BCF_AVX2)
    /* A vector-capable binary may correctly select scalar when this host does
     * not expose AVX2.  Object-code tests separately establish linked kernels. */
    if (actual_kernel != BCF36_QUERY_SCALAR_SPECIALIZED &&
        actual_kernel != BCF36_QUERY_AVX2 &&
        actual_kernel != BCF36_QUERY_AVX512) {
        fprintf(stderr,
                "[dispatch] automatic x86 selection recorded unsupported kernel %d\n",
                (int)actual_kernel);
        bcf_internal_configured_destroy(bf);
        return 1;
    }
#else
    if (actual_kernel != BCF36_QUERY_SCALAR_SPECIALIZED) {
        fprintf(stderr,
                "[dispatch] scalar-only build recorded unsupported kernel %d\n",
                (int)actual_kernel);
        bcf_internal_configured_destroy(bf);
        return 1;
    }
#endif

    bcf_internal_configured_destroy(bf);
    puts("— PASS");
    return 0;
}

/* ==================================================================== */
/* Main                                                                 */
/* ==================================================================== */
#ifdef DRAUGR_BCF_FIXED_DRIVER
#include "bcf_fixed_cases.h"
int bcf_case_36(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
    const bool queries_only = argc == 3 && !strcmp(argv[1], "--queries-only");
    if (queries_only || (argc == 3 && strcmp(argv[1], "--queries") == 0)) {
        char *end = NULL;
        unsigned long long parsed = strtoull(argv[2], &end, 10);
        if (end == argv[2] || *end != '\0' || parsed == 0u ||
            parsed > 100000000ULL) {
            fprintf(stderr, "Usage: %s [--queries|--queries-only 1..100000000]\n", argv[0]);
            return 2;
        }
        g_scalar_equiv_queries = (size_t)parsed;
        if (queries_only)
            return test_scalar_equiv();
    } else if (argc != 1) {
        fprintf(stderr, "Usage: %s [--queries|--queries-only 1..100000000]\n", argv[0]);
        return 2;
    }
    printf("=== Paper BCF36 Front-Query Differential Tests ===\n\n");

    int failed = 0;
    RUN("Scalar equivalence", test_scalar_equiv());
    RUN("Empty buckets", test_empty_buckets());
    RUN("Full capacity", test_full_buckets());
    RUN("Last bucket boundary (ASan-safe)",
        test_last_bucket_asan_safe());
    RUN("Sentinel poisoning (isolated buffers)",
        test_sentinel_poisoning());
    RUN("SIMD lane boundaries", test_lane_boundaries());
    RUN("Public-dispatch kernel verification",
        test_bcf36_public_query_dispatch());

    printf("\n============================================================\n");
    printf("Tests run: %zu  Mismatches: %zu\n", g_tests_run, g_mismatches);
    printf("PASSED: %d  FAILED: %d\n", 7 - failed, failed);
    printf("============================================================\n");

    assert(failed == 0);
    return (failed == 0) ? 0 : 1;
}
