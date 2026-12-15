# ─── CTest Pipeline Module ─────────────────────────────────────────
#
# register_test_pipeline(COMPONENT
#   TIER_1  test1  TIER_2  test2  ...
# )
#
# Chains the given test targets into a sequential pipeline per tier.
# Each tier is labelled with the component name and tier label.
# If a tier is omitted, the chain bridges over it automatically.
#
# Usage example:
#   register_test_pipeline(filters
#     UNIT_FAST    test_filter_combined
#     UNIT_LARGE   test_filter_edge_cases
#     PROPERTY_FAST  test_amq_property
#     PROPERTY_LARGE test_amq_property_large
#     FUZZ_FAST      test_qf_fuzz_combined
#     FUZZ_LARGE     test_qf_fuzz_combined_large
#     VERIFICATION   test_filter_cbmc
#   )
#
# Generated labels:
#   - "filters;unit-fast"      → ctest -L filters -L unit-fast
#   - "filters;property-large" → ctest -L filters -L property-large
#   - "filters"                → ctest -L filters  (entire pipeline)

function(register_test_pipeline COMPONENT)
    set(_TIER_NAMES
        UNIT_FAST       UNIT_LARGE
        PROPERTY_FAST   FUZZ_FAST   VERIFICATION_FAST
        PROPERTY_LARGE  FUZZ_LARGE  VERIFICATION_LARGE
        VERIFICATION
    )

    # Parse positional args: TIER_NAME TEST_NAME TIER_NAME TEST_NAME ...
    set(_args ${ARGN})
    list(LENGTH _args _nargs)

    if(NOT _nargs GREATER 0)
        message(WARNING "register_test_pipeline(${COMPONENT}): no tiers specified")
        return()
    endif()

    math(EXPR _remainder "${_nargs} % 2")
    if(NOT _remainder EQUAL 0)
        message(WARNING "register_test_pipeline(${COMPONENT}): odd number of arguments")
        return()
    endif()

    set(_previous "")

    foreach(_i RANGE 0 ${_nargs} 2)
        math(EXPR _j "${_i} + 1")
        if(_j GREATER ${_nargs})
            break()
        endif()

        list(GET _args ${_i} _tier_name)
        list(GET _args ${_j} _test_name)

        # Verify the tier name is recognized
        list(FIND _TIER_NAMES "${_tier_name}" _tier_idx)
        if(_tier_idx EQUAL -1)
            message(WARNING "register_test_pipeline(${COMPONENT}): unknown tier '${_tier_name}'")
            continue()
        endif()

        # Build the label (lowercase, hyphens)
        string(TOLOWER "${_tier_name}" _label)
        string(REPLACE "_" "-" _label "${_label}")
        set(_full_label "${COMPONENT};${_label}")

        # Preserve semantic labels assigned at registration time (for example
        # "merge" or "concurrent") while adding pipeline selection labels.
        # Replacing LABELS here made `ctest -L merge` silently omit every
        # merge test that also participated in a component pipeline.
        get_property(_existing_labels TEST ${_test_name} PROPERTY LABELS)
        set(_labels ${_existing_labels} ${COMPONENT} ${_label})
        list(REMOVE_DUPLICATES _labels)
        set_tests_properties(${_test_name} PROPERTIES LABELS "${_labels}")

        # Chain to previous tier if it exists
        if(_previous)
            set_tests_properties(${_test_name} PROPERTIES DEPENDS ${_previous})
        endif()

        set(_previous ${_test_name})
    endforeach()
endfunction()
