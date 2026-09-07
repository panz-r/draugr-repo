# ─── Benchmarks ───────────────────────────────────────────────────
include("${CMAKE_SOURCE_DIR}/cmake/Benchmark.cmake")

# Columns: operations,capacity,window,cpu_ns,wall_ns,misses,digest,index_bytes
dr_add_benchmark(bench_ht_churn SRCS bench_ht_churn.c LINK_OPTS "-lpthread")

# ── HTC benchmark ──
dr_add_benchmark(bench_htc
    SRCS bench_htc.c
    LINK_OPTS "-lpthread"
)

# ── Register run target ──
run_all_benchmarks()
