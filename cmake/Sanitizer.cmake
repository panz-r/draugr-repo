# Shared sanitizer configuration for the library and test targets.
# Benchmark targets intentionally do not use these flags.

set(DRAUGR_SANITIZER_COMPILE_FLAGS)
set(DRAUGR_SANITIZER_LINK_FLAGS)
set(DRAUGR_SANITIZER_ENABLED OFF)

if(ENABLE_TSAN AND (ENABLE_ASAN OR ENABLE_UBSAN))
    message(FATAL_ERROR
        "ENABLE_TSAN cannot be combined with ENABLE_ASAN or ENABLE_UBSAN")
endif()

if(ENABLE_ASAN)
    list(APPEND DRAUGR_SANITIZER_COMPILE_FLAGS
        -fsanitize=address
        -fno-omit-frame-pointer)
    list(APPEND DRAUGR_SANITIZER_LINK_FLAGS -fsanitize=address)
    set(DRAUGR_SANITIZER_ENABLED ON)
endif()

if(ENABLE_UBSAN)
    # A sanitizer run must stop at the first invalid operation. Enforce this
    # in the generated checks, not only through UBSAN_OPTIONS: recoverable
    # null-pointer reports can otherwise leave invalid continuation paths that
    # GCC diagnoses during LTO (including subsequent atomic byte accesses).
    # All undefined-behavior checks remain enabled; release code is unchanged.
    list(APPEND DRAUGR_SANITIZER_COMPILE_FLAGS
        -fsanitize=undefined -fno-sanitize-recover=undefined)
    list(APPEND DRAUGR_SANITIZER_LINK_FLAGS -fsanitize=undefined)
    set(DRAUGR_SANITIZER_ENABLED ON)
endif()

if(ENABLE_TSAN)
    list(APPEND DRAUGR_SANITIZER_COMPILE_FLAGS
        -fsanitize=thread
        -fno-omit-frame-pointer)
    list(APPEND DRAUGR_SANITIZER_LINK_FLAGS -fsanitize=thread)
    set(DRAUGR_SANITIZER_ENABLED ON)
endif()

function(draugr_apply_sanitizer_compile TARGET_NAME)
    if(DRAUGR_SANITIZER_COMPILE_FLAGS)
        target_compile_options(
            ${TARGET_NAME} PRIVATE ${DRAUGR_SANITIZER_COMPILE_FLAGS})
    endif()
endfunction()

function(draugr_apply_sanitizer_link TARGET_NAME)
    if(DRAUGR_SANITIZER_LINK_FLAGS)
        target_link_options(
            ${TARGET_NAME} PRIVATE ${DRAUGR_SANITIZER_LINK_FLAGS})
    endif()
endfunction()

function(draugr_apply_sanitizer TARGET_NAME)
    draugr_apply_sanitizer_compile(${TARGET_NAME})
    draugr_apply_sanitizer_link(${TARGET_NAME})
endfunction()
