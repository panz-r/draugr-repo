# ─── Benchmarks ───────────────────────────────────────────────────
include("${CMAKE_SOURCE_DIR}/cmake/Benchmark.cmake")

# ── HTC benchmark ──
dr_add_benchmark(bench_htc
    SRCS bench_htc.c
    LINK_OPTS "-lpthread"
)

# ── Register run target ──
run_all_benchmarks()
