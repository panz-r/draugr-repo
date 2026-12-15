#!/bin/bash
set -euo pipefail
ulimit -c 0

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/draugr-bcf-mutations.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
# Optional local-development selector. The default remains the complete
# manifest; selecting one name still runs its baseline and negative control.
MUTATION_FILTER="${DRAUGR_BCF_MUTATION_FILTER:-}"

# A rejected mutation supports only the category named in the manifest below.
# The summary is a sensitivity inventory, not an aggregate correctness score.
semantic_correctness=0
paper_correspondence=0
transactional_error_path=0
optimization_performance=0

# Replace the strict mini-bucket frontier comparison in exactly one named
# front-insertion helper.  The resulting >= predicate incorrectly overflows
# an equal-mini-bucket record even when its remainder belongs in the retained
# lexicographic prefix.  Count braces rather than relying on a line range:
# these helpers contain nested blocks before the predicate.
mutate_prefix_overflow_guard() {
  local source="$1"
  local function_name="$2"
  local temporary="${source}.mutation"

  awk -v function_name="$function_name" '
    function count_character(text, character, count, position) {
      count = 0
      while ((position = index(text, character)) != 0) {
        count++
        text = substr(text, position + 1)
      }
      return count
    }

    {
      if (!inside &&
          $0 ~ "mini_insert_result_t[[:space:]]+" function_name "[[:space:]]*\\(") {
        inside = 1
        functions++
      }

      if (inside && $0 ~ /^[[:space:]]*if[[:space:]]*\(m > max_m/) {
        sub(/m > max_m/, "m >= max_m")
        mutations++
      }

      print

      if (inside) {
        opened += count_character($0, "{")
        closed += count_character($0, "}")
        if (opened > 0 && opened == closed)
          inside = 0
      }
    }

    END {
      if (functions != 1 || mutations != 1 || inside)
        exit 1
    }
  ' "$source" >"$temporary" || {
    rm -f "$temporary"
    echo "FAIL: expected one strict overflow guard in $function_name" >&2
    return 1
  }
  mv "$temporary" "$source"
}

# Mutate every profile branch that sets a batch-query result bit.  Keep the
# search inside the two named kernels and count braces rather than depending on
# indentation or a fixed number of profile branches.
mutate_batch_result_bits() {
  local source="$1"
  local temporary="${source}.mutation"
  local status=0

  awk '
    function count_character(text, character, count, position) {
      count = 0
      while ((position = index(text, character)) != 0) {
        count++
        text = substr(text, position + 1)
      }
      return count
    }

    {
      if (!inside &&
          $0 ~ /^uint64_t[[:space:]]+bcf_x_table_batch_lookup_(unlocked|52t)[[:space:]]*\(/) {
        inside = 1
        functions++
        opened = closed = branch_mutations = 0
      }

      if (inside &&
          $0 ~ /result[[:space:]]*\|=[[:space:]]*UINT64_C\(1\)[[:space:]]*<<[[:space:]]*i;/) {
        sub(/<<[[:space:]]*i;/, "<< (i ^ 1u);")
        mutations++
        branch_mutations++
      }

      print

      if (inside) {
        opened += count_character($0, "{")
        closed += count_character($0, "}")
        if (opened > 0 && opened == closed) {
          if (branch_mutations == 0) missing_branch = 1
          inside = 0
        }
      }
    }

    END {
      if (functions != 2 || inside)
        exit 2
      if (mutations == 0 || missing_branch)
        exit 3
    }
  ' "$source" >"$temporary" || status=$?

  if [[ "$status" -ne 0 ]]; then
    rm -f "$temporary"
    case "$status" in
      2)
        echo "FAIL: source shape changed: expected both X batch lookup kernels" >&2
        ;;
      3)
        echo "FAIL: source shape changed: no batch result-bit expression found" >&2
        ;;
      *)
        echo "FAIL: source mutation setup failed for X batch lookup kernels" >&2
        ;;
    esac
    return 1
  fi
  mv "$temporary" "$source"
}

# Drop one record from the shift performed by the general packed-bucket
# insertion rebuild. A second, intentionally similar memmove exists in the
# ownership-domain front/victim builder; mutating both would combine two
# defects and would no longer test the designated rebuild property.
mutate_x_shift_record() {
  local source="$1"
  local temporary="${source}.mutation"
  local status=0

  awk '
    function count_character(text, character, count, position) {
      count = 0
      while ((position = index(text, character)) != 0) {
        count++
        text = substr(text, position + 1)
      }
      return count
    }

    {
      if (!inside &&
          $0 ~ /^vx_bucket_insert_impl[[:space:]]*\(/) {
        inside = 1
        functions++
        opened = closed = 0
      }

      if (inside &&
          $0 ~ /\(size_t\)\(count - position\) \* sizeof\(\*records\)\);/) {
        sub(/\(count - position\) \* sizeof\(\*records\)/,
            "(count > position ? count - position - 1u : 0u) * sizeof(*records)")
        mutations++
      }

      print

      if (inside) {
        opened += count_character($0, "{")
        closed += count_character($0, "}")
        if (opened > 0 && opened == closed)
          inside = 0
      }
    }

    END {
      if (functions != 1 || mutations != 1 || inside)
        exit 2
    }
  ' "$source" >"$temporary" || status=$?

  if [[ "$status" -ne 0 ]]; then
    rm -f "$temporary"
    echo "FAIL: source shape changed: expected one X record shift in vx_bucket_insert_impl" >&2
    return 1
  fi
  mv "$temporary" "$source"
}

# Fixed deletion must promote the smallest remainder in the first matching
# mini-bucket. Both generic metadata paths and the compact aliased-backyard
# path carry an explicit remainder comparison. Reverse all three while keeping
# first-match initialization intact so the mutant consistently selects the
# largest matching remainder instead.
mutate_fixed_promotion_remainder() {
  local source="$1"
  local temporary="${source}.mutation"

  awk '
    function count_character(text, character, count, position) {
      count = 0
      while ((position = index(text, character)) != 0) {
        count++
        text = substr(text, position + 1)
      }
      return count
    }

    {
      if (!inside &&
          ($0 ~ /static[[:space:]]+bool[[:space:]]+find_promotion_candidate[[:space:]]*[(]/ ||
           $0 ~ /static[[:space:]]+bool[[:space:]]+find_promotion_candidates_aliased[[:space:]]*[(]/)) {
        inside = 1
        opened = 0
        closed = 0
        functions++
      }

      if (inside && $0 ~ /r_cand < best_r/) {
        sub(/r_cand < best_r/, "r_cand > best_r")
        mutations++
      }

      if (inside && $0 ~ /remainder < candidate->r/) {
        sub(/remainder < candidate->r/, "remainder > candidate->r")
        mutations++
      }

      print

      if (inside) {
        opened += count_character($0, "{")
        closed += count_character($0, "}")
        if (opened > 0 && opened == closed)
          inside = 0
      }
    }

    END {
      if (functions != 2 || mutations != 3 || inside)
        exit 1
    }
  ' "$source" >"$temporary" || {
    rm -f "$temporary"
    echo "FAIL: expected three fixed promotion remainder comparisons" >&2
    return 1
  }
  mv "$temporary" "$source"
}

compile_bcf_test_tree() {
  local tree="$1"
  local output="$2"
  # All mutants edit one C file. Keep the harness and unchanged objects
  # from this run's baseline, with identical headers and compiler flags.
  local source object changed=0
  local -a objects=()
  local -a sources=(
    tests/test_bcf_all.c
    src/{bcf_filter,bcf_fixed_hot,bcfx_filter,bcf_query,bcf_gate,bcf_policy}.c
    src/{bcf_fixed_management,bcfx_management}.c
  )
  for source in "${sources[@]}"; do
    object="$BASELINE_TREE/${source##*/}.o"
    if [[ "$tree" == "$BASELINE_TREE" ]] ||
       ! cmp -s "$tree/$source" "$BASELINE_TREE/$source"; then
      object="$tree/${source##*/}.o"
      "$CC_BIN" -std=c11 -O1 -Wall -Wextra -Wno-unused-function -pedantic \
        -pthread -DDRAUGR_BCF_TESTING -DBCF_NO_BMI2 \
        -I"$tree/include" -I"$tree/src" -c "$tree/$source" -o "$object"
      changed=$((changed + 1))
    fi
    objects+=("$object")
  done
  if [[ "$tree" != "$BASELINE_TREE" && "$changed" != 1 ]]; then
    echo "FAIL: expected one changed translation unit in $tree, got $changed" >&2
    return 1
  fi
  "$CC_BIN" -pthread "${objects[@]}" -lm -o "$output"
}

# A killed native mutant must reach the assertion designated by its manifest
# property. An arbitrary assertion elsewhere in the selected fixture is not
# sensitivity evidence for that property.
is_designated_property_failure() {
  local status="$1"
  local log="$2"
  local property="$3"
  if [[ "$status" -eq 0 ]]; then
    return 1
  fi
  case "$status" in
    124|125|126|127|137|143)
      return 1
      ;;
  esac
  grep -Eq 'Assertion .* failed\.' "$log" &&
    ! grep -Fqx "MUTATION PROPERTY PASS: $property" "$log" &&
    grep -Fqx "MUTATION PROPERTY FAIL: $property" "$log"
}

require_negative_control_rejection() {
  local property="$1"
  local log="$TMP_DIR/negative-${property}.log"
  local status=0
  { timeout 180 "$BASELINE_BINARY" --mutation-property-negative-control "$property" \
      >"$log" 2>&1; } 2>/dev/null || status=$?
  if [[ "$status" -eq 0 ]] ||
     ! grep -Eq 'Assertion .* failed\.' "$log" ||
     grep -Fqx "MUTATION PROPERTY FAIL: $property" "$log"; then
    echo "FAIL: negative control did not produce an unrelated assertion for $property" >&2
    tail -20 "$log" >&2 || true
    return 1
  fi
  if is_designated_property_failure "$status" "$log" "$property"; then
    echo "FAIL: negative control was accepted as property $property" >&2
    tail -20 "$log" >&2 || true
    return 1
  fi
  echo "PASS: negative control rejected for $property"
}

compile_and_require_failure() {
  local name="$1"
  local category="$2"
  local property="$3"
  local tree="$TMP_DIR/$name"
  mkdir -p "$tree"
  cp -R "$BASELINE_TREE/include" "$BASELINE_TREE/src" "$BASELINE_TREE/tests" "$tree/"

  # The named property is intentionally checked against one separately built
  # baseline. This prevents a stale selector or broken baseline from
  # masquerading as a killed mutant below without recompiling it per mutant.
  local baseline_status=0
  { timeout 180 "$BASELINE_BINARY" --mutation-property "$property" \
      >"$tree/baseline.log" 2>&1; } 2>/dev/null || baseline_status=$?
  if [[ "$baseline_status" -ne 0 ]] ||
     ! grep -Fqx "MUTATION PROPERTY PASS: $property" "$tree/baseline.log"; then
    echo "FAIL: baseline did not establish mutation property $property" >&2
    tail -20 "$tree/baseline.log" >&2 || true
    return 1
  fi

  case "$name" in
    wrong-crumb-choice)
      test "$(grep -Fxc '  crumbs[1] = (d1 << 1u) | 1u;' \
        "$tree/src/bcfx_filter.c")" -eq 1
      sed -i 's/crumbs\[1\] = (d1 << 1u) | 1u;/crumbs[1] = (d1 << 1u) | 0u;/' \
        "$tree/src/bcfx_filter.c"
      ;;
    ignored-extension-bit)
      test "$(grep -Fxc '      stored_length == 0u ? 0u : (UINT32_C(1) << stored_length) - UINT32_C(1);' \
        "$tree/src/bcfx_filter.c")" -eq 1
      sed -i '/stored_length == 0u ? 0u :/s/UINT32_C(1);/UINT32_C(2);/' \
        "$tree/src/bcfx_filter.c"
      ;;
    reversed-promotion)
      test "$(grep -Foc 'x_pair_less(&candidate, &promoted)' \
        "$tree/src/bcfx_filter.c")" -eq 1
      sed -i 's/x_pair_less(&candidate, &promoted)/x_pair_less(\&promoted, \&candidate)/' \
        "$tree/src/bcfx_filter.c"
      ;;
    reversed-fixed-promotion)
      mutate_fixed_promotion_remainder "$tree/src/bcf_filter.c"
      ;;
    nontransactional-insert)
      # Full-bucket scratch is explicitly cache-line aligned.  Accept that
      # enduring representation detail while still requiring exactly one
      # staged front image in the named transactional helper.
      matches="$(sed -n '/^x_table_try_insert_decoded_unlocked(/,/^}/p' \
        "$tree/src/bcfx_filter.c" | \
        grep -Ec '^  (_Alignas\(64\) )?uint8_t front_copy\[64\];$' || true)"
      if [[ "$matches" -ne 1 ]]; then
        echo "FAIL: source shape changed: expected one staged X front image" >&2
        return 1
      fi
      sed -E -i '/^x_table_try_insert_decoded_unlocked\(/,/^}/ s/^  (_Alignas\(64\) )?uint8_t front_copy\[64\];/  uint8_t *front_copy = front;/' \
        "$tree/src/bcfx_filter.c"
      ;;
    skip-second-backyard)
      test "$(grep -Fxc '  for (uint32_t i = 0u; i < 2u; ++i) {' \
        "$tree/src/bcfx_filter.c")" -ge 1
      sed -i '/static bool x_table_lookup_mapped_unlocked/,/^}/ s/i < 2u/i < 1u/' \
        "$tree/src/bcfx_filter.c"
      ;;
    equal-load-first-choice)
      # Algorithm 2 selects candidate 1 on an equal load. This pins the
      # published deterministic tie direction and byte-stable layout; choosing
      # candidate 0 remains structurally valid BCF behavior.
      test "$(grep -Fxc '  if (count0 < count1) {' \
        "$tree/src/bcf_filter.c")" -eq 1
      sed -i 's/^  if (count0 < count1) {/  if (count0 <= count1) {/' \
        "$tree/src/bcf_filter.c"
      ;;
    wrong-generic-prefix-overflow)
      mutate_prefix_overflow_guard "$tree/src/bcf_filter.c" \
        mini_filter_insert_with_view
      ;;
    wrong-bcf53-prefix-overflow)
      mutate_prefix_overflow_guard "$tree/src/bcf_filter.c" \
        mini_filter_insert_bcf53_front_scalar_with_view
      ;;
    wrong-bcf36-prefix-overflow)
      mutate_prefix_overflow_guard "$tree/src/bcf_filter.c" \
        mini_filter_insert_bcf36_front_with_view
      ;;
    dropped-x-shift-record)
      mutate_x_shift_record "$tree/src/bcfx_filter.c"
      ;;
    wrong-batch-result-bit)
      mutate_batch_result_bits "$tree/src/bcfx_filter.c"
      ;;
    dropped-merge-multiplicity)
      test "$(grep -Fxc '      for (size_t i = front_count; i < group_count; i++) {' \
        "$tree/src/bcf_filter.c")" -eq 1
      sed -i 's/i < group_count/i + 1u < group_count/' \
        "$tree/src/bcf_filter.c"
      ;;
  esac

  compile_bcf_test_tree "$tree" "$tree/test_bcf_all"
  local status=0
  { timeout 180 "$tree/test_bcf_all" --mutation-property "$property" \
      >"$tree/result.log" 2>&1; } 2>/dev/null || status=$?
  if ! is_designated_property_failure "$status" "$tree/result.log" "$property"; then
    echo "FAIL: mutation $name did not fail designated property $property" >&2
    tail -20 "$tree/result.log" >&2 || true
    return 1
  fi
  case "$category" in
    semantic-correctness)
      semantic_correctness=$((semantic_correctness + 1))
      ;;
    paper-correspondence)
      paper_correspondence=$((paper_correspondence + 1))
      ;;
    transactional-error-path)
      transactional_error_path=$((transactional_error_path + 1))
      ;;
    optimization-performance)
      optimization_performance=$((optimization_performance + 1))
      ;;
    *)
      echo "FAIL: unknown mutation category: $category" >&2
      return 1
      ;;
  esac
  echo "PASS: [$category] $property rejects mutation $name"
}

# `category:name:property`; keep every mutation, but do not conflate literal
# paper/layout correspondence with semantic membership correctness. Each
# property is a narrow selector in test_bcf_all, not an aggregate-suite crash.
mutations=(
  "semantic-correctness:wrong-crumb-choice:x_crumb_choice"
  "semantic-correctness:ignored-extension-bit:x_extension_matching"
  "semantic-correctness:reversed-promotion:x_promotion_minimum"
  "semantic-correctness:reversed-fixed-promotion:fixed_promotion_minimum"
  "transactional-error-path:nontransactional-insert:x_insert_rollback"
  "semantic-correctness:skip-second-backyard:x_second_backyard_lookup"
  "paper-correspondence:equal-load-first-choice:fixed_equal_load_layout"
  "semantic-correctness:wrong-generic-prefix-overflow:fixed_prefix_generic"
  "semantic-correctness:wrong-bcf53-prefix-overflow:fixed_prefix_bcf53"
  "semantic-correctness:wrong-bcf36-prefix-overflow:fixed_prefix_bcf36"
  "semantic-correctness:dropped-x-shift-record:x_shift_preservation"
  "semantic-correctness:wrong-batch-result-bit:x_batch_result_mask"
  "semantic-correctness:dropped-merge-multiplicity:fixed_merge_multiplicity"
)

if [[ -n "$MUTATION_FILTER" ]]; then
  selected=()
  for entry in "${mutations[@]}"; do
    remainder="${entry#*:}"
    mutation="${remainder%%:*}"
    if [[ "$mutation" == "$MUTATION_FILTER" ]]; then
      selected+=("$entry")
    fi
  done
  if [[ "${#selected[@]}" -ne 1 ]]; then
    echo "FAIL: unknown mutation selector: $MUTATION_FILTER" >&2
    exit 2
  fi
  mutations=("${selected[@]}")
fi

# Build a single unmodified executable for every property baseline. Each
# mutation gets a separate link with its own edited translation unit.
BASELINE_TREE="$TMP_DIR/baseline"
mkdir -p "$BASELINE_TREE/tests"
cp -R "$ROOT_DIR/include" "$ROOT_DIR/src" "$BASELINE_TREE/"
cp "$ROOT_DIR/tests/test_bcf_all.c" "$ROOT_DIR/tests/bcf_ref_model.h" \
  "$ROOT_DIR/tests/bcf_test_fixtures.h" "$BASELINE_TREE/tests/"
BASELINE_BINARY="$BASELINE_TREE/test_bcf_all"
compile_bcf_test_tree "$BASELINE_TREE" "$BASELINE_BINARY"

for entry in "${mutations[@]}"; do
  remainder="${entry#*:}"
  property="${remainder#*:}"
  require_negative_control_rejection "$property"
done

for entry in "${mutations[@]}"; do
  category="${entry%%:*}"
  remainder="${entry#*:}"
  mutation="${remainder%%:*}"
  property="${remainder#*:}"
  compile_and_require_failure "$mutation" "$category" "$property"
done

echo "PASS: mutation sensitivity categories (not a correctness score):"
echo "      semantic-correctness=$semantic_correctness"
echo "      paper-correspondence=$paper_correspondence"
echo "      transactional-error-path=$transactional_error_path"
echo "      optimization-performance=$optimization_performance"
