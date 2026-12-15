#!/bin/bash
set -euo pipefail

MODE="compile"
case "${1:-}" in
  --execute) MODE="aarch64"; shift ;;
  --execute-big-endian) MODE="big-endian"; shift ;;
  --execute-ilp32) MODE="ilp32"; shift ;;
  --compile-aarch64) MODE="compile-aarch64"; shift ;;
  --compile-big-endian) MODE="compile-big-endian"; shift ;;
  --compile-ilp32) MODE="compile-ilp32"; shift ;;
esac
REQUIRE_EXECUTION="${DRAUGR_BCF_REQUIRE_CROSS_RUNTIME:-0}"
if [[ "${1:-}" == "--require-execution" ]]; then
  REQUIRE_EXECUTION=1
  shift
fi
if [[ $# -ne 0 ]]; then
  echo "usage: $0 [mode] [--require-execution]" >&2
  exit 2
fi

skip_unavailable() {
  echo "SKIP: $1"
  if [[ "$REQUIRE_EXECUTION" == "1" ]]; then
    exit 1
  fi
  exit 2
}

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

# Keep architecture checks aligned with the complete non-persistence BCF
# implementation. Persistence is an optional module and has separate tests.
BCF_PRODUCTION_SOURCES=(
  "$ROOT_DIR/src/bcf_filter.c"
  "$ROOT_DIR/src/bcf_fixed_hot.c"
  "$ROOT_DIR/src/bcfx_filter.c"
  "$ROOT_DIR/src/bcf_query.c"
  "$ROOT_DIR/src/bcf_gate.c"
  "$ROOT_DIR/src/bcf_policy.c"
  "$ROOT_DIR/src/bcf_fixed_management.c"
  "$ROOT_DIR/src/bcfx_management.c"
)

if [[ "$MODE" == "compile" || "$MODE" == "aarch64" ]]; then
if [[ "$(uname -m)" == "aarch64" && -z "${CLANG_BIN:-}" ]]; then
  # Native GCC can inspect the generated NEON instructions directly. This
  # avoids imposing an unrelated bare-metal Clang target on an AArch64 host.
  NEON_CC_BIN="${CC:-cc}"
  NEON_TARGET_ARGS=()
else
  NEON_CC_BIN="${CLANG_BIN:-clang}"
  NEON_TARGET_ARGS=(--target=aarch64-none-elf)
fi
if ! command -v "$NEON_CC_BIN" >/dev/null 2>&1; then
  skip_unavailable "NEON compiler unavailable"
fi

"$NEON_CC_BIN" "${NEON_TARGET_ARGS[@]}" -O2 -S \
  -I"$ROOT_DIR/include" "$ROOT_DIR/src/bcf_query.c" \
  -o "$TMP_DIR/check.s"

extract_function() {
  local symbol="$1"
  local output="$2"
  awk -v label="${symbol}:" '
    $1 == label { in_function = 1 }
    in_function { print }
    in_function && /^[.]Lfunc_end/ { exit }
  ' "$TMP_DIR/check.s" > "$output"
}

for function_name in bcf36_scan_neon bcf53_scan_neon; do
  function_body="$TMP_DIR/${function_name}.body.s"
  extract_function "$function_name" "$function_body"
  test -s "$function_body"
  grep -Eq 'cmeq|cmtst' "$function_body"
  grep -Eq 'umaxv|addv' "$function_body"
  grep -Eq 'ldr[[:space:]]+q|ld1' "$function_body"
done
echo "PASS: BCF36 and shared BCF53/BCF52T NEON scans contain vector load, compare, and reduction"
fi

if [[ "$MODE" == "compile" ]]; then
  exit 0
fi

if [[ "$MODE" == compile-* ]]; then
  case "$MODE" in
    compile-aarch64)
      CROSS_CC_BIN="${AARCH64_CC:-aarch64-linux-gnu-gcc}"
      TARGET_LABEL="aarch64"
      ARCH_FLAGS=()
      ;;
    compile-big-endian)
      CROSS_CC_BIN="${S390X_CC:-s390x-linux-gnu-gcc}"
      TARGET_LABEL="s390x"
      ARCH_FLAGS=()
      ;;
    compile-ilp32)
      CROSS_CC_BIN="${ILP32_CC:-gcc}"
      TARGET_LABEL="ilp32"
      ARCH_FLAGS=(-m32)
      ;;
  esac
  if ! command -v "$CROSS_CC_BIN" >/dev/null 2>&1; then
    skip_unavailable "$TARGET_LABEL compiler unavailable"
  fi
  cat >"$TMP_DIR/compile-preflight.c" <<'EOF'
#include <pthread.h>
#include <stdint.h>
int architecture_compile_preflight(void) { return 0; }
EOF
  if ! "$CROSS_CC_BIN" -std=c11 "${ARCH_FLAGS[@]}" -pthread -c \
    "$TMP_DIR/compile-preflight.c" -o "$TMP_DIR/compile-preflight.o"; then
    skip_unavailable "$TARGET_LABEL development headers unavailable"
  fi
  sources=(
    "${BCF_PRODUCTION_SOURCES[@]}"
    "$ROOT_DIR/tests/test_bcf_all.c"
    "$ROOT_DIR/tests/test_bcf53.c"
    "$ROOT_DIR/tests/test_bcf36.c"
    "$ROOT_DIR/tests/test_bcf52t.c"
  )
  object_index=0
  for source in "${sources[@]}"; do
    "$CROSS_CC_BIN" -std=c11 -O2 "${ARCH_FLAGS[@]}" -pthread \
      -DDRAUGR_BCF_TESTING \
      -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" -c "$source" \
      -o "$TMP_DIR/architecture-$object_index.o"
    object_index=$((object_index + 1))
  done
  for source in "${BCF_PRODUCTION_SOURCES[@]}"; do
    "$CROSS_CC_BIN" -std=c11 -O2 "${ARCH_FLAGS[@]}" -pthread \
      -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" -c "$source" \
      -o "$TMP_DIR/production-$object_index.o"
    object_index=$((object_index + 1))
  done
  for source in "$ROOT_DIR/tests/test_bcf53.c" \
                "$ROOT_DIR/tests/test_bcf52t.c"; do
    "$CROSS_CC_BIN" -std=c11 -O2 "${ARCH_FLAGS[@]}" -pthread \
      -DDRAUGR_BCF_PUBLIC_ONLY \
      -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" -c "$source" \
      -o "$TMP_DIR/public-$object_index.o"
    object_index=$((object_index + 1))
  done
  echo "PASS: internal and production/public-only BCF configurations compile for $TARGET_LABEL"
  exit 0
fi

NATIVE_AARCH64=0
if [[ "$MODE" == "aarch64" && "$(uname -m)" == "aarch64" &&
      -z "${AARCH64_CC:-}" ]]; then
  # A native AArch64 host already provides the target ABI and execution
  # environment. Do not require a redundant cross compiler, static libc, or
  # qemu just to run this architecture qualification.
  CROSS_CC_BIN="${CC:-cc}"
  QEMU_BIN=""
  TARGET_LABEL="native-aarch64"
  NATIVE_AARCH64=1
elif [[ "$MODE" == "big-endian" ]]; then
  CROSS_CC_BIN="${S390X_CC:-s390x-linux-gnu-gcc}"
  QEMU_BIN="${QEMU_S390X:-qemu-s390x}"
  TARGET_LABEL="s390x"
elif [[ "$MODE" == "ilp32" ]]; then
  CROSS_CC_BIN="${ILP32_CC:-gcc}"
  QEMU_BIN=""
  TARGET_LABEL="ilp32"
else
  CROSS_CC_BIN="${AARCH64_CC:-aarch64-linux-gnu-gcc}"
  QEMU_BIN="${QEMU_AARCH64:-qemu-aarch64}"
  TARGET_LABEL="aarch64"
fi
if ! command -v "$CROSS_CC_BIN" >/dev/null 2>&1 ||
   { [[ -n "$QEMU_BIN" ]] && ! command -v "$QEMU_BIN" >/dev/null 2>&1; }; then
  skip_unavailable "$TARGET_LABEL compiler or emulator unavailable"
fi
EXTRA_FLAGS=()
RUNNER=()
if [[ "$MODE" == "ilp32" ]]; then
  EXTRA_FLAGS=(-m32)
elif [[ "$NATIVE_AARCH64" == "1" ]]; then
  EXTRA_FLAGS=()
  RUNNER=()
else
  EXTRA_FLAGS=(-static)
  RUNNER=("$QEMU_BIN")
fi
LIBC_ARCHIVE="$($CROSS_CC_BIN -print-file-name=libc.a)"
if [[ "$MODE" != "ilp32" && "$NATIVE_AARCH64" != "1" &&
      ( "$LIBC_ARCHIVE" == "libc.a" || ! -f "$LIBC_ARCHIVE" ) ]]; then
  skip_unavailable "$TARGET_LABEL static libc unavailable"
fi

# Separate an unavailable/incomplete execution environment from a regression
# in the BCF sources.  Only this toolchain preflight may turn a failure into a
# CTest skip; after it succeeds, every BCF compile and execution must fail the
# test normally.
cat >"$TMP_DIR/preflight.c" <<'EOF'
#include <pthread.h>
#include <stdint.h>

static void *identity(void *value) { return value; }

int main(void) {
  pthread_t thread;
  uintptr_t token = 7u;
  void *result = 0;
  if (pthread_create(&thread, 0, identity, &token) != 0)
    return 1;
  if (pthread_join(thread, &result) != 0)
    return 1;
  return result == &token ? 0 : 1;
}
EOF
if ! "$CROSS_CC_BIN" -std=c11 -O2 "${EXTRA_FLAGS[@]}" -pthread \
  "$TMP_DIR/preflight.c" -lm -o "$TMP_DIR/preflight-$TARGET_LABEL"; then
  skip_unavailable "$TARGET_LABEL development files unavailable"
fi
if ! "${RUNNER[@]}" "$TMP_DIR/preflight-$TARGET_LABEL"; then
  skip_unavailable "$TARGET_LABEL execution environment unavailable"
fi

# Compile and execute the true public-only configuration with the complete
# non-persistence BCF implementation before enabling any white-box hooks.
"$CROSS_CC_BIN" -std=c11 -O2 "${EXTRA_FLAGS[@]}" -pthread \
  -DDRAUGR_BCF_PUBLIC_ONLY \
  -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" \
  "$ROOT_DIR/tests/test_bcf53.c" \
  "${BCF_PRODUCTION_SOURCES[@]}" -lm \
  -o "$TMP_DIR/test_bcf_public-$TARGET_LABEL"
"${RUNNER[@]}" "$TMP_DIR/test_bcf_public-$TARGET_LABEL" \
  --differential 10000 42

# Reuse the real BCF36 test program and compile it together with the complete
# non-persistence BCF implementation. It deliberately does not link Draugr.
"$CROSS_CC_BIN" -std=c11 -O2 "${EXTRA_FLAGS[@]}" -pthread \
  -DDRAUGR_BCF_TESTING \
  -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" \
  "$ROOT_DIR/tests/test_bcf36.c" \
  "${BCF_PRODUCTION_SOURCES[@]}" -lm -o "$TMP_DIR/test_bcf36-$TARGET_LABEL"
"${RUNNER[@]}" "$TMP_DIR/test_bcf36-$TARGET_LABEL" --queries 250000

# Reuse the shared six-variant differential program as the architecture-level
# execution check.  This exercises fixed and variable-X metadata, packed
# backyard terminals, expansion, validation, and public orchestration rather
# than treating successful NEON code generation as whole-filter validation.
"$CROSS_CC_BIN" -std=c11 -O2 "${EXTRA_FLAGS[@]}" -pthread \
  -DDRAUGR_BCF_TESTING \
  -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" \
  "$ROOT_DIR/tests/test_bcf_all.c" \
  "${BCF_PRODUCTION_SOURCES[@]}" -lm -o "$TMP_DIR/test_bcf_all-$TARGET_LABEL"
"${RUNNER[@]}" "$TMP_DIR/test_bcf_all-$TARGET_LABEL" 30000 42
"${RUNNER[@]}" "$TMP_DIR/test_bcf_all-$TARGET_LABEL" --deep-fixed
"${RUNNER[@]}" "$TMP_DIR/test_bcf_all-$TARGET_LABEL" --dense-transforms

# The architecture execution tier also runs the concurrent implementation;
# this is the same BCF52T source used by native and sanitizer builds.
"$CROSS_CC_BIN" -std=c11 -O2 "${EXTRA_FLAGS[@]}" -pthread \
  -DDRAUGR_BCF_TESTING \
  -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" \
  "$ROOT_DIR/tests/test_bcf52t.c" \
  "${BCF_PRODUCTION_SOURCES[@]}" -lm -o "$TMP_DIR/test_bcf52t-$TARGET_LABEL"
"${RUNNER[@]}" "$TMP_DIR/test_bcf52t-$TARGET_LABEL" --stress 4 2
