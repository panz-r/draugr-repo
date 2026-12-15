#!/usr/bin/env bash
#
# check_bcf36_simd_object.sh — Verify SIMD object-code for BCF36 kernels.
#
# Separates compiled-instruction verification from runtime dispatch tests.
# Runtime tests prove the dispatcher is callable; this script proves the
# binary contains the expected vector instructions.
#
# Usage:
#   scripts/check_bcf36_simd_object.sh --binary=<path> --kernel=avx2
#   scripts/check_bcf36_simd_object.sh --binary=<path> --kernel=avx512
#
# Repeat --kernel to inspect both instruction sets in one disassembly.
# Arguments:
#   --binary=<path>    Path to library or executable containing the kernel.
#   --kernel=avx2      Require the paper-width uint16_t scan + YMM ops.
#   --kernel=avx512    Require all three fixed-family scans + ZMM ops.
#
# Exit codes:
#   0  All required symbols and instructions found.
#   1  One or more requirements failed (missing symbol, missing instr).
#   2  objdump/llvm-objdump not available → SKIP (never reports PASS).

set -euo pipefail

KERNELS=()
BINARY=""

for arg in "$@"; do
    case "$arg" in
        --binary=*)   BINARY="${arg#--binary=}"    ;;
        --kernel=*)   KERNELS+=("${arg#--kernel=}")    ;;
        *) echo "Unknown argument: $arg" >&2; exit 2 ;;
    esac
done

if [[ -z "$BINARY" || ${#KERNELS[@]} -eq 0 ]]; then
    echo "Usage: $0 --binary=<path> --kernel=avx2" >&2
    exit 2
fi

if [[ ! -f "$BINARY" ]]; then
    echo "SKIP: binary not found at $BINARY" >&2
    exit 2
fi

# Inspect local symbols and instructions, not externally fetched DWARF data.
# A host debuginfod URL can otherwise stall disassembly on network discovery
# before any instruction assertion runs. This affects only this script's tools.
export DEBUGINFOD_URLS=

# Locate the best objdump variant.
OBJDUMP=""
if command -v llvm-objdump &>/dev/null; then
    OBJDUMP="llvm-objdump"
elif command -v objdump &>/dev/null; then
    OBJDUMP="objdump"
else
    echo "SKIP: no objdump or llvm-objdump available on PATH" >&2
    exit 2
fi

echo "=== BCF36 SIMD Object-Code Verification ==="
echo "  Binary : $BINARY"
echo "  Kernels: ${KERNELS[*]}"
echo "  Tool   : $OBJDUMP"
echo ""

FAILED=0
PASS_COUNT=0
TOTAL_COUNT=0

check_pass() {
    PASS_COUNT=$((PASS_COUNT + 1))
    echo "  [OK]   $1"
}

check_fail() {
    FAILED=$((FAILED + 1))
    echo "  [FAIL] $1"
}

cleanup() {
    rm -rf "$TMP_DIR" 2>/dev/null || true
}
trap cleanup EXIT

# ─── Prepare an extractable object file ──────────────────────────
TMP_DIR=$(mktemp -d)
TMP_DISAS="$TMP_DIR/disasm.txt"

# ─── Disassemble ────────────────────────────────────────────────
"$OBJDUMP" -d "$BINARY" > "$TMP_DISAS" 2>/dev/null || {
    echo "SKIP: $OBJDUMP produced no output for $BINARY" >&2
    exit 2
}

# Both tools read executables and archives directly. A reference to an
# undefined symbol cannot satisfy a scan or shift implementation check.
if ! nm --defined-only "$BINARY" >"$TMP_DIR/symbols" 2>/dev/null; then
    "$OBJDUMP" --syms "$BINARY" | awk '!/\*UND\*/' >"$TMP_DIR/symbols"
fi

extract_function() {
    local function_name="$1"
    local output="$2"
    awk -v symbol="$function_name" '
        index($0, "<" symbol ">:") { in_function = 1 }
        in_function && /<[[:alnum:]_.]+>:/ &&
            !index($0, "<" symbol ">:") { exit }
        in_function { print }
    ' "$TMP_DISAS" > "$output"
}

check_function_pattern() {
    local function_name="$1"
    local pattern="$2"
    local description="$3"
    local body="$TMP_DIR/${function_name}.disasm"
    if [[ ! -f "$body" ]]; then
        extract_function "$function_name" "$body"
    fi
    TOTAL_COUNT=$((TOTAL_COUNT + 1))
    if [[ -s "$body" ]] && grep -Eqi "$pattern" "$body" 2>/dev/null; then
        check_pass "${function_name}: ${description}"
    else
        check_fail "${function_name}: missing ${description}"
    fi
}

for KERNEL in "${KERNELS[@]}"; do
    # Pick the target function name and architecture label.
    case "$KERNEL" in
        avx2)
            # Paper BCF36 stores 16-bit remainders.  Require the word comparison
            # and byte-mask extraction that define the scan.  Do not require a
            # separate vector-load mnemonic: optimized compilers may legally fold
            # the 32-byte memory load into vpcmpeqw's memory operand.
            REQUIRED_FUNCTIONS=(
                'bcf53_scan_avx2_whole'
                'bcf36_scan_avx2_whole'
                'bcf52t_scan_avx2_remainders'
            )
            ARCH_LABEL="AVX2"
            ;;
        avx512)
            REQUIRED_FUNCTIONS=(
                'bcf53_scan_avx512_whole'
                'bcf36_scan_avx512_whole'
                'bcf52t_scan_avx512_remainders'
                'bcf_shift_u8_right_avx512'
                'bcf_shift_u8_left_avx512'
            )
            ARCH_LABEL="AVX-512BW"
            ;;
        *)
            echo "SKIP: unknown kernel '$KERNEL' (expected avx2 or avx512)" >&2
            exit 2
            ;;
    esac

    echo "--- $ARCH_LABEL ---"
    for required_function in "${REQUIRED_FUNCTIONS[@]}"; do
        if grep -qw "$required_function" "$TMP_DIR/symbols"; then
            check_pass "Function symbol '$required_function' present in binary"
        else
            check_fail "Function symbol '$required_function' NOT found in binary"
        fi
        TOTAL_COUNT=$((TOTAL_COUNT + 1))
    done

    case "$KERNEL" in
        avx2)
            check_function_pattern bcf53_scan_avx2_whole 'vpcmpeqb' \
                'byte-vector comparison present'
            check_function_pattern bcf53_scan_avx2_whole 'vpmovmskb' \
                'vector mask extraction present'
            check_function_pattern bcf53_scan_avx2_whole '%ymm[0-9]+' \
                'YMM register use present'
            check_function_pattern bcf36_scan_avx2_whole 'vpcmpeqw' \
                'word-vector comparison present'
            check_function_pattern bcf36_scan_avx2_whole 'vpmovmskb' \
                'vector mask extraction present'
            check_function_pattern bcf36_scan_avx2_whole '%ymm[0-9]+' \
                'YMM register use present'
            check_function_pattern bcf52t_scan_avx2_remainders 'vpcmpeqb' \
                'byte-vector comparison present'
            check_function_pattern bcf52t_scan_avx2_remainders 'vpmovmskb' \
                'vector mask extraction present'
            check_function_pattern bcf52t_scan_avx2_remainders '%ymm[0-9]+' \
                'YMM register use present'
            ;;
        avx512)
            for function_name in bcf53_scan_avx512_whole \
                                 bcf52t_scan_avx512_remainders; do
                check_function_pattern "$function_name" 'vpcmpeqb' \
                    'byte-vector comparison present'
                check_function_pattern "$function_name" 'kmov[a-z]*' \
                    'mask-register transfer present'
                check_function_pattern "$function_name" '%zmm[0-9]+' \
                    'ZMM register use present'
            done
            check_function_pattern bcf36_scan_avx512_whole 'vpcmpeqw' \
                'word-vector comparison present'
            check_function_pattern bcf36_scan_avx512_whole 'kmov[a-z]*' \
                'mask-register transfer present'
            check_function_pattern bcf36_scan_avx512_whole '%zmm[0-9]+' \
                'ZMM register use present'
            for function_name in bcf_shift_u8_right_avx512 \
                                 bcf_shift_u8_left_avx512; do
                check_function_pattern "$function_name" 'vpermb' \
                    'byte permutation present'
                check_function_pattern "$function_name" '%k[0-9]+' \
                    'mask-register use present'
                check_function_pattern "$function_name" '%zmm[0-9]+' \
                    'ZMM register use present'
            done
            ;;
    esac
done

echo ""
echo "Results: $PASS_COUNT/$TOTAL_COUNT checks passed."

if [[ $FAILED -gt 0 ]]; then
    echo "Status  : FAIL (${KERNELS[*]})"
    exit 1
fi

echo "Status  : PASS (${KERNELS[*]})"
exit 0
