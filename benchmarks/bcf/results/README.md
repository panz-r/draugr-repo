# Benchmark evidence for the Draugr report

These logs preserve the commands, output, and diagnostics for Section 7.
[SHA256SUMS](SHA256SUMS) lists the digest of each file.

| Evidence | What it supports |
| --- | --- |
| [x86-64, 17 December 2026](report-x86_64-2026-12-17.log) | Ryzen 5 9600X results for the six Draugr profiles and the paired BCF53 and BCF36 comparisons below. |
| [AArch64, 17 December 2026](report-aarch64-2026-12-17.log) | CIX P1 CD8160 results for all six profiles with NEON dispatch and SVE front scans. All 119 merge fixtures matched. |
| [BCF52T reference smoke test, 17 December 2026](reference-bcf52t-smoke-2026-12-17.log#L13-L15) | The separate AVX2 run reproduced the abort when deleting 3,112 records from a filter with 4,096 nominal slots. This is why the paired comparison omits BCF52T. |

## Source identity

The December x86-64 and AArch64 campaigns used the same benchmark inputs
as implementation commit `5b66e7564`. Both manifests record the same
`source_sha256` despite the different checkout revisions.

```text
6dda511ac5ed3cb448830d732c951b87ce0fbbf754dab5946ba51d75a881ffcf
```

Both campaigns ran all five native studies with seed 42. The x86-64 run
used CPUs 4, 0, 1, 2, 3, and 5 with CPU 4 as the primary core. The AArch64
run used CPUs 0, 1, 6, 7, 8, 9, 10, and 11 with CPU 0 as the primary core.
The reference adapters require x86-64.

See the [benchmark instructions](../README.md), [driver](../bcf_benchmark.c)
and [pinned upstream implementation](https://github.com/saltsystemslab/BreadcrumbFilter/tree/01e651db5bfd8478c28be62247bb58d7b82386c6).

## x86-64 throughput relative to the reference

The x86-64 run measured Draugr and both reference adapters in the same campaign.
The table reports median Draugr/reference throughput ratios across five
paired trials at the common population (946,205 for BCF53 and 917,238 for
BCF36). Merge used two equal inputs of half that population, rounded down.
See the log’s `reference_summary` rows for bootstrap intervals. Small
differences around 1× may be indistinguishable from measurement noise.

| Profile | Dispatch | Fill | Present lookup | Absent lookup | Delete | Ordered merge |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| BCF53 | AVX2 | 1.145 | 1.410 | 1.503 | 1.230 | 1.311 |
| BCF36 | AVX2 | 1.514 | 1.156 | 1.372 | 1.019 | 1.333 |
| BCF53 | AVX-512 | 1.002 | 1.265 | 1.492 | 0.947 | 1.709 |
| BCF36 | AVX-512 | 1.236 | 0.990 | 1.153 | 0.900 | 1.743 |
