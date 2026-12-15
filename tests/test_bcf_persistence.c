#include "bcf_management_cases.h"
#include "draugr/bcf_filter_persistence.h"
#include "draugr/bcf_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DRAUGR_BCF_PERSISTENCE_FAULT_ALLOC
/* This target interposes Draugr's direct allocation calls in its own
 * executable. It cannot observe allocator calls made internally by a shared
 * library, so qsort is wrapped separately to prevent an indirectly allocating
 * libc sort from returning to the store path. */
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
void *__real_aligned_alloc(size_t alignment, size_t size);
void __real_free(void *pointer);
typedef int (*persistence_qsort_compare_fn)(const void *, const void *);
void __real_qsort(void *base, size_t count, size_t size,
                  persistence_qsort_compare_fn compare);

static _Thread_local bool persistence_fault_armed;
static _Thread_local bool persistence_fault_injecting;
static _Thread_local size_t persistence_fault_call;
static _Thread_local size_t persistence_fault_at;
static _Thread_local bool persistence_fault_triggered;
static _Thread_local size_t persistence_qsort_calls;
enum { PERSISTENCE_FAULT_LEDGER_CAPACITY = 256 };
static _Thread_local void *persistence_fault_ledger[PERSISTENCE_FAULT_LEDGER_CAPACITY];
static _Thread_local size_t persistence_fault_outstanding;

static void persistence_fault_track_add(void *pointer) {
  if (!persistence_fault_armed || pointer == NULL)
    return;
  assert(persistence_fault_outstanding < PERSISTENCE_FAULT_LEDGER_CAPACITY);
  persistence_fault_ledger[persistence_fault_outstanding++] = pointer;
}

static void persistence_fault_track_remove(void *pointer) {
  if (!persistence_fault_armed || pointer == NULL)
    return;
  for (size_t i = 0u; i < persistence_fault_outstanding; ++i) {
    if (persistence_fault_ledger[i] == pointer) {
      persistence_fault_ledger[i] =
          persistence_fault_ledger[--persistence_fault_outstanding];
      return;
    }
  }
}

static bool persistence_fault_now(void) {
  if (!persistence_fault_armed || !persistence_fault_injecting)
    return false;
  persistence_fault_call++;
  if (persistence_fault_call != persistence_fault_at)
    return false;
  persistence_fault_triggered = true;
  return true;
}

void *__wrap_malloc(size_t size) {
  void *result = persistence_fault_now() ? NULL : __real_malloc(size);
  persistence_fault_track_add(result);
  return result;
}

void *__wrap_calloc(size_t count, size_t size) {
  void *result = persistence_fault_now() ? NULL : __real_calloc(count, size);
  persistence_fault_track_add(result);
  return result;
}

void *__wrap_realloc(void *pointer, size_t size) {
  if (persistence_fault_now())
    return NULL;
  void *result = __real_realloc(pointer, size);
  if (result != NULL) {
    persistence_fault_track_remove(pointer);
    persistence_fault_track_add(result);
  } else if (size == 0u) {
    persistence_fault_track_remove(pointer);
  }
  return result;
}

void *__wrap_aligned_alloc(size_t alignment, size_t size) {
  void *result = persistence_fault_now() ? NULL :
      __real_aligned_alloc(alignment, size);
  persistence_fault_track_add(result);
  return result;
}

void __wrap_free(void *pointer) {
  persistence_fault_track_remove(pointer);
  __real_free(pointer);
}

void __wrap_qsort(void *base, size_t count, size_t size,
                  persistence_qsort_compare_fn compare) {
  persistence_qsort_calls++;
  __real_qsort(base, count, size, compare);
}

static void persistence_fault_begin(size_t fail_at) {
  persistence_fault_call = 0u;
  persistence_fault_at = fail_at;
  persistence_fault_triggered = false;
  persistence_fault_outstanding = 0u;
  persistence_qsort_calls = 0u;
  persistence_fault_armed = true;
  persistence_fault_injecting = true;
}

static size_t persistence_fault_pause(void) {
  persistence_fault_injecting = false;
  return persistence_fault_call;
}

static void persistence_fault_end(void) {
  persistence_fault_injecting = false;
  persistence_fault_armed = false;
}

static void persistence_fault_assert_no_leaks(void) {
  assert(persistence_fault_outstanding == 0u);
}
#endif

static bcf_options_t persistence_options(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(16u, 3u);
  return options;
}

static uint64_t test_crc64(const uint8_t *bytes, size_t count) {
  uint64_t crc = 0u;
  for (size_t i = 0u; i < count; ++i) {
    uint8_t byte = (i >= 80u && i < 88u) ? 0u : bytes[i];
    crc ^= (uint64_t)byte << 56u;
    for (unsigned bit = 0u; bit < 8u; ++bit)
      crc = (crc & (UINT64_C(1) << 63u)) != 0u ?
          (crc << 1u) ^ UINT64_C(0x42f0e1eba9ea3693) : crc << 1u;
  }
  return crc;
}
#ifdef DRAUGR_BCF_PERSISTENCE_FAULT_ALLOC
static void test_put_u16(uint8_t *bytes, uint16_t value) {
  for (unsigned i = 0u; i < 2u; ++i) bytes[i] = (uint8_t)(value >> (8u * i));
}
#endif
static void test_put_u64(uint8_t *bytes, uint64_t value) {
  for (unsigned i = 0u; i < 8u; ++i) bytes[i] = (uint8_t)(value >> (8u * i));
}
static void test_put_u32(uint8_t *bytes, uint32_t value) {
  for (unsigned i = 0u; i < 4u; ++i) bytes[i] = (uint8_t)(value >> (8u * i));
}
#ifndef DRAUGR_BCF_PERSISTENCE_FAULT_ALLOC
static uint64_t test_get_u64(const uint8_t *bytes) {
  uint64_t value = 0u;
  for (unsigned i = 0u; i < 8u; ++i)
    value |= (uint64_t)bytes[i] << (8u * i);
  return value;
}

static uint64_t persistence_mix64(uint64_t value) {
  value += UINT64_C(0x9e3779b97f4a7c15);
  value = (value ^ (value >> 30u)) * UINT64_C(0xbf58476d1ce4e5b9);
  value = (value ^ (value >> 27u)) * UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31u);
}

static void test_fixed_common(void) {
  bcf_options_t options = persistence_options();
  bcf_err_t error = BCF_OK;
  struct bcf53_t *source = bcf53_create(&options, &error);
  assert(source != NULL && error == BCF_OK);
  assert(bcf53_insert(source, UINT64_C(1)) == BCF_OK);
  assert(bcf53_insert(source, UINT64_C(1)) == BCF_OK);
  assert(bcf53_insert(source, UINT64_C(7)) == BCF_OK);
  size_t required = 0u;
  assert(bcf53_persistence_size(source, &required) == BCF_OK);
  uint8_t *allocation = malloc(required + 1u);
  assert(allocation != NULL);
  uint8_t *bytes = allocation + 1u; /* Deliberately unaligned input/output. */
  memset(bytes, 0xa5, required);
  size_t written = 0u;
  assert(bcf53_persistence_store(source, UINT64_C(0x1234), bytes, required - 1u,
                                 &written) == BCF_ERR_BUFFER_TOO_SMALL);
  assert(written == required && bytes[0] == 0xa5);
  written = SIZE_MAX;
  assert(bcf53_persistence_store(source, UINT64_C(0x1234), NULL, required,
                                 &written) == BCF_ERR_INVALID_PARAM);
  assert(written == 0u && bytes[0] == 0xa5);
  assert(bcf53_persistence_store(source, UINT64_C(0x1234), bytes, required,
                                 &written) == BCF_OK && written == required);
  bcf_persistence_info_t stream;
  assert(bcf_persistence_inspect(bytes, written, &stream) == BCF_OK);
  assert(stream.profile == BCF_PROFILE_53 && stream.record_count == 3u &&
         stream.hash_domain_id == UINT64_C(0x1234));
  struct bcf53_t *loaded = bcf53_persistence_load(bytes, written,
      UINT64_C(0x1234), &error);
  assert(loaded != NULL && error == BCF_OK && bcf53_validate(loaded));
  assert(bcf53_count(loaded) == bcf53_count(source));
  bcf_info_t source_info, loaded_info;
  assert(bcf53_get_info(source, &source_info) == BCF_OK);
  assert(bcf53_get_info(loaded, &loaded_info) == BCF_OK);
  assert(loaded_info.base_front_buckets == source_info.base_front_buckets &&
         loaded_info.max_expansions == source_info.max_expansions &&
         loaded_info.max_owned_bytes == source_info.max_owned_bytes);
  uint8_t *roundtrip = malloc(required);
  assert(roundtrip != NULL);
  assert(bcf53_persistence_store(loaded, UINT64_C(0x1234), roundtrip, required,
                                 &written) == BCF_OK);
  assert(memcmp(bytes, roundtrip, required) == 0);
  assert(bcf53_persistence_load(bytes, written, UINT64_C(0x1235), &error) == NULL);
  assert(error == BCF_ERR_INVALID_PARAM);
  for (size_t length = 0u; length < required; ++length) {
    assert(bcf53_persistence_load(bytes, length, UINT64_C(0x1234), &error) == NULL);
    assert(error == BCF_ERR_INTEGRITY);
  }
  for (size_t offset = 0u; offset < BCF_PERSISTENCE_HEADER_BYTES; ++offset) {
    uint8_t saved = bytes[offset];
    bytes[offset] ^= 1u;
    assert(bcf53_persistence_load(bytes, required, UINT64_C(0x1234), &error) == NULL);
    assert(error == BCF_ERR_INTEGRITY);
    bytes[offset] = saved;
  }
  uint8_t saved_profile = bytes[12u];
  bytes[12u] = UINT8_MAX;
  test_put_u64(bytes + 80u, test_crc64(bytes, required));
  assert(bcf_persistence_inspect(bytes, required, &stream) == BCF_ERR_INTEGRITY);
  bytes[12u] = saved_profile;
  test_put_u64(bytes + 80u, test_crc64(bytes, required));
  uint8_t saved_count[8];
  memcpy(saved_count, bytes + 64u, sizeof(saved_count));
  test_put_u64(bytes + 64u, UINT64_MAX);
  test_put_u64(bytes + 80u, test_crc64(bytes, required));
  assert(bcf_persistence_inspect(bytes, required, &stream) == BCF_ERR_OVERFLOW);
  memcpy(bytes + 64u, saved_count, sizeof(saved_count));
  test_put_u64(bytes + 80u, test_crc64(bytes, required));
  /* Canonical ordering is part of framing, not only a property of our writer. */
  assert(memcmp(bytes + BCF_PERSISTENCE_HEADER_BYTES,
                bytes + BCF_PERSISTENCE_HEADER_BYTES + 16u, 8u) != 0);
  uint8_t first[8];
  memcpy(first, bytes + BCF_PERSISTENCE_HEADER_BYTES, sizeof(first));
  memcpy(bytes + BCF_PERSISTENCE_HEADER_BYTES,
         bytes + BCF_PERSISTENCE_HEADER_BYTES + 16u, sizeof(first));
  memcpy(bytes + BCF_PERSISTENCE_HEADER_BYTES + 16u, first, sizeof(first));
  test_put_u64(bytes + 80u, test_crc64(bytes, required));
  assert(bcf53_persistence_load(bytes, required, UINT64_C(0x1234), &error) == NULL);
  assert(error == BCF_ERR_INTEGRITY);
  memcpy(first, bytes + BCF_PERSISTENCE_HEADER_BYTES, sizeof(first));
  memcpy(bytes + BCF_PERSISTENCE_HEADER_BYTES,
         bytes + BCF_PERSISTENCE_HEADER_BYTES + 16u, sizeof(first));
  memcpy(bytes + BCF_PERSISTENCE_HEADER_BYTES + 16u, first, sizeof(first));
  test_put_u64(bytes + 80u, test_crc64(bytes, required));
  /* A failed decode never changes an unrelated committed object. */
  bytes[0] ^= 1u;
  assert(bcf53_persistence_load(bytes, required, UINT64_C(0x1234), &error) == NULL);
  assert(bcf53_validate(source) && bcf53_count(source) == 3u);
  bytes[0] ^= 1u;
  bcf53_destroy(loaded);
  bcf53_destroy(source);
  free(roundtrip);
  free(allocation);
}

/* Store is an integrity boundary, not a logical-record salvage operation.
 * Preserve valid canonical records and counts while breaking only the fixed
 * front-prefix invariant: a full front containing 0..50 owns a backyard 200;
 * replacing its first front remainder with 250 puts a smaller owned record in
 * the backyard. */
static void test_store_rejects_invalid_fixed_prefix(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 0u);
  bcf_err_t error = BCF_OK;
  struct bcf53_t *source = bcf53_create(&options, &error);
  assert(source != NULL && error == BCF_OK);
  bcf_filter_t *core = bcf53_internal_core(source);
  assert(core != NULL);

  for (uint32_t remainder = 0u; remainder <= 50u; ++remainder) {
    uint64_t fingerprint = 0u;
    assert(bcf_filter_encode_fingerprint(core, 0u, 0u, remainder,
                                         &fingerprint));
    assert(bcf53_insert(source, fingerprint) == BCF_OK);
  }
  uint64_t overflow = 0u;
  assert(bcf_filter_encode_fingerprint(core, 0u, 0u, 200u, &overflow));
  assert(bcf53_insert(source, overflow) == BCF_OK);
  assert(bcf53_validate(source));

  size_t required = 0u;
  assert(bcf53_persistence_size(source, &required) == BCF_OK);
  uint8_t *bytes = malloc(required);
  assert(bytes != NULL);
  memset(bytes, 0xa5, required);

  /* BCF53's tested fixture has an unshifted, byte-wide front remainder
   * region. Alter its first logical remainder without touching metadata or
   * the separately valid backyard record. */
  assert(core->front_element_bits == 8u && core->front_data_bit_offset == 0u);
  const size_t front_data_byte = (core->front_meta_bits + 7u) / 8u;
  core->front_buckets[front_data_byte] = 250u;
  assert(!bcf53_validate(source));
  size_t written = SIZE_MAX;
  assert(bcf53_persistence_store(source, UINT64_C(0x1234), bytes, required,
                                 &written) == BCF_ERR_INTEGRITY);
  assert(written == 0u);
  for (size_t i = 0u; i < required; ++i)
    assert(bytes[i] == 0xa5);

  free(bytes);
  bcf53_destroy(source);
}

/* V1 records are sorted before load.  These two one-owner fixtures force
 * direct construction to seed a complete front and use the established exact
 * tail placement.  Re-serializing checks the exact logical multiset, including
 * the X retained tag, rather than relying on a byte-level bucket layout. */
static void test_sorted_restore_owner_tails(void) {
  const uint64_t fixed_domain = UINT64_C(0x5c1e3d7a9b02f461);
  bcf_options_t fixed_options = BCF_OPTIONS_INIT(1u, 0u);
  bcf_err_t error = BCF_OK;
  struct bcf53_t *fixed = bcf53_create(&fixed_options, &error);
  assert(fixed != NULL && error == BCF_OK);
  bcf_filter_t *core = bcf53_internal_core(fixed);
  for (uint32_t remainder = 0u; remainder < 61u; ++remainder) {
    uint64_t canonical = 0u;
    assert(bcf_filter_encode_fingerprint(core, 0u, 0u, remainder, &canonical));
    assert(bcf53_insert(fixed, canonical) == BCF_OK);
  }
  size_t fixed_bytes = 0u, written = 0u;
  assert(bcf53_persistence_size(fixed, &fixed_bytes) == BCF_OK);
  uint8_t *fixed_stream = malloc(fixed_bytes);
  uint8_t *fixed_roundtrip = malloc(fixed_bytes);
  assert(fixed_stream != NULL && fixed_roundtrip != NULL);
  assert(bcf53_persistence_store(fixed, fixed_domain, fixed_stream, fixed_bytes,
                                 &written) == BCF_OK && written == fixed_bytes);
  struct bcf53_t *fixed_loaded = bcf53_persistence_load(
      fixed_stream, fixed_bytes, fixed_domain, &error);
  assert(fixed_loaded != NULL && error == BCF_OK && bcf53_validate(fixed_loaded));
  assert(bcf53_count(fixed_loaded) == 61u);
  assert(bcf53_persistence_store(fixed_loaded, fixed_domain, fixed_roundtrip,
                                 fixed_bytes, &written) == BCF_OK &&
         memcmp(fixed_stream, fixed_roundtrip, fixed_bytes) == 0);
  bcf53_destroy(fixed_loaded);
  bcf53_destroy(fixed);
  free(fixed_roundtrip);
  free(fixed_stream);

  const uint64_t x_domain = UINT64_C(0x1a4c7e3f96b205d8);
  bcf_options_t x_options = BCF_OPTIONS_INIT(1u, 3u);
  struct bcf53x_t *x = bcf53x_create(&x_options, &error);
  assert(x != NULL && error == BCF_OK);
  /* The first exact X3 replay grows the source to level three. Equal copies
   * then force the maximal-prefix selector to split one structural tie. */
  for (uint32_t copy = 0u; copy < 60u; ++copy)
    assert(bcf53x_reinsert(x, 0u, 3u) == BCF_OK);
  assert(bcf53x_validate(x) && bcf53x_count(x) == 60u);
  size_t x_bytes = 0u;
  assert(bcf53x_persistence_size(x, &x_bytes) == BCF_OK);
  uint8_t *x_stream = malloc(x_bytes);
  uint8_t *x_roundtrip = malloc(x_bytes);
  assert(x_stream != NULL && x_roundtrip != NULL);
  assert(bcf53x_persistence_store(x, x_domain, x_stream, x_bytes, &written) ==
         BCF_OK && written == x_bytes);
  struct bcf53x_t *x_loaded = bcf53x_persistence_load(
      x_stream, x_bytes, x_domain, &error);
  assert(x_loaded != NULL && error == BCF_OK && bcf53x_validate(x_loaded));
  assert(bcf53x_count(x_loaded) == 60u);
  assert(bcf53x_persistence_store(x_loaded, x_domain, x_roundtrip, x_bytes,
                                  &written) == BCF_OK &&
         memcmp(x_stream, x_roundtrip, x_bytes) == 0);
  bcf53x_destroy(x_loaded);
  bcf53x_destroy(x);
  free(x_roundtrip);
  free(x_stream);
}

#define TEST_FIXED_VARIANT(prefix)                                           \
  do {                                                                        \
    bcf_options_t options = persistence_options();                            \
    bcf_err_t error = BCF_OK;                                                 \
    struct prefix##_t *source = prefix##_create(&options, &error);            \
    assert(source != NULL && error == BCF_OK);                                \
    assert(prefix##_insert(source, UINT64_C(3)) == BCF_OK);                   \
    size_t bytes = 0u, written = 0u;                                          \
    assert(prefix##_persistence_size(source, &bytes) == BCF_OK);              \
    uint8_t *buffer = malloc(bytes); assert(buffer != NULL);                  \
    assert(prefix##_persistence_store(source, UINT64_C(9), buffer, bytes,     \
                                      &written) == BCF_OK);                    \
    struct prefix##_t *loaded = prefix##_persistence_load(buffer, written,    \
        UINT64_C(9), &error);                                                 \
    assert(loaded != NULL && error == BCF_OK && prefix##_validate(loaded));   \
    assert(prefix##_count(loaded) == prefix##_count(source));                 \
    prefix##_destroy(loaded); prefix##_destroy(source); free(buffer);         \
  } while (0)

#define TEST_X_VARIANT(prefix, m_, rem_)                                     \
  do {                                                                        \
    bcf_options_t options = persistence_options();                            \
    bcf_err_t error = BCF_OK;                                                 \
    struct prefix##_t *source = prefix##_create(&options, &error);            \
    assert(source != NULL && error == BCF_OK);                                \
    const uint64_t domain = UINT64_C(16) * (m_) * (UINT64_C(1) << (rem_));   \
    /* X1--X3 use nonzero extension values. These records are valid exact     \
     * replays but fail a fixed-width canonical range check. */                \
    assert(prefix##_reinsert(source, UINT64_C(0), 0u) == BCF_OK);              \
    assert(prefix##_reinsert(source, domain + 1u, 1u) == BCF_OK);              \
    assert(prefix##_reinsert(source, domain * 3u + 2u, 2u) == BCF_OK);         \
    assert(prefix##_reinsert(source, domain * 7u + 3u, 3u) == BCF_OK);         \
    assert(prefix##_reinsert(source, domain * 7u + 3u, 3u) == BCF_OK);         \
    /* V1 canonical order is extension-major. Keep all eight nonempty here so
     * the load path's bounded eight-run h merge is exercised for every X
     * variant, including empty-free intermediate extension runs. */            \
    for (uint32_t extension = 0u; extension < 8u; ++extension)                 \
      assert(prefix##_reinsert(source, domain * extension + 64u + extension, 3u) == BCF_OK); \
    bcf_x_insert_info_t inserted = {0u};                                      \
    assert(prefix##_insert(source, domain * 15u + 4u, &inserted) == BCF_OK);  \
    assert(inserted.preferred_x == 3u && inserted.retained_x == 3u &&         \
           !inserted.fell_back);                                               \
    size_t bytes = 0u, written = 0u;                                          \
    assert(prefix##_persistence_size(source, &bytes) == BCF_OK);              \
    uint8_t *buffer = malloc(bytes + 1u); assert(buffer != NULL);             \
    assert(prefix##_persistence_store(source, UINT64_C(10), buffer + 1u,      \
                                      bytes, &written) == BCF_OK);             \
    bcf_persistence_info_t inspected;                                         \
    assert(bcf_persistence_inspect(buffer + 1u, written, &inspected) ==       \
           BCF_OK && inspected.saved_level == 3u &&                           \
           inspected.record_count == prefix##_count(source));                 \
    struct prefix##_t *loaded = prefix##_persistence_load(buffer + 1u, written, \
        UINT64_C(10), &error);                                                \
    assert(loaded != NULL && error == BCF_OK && prefix##_validate(loaded));   \
    assert(prefix##_count(loaded) == prefix##_count(source));                 \
    const uint64_t positives[] = {                                             \
        0u, domain + 1u, domain * 3u + 2u, domain * 7u + 3u,                  \
        domain * 15u + 4u, domain * 3u + 2u + domain * 4u,                   \
        domain * 7u + 3u + domain * 8u};                                      \
    const uint64_t negatives[] = {                                             \
        domain * 2u + 1u, domain * 4u + 2u, domain * 8u + 3u,                \
        domain * 16u + 4u};                                                    \
    for (size_t i = 0u; i < sizeof(positives) / sizeof(*positives); ++i) {    \
      assert(prefix##_lookup(source, positives[i]));                           \
      assert(prefix##_lookup(loaded, positives[i]));                           \
    }                                                                           \
    for (size_t i = 0u; i < sizeof(negatives) / sizeof(*negatives); ++i) {    \
      assert(!prefix##_lookup(source, negatives[i]));                          \
      assert(!prefix##_lookup(loaded, negatives[i]));                          \
    }                                                                           \
    uint8_t *again = malloc(bytes); assert(again != NULL);                    \
    assert(prefix##_persistence_store(loaded, UINT64_C(10), again, bytes,     \
                                      &written) == BCF_OK);                    \
    assert(memcmp(buffer + 1u, again, bytes) == 0);                           \
    const size_t x_record_bytes =                                          \
        (bytes - BCF_PERSISTENCE_HEADER_BYTES) / prefix##_count(source);     \
    assert(x_record_bytes == 9u);                                             \
    uint8_t *last = buffer + 1u + BCF_PERSISTENCE_HEADER_BYTES +             \
        (prefix##_count(source) - 1u) * x_record_bytes;                      \
    test_put_u64(last, UINT64_MAX);                                            \
    test_put_u64(buffer + 1u + 80u, test_crc64(buffer + 1u, bytes));          \
    assert(bcf_persistence_inspect(buffer + 1u, bytes, &inspected) ==         \
           BCF_ERR_INTEGRITY);                                                 \
    assert(prefix##_persistence_load(buffer + 1u, bytes, UINT64_C(10),        \
        &error) == NULL && error == BCF_ERR_INTEGRITY);                       \
    memcpy(buffer + 1u, again, bytes);                                        \
    (buffer + 1u)[BCF_PERSISTENCE_HEADER_BYTES + 8u] = 4u;                    \
    test_put_u64(buffer + 1u + 80u, test_crc64(buffer + 1u, bytes));          \
    assert(bcf_persistence_inspect(buffer + 1u, bytes, &inspected) ==         \
           BCF_ERR_INTEGRITY);                                                 \
    assert(prefix##_persistence_load(buffer + 1u, bytes, UINT64_C(10),        \
        &error) == NULL && error == BCF_ERR_INTEGRITY);                       \
    prefix##_destroy(loaded); prefix##_destroy(source); free(again); free(buffer); \
  } while (0)

/* Empty persistence is deliberately table-driven: fixed and X stores both
 * exercise the shared no-record store path. Exercise a new filter and the
 * equally important reset-to-empty state for every public profile. */
typedef struct {
  bcf_profile_id_t profile;
  bcf_persistence_encoding_t encoding;
  void *(*create)(const bcf_options_t *, bcf_err_t *);
  void (*destroy)(void *);
  bcf_err_t (*insert_one)(void *, uint64_t);
  bcf_err_t (*reset)(void *);
  bool (*validate)(void *);
  size_t (*count)(void *);
  bcf_err_t (*serialized_size)(void *, size_t *);
  bcf_err_t (*store)(void *, uint64_t, uint8_t *, size_t, size_t *);
  void *(*load)(const uint8_t *, size_t, uint64_t, bcf_err_t *);
} persistence_empty_api_t;

#define DEFINE_PERSISTENCE_EMPTY_FIXED_API(prefix)                           \
  static void *prefix##_empty_create(const bcf_options_t *options,           \
                                      bcf_err_t *error) {                     \
    return prefix##_create(options, error);                                   \
  }                                                                            \
  static void prefix##_empty_destroy(void *filter) {                          \
    prefix##_destroy((struct prefix##_t *)filter);                            \
  }                                                                            \
  static bcf_err_t prefix##_empty_insert_one(void *filter, uint64_t key) {   \
    return prefix##_insert((struct prefix##_t *)filter, key);                 \
  }                                                                            \
  static bcf_err_t prefix##_empty_reset(void *filter) {                       \
    return prefix##_reset((struct prefix##_t *)filter);                       \
  }                                                                            \
  static bool prefix##_empty_validate(void *filter) {                         \
    return prefix##_validate((struct prefix##_t *)filter);                    \
  }                                                                            \
  static size_t prefix##_empty_count(void *filter) {                          \
    return prefix##_count((struct prefix##_t *)filter);                       \
  }                                                                            \
  static bcf_err_t prefix##_empty_size(void *filter, size_t *out) {          \
    return prefix##_persistence_size((struct prefix##_t *)filter, out);      \
  }                                                                            \
  static bcf_err_t prefix##_empty_store(void *filter, uint64_t domain,       \
      uint8_t *bytes, size_t byte_count, size_t *written) {                   \
    return prefix##_persistence_store((struct prefix##_t *)filter, domain,   \
                                      bytes, byte_count, written);            \
  }                                                                            \
  static void *prefix##_empty_load(const uint8_t *bytes, size_t byte_count,  \
                                   uint64_t domain, bcf_err_t *error) {       \
    return prefix##_persistence_load(bytes, byte_count, domain, error);      \
  }

#define DEFINE_PERSISTENCE_EMPTY_X_API(prefix)                               \
  static void *prefix##_empty_create(const bcf_options_t *options,           \
                                      bcf_err_t *error) {                     \
    return prefix##_create(options, error);                                   \
  }                                                                            \
  static void prefix##_empty_destroy(void *filter) {                          \
    prefix##_destroy((struct prefix##_t *)filter);                            \
  }                                                                            \
  static bcf_err_t prefix##_empty_insert_one(void *filter, uint64_t key) {   \
    return prefix##_insert((struct prefix##_t *)filter, key, NULL);          \
  }                                                                            \
  static bcf_err_t prefix##_empty_reset(void *filter) {                       \
    return prefix##_reset((struct prefix##_t *)filter);                       \
  }                                                                            \
  static bool prefix##_empty_validate(void *filter) {                         \
    return prefix##_validate((struct prefix##_t *)filter);                    \
  }                                                                            \
  static size_t prefix##_empty_count(void *filter) {                          \
    return prefix##_count((struct prefix##_t *)filter);                       \
  }                                                                            \
  static bcf_err_t prefix##_empty_size(void *filter, size_t *out) {          \
    return prefix##_persistence_size((struct prefix##_t *)filter, out);      \
  }                                                                            \
  static bcf_err_t prefix##_empty_store(void *filter, uint64_t domain,       \
      uint8_t *bytes, size_t byte_count, size_t *written) {                   \
    return prefix##_persistence_store((struct prefix##_t *)filter, domain,   \
                                      bytes, byte_count, written);            \
  }                                                                            \
  static void *prefix##_empty_load(const uint8_t *bytes, size_t byte_count,  \
                                   uint64_t domain, bcf_err_t *error) {       \
    return prefix##_persistence_load(bytes, byte_count, domain, error);      \
  }

DEFINE_PERSISTENCE_EMPTY_FIXED_API(bcf53)
DEFINE_PERSISTENCE_EMPTY_FIXED_API(bcf36)
DEFINE_PERSISTENCE_EMPTY_FIXED_API(bcf52t)
DEFINE_PERSISTENCE_EMPTY_X_API(bcf53x)
DEFINE_PERSISTENCE_EMPTY_X_API(bcf36x)
DEFINE_PERSISTENCE_EMPTY_X_API(bcf52tx)
#undef DEFINE_PERSISTENCE_EMPTY_FIXED_API
#undef DEFINE_PERSISTENCE_EMPTY_X_API

static void persistence_test_empty_state(const persistence_empty_api_t *api,
                                         void *filter) {
  const uint64_t domain = UINT64_C(0x5b06d2ce793841af);
  assert(api->validate(filter) && api->count(filter) == 0u);
  size_t bytes = 0u;
  assert(api->serialized_size(filter, &bytes) == BCF_OK);
  assert(bytes == BCF_PERSISTENCE_HEADER_BYTES);
  uint8_t *stream = malloc(bytes);
  uint8_t *again = malloc(bytes);
  assert(stream != NULL && again != NULL);
  size_t written = SIZE_MAX;
  assert(api->store(filter, domain, stream, bytes, &written) == BCF_OK);
  assert(written == bytes);
  bcf_persistence_info_t info;
  assert(bcf_persistence_inspect(stream, written, &info) == BCF_OK);
  assert(info.profile == api->profile && info.encoding == api->encoding &&
         info.record_count == 0u && info.serialized_bytes == bytes);
  bcf_err_t error = BCF_ERR_INTEGRITY;
  void *loaded = api->load(stream, written, domain, &error);
  assert(loaded != NULL && error == BCF_OK && api->validate(loaded) &&
         api->count(loaded) == 0u);
  written = SIZE_MAX;
  assert(api->store(loaded, domain, again, bytes, &written) == BCF_OK);
  assert(written == bytes && memcmp(stream, again, bytes) == 0);
  api->destroy(loaded);
  free(again);
  free(stream);
}

static const persistence_empty_api_t persistence_apis[] = {
      {BCF_PROFILE_53, BCF_PERSISTENCE_ENCODING_FIXED,
       bcf53_empty_create, bcf53_empty_destroy, bcf53_empty_insert_one,
       bcf53_empty_reset, bcf53_empty_validate, bcf53_empty_count,
       bcf53_empty_size, bcf53_empty_store, bcf53_empty_load},
      {BCF_PROFILE_36, BCF_PERSISTENCE_ENCODING_FIXED,
       bcf36_empty_create, bcf36_empty_destroy, bcf36_empty_insert_one,
       bcf36_empty_reset, bcf36_empty_validate, bcf36_empty_count,
       bcf36_empty_size, bcf36_empty_store, bcf36_empty_load},
      {BCF_PROFILE_52T, BCF_PERSISTENCE_ENCODING_FIXED,
       bcf52t_empty_create, bcf52t_empty_destroy, bcf52t_empty_insert_one,
       bcf52t_empty_reset, bcf52t_empty_validate, bcf52t_empty_count,
       bcf52t_empty_size, bcf52t_empty_store, bcf52t_empty_load},
      {BCF_PROFILE_53X, BCF_PERSISTENCE_ENCODING_X0_X3,
       bcf53x_empty_create, bcf53x_empty_destroy, bcf53x_empty_insert_one,
       bcf53x_empty_reset, bcf53x_empty_validate, bcf53x_empty_count,
       bcf53x_empty_size, bcf53x_empty_store, bcf53x_empty_load},
      {BCF_PROFILE_36X, BCF_PERSISTENCE_ENCODING_X0_X3,
       bcf36x_empty_create, bcf36x_empty_destroy, bcf36x_empty_insert_one,
       bcf36x_empty_reset, bcf36x_empty_validate, bcf36x_empty_count,
       bcf36x_empty_size, bcf36x_empty_store, bcf36x_empty_load},
      {BCF_PROFILE_52TX, BCF_PERSISTENCE_ENCODING_X0_X3,
       bcf52tx_empty_create, bcf52tx_empty_destroy, bcf52tx_empty_insert_one,
       bcf52tx_empty_reset, bcf52tx_empty_validate, bcf52tx_empty_count,
       bcf52tx_empty_size, bcf52tx_empty_store, bcf52tx_empty_load},
};

static void test_persistence_empty_streams(void) {
  for (size_t i = 0u;
       i < sizeof(persistence_apis) / sizeof(*persistence_apis); ++i) {
    bcf_options_t options = persistence_options();
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *filter = persistence_apis[i].create(&options, &error);
    assert(filter != NULL && error == BCF_OK);
    persistence_test_empty_state(&persistence_apis[i], filter);
    assert(persistence_apis[i].insert_one(filter, UINT64_C(0x7f)) == BCF_OK);
    assert(persistence_apis[i].count(filter) == 1u);
    assert(persistence_apis[i].reset(filter) == BCF_OK);
    persistence_test_empty_state(&persistence_apis[i], filter);
    persistence_apis[i].destroy(filter);
  }
}

/* Inspection must reject malformed geometry before load reaches its private
 * restore planners. Exercise both an impossible saved generation and an
 * otherwise-valid saved generation with an impossible stored level ceiling. */
static void test_persistence_rejects_impossible_geometry(void) {
  enum { MAX_FRONT_BUCKETS = 1u << 30u };
  const uint64_t domain = UINT64_C(0x0d3ed5782a96f14b);
  for (size_t i = 0u;
       i < sizeof(persistence_apis) / sizeof(*persistence_apis); ++i) {
    const persistence_empty_api_t *api = &persistence_apis[i];
    bcf_options_t options = persistence_options();
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *source = api->create(&options, &error);
    assert(source != NULL && error == BCF_OK);
    size_t bytes = 0u, written = 0u;
    assert(api->serialized_size(source, &bytes) == BCF_OK);
    assert(bytes == BCF_PERSISTENCE_HEADER_BYTES);
    uint8_t valid[BCF_PERSISTENCE_HEADER_BYTES];
    uint8_t mutated[BCF_PERSISTENCE_HEADER_BYTES];
    assert(api->store(source, domain, valid, bytes, &written) == BCF_OK &&
           written == bytes);

    memcpy(mutated, valid, bytes);
    const uint32_t impossible_saved_level =
        api->encoding == BCF_PERSISTENCE_ENCODING_X0_X3 ? 2u : 1u;
    test_put_u64(mutated + 56u, MAX_FRONT_BUCKETS);
    test_put_u32(mutated + 24u, impossible_saved_level);
    test_put_u32(mutated + 32u, impossible_saved_level);
    test_put_u64(mutated + 80u, test_crc64(mutated, bytes));
    bcf_persistence_info_t info;
    assert(bcf_persistence_inspect(mutated, bytes, &info) == BCF_ERR_INTEGRITY);
    assert(api->load(mutated, bytes, domain, &error) == NULL &&
           error == BCF_ERR_INTEGRITY);

    memcpy(mutated, valid, bytes);
    test_put_u64(mutated + 56u, (uint64_t)MAX_FRONT_BUCKETS >> 1u);
    test_put_u32(mutated + 24u, 0u);
    test_put_u32(mutated + 32u, 3u);
    test_put_u64(mutated + 80u, test_crc64(mutated, bytes));
    assert(bcf_persistence_inspect(mutated, bytes, &info) == BCF_ERR_INTEGRITY);
    assert(api->load(mutated, bytes, domain, &error) == NULL &&
           error == BCF_ERR_INTEGRITY);

    assert(bcf_persistence_inspect(valid, bytes, &info) == BCF_OK);
    void *loaded = api->load(valid, bytes, domain, &error);
    assert(loaded != NULL && error == BCF_OK && api->validate(loaded));
    api->destroy(loaded);
    api->destroy(source);
  }
}

/* CRC-repaired mutations reach the parser's semantic checks rather than
 * stopping at framing.  Keep this table-driven across every V1 profile: the
 * fixed/X record forms differ, but reserved fields, geometry, canonicality,
 * and canonical order are common wire-format obligations. */
static void persistence_expect_rejected(const persistence_empty_api_t *api,
                                        uint8_t *bytes, size_t byte_count,
                                        const uint8_t *original,
                                        uint64_t domain) {
  bcf_persistence_info_t info;
  bcf_err_t error = BCF_ERR_STOPPED;
  assert(bcf_persistence_inspect(bytes, byte_count, &info) == BCF_ERR_INTEGRITY);
  assert(api->load(bytes, byte_count, domain, &error) == NULL &&
         error == BCF_ERR_INTEGRITY);
  assert(memcmp(bytes, original, byte_count) != 0);
}

static void test_persistence_checksum_repaired_corruption(void) {
  const uint64_t domain = UINT64_C(0x4c1ac27f905bd863);
  for (size_t i = 0u;
       i < sizeof(persistence_apis) / sizeof(*persistence_apis); ++i) {
    const persistence_empty_api_t *api = &persistence_apis[i];
    bcf_options_t options = persistence_options();
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *source = api->create(&options, &error);
    assert(source != NULL && error == BCF_OK);
    assert(api->insert_one(source, persistence_mix64(UINT64_C(11))) == BCF_OK);
    assert(api->insert_one(source, persistence_mix64(UINT64_C(17))) == BCF_OK);
    assert(api->validate(source) && api->count(source) == 2u);

    size_t bytes = 0u, written = 0u;
    assert(api->serialized_size(source, &bytes) == BCF_OK);
    const size_t record_bytes =
        api->encoding == BCF_PERSISTENCE_ENCODING_X0_X3 ? 9u : 8u;
    assert(bytes == BCF_PERSISTENCE_HEADER_BYTES + 2u * record_bytes);
    uint8_t *original = malloc(bytes);
    uint8_t *mutated = malloc(bytes);
    assert(original != NULL && mutated != NULL);
    assert(api->store(source, domain, original, bytes, &written) == BCF_OK &&
           written == bytes);

    /* Reserved/header fields and impossible base geometry. */
    memcpy(mutated, original, bytes);
    test_put_u32(mutated + 44u, 1u);
    test_put_u64(mutated + 80u, test_crc64(mutated, bytes));
    persistence_expect_rejected(api, mutated, bytes, original, domain);
    memcpy(mutated, original, bytes);
    test_put_u64(mutated + 56u, 0u);
    test_put_u64(mutated + 80u, test_crc64(mutated, bytes));
    persistence_expect_rejected(api, mutated, bytes, original, domain);

    /* An in-range record slot with a noncanonical canonical value. */
    memcpy(mutated, original, bytes);
    test_put_u64(mutated + BCF_PERSISTENCE_HEADER_BYTES, UINT64_MAX);
    test_put_u64(mutated + 80u, test_crc64(mutated, bytes));
    persistence_expect_rejected(api, mutated, bytes, original, domain);

    /* The writer canonicalizes records. Swapping distinct wire records must
     * therefore fail even after repairing the checksum. */
    memcpy(mutated, original, bytes);
    uint8_t saved[9u];
    memcpy(saved, mutated + BCF_PERSISTENCE_HEADER_BYTES, record_bytes);
    memcpy(mutated + BCF_PERSISTENCE_HEADER_BYTES,
           mutated + BCF_PERSISTENCE_HEADER_BYTES + record_bytes, record_bytes);
    memcpy(mutated + BCF_PERSISTENCE_HEADER_BYTES + record_bytes, saved,
           record_bytes);
    test_put_u64(mutated + 80u, test_crc64(mutated, bytes));
    persistence_expect_rejected(api, mutated, bytes, original, domain);

    if (api->encoding == BCF_PERSISTENCE_ENCODING_X0_X3) {
      /* Tags are interpreted before tag-derived record validity. A tag that
       * exceeds the saved level is malformed even when its payload is intact. */
      memcpy(mutated, original, bytes);
      mutated[BCF_PERSISTENCE_HEADER_BYTES + 8u] = 1u;
      test_put_u64(mutated + 80u, test_crc64(mutated, bytes));
      persistence_expect_rejected(api, mutated, bytes, original, domain);
    }

    assert(api->validate(source));
    free(mutated);
    free(original);
    api->destroy(source);
  }
}

/* Exercise enough records to make the ordering implementation substantive,
 * while checking the canonical V1 order independently of its sort routine. */
static void test_persistence_large_canonical_sort(void) {
  enum { RECORDS = 1000 };
  const uint64_t domain = UINT64_C(0x179dbf4a6e2305c8);
  for (size_t variant = 0u;
       variant < sizeof(persistence_apis) / sizeof(*persistence_apis);
       ++variant) {
    const persistence_empty_api_t *api = &persistence_apis[variant];
    bcf_options_t options = BCF_OPTIONS_INIT(128u, 0u);
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *source = api->create(&options, &error);
    assert(source != NULL && error == BCF_OK);
    size_t expected = 0u;
    for (size_t i = 0u; i < RECORDS; ++i) {
      uint64_t key = persistence_mix64((uint64_t)(RECORDS - i));
      assert(api->insert_one(source, key) == BCF_OK);
      expected++;
      if (i % 127u == 0u) {
        assert(api->insert_one(source, key) == BCF_OK);
        expected++;
      }
    }
    assert(api->validate(source) && api->count(source) == expected);

    size_t bytes = 0u, written = 0u;
    assert(api->serialized_size(source, &bytes) == BCF_OK);
    uint8_t *first = malloc(bytes);
    uint8_t *second = malloc(bytes);
    assert(first != NULL && second != NULL);
    assert(api->store(source, domain, first, bytes, &written) == BCF_OK &&
           written == bytes);
    assert(api->store(source, domain, second, bytes, &written) == BCF_OK &&
           written == bytes && memcmp(first, second, bytes) == 0);

    const size_t record_bytes =
        api->encoding == BCF_PERSISTENCE_ENCODING_X0_X3 ? 9u : 8u;
    for (size_t record = 1u; record < expected; ++record) {
      const uint8_t *previous = first + BCF_PERSISTENCE_HEADER_BYTES +
                                (record - 1u) * record_bytes;
      const uint8_t *current = previous + record_bytes;
      uint64_t previous_value = test_get_u64(previous);
      uint64_t current_value = test_get_u64(current);
      assert(previous_value < current_value ||
             (previous_value == current_value &&
              (record_bytes == 8u || previous[8] <= current[8])));
    }

    void *loaded = api->load(first, bytes, domain, &error);
    assert(loaded != NULL && error == BCF_OK && api->validate(loaded) &&
           api->count(loaded) == expected);
    assert(api->store(loaded, domain, second, bytes, &written) == BCF_OK &&
           written == bytes && memcmp(first, second, bytes) == 0);
    api->destroy(loaded);
    api->destroy(source);
    free(second);
    free(first);
  }
}

/* This is intentionally a property-large companion to the compact wire-format
 * tests above. Restore is a logical reconstruction API: physical placement is
 * not preserved, so compare sorted logical streams rather than bucket images. */
typedef struct {
  uint64_t *values;
  size_t count, capacity;
} dense_fixed_records_t;

typedef struct {
  bcf_x_fingerprint_t *values;
  size_t count, capacity;
} dense_x_records_t;

static bool dense_collect_fixed(uint64_t fingerprint, void *opaque) {
  dense_fixed_records_t *records = opaque;
  assert(records->count < records->capacity);
  records->values[records->count++] = fingerprint;
  return true;
}

static bool dense_collect_x(uint64_t fingerprint, uint32_t retained_x,
                            void *opaque) {
  dense_x_records_t *records = opaque;
  assert(records->count < records->capacity);
  records->values[records->count++] =
      (bcf_x_fingerprint_t){fingerprint, retained_x};
  return true;
}

static int dense_compare_fixed(const void *left, const void *right) {
  const uint64_t a = *(const uint64_t *)left;
  const uint64_t b = *(const uint64_t *)right;
  return a > b ? 1 : a < b ? -1 : 0;
}

static int dense_compare_x(const void *left, const void *right) {
  const bcf_x_fingerprint_t *a = left;
  const bcf_x_fingerprint_t *b = right;
  if (a->canonical_fingerprint != b->canonical_fingerprint)
    return a->canonical_fingerprint > b->canonical_fingerprint ? 1 : -1;
  return a->retained_x > b->retained_x ? 1 :
      a->retained_x < b->retained_x ? -1 : 0;
}

static bool dense_equal_x(const dense_x_records_t *left,
                          const dense_x_records_t *right) {
  if (left->count != right->count)
    return false;
  for (size_t i = 0u; i < left->count; ++i) {
    if (dense_compare_x(&left->values[i], &right->values[i]) != 0)
      return false;
  }
  return true;
}

static void dense_reverse(void *records, size_t count, size_t size) {
  uint8_t *bytes = records;
  for (size_t i = 0u; i < count / 2u; ++i) {
    const size_t other = count - i - 1u;
    for (size_t byte = 0u; byte < size; ++byte) {
      const uint8_t saved = bytes[i * size + byte];
      bytes[i * size + byte] = bytes[other * size + byte];
      bytes[other * size + byte] = saved;
    }
  }
}

static void dense_shuffle(void *records, size_t count, size_t size,
                          uint64_t seed) {
  uint8_t *bytes = records;
  for (size_t i = count; i > 1u; --i) {
    seed = persistence_mix64(seed);
    const size_t other = (size_t)(seed % i);
    const size_t last = i - 1u;
    for (size_t byte = 0u; byte < size; ++byte) {
      const uint8_t saved = bytes[last * size + byte];
      bytes[last * size + byte] = bytes[other * size + byte];
      bytes[other * size + byte] = saved;
    }
  }
}

#define TEST_DENSE_FIXED_RECONSTRUCTION(prefix, profile_)                    \
  do {                                                                         \
    enum { dense_records = 900u };                                             \
    bcf_options_t options = BCF_OPTIONS_INIT(8u, 3u);                         \
    bcf_err_t error = BCF_ERR_INTEGRITY;                                      \
    struct prefix##_t *source = prefix##_create(&options, &error);            \
    assert(source != NULL && error == BCF_OK);                                \
    for (size_t i = 0u; i < dense_records; ++i) {                             \
      const uint64_t key = persistence_mix64(UINT64_C(0x35a7) + i);           \
      assert(prefix##_insert(source, key) == BCF_OK);                         \
      if (i % 127u == 0u) assert(prefix##_insert(source, key) == BCF_OK);     \
    }                                                                          \
    bcf_info_t info;                                                           \
    assert(prefix##_get_info(source, &info) == BCF_OK && info.level > 0u);    \
    dense_fixed_records_t original = {malloc(info.count * sizeof(*original.values)), \
                                      0u, info.count};                        \
    dense_fixed_records_t work = {malloc(info.count * sizeof(*work.values)), \
                                  0u, info.count};                            \
    dense_fixed_records_t observed = {malloc(info.count * sizeof(*observed.values)), \
                                      0u, info.count};                        \
    assert(original.values != NULL && work.values != NULL &&                  \
           observed.values != NULL);                                          \
    assert(prefix##_enumerate(source, dense_collect_fixed, &original) == BCF_OK); \
    assert(original.count == info.count);                                     \
    qsort(original.values, original.count, sizeof(*original.values),          \
          dense_compare_fixed);                                               \
    bcf_record_stream_info_t stream = {BCF_RECORD_STREAM_FORMAT_VERSION,      \
        (profile_), info.base_front_buckets, info.base_remainder_bits,         \
        info.level, info.count};                                               \
    for (unsigned order = 0u; order < 3u; ++order) {                          \
      memcpy(work.values, original.values,                                    \
             original.count * sizeof(*work.values));                          \
      if (order == 1u) dense_reverse(work.values, work.capacity,              \
                                     sizeof(*work.values));                   \
      if (order == 2u) dense_shuffle(work.values, work.capacity,              \
                                     sizeof(*work.values), UINT64_C(0x81));   \
      error = BCF_ERR_INTEGRITY;                                              \
      struct prefix##_t *restored = prefix##_restore(&stream, work.values,    \
          work.capacity, &options, &error);                                   \
      assert(restored != NULL && error == BCF_OK && prefix##_validate(restored)); \
      assert(prefix##_count(restored) == original.count);                     \
      observed.count = 0u;                                                    \
      assert(prefix##_enumerate(restored, dense_collect_fixed, &observed) == BCF_OK); \
      qsort(observed.values, observed.count, sizeof(*observed.values),        \
            dense_compare_fixed);                                             \
      assert(observed.count == original.count &&                              \
             memcmp(observed.values, original.values,                         \
                    original.count * sizeof(*original.values)) == 0);        \
      prefix##_destroy(restored);                                             \
    }                                                                          \
    bcf_options_t restricted = options; restricted.max_expansions = info.level - 1u; \
    assert(prefix##_restore(&stream, original.values, original.count,         \
                            &restricted, &error) == NULL && error == BCF_ERR_FULL); \
    assert(prefix##_validate(source));                                        \
    free(observed.values); free(work.values); free(original.values);          \
    prefix##_destroy(source);                                                 \
  } while (0)

#define TEST_DENSE_X_RECONSTRUCTION(prefix, profile_, m_, rem_)               \
  do {                                                                         \
    enum { dense_records = 900u };                                            \
    bcf_options_t options = BCF_OPTIONS_INIT(8u, 3u);                         \
    bcf_err_t error = BCF_ERR_INTEGRITY;                                      \
    struct prefix##_t *source = prefix##_create(&options, &error);            \
    assert(source != NULL && error == BCF_OK);                                \
    const uint64_t domain = UINT64_C(8) * (m_) * (UINT64_C(1) << (rem_));     \
    assert(prefix##_reinsert(source, 0u, 0u) == BCF_OK);                      \
    assert(prefix##_reinsert(source, domain + 1u, 1u) == BCF_OK);             \
    assert(prefix##_reinsert(source, domain * 3u + 2u, 2u) == BCF_OK);        \
    assert(prefix##_reinsert(source, domain * 7u + 3u, 3u) == BCF_OK);        \
    for (size_t i = 0u; i < dense_records; ++i) {                             \
      bcf_x_insert_info_t inserted = {0u};                                   \
      assert(prefix##_insert(source,                                           \
          persistence_mix64(UINT64_C(0x9bc1) + i), &inserted) == BCF_OK);     \
    }                                                                          \
    bcf_info_t info;                                                           \
    assert(prefix##_get_info(source, &info) == BCF_OK && info.level == 3u);  \
    dense_x_records_t original = {malloc(info.count * sizeof(*original.values)), \
                                  0u, info.count};                            \
    dense_x_records_t work = {malloc(info.count * sizeof(*work.values)),     \
                              0u, info.count};                                \
    dense_x_records_t observed = {malloc(info.count * sizeof(*observed.values)), \
                                  0u, info.count};                            \
    assert(original.values != NULL && work.values != NULL &&                  \
           observed.values != NULL);                                          \
    assert(prefix##_enumerate(source, dense_collect_x, &original) == BCF_OK); \
    assert(original.count == info.count);                                     \
    uint64_t histogram[4] = {0u};                                             \
    assert(prefix##_retained_x_histogram(source, histogram) == BCF_OK);       \
    for (uint32_t tag = 0u; tag < 4u; ++tag) assert(histogram[tag] != 0u);    \
    qsort(original.values, original.count, sizeof(*original.values),          \
          dense_compare_x);                                                   \
    bcf_record_stream_info_t stream = {BCF_RECORD_STREAM_FORMAT_VERSION,      \
        (profile_), info.base_front_buckets, info.base_remainder_bits,         \
        info.level, info.count};                                               \
    for (unsigned order = 0u; order < 3u; ++order) {                          \
      memcpy(work.values, original.values,                                    \
             original.count * sizeof(*work.values));                          \
      if (order == 1u) dense_reverse(work.values, work.capacity,              \
                                     sizeof(*work.values));                   \
      if (order == 2u) dense_shuffle(work.values, work.capacity,              \
                                     sizeof(*work.values), UINT64_C(0x82));   \
      error = BCF_ERR_INTEGRITY;                                              \
      struct prefix##_t *restored = prefix##_restore(&stream, work.values,    \
          work.capacity, &options, &error);                                   \
      assert(restored != NULL && error == BCF_OK && prefix##_validate(restored)); \
      assert(prefix##_count(restored) == original.count);                     \
      observed.count = 0u;                                                    \
      assert(prefix##_enumerate(restored, dense_collect_x, &observed) == BCF_OK); \
      qsort(observed.values, observed.count, sizeof(*observed.values),        \
            dense_compare_x);                                                 \
      assert(dense_equal_x(&observed, &original));                            \
      prefix##_destroy(restored);                                             \
    }                                                                          \
    bcf_options_t restricted = options; restricted.max_expansions = 2u;      \
    assert(prefix##_restore(&stream, original.values, original.count,         \
                            &restricted, &error) == NULL && error == BCF_ERR_FULL); \
    assert(prefix##_validate(source));                                        \
    free(observed.values); free(work.values); free(original.values);          \
    prefix##_destroy(source);                                                 \
  } while (0)

static void test_persistence_dense_reconstruction(void) {
  TEST_DENSE_FIXED_RECONSTRUCTION(bcf53, BCF_PROFILE_53);
  TEST_DENSE_FIXED_RECONSTRUCTION(bcf36, BCF_PROFILE_36);
  TEST_DENSE_FIXED_RECONSTRUCTION(bcf52t, BCF_PROFILE_52T);
  TEST_DENSE_X_RECONSTRUCTION(bcf53x, BCF_PROFILE_53X, 53u, 8u);
  TEST_DENSE_X_RECONSTRUCTION(bcf36x, BCF_PROFILE_36X, 36u, 16u);
  TEST_DENSE_X_RECONSTRUCTION(bcf52tx, BCF_PROFILE_52TX, 52u, 8u);
}

#undef TEST_DENSE_FIXED_RECONSTRUCTION
#undef TEST_DENSE_X_RECONSTRUCTION
#endif

#ifdef DRAUGR_BCF_PERSISTENCE_FAULT_ALLOC
typedef struct {
  const char *name;
  bcf_err_t (*plan)(const bcf_options_t *, bcf_plan_t *);
  void *(*make_source)(const bcf_options_t *);
  void (*destroy)(void *);
  bool (*validate)(void *);
  size_t (*count)(void *);
  bcf_err_t (*get_info)(void *, bcf_info_t *);
  bcf_err_t (*serialized_size)(const void *, size_t *);
  bcf_err_t (*store)(const void *, uint64_t, uint8_t *, size_t, size_t *);
  void *(*load)(const uint8_t *, size_t, uint64_t, bcf_err_t *);
} persistence_fault_api_t;

#define DEFINE_PERSISTENCE_FAULT_API(prefix)                                \
  static bcf_err_t prefix##_persistence_fault_plan(                          \
      const bcf_options_t *options, bcf_plan_t *plan) {                       \
    return prefix##_plan(options, plan);                                      \
  }                                                                            \
  static void prefix##_persistence_fault_destroy(void *filter) {             \
    prefix##_destroy((struct prefix##_t *)filter);                            \
  }                                                                            \
  static bool prefix##_persistence_fault_validate(void *filter) {             \
    return prefix##_validate((struct prefix##_t *)filter);                    \
  }                                                                            \
  static size_t prefix##_persistence_fault_count(void *filter) {              \
    return prefix##_count((struct prefix##_t *)filter);                       \
  }                                                                            \
  static bcf_err_t prefix##_persistence_fault_info(void *filter,              \
                                                    bcf_info_t *out) {         \
    return prefix##_get_info((struct prefix##_t *)filter, out);               \
  }                                                                            \
  static bcf_err_t prefix##_persistence_fault_size(const void *filter,        \
                                                    size_t *out) {             \
    return prefix##_persistence_size((struct prefix##_t *)filter, out);       \
  }                                                                            \
  static bcf_err_t prefix##_persistence_fault_store(                         \
      const void *filter, uint64_t domain, uint8_t *buffer, size_t bytes,     \
      size_t *written) {                                                       \
    return prefix##_persistence_store((struct prefix##_t *)filter, domain,   \
                                      buffer, bytes, written);                 \
  }                                                                            \
  static void *prefix##_persistence_fault_load(const uint8_t *buffer,         \
                                                size_t bytes, uint64_t domain, \
                                                bcf_err_t *error) {            \
    return prefix##_persistence_load(buffer, bytes, domain, error);           \
  }

DEFINE_PERSISTENCE_FAULT_API(bcf53)
DEFINE_PERSISTENCE_FAULT_API(bcf36)
DEFINE_PERSISTENCE_FAULT_API(bcf52t)
DEFINE_PERSISTENCE_FAULT_API(bcf53x)
DEFINE_PERSISTENCE_FAULT_API(bcf36x)
DEFINE_PERSISTENCE_FAULT_API(bcf52tx)
#undef DEFINE_PERSISTENCE_FAULT_API

#define DEFINE_PERSISTENCE_FAULT_FIXED_SOURCE(prefix)                        \
  static void *prefix##_persistence_fault_make_source(                        \
      const bcf_options_t *options) {                                         \
    bcf_err_t error = BCF_OK;                                                  \
    struct prefix##_t *filter = prefix##_create(options, &error);             \
    assert(filter != NULL && error == BCF_OK);                                 \
    assert(prefix##_insert(filter, UINT64_C(1)) == BCF_OK);                    \
    assert(prefix##_insert(filter, UINT64_C(1)) == BCF_OK);                    \
    assert(prefix##_insert(filter, UINT64_C(7)) == BCF_OK);                    \
    return filter;                                                              \
  }

DEFINE_PERSISTENCE_FAULT_FIXED_SOURCE(bcf53)
DEFINE_PERSISTENCE_FAULT_FIXED_SOURCE(bcf36)
DEFINE_PERSISTENCE_FAULT_FIXED_SOURCE(bcf52t)
#undef DEFINE_PERSISTENCE_FAULT_FIXED_SOURCE

#define DEFINE_PERSISTENCE_FAULT_X_SOURCE(prefix, m_, rem_)                  \
  static void *prefix##_persistence_fault_make_source(                        \
      const bcf_options_t *options) {                                         \
    bcf_err_t error = BCF_OK;                                                  \
    struct prefix##_t *filter = prefix##_create(options, &error);             \
    assert(filter != NULL && error == BCF_OK);                                 \
    assert(prefix##_insert(filter, UINT64_C(1), NULL) == BCF_OK);              \
    assert(prefix##_insert(filter, UINT64_C(1), NULL) == BCF_OK);              \
    assert(prefix##_insert(filter, UINT64_C(7), NULL) == BCF_OK);              \
    return filter;                                                              \
  }

DEFINE_PERSISTENCE_FAULT_X_SOURCE(bcf53x, 53u, 8u)
DEFINE_PERSISTENCE_FAULT_X_SOURCE(bcf36x, 36u, 16u)
DEFINE_PERSISTENCE_FAULT_X_SOURCE(bcf52tx, 52u, 8u)
#undef DEFINE_PERSISTENCE_FAULT_X_SOURCE

static void persistence_fault_assert_byte(const uint8_t *bytes, size_t count,
                                          uint8_t expected) {
  for (size_t i = 0u; i < count; ++i)
    assert(bytes[i] == expected);
}

static void persistence_fault_verify_source(const persistence_fault_api_t *api,
                                            void *source, size_t expected_count,
                                            uint64_t domain,
                                            const uint8_t *expected,
                                            size_t expected_bytes,
                                            uint8_t *scratch) {
  size_t written = 0u;
  assert(api->validate(source));
  assert(api->count(source) == expected_count);
  assert(api->serialized_size(source, &written) == BCF_OK);
  assert(written == expected_bytes);
  assert(api->store(source, domain, scratch, expected_bytes, &written) == BCF_OK);
  assert(written == expected_bytes);
  assert(memcmp(scratch, expected, expected_bytes) == 0);
}

static void persistence_fault_verify_loaded(const persistence_fault_api_t *api,
                                            void *loaded, size_t expected_count,
                                            uint64_t domain,
                                            const uint8_t *expected,
                                            size_t expected_bytes,
                                            uint8_t *scratch) {
  size_t written = 0u;
  assert(api->validate(loaded));
  assert(api->count(loaded) == expected_count);
  assert(api->store(loaded, domain, scratch, expected_bytes, &written) == BCF_OK);
  assert(written == expected_bytes);
  assert(memcmp(scratch, expected, expected_bytes) == 0);
}

static void persistence_fault_run_variant(const persistence_fault_api_t *api) {
  const uint64_t domain = UINT64_C(0x6bcf9d1e7a2f5031);
  bcf_options_t options = persistence_options();
  bcf_plan_t plan;
  assert(api->plan(&options, &plan) == BCF_OK);
  options.max_owned_bytes = plan.initial_total_bytes;
  void *source = api->make_source(&options);
  bcf_info_t before_store;
  assert(api->get_info(source, &before_store) == BCF_OK &&
         before_store.max_owned_bytes == plan.initial_total_bytes);
  const size_t source_count = api->count(source);
  size_t stream_bytes = 0u;
  assert(source_count != 0u);
  assert(api->serialized_size(source, &stream_bytes) == BCF_OK);
  assert(stream_bytes != 0u);

  uint8_t *stream = malloc(stream_bytes);
  uint8_t *stream_copy = malloc(stream_bytes);
  uint8_t *scratch = malloc(stream_bytes);
  assert(stream != NULL && stream_copy != NULL && scratch != NULL);

  size_t written = 0u;
  persistence_fault_begin(1u);
  assert(api->store(source, domain, stream, stream_bytes, &written) == BCF_OK);
  const size_t store_allocations = persistence_fault_pause();
  assert(written == stream_bytes && store_allocations == 0u &&
         persistence_qsort_calls == 0u && !persistence_fault_triggered);
  bcf_info_t after_store;
  assert(api->get_info(source, &after_store) == BCF_OK &&
         after_store.allocated_bytes == before_store.allocated_bytes &&
         after_store.peak_allocated_bytes == before_store.peak_allocated_bytes);
  persistence_fault_assert_no_leaks();
  persistence_fault_end();
  memcpy(stream_copy, stream, stream_bytes);

  /* Output validation is intentionally before either enumeration pass. The
   * armed allocator proves these public rejection paths allocate nothing. */
  written = SIZE_MAX;
  persistence_fault_begin(1u);
  assert(api->store(source, domain, NULL, stream_bytes, &written) ==
         BCF_ERR_INVALID_PARAM);
  assert(persistence_fault_pause() == 0u && !persistence_fault_triggered &&
         written == 0u);
  persistence_fault_assert_no_leaks();
  persistence_fault_end();

  memset(scratch, 0xa5, stream_bytes);
  persistence_fault_begin(1u);
  assert(api->store(source, domain, scratch, stream_bytes, NULL) ==
         BCF_ERR_INVALID_PARAM);
  assert(persistence_fault_pause() == 0u && !persistence_fault_triggered);
  persistence_fault_assert_byte(scratch, stream_bytes, 0xa5);
  persistence_fault_assert_no_leaks();
  persistence_fault_end();

  memset(scratch, 0xa5, stream_bytes);
  written = SIZE_MAX;
  persistence_fault_begin(1u);
  assert(api->store(source, domain, scratch, stream_bytes - 1u, &written) ==
         BCF_ERR_BUFFER_TOO_SMALL);
  assert(persistence_fault_pause() == 0u && !persistence_fault_triggered &&
         written == stream_bytes);
  persistence_fault_assert_byte(scratch, stream_bytes, 0xa5);
  persistence_fault_assert_no_leaks();
  persistence_fault_end();

  persistence_fault_begin(SIZE_MAX);
  bcf_err_t error = BCF_ERR_INTEGRITY;
  void *loaded = api->load(stream, stream_bytes, domain, &error);
  const size_t load_allocations = persistence_fault_pause();
  assert(loaded != NULL && error == BCF_OK && load_allocations != 0u);
  persistence_fault_verify_loaded(api, loaded, source_count, domain, stream,
                                  stream_bytes, scratch);
  api->destroy(loaded);
  persistence_fault_assert_no_leaks();
  persistence_fault_end();

  for (size_t fail = 1u; fail <= load_allocations; ++fail) {
    error = BCF_ERR_INTEGRITY;
    persistence_fault_begin(fail);
    loaded = api->load(stream, stream_bytes, domain, &error);
    const size_t calls = persistence_fault_pause();
    assert(loaded == NULL && error == BCF_ERR_ALLOC);
    assert(persistence_fault_triggered && calls >= fail);
    persistence_fault_assert_no_leaks();
    persistence_fault_end();
    assert(memcmp(stream, stream_copy, stream_bytes) == 0);
    persistence_fault_verify_source(api, source, source_count, domain, stream,
                                    stream_bytes, scratch);
    error = BCF_ERR_INTEGRITY;
    loaded = api->load(stream, stream_bytes, domain, &error);
    assert(loaded != NULL && error == BCF_OK);
    persistence_fault_verify_loaded(api, loaded, source_count, domain, stream,
                                    stream_bytes, scratch);
    api->destroy(loaded);
  }

  api->destroy(source);
  free(scratch);
  free(stream_copy);
  free(stream);
  printf("BCF persistence allocation faults: %s PASS\n", api->name);
}

static void test_persistence_allocation_failure_atomicity(void) {
  static const persistence_fault_api_t apis[] = {
      {"BCF53", bcf53_persistence_fault_plan, bcf53_persistence_fault_make_source,
       bcf53_persistence_fault_destroy, bcf53_persistence_fault_validate,
       bcf53_persistence_fault_count, bcf53_persistence_fault_info,
       bcf53_persistence_fault_size,
       bcf53_persistence_fault_store, bcf53_persistence_fault_load},
      {"BCF36", bcf36_persistence_fault_plan, bcf36_persistence_fault_make_source,
       bcf36_persistence_fault_destroy, bcf36_persistence_fault_validate,
       bcf36_persistence_fault_count, bcf36_persistence_fault_info,
       bcf36_persistence_fault_size,
       bcf36_persistence_fault_store, bcf36_persistence_fault_load},
      {"BCF52T", bcf52t_persistence_fault_plan, bcf52t_persistence_fault_make_source,
       bcf52t_persistence_fault_destroy, bcf52t_persistence_fault_validate,
       bcf52t_persistence_fault_count, bcf52t_persistence_fault_info,
       bcf52t_persistence_fault_size,
       bcf52t_persistence_fault_store, bcf52t_persistence_fault_load},
      {"BCF53X", bcf53x_persistence_fault_plan, bcf53x_persistence_fault_make_source,
       bcf53x_persistence_fault_destroy, bcf53x_persistence_fault_validate,
       bcf53x_persistence_fault_count, bcf53x_persistence_fault_info,
       bcf53x_persistence_fault_size,
       bcf53x_persistence_fault_store, bcf53x_persistence_fault_load},
      {"BCF36X", bcf36x_persistence_fault_plan, bcf36x_persistence_fault_make_source,
       bcf36x_persistence_fault_destroy, bcf36x_persistence_fault_validate,
       bcf36x_persistence_fault_count, bcf36x_persistence_fault_info,
       bcf36x_persistence_fault_size,
       bcf36x_persistence_fault_store, bcf36x_persistence_fault_load},
      {"BCF52TX", bcf52tx_persistence_fault_plan, bcf52tx_persistence_fault_make_source,
       bcf52tx_persistence_fault_destroy, bcf52tx_persistence_fault_validate,
       bcf52tx_persistence_fault_count, bcf52tx_persistence_fault_info,
       bcf52tx_persistence_fault_size,
       bcf52tx_persistence_fault_store, bcf52tx_persistence_fault_load},
  };
  for (size_t i = 0u; i < sizeof(apis) / sizeof(apis[0]); ++i)
    persistence_fault_run_variant(&apis[i]);
}

/* A syntactically valid logical stream can exhaust every candidate allowed by
 * its policy.  Exercise that real replay-FULL path while the allocation ledger
 * is armed: rejected candidates must be reclaimed, records stay caller-owned,
 * and a wider policy can retry from the original stream. */
static void test_persistence_restore_full_cleanup(void) {
  enum { RESTORE_COUNT = 122u,
         STREAM_BYTES = BCF_PERSISTENCE_HEADER_BYTES + RESTORE_COUNT * 8u };
  uint64_t records[RESTORE_COUNT];
  uint64_t original[RESTORE_COUNT];
  /* Keep the logical stream in canonical order. The same concentrated two
   * mini-buckets cannot be replayed by the policy capped at level one, but
   * can be rebuilt with one further permitted level. */
  for (size_t i = 0u; i < RESTORE_COUNT / 2u; ++i)
    records[i] = (uint64_t)(i * 2u);
  for (size_t i = 0u; i < RESTORE_COUNT / 2u; ++i)
    records[RESTORE_COUNT / 2u + i] =
        ((uint64_t)(53u / 2u - 1u) << 8u) | (uint64_t)(i * 2u + 1u);
  memcpy(original, records, sizeof(records));
  const bcf_record_stream_info_t stream = {
      BCF_RECORD_STREAM_FORMAT_VERSION, BCF_PROFILE_53, 1u, 8u, 0u,
      RESTORE_COUNT};
  bcf_options_t restricted = BCF_OPTIONS_INIT(1u, 1u);
  bcf_err_t error = BCF_ERR_INTEGRITY;
  persistence_fault_begin(SIZE_MAX);
  assert(bcf53_restore(&stream, records, RESTORE_COUNT, &restricted, &error) ==
             NULL &&
         error == BCF_ERR_FULL);
  assert(persistence_fault_pause() != 0u);
  persistence_fault_assert_no_leaks();
  persistence_fault_end();
  assert(memcmp(records, original, sizeof(records)) == 0);

  /* Exercise the public binary loader rather than only restore(). This is a
   * deliberately valid logical stream whose saved policy is too small for
   * replay; it tests transactional BCF_ERR_FULL handling, not a claim that a
   * store-produced stream is always unreloadable. */
  uint8_t bytes[STREAM_BYTES];
  uint8_t saved_bytes[STREAM_BYTES];
  memset(bytes, 0, sizeof(bytes));
  memcpy(bytes, "DRAUGBCF", 8u);
  test_put_u16(bytes + 8u, BCF_PERSISTENCE_FORMAT_VERSION);
  test_put_u16(bytes + 10u, BCF_PERSISTENCE_HEADER_BYTES);
  test_put_u32(bytes + 12u, BCF_PROFILE_53);
  test_put_u32(bytes + 16u, BCF_PERSISTENCE_ENCODING_FIXED);
  test_put_u32(bytes + 20u, 8u);
  test_put_u32(bytes + 24u, 0u);
  test_put_u32(bytes + 28u, 8u);
  test_put_u32(bytes + 32u, restricted.max_expansions);
  test_put_u64(bytes + 56u, 1u);
  test_put_u64(bytes + 64u, RESTORE_COUNT);
  test_put_u64(bytes + 72u, UINT64_C(0x6bcf9d1e7a2f5031));
  for (size_t i = 0u; i < RESTORE_COUNT; ++i)
    test_put_u64(bytes + BCF_PERSISTENCE_HEADER_BYTES + i * 8u, records[i]);
  test_put_u64(bytes + 80u, test_crc64(bytes, sizeof(bytes)));
  bcf_persistence_info_t inspected;
  assert(bcf_persistence_inspect(bytes, sizeof(bytes), &inspected) == BCF_OK);
  memcpy(saved_bytes, bytes, sizeof(bytes));
  persistence_fault_begin(SIZE_MAX);
  assert(bcf53_persistence_load(bytes, sizeof(bytes),
                                UINT64_C(0x6bcf9d1e7a2f5031), &error) == NULL &&
         error == BCF_ERR_FULL);
  assert(persistence_fault_pause() != 0u);
  persistence_fault_assert_no_leaks();
  persistence_fault_end();
  assert(memcmp(bytes, saved_bytes, sizeof(bytes)) == 0);

  bcf_options_t retry = BCF_OPTIONS_INIT(1u, 2u);
  struct bcf53_t *restored =
      bcf53_restore(&stream, records, RESTORE_COUNT, &retry, &error);
  assert(restored != NULL && error == BCF_OK && bcf53_validate(restored) &&
         bcf53_count(restored) == RESTORE_COUNT);
  bcf53_destroy(restored);
}
#endif

#ifdef DRAUGR_BCF_PERSISTENCE_FAULT_ALLOC
int main(void) {
  test_persistence_allocation_failure_atomicity();
  test_persistence_restore_full_cleanup();
  puts("BCF persistence allocation-failure tests passed");
  return 0;
}
#else
int bcf_case_persistence(bool dense) {
  if (dense) {
    test_persistence_dense_reconstruction();
    puts("BCF dense persistence/reconstruction tests passed");
    return 0;
  }
  test_fixed_common();
  test_store_rejects_invalid_fixed_prefix();
  test_sorted_restore_owner_tails();
  TEST_FIXED_VARIANT(bcf36);
  TEST_FIXED_VARIANT(bcf52t);
  TEST_X_VARIANT(bcf53x, 53u, 8u);
  TEST_X_VARIANT(bcf36x, 36u, 16u);
  TEST_X_VARIANT(bcf52tx, 52u, 8u);
  test_persistence_empty_streams();
  test_persistence_rejects_impossible_geometry();
  test_persistence_checksum_repaired_corruption();
  test_persistence_large_canonical_sort();
  puts("BCF persistence tests passed");
  return 0;
}
#endif
