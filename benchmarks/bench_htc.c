/**
 * bench_htc.c — Performance benchmark for htc table (§28)
 *
 * Usage: ./bench_htc [options]
 *   -t N        thread count (default 1)
 *   -n N        operations per thread (default 100000)
 *   -b N        minimum buckets (default 64)
 *   -l FLOAT    growth threshold in records per bucket (default 0.75)
 *   -m MIX      r read, b balanced (default), w write, i insert-nogrow,
 *               j insert-withgrow, n neg, p pureneg, g mixednogrow
 *   -k DIST     s seq (default), r random
 *   -f          enable synchronized cuckoo filter
 *   -c FLOAT    miss fraction for 'neg', rounded to nearest whole miss
 *               across all threads (default 0.5)
 *
 * Output: tab-separated columns for easy import into spreadsheets.
 */

#include "draugr/htc_internal.h"
#include "draugr/htc_filter.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <sys/time.h>

/* ─── Configuration ─────────────────────────────────────────── */
static int    opt_threads    = 1;
static int    opt_ops        = 100000;
static int    opt_buckets    = 64;
static double opt_load       = 0.75;
static char   opt_mix        = 'b';
static char   opt_key        = 's'; /* s=seq, r=random */
static int    opt_filter     = 0;
static size_t warmup;
static double opt_neg_frac   = 0.5;

/* ─── Timer ─────────────────────────────────────────────────── */
static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/* ─── Per-thread state ──────────────────────────────────────── */
typedef struct {
    htc_table_t *t;
    int          id;
    int          ops;
    double       elapsed;
    uint64_t     seed;
    size_t       inserted;
    size_t       removed;
    uint32_t     miss_target;
    uint32_t     misses;
    htc_error_t  error;
    bool         unexpected_hit;
} worker_t;

static uint64_t hash_seq(uint64_t i) {
    return (uint64_t)i * 0x9e3779b97f4a7c15ULL;
}

/* XORSHIFT PRNG for random keys */
static uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

/* ─── Worker functions ──────────────────────────────────────── */
/* The warmup, absent probes and each worker's mutations draw disjoint
 * ordinals. Both mappings are permutations of the 64-bit domain. */
static uint64_t key(uint64_t i) {
    if (opt_key == 's') return hash_seq(i);
    i ^= i >> 30;
    i *= UINT64_C(0xbf58476d1ce4e5b9);
    i ^= i >> 27;
    i *= UINT64_C(0x94d049bb133111eb);
    return i ^ (i >> 31);
}

static uint64_t ordinal(const worker_t *w, int i) {
    return warmup + (uint64_t)w->id * w->ops + i;
}

static void insert(worker_t *w, uint64_t h) {
    w->error = htc_insert(w->t, h, h >> 1);
    if (w->error == HTC_OK) w->inserted++;
}

static void find(worker_t *w, uint64_t h, bool present) {
    uint64_t out;
    htc_error_t status = htc_find(w->t, h, &out);
    if (status == HTC_ERR_NOT_FOUND) w->misses++;
    if (status == HTC_OK && !present) w->unexpected_hit = true;
    else if (status != (present ? HTC_OK : HTC_ERR_NOT_FOUND)) w->error = status;
}

static void worker_read(worker_t *w) {
    for (int i = 0; i < w->ops && !w->error; i++)
        find(w, key((size_t)i % warmup), true);
}

static void worker_balanced(worker_t *w) {
    for (int i = 0; i < w->ops && !w->error; i++) {
        uint64_t h = key(ordinal(w, i & ~3));
        switch (i & 3) {
        case 0: insert(w, h); break;
        case 1: find(w, h, true); break;
        case 2: w->error = htc_upsert(w->t, h, h >> 1); break;
        case 3:
            w->error = htc_remove(w->t, h);
            if (!w->error) w->removed++;
            break;
        }
    }
}

static void worker_write(worker_t *w) {
    for (int i = 0; i < w->ops && !w->error; i++)
        insert(w, key(ordinal(w, i)));
}

static void worker_neg(worker_t *w) {
    /* Distribute exactly miss_target misses over this worker's operations.
     * Both terms in the sum are bounded by INT_MAX. */
    uint32_t credit = 0;
    for (int i = 0; i < w->ops && !w->error; i++) {
        credit += w->miss_target;
        bool miss = credit >= (uint32_t)w->ops;
        if (miss) credit -= (uint32_t)w->ops;
        find(w, key(miss ? ordinal(w, i) : (size_t)i % warmup), !miss);
    }
}

/* Each worker owns at most one extra live record. Alternate insertion
 * and removal on that record, keeping the lookup population immutable. */
static void worker_mixed_nogrow(worker_t *w) {
    uint64_t extra = 0;
    bool live = false;
    for (int i = 0; i < w->ops && !w->error; i++) {
        unsigned r = xorshift64(&w->seed) % 100;
        if (r < 5) {
            if (live) {
                w->error = htc_remove(w->t, extra);
                if (!w->error) w->removed++;
            } else {
                /* AMQ deletions leave stale positives. Use a fresh key
                 * so they do not fill the same two cuckoo buckets. */
                extra = key(ordinal(w, i));
                insert(w, extra);
            }
            live = !live;
        } else if (r < 20) {
            find(w, key(UINT64_MAX - ordinal(w, i)), false);
        } else {
            find(w, key(xorshift64(&w->seed) % warmup), true);
        }
    }
}

static void *worker_run(void *arg) {
    worker_t *w = (worker_t *)arg;
    w->seed = (uint64_t)w->id * 0x9e3779b97f4a7c15ULL + 1;
    double t0 = now_us();
    switch (opt_mix) {
    case 'r': worker_read(w); break;
    case 'b': worker_balanced(w); break;
    case 'w': case 'i': case 'j': worker_write(w); break;
    case 'n': case 'p': worker_neg(w); break;
    case 'g': worker_mixed_nogrow(w); break;
    }
    w->elapsed = now_us() - t0;
    return NULL;
}

static bool parse_options(int argc, char **argv) {
    static const struct { const char *name; char code; } mixes[] = {
        {"read", 'r'}, {"balanced", 'b'}, {"write", 'w'},
        {"insert-nogrow", 'i'}, {"insert-withgrow", 'j'},
        {"neg", 'n'}, {"pureneg", 'p'}, {"mixednogrow", 'g'},
        {"insertnogrow", 'i'}, {"insertwithgrow", 'j'}
    };
    for (int i = 1; i < argc; i++) {
        const char *option = argv[i];
        if (!strcmp(option, "-f")) { opt_filter = 1; continue; }
        if (option[0] != '-' || !option[1] || option[2] || ++i == argc)
            return false;
        const char *arg = argv[i];
        char *end;
        errno = 0;
        switch (option[1]) {
        case 't': case 'n': case 'b': {
            long v = strtol(arg, &end, 10);
            if (errno || *end || v <= 0 || v > INT_MAX) return false;
            if (option[1] == 't') opt_threads = (int)v;
            if (option[1] == 'n') opt_ops = (int)v;
            if (option[1] == 'b') opt_buckets = (int)v;
            break;
        }
        case 'c': case 'l': {
            double v = strtod(arg, &end);
            if (errno || end == arg || *end || !isfinite(v) || v < 0 || v > 1)
                return false;
            if (option[1] == 'c') opt_neg_frac = v;
            else opt_load = v;
            break;
        }
        case 'm':
            opt_mix = 0;
            for (size_t k = 0; k < sizeof(mixes)/sizeof(*mixes); k++) {
                if (!strcmp(arg, mixes[k].name) || (*arg == mixes[k].code && !arg[1])) {
                    opt_mix = mixes[k].code;
                    break;
                }
            }
            if (!opt_mix) return false;
            break;
        case 'k':
            if (!strcmp(arg, "seq") || !strcmp(arg, "s")) opt_key = 's';
            else if (!strcmp(arg, "random") || !strcmp(arg, "r")) opt_key = 'r';
            else return false;
            break;
        default: return false;
        }
    }
    return opt_threads <= HTC_EPOCH_MAX_THREADS && opt_load > 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!parse_options(argc, argv)) {
        fprintf(stderr, "Invalid bench_htc arguments (threads 1..%d, positive "
                "ops and buckets, 0 < load <= 1, 0 <= fraction <= 1)\n",
                HTC_EPOCH_MAX_THREADS);
        return 1;
    }

    /* HTC compares size / num_buckets with max_load_factor. Slot
     * occupancy is a separate metric. Size for peak live records. */
    uint64_t operations = (uint64_t)opt_threads * opt_ops;
    uint32_t buckets = 4;
    while (buckets < (uint32_t)opt_buckets) buckets *= 2;
    if (opt_mix != 'w' && opt_mix != 'j') {
        warmup = (size_t)(buckets * opt_load * (opt_mix == 'i' ? 0.3 : 0.5));
        if (!warmup) warmup = 1;
    }
    bool no_growth = opt_mix == 'i' || opt_mix == 'g';
    if (no_growth) {
        uint64_t peak = warmup + (opt_mix == 'i' ? operations : (uint64_t)opt_threads);
        while (peak > buckets * opt_load) {
            if (buckets >= (UINT32_C(1) << 31)) {
                fprintf(stderr, "No-growth workload exceeds HTC capacity\n");
                return 1;
            }
            buckets *= 2;
        }
    }
    if (operations + warmup > UINT32_MAX || operations + warmup > SIZE_MAX / 2) {
        fprintf(stderr, "Workload too large\n");
        return 1;
    }

    int result = 1;
    htc_config_t cfg = {buckets, opt_load, 0, HTC_CFG_DISABLE_FRONT_CACHE};
    htc_table_t *t = htc_create(&cfg);
    if (!t) { fprintf(stderr, "Cannot create HTC table\n"); return 1; }
    cuckoo_filter_t *cf = NULL;
    htc_filter_t *hf = NULL;
    if (opt_filter) {
        cf = cuckoo_filter_create((size_t)operations + warmup, 4, 10, 200);
        if (!cf || !(hf = htc_filter_create(htc_amq_cuckoo(cf)))) {
            fprintf(stderr, "Cannot create synchronized cuckoo filter\n");
            goto done;
        }
        htc_amq_filter_t amq = htc_amq_htc_filter(hf);
        htc_set_filter(t, &amq);
    }

    for (size_t i = 0; i < warmup; i++) {
        uint64_t h = key(i);
        if (htc_insert(t, h, h >> 1) != HTC_OK) {
            fprintf(stderr, "Warmup failed at record %zu\n", i);
            goto done;
        }
    }
    size_t initial_size = htc_size(t);
    uint32_t initial_buckets = atomic_load(&t->num_buckets);
    pthread_t threads[HTC_EPOCH_MAX_THREADS];
    worker_t workers[HTC_EPOCH_MAX_THREADS] = {0};
    /* Round once so small per-thread samples cannot lose fractional misses. */
    bool negative_mix = opt_mix == 'n' || opt_mix == 'p';
    double fraction = opt_mix == 'p' ? 1.0 : opt_neg_frac;
    uint64_t target = (uint64_t)(fraction * (double)operations + 0.5);
    for (int i = 0; i < opt_threads; i++) {
        workers[i].miss_target = (uint32_t)(target / opt_threads +
                                            ((uint64_t)i < target % opt_threads));
    }
    int started = 0;
    double t_start = now_us();
    for (; started < opt_threads; started++) {
        worker_t *w = &workers[started];
        w->t = t;
        w->id = started;
        w->ops = opt_ops;
        int err = pthread_create(&threads[started], NULL, worker_run, w);
        if (err) {
            fprintf(stderr, "pthread_create: %s\n", strerror(err));
            break;
        }
    }
    for (int i = 0; i < started; i++) {
        int err = pthread_join(threads[i], NULL);
        if (err) {
            fprintf(stderr, "pthread_join: %s\n", strerror(err));
            /* A worker may still be using the table. */
            exit(EXIT_FAILURE);
        }
    }
    double t_elapsed = now_us() - t_start;
    if (started != opt_threads) goto done;
    size_t inserted = 0, removed = 0, misses = 0;
    for (int i = 0; i < started; i++) {
        if (workers[i].unexpected_hit) {
            fprintf(stderr, "Worker %d found an absent key\n", i);
            goto done;
        }
        if (workers[i].error) {
            fprintf(stderr, "Worker %d: unexpected HTC result %d\n", i, workers[i].error);
            goto done;
        }
        inserted += workers[i].inserted;
        removed += workers[i].removed;
        misses += workers[i].misses;
    }
    if (negative_mix && misses != target) {
        fprintf(stderr, "Unexpected number of negative lookups\n");
        goto done;
    }
    size_t final_sz = htc_size(t);
    uint32_t final_buckets = atomic_load(&t->num_buckets);
    if ((no_growth && initial_buckets != final_buckets) ||
        (opt_mix == 'j' && initial_buckets == final_buckets)) {
        fprintf(stderr, "Unexpected growth for mix %c (%u -> %u buckets)\n",
                opt_mix, initial_buckets, final_buckets);
        goto done;
    }
    if (hf && !atomic_load(&t->amq_trusted)) {
        fprintf(stderr, "Filter maintenance failed, discarding sample\n");
        goto done;
    }
    if (initial_size != warmup || final_sz != initial_size + inserted - removed ||
        t_elapsed <= 0) {
        fprintf(stderr, "Invalid population or elapsed time\n");
        goto done;
    }
    double total_ops = (double)operations;

    /* Results — tab-separated data line */
    const char *mix_name = "read";
    if (opt_mix == 'b') mix_name = "bal";
    else if (opt_mix == 'w') mix_name = "write";
    else if (opt_mix == 'n') mix_name = "neg";
    else if (opt_mix == 'p') mix_name = "pureneg";
    else if (opt_mix == 'i') mix_name = "insertnogrow";
    else if (opt_mix == 'j') mix_name = "insertwithgrow";
    else if (opt_mix == 'g') mix_name = "mixednogrow";

    /* Battery 13 Q29, Battery 28 §29: reproducibility manifest */
    {
        FILE *git_f = popen("git rev-parse HEAD 2>/dev/null", "r");
        char git_commit[48] = "unknown";
        if (git_f) {
            if (fgets(git_commit, sizeof(git_commit), git_f)) {
                size_t ln = strlen(git_commit);
                if (ln > 0 && git_commit[ln-1] == '\n') git_commit[ln-1] = '\0';
            }
            pclose(git_f);
        }
        fprintf(stderr, "git_commit %s\n", git_commit);
    }
    {
        time_t now = time(NULL);
        char date_buf[32];
        struct tm *tm_ptr = localtime(&now);
        if (tm_ptr) {
            strftime(date_buf, sizeof(date_buf), "%Y-%m-%d %H:%M:%S %z", tm_ptr);
            fprintf(stderr, "date %s\n", date_buf);
        }
    }
    fprintf(stderr, "=== bench_htc manifest ===\n");
    fprintf(stderr, "threads %d\n", opt_threads);
    fprintf(stderr, "mix %s\n", mix_name);
    if (negative_mix) {
        fprintf(stderr, "negative_fraction_requested %.17g\n", fraction);
        fprintf(stderr, "negative_lookups %zu\n", misses);
        fprintf(stderr, "negative_fraction_actual %.17g\n", (double)misses / total_ops);
    }
    fprintf(stderr, "filter %d\n", opt_filter);
    fprintf(stderr, "load %.2f\n", opt_load);
    fprintf(stderr, "key_dist %c\n", opt_key);
    fprintf(stderr, "buckets_requested %d\n", opt_buckets);
    fprintf(stderr, "buckets_initial %u\n", initial_buckets);
    fprintf(stderr, "buckets_final %u\n", final_buckets);
    fprintf(stderr, "filter_synchronized %d\n", opt_filter);
    fprintf(stderr, "ops_per_thread %d\n", opt_ops);
    fprintf(stderr, "warmup %zu\n", initial_size);
    fprintf(stderr, "inserted %zu\nremoved %zu\n", inserted, removed);
    fprintf(stderr, "stats %s\n",
#ifdef HTC_STATS
            "enabled"
#else
            "disabled"
#endif
           );
    fprintf(stderr, "debug %s\n",
#ifdef HTC_DEBUG
            "enabled"
#else
            "disabled"
#endif
           );
#if defined(__clang__)
    fprintf(stderr, "compiler clang\n");
    fprintf(stderr, "compiler_version %d.%d\n", __clang_major__, __clang_minor__);
#elif defined(__GNUC__) || defined(__GNUG__)
    fprintf(stderr, "compiler gcc\n");
    fprintf(stderr, "compiler_version %d.%d\n", __GNUC__, __GNUC_MINOR__);
#else
    fprintf(stderr, "compiler unknown\n");
#endif
#if defined(__aarch64__)
    fprintf(stderr, "arch aarch64\n");
#elif defined(__x86_64__) || defined(__amd64__)
    fprintf(stderr, "arch x86_64\n");
#else
    fprintf(stderr, "arch unknown\n");
#endif
    /* Each HTC growth doubles the bucket count. */
    int grows = 0;
    for (uint32_t n = initial_buckets; n < final_buckets; n *= 2) grows++;
    double final_lf = (double)final_sz / ((double)final_buckets * HTC_BUCKET_SLOTS);
    fprintf(stderr, "records_per_bucket %.8f\n", (double)final_sz / final_buckets);
    fprintf(stderr, "elapsed_us %.0f\n", t_elapsed);
    fprintf(stderr, "total_ops %.0f\n", total_ops);
    fprintf(stderr, "final_size %zu\n", final_sz);
    fprintf(stderr, "initial_capacity %llu\n",
            (unsigned long long)initial_buckets * HTC_BUCKET_SLOTS);
    fprintf(stderr, "final_capacity %llu\n",
            (unsigned long long)final_buckets * HTC_BUCKET_SLOTS);
    fprintf(stderr, "final_load_factor %.8f\n", final_lf);
    fprintf(stderr, "growths %d\n", grows);
    fprintf(stderr, "front_cache %s\n", "disabled");

    printf("threads\tmix\tfilter\tload\tfinal_lf\tgrows\tops/sec\tus/op\tsize\n");
    printf("%d\t%s\t%d\t%.2f\t%.6f\t%d\t%.0f\t%.1f\t%zu\n",
           opt_threads, mix_name, opt_filter, opt_load,
           final_lf, grows,
           total_ops / (t_elapsed / 1e6),
           t_elapsed / total_ops,
           final_sz);

    result = 0;
done:
    htc_destroy(t);
    htc_filter_destroy(hf);
    if (cf) cuckoo_filter_destroy(cf);
    return result;
}
