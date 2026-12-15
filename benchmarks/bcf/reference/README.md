# Authors’ BCF reference

The `bcf-report-reference` preset fetches
[BreadcrumbFilter at 01e651d](https://github.com/saltsystemslab/BreadcrumbFilter/tree/01e651db5bfd8478c28be62247bb58d7b82386c6)
into the ignored `fetch/BreadcrumbFilter` directory here. The checkout must
be clean, including its recursive submodules. CMake copies the headers
into the build directory and applies `merge-seed.patch` there to make
merge seeds deterministic. Native Draugr builds never fetch this dependency.

For an offline x86-64 build with a separate pristine checkout, use a
dedicated build directory. This example selects AVX2. Check the CPU for
AVX2, BMI2, POPCNT and LZCNT before running it.

```sh
ref=/absolute/path/to/BreadcrumbFilter
cmake --preset bcf-report -B build-bcf-offline -DDRAUGR_BCF_REFERENCE_ROOT="$ref"
cmake --build build-bcf-offline -j2 --target bcf_benchmark bcf_reference_avx2
./benchmarks/bcf/run.sh direct --study reference --reference-root "$ref" \
  --benchmark build-bcf-offline/benchmarks/bcf/bcf_benchmark \
  --reference-avx2 build-bcf-offline/benchmarks/bcf/bcf_reference_avx2
```

The [report runner](../README.md) checks capabilities and builds suitable
adapters automatically with `--with-reference`. The AVX-512 adapter also
requires F, BW, VL, VBMI, VBMI2 and BITALG.
