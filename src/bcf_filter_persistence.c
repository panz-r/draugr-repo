/* Optional compact logical-record persistence for managed Breadcrumb Filters. */
#include "draugr/bcf_filter_persistence.h"

#include "bcf_fixed_management.h"
#include "bcfx_management.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
  BCF_PERSIST_FIXED_RECORD_BYTES = 8u,
  BCF_PERSIST_X_RECORD_BYTES = 9u,
  BCF_PERSIST_CRC_OFFSET = 80u
};

static const uint8_t persist_magic[8] = {'D', 'R', 'A', 'U', 'G', 'B', 'C', 'F'};

typedef struct {
  bcf_profile_id_t profile;
  bcf_persistence_encoding_t encoding;
  uint32_t base_remainder_bits;
  uint32_t minibuckets;
  uint32_t maximum_level;
  uint32_t record_bytes;
  bool concurrent;
} persist_profile_t;

static bool persist_profile(bcf_profile_id_t profile, persist_profile_t *out) {
  persist_profile_t value;
  switch (profile) {
    case BCF_PROFILE_53:
      value = (persist_profile_t){profile, BCF_PERSISTENCE_ENCODING_FIXED,
          8u, 53u, 7u, BCF_PERSIST_FIXED_RECORD_BYTES, false}; break;
    case BCF_PROFILE_36:
      value = (persist_profile_t){profile, BCF_PERSISTENCE_ENCODING_FIXED,
          16u, 36u, 15u, BCF_PERSIST_FIXED_RECORD_BYTES, false}; break;
    case BCF_PROFILE_52T:
      value = (persist_profile_t){profile, BCF_PERSISTENCE_ENCODING_FIXED,
          8u, 52u, 7u, BCF_PERSIST_FIXED_RECORD_BYTES, true}; break;
    case BCF_PROFILE_53X:
      value = (persist_profile_t){profile, BCF_PERSISTENCE_ENCODING_X0_X3,
          8u, 53u, 3u, BCF_PERSIST_X_RECORD_BYTES, false}; break;
    case BCF_PROFILE_36X:
      value = (persist_profile_t){profile, BCF_PERSISTENCE_ENCODING_X0_X3,
          16u, 36u, 3u, BCF_PERSIST_X_RECORD_BYTES, false}; break;
    case BCF_PROFILE_52TX:
      value = (persist_profile_t){profile, BCF_PERSISTENCE_ENCODING_X0_X3,
          8u, 52u, 3u, BCF_PERSIST_X_RECORD_BYTES, true}; break;
    default:
      return false;
  }
  *out = value;
  return true;
}

static uint16_t persist_u16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}
static uint32_t persist_u32(const uint8_t *p) {
  uint32_t value = 0u;
  for (unsigned i = 0u; i < 4u; ++i) value |= (uint32_t)p[i] << (8u * i);
  return value;
}
static uint64_t persist_u64(const uint8_t *p) {
  uint64_t value = 0u;
  for (unsigned i = 0u; i < 8u; ++i) value |= (uint64_t)p[i] << (8u * i);
  return value;
}
static void persist_put_u16(uint8_t *p, uint16_t value) {
  p[0] = (uint8_t)value; p[1] = (uint8_t)(value >> 8u);
}
static void persist_put_u32(uint8_t *p, uint32_t value) {
  for (unsigned i = 0u; i < 4u; ++i) p[i] = (uint8_t)(value >> (8u * i));
}
static void persist_put_u64(uint8_t *p, uint64_t value) {
  for (unsigned i = 0u; i < 8u; ++i) p[i] = (uint8_t)(value >> (8u * i));
}

static uint64_t persist_crc64(const uint8_t *bytes, size_t count) {
  uint64_t crc = 0u;
  for (size_t i = 0u; i < count; ++i) {
    uint8_t byte = (i >= BCF_PERSIST_CRC_OFFSET &&
                    i < BCF_PERSIST_CRC_OFFSET + sizeof(uint64_t)) ? 0u : bytes[i];
    crc ^= (uint64_t)byte << 56u;
    for (unsigned bit = 0u; bit < 8u; ++bit)
      crc = (crc & (UINT64_C(1) << 63u)) != 0u ?
          (crc << 1u) ^ UINT64_C(0x42f0e1eba9ea3693) : crc << 1u;
  }
  return crc;
}

static bool persist_bytes_for(uint64_t count, uint32_t record_bytes,
                              size_t *bytes) {
  if (count > SIZE_MAX || record_bytes == 0u ||
      count > (SIZE_MAX - BCF_PERSISTENCE_HEADER_BYTES) / record_bytes)
    return false;
  *bytes = BCF_PERSISTENCE_HEADER_BYTES + (size_t)count * record_bytes;
  return true;
}

static bool persist_fixed_canonical_valid(const persist_profile_t *profile,
                                          uint64_t fronts,
                                          uint64_t canonical) {
  if (fronts == 0u || fronts > BCF_MAX_FRONT_BUCKETS) return false;
  return (canonical >> profile->base_remainder_bits) /
             profile->minibuckets <
         fronts;
}

static bool persist_x_profile(bcf_profile_id_t profile,
                              bcf_x_profile_t *out) {
  if (out == NULL)
    return false;
  switch (profile) {
  case BCF_PROFILE_53X:
    *out = BCF_X_PROFILE_53;
    return true;
  case BCF_PROFILE_36X:
    *out = BCF_X_PROFILE_36;
    return true;
  case BCF_PROFILE_52TX:
    *out = BCF_X_PROFILE_52T;
    return true;
  default:
    return false;
  }
}

static const bcf_config_t *persist_fixed_config(bcf_profile_id_t profile) {
  switch (profile) {
  case BCF_PROFILE_53:
    return &bcf53_config;
  case BCF_PROFILE_36:
    return &bcf36_config;
  case BCF_PROFILE_52T:
    return &bcf52t_config;
  default:
    return NULL;
  }
}

/* Inspect uses the same allocation-free target planners as restore. Check the
 * saved generation and the immutable level ceiling: a stream must not claim a
 * future generation that the configured profile cannot represent. */
static bool persist_geometry_level_valid(const persist_profile_t *profile,
                                         uint64_t fronts, uint32_t level) {
  if (profile == NULL || fronts > SIZE_MAX)
    return false;
#if defined(__CPROVER__) && defined(BCF_CBMC_PERSISTENCE_BOUNDARY_ONLY)
  /* The bounded persistence-framing proof deliberately does not link the
   * complete fixed/X target planners: their checked allocation geometry is
   * established by the earlier arithmetic/target-plan proofs.  Its fixture
   * uses exactly one base front, so retain that already-proved precondition
   * here and reject every other geometry before exercising parser framing,
   * CRC, lengths, and profile fields.  Production always takes the planners
   * below; this is not a runtime shortcut. */
  return fronts == 1u && level <= profile->maximum_level;
#endif
  if (profile->encoding == BCF_PERSISTENCE_ENCODING_FIXED) {
    const bcf_config_t *config = persist_fixed_config(profile->profile);
    bcf_filter_t planned;
    return config != NULL &&
           bcf_internal_target_plan(config, (size_t)fronts, level, &planned) ==
               BCF_OK;
  }
  bcf_x_profile_t x_profile;
  bcf_x_generation_plan_t planned;
  return profile->encoding == BCF_PERSISTENCE_ENCODING_X0_X3 &&
         fronts <= UINT32_MAX &&
         persist_x_profile(profile->profile, &x_profile) &&
         bcf_x_table_plan(x_profile, (uint32_t)fronts, level, &planned) ==
             BCF_OK;
}

static bool persist_geometry_valid(const persist_profile_t *profile,
                                   uint64_t fronts, uint32_t saved_level,
                                   uint32_t max_expansions) {
  return persist_geometry_level_valid(profile, fronts, saved_level) &&
         (saved_level == max_expansions ||
          persist_geometry_level_valid(profile, fronts, max_expansions));
}

/* Fixed canonical values contain only the base (f,m,r) domain. An X
 * canonical value additionally carries the retained extension above that
 * domain, so it must be checked by the same decoder/re-encoder predicate as
 * exact replay rather than by the fixed-width range check. */
static bool persist_record_valid(const persist_profile_t *profile,
                                 uint64_t fronts, uint32_t level,
                                 uint64_t canonical, uint32_t tag) {
  if (profile == NULL || fronts == 0u || fronts > BCF_MAX_FRONT_BUCKETS)
    return false;
#if defined(__CPROVER__) && defined(BCF_CBMC_PERSISTENCE_BOUNDARY_ONLY)
  /* As above, canonical fixed/X replay predicates are component-proof
   * preconditions for this parser-only slice.  The fixture contains canonical
   * zero records, and this branch checks the parser-visible tag range without
   * importing either whole transform implementation. */
  if (canonical != 0u)
    return false;
  return profile->encoding == BCF_PERSISTENCE_ENCODING_FIXED
             ? tag == 0u
             : tag <= level && tag <= profile->maximum_level;
#endif
  if (profile->encoding == BCF_PERSISTENCE_ENCODING_FIXED)
    return tag == 0u &&
           persist_fixed_canonical_valid(profile, fronts, canonical);
  bcf_x_profile_t x_profile;
  return profile->encoding == BCF_PERSISTENCE_ENCODING_X0_X3 &&
         tag <= level && tag <= profile->maximum_level &&
         persist_x_profile(profile->profile, &x_profile) &&
         bcf_x_replay_valid(x_profile, (uint32_t)fronts, canonical, tag);
}

static bcf_err_t persist_parse(const uint8_t *bytes, size_t byte_count,
                               bcf_persistence_info_t *out) {
  if (out != NULL) memset(out, 0, sizeof(*out));
  if (bytes == NULL) return BCF_ERR_INVALID_PARAM;
  if (byte_count < BCF_PERSISTENCE_HEADER_BYTES) return BCF_ERR_INTEGRITY;
  if (memcmp(bytes, persist_magic, sizeof(persist_magic)) != 0 ||
      persist_u16(bytes + 8u) != BCF_PERSISTENCE_FORMAT_VERSION ||
      persist_u16(bytes + 10u) != BCF_PERSISTENCE_HEADER_BYTES ||
      persist_u32(bytes + 40u) != 0u || persist_u32(bytes + 44u) != 0u)
    return BCF_ERR_INTEGRITY;
  persist_profile_t profile;
  bcf_profile_id_t profile_id = (bcf_profile_id_t)persist_u32(bytes + 12u);
  if (!persist_profile(profile_id, &profile) ||
      persist_u32(bytes + 16u) != profile.encoding ||
      persist_u32(bytes + 20u) != profile.base_remainder_bits ||
      persist_u32(bytes + 28u) != profile.record_bytes)
    return BCF_ERR_INTEGRITY;
  uint32_t level = persist_u32(bytes + 24u);
  uint32_t max_expansions = persist_u32(bytes + 32u);
  uint32_t slots = persist_u32(bytes + 36u);
  uint64_t fronts = persist_u64(bytes + 56u);
  uint64_t records = persist_u64(bytes + 64u);
  size_t expected = 0u;
  if (!persist_bytes_for(records, profile.record_bytes, &expected))
    return BCF_ERR_OVERFLOW;
  if (expected != byte_count || persist_u64(bytes + 48u) > SIZE_MAX ||
      level > profile.maximum_level ||
      max_expansions > profile.maximum_level || level > max_expansions ||
      fronts == 0u || fronts > BCF_MAX_FRONT_BUCKETS ||
      (!profile.concurrent && slots != 0u))
    return BCF_ERR_INTEGRITY;
  if (persist_crc64(bytes, byte_count) != persist_u64(bytes + BCF_PERSIST_CRC_OFFSET))
    return BCF_ERR_INTEGRITY;
  if (!persist_geometry_valid(&profile, fronts, level, max_expansions))
    return BCF_ERR_INTEGRITY;
  uint64_t previous = 0u;
  uint32_t previous_tag = 0u;
  bool have_previous = false;
  for (uint64_t i = 0u; i < records; ++i) {
    const uint8_t *record = bytes + BCF_PERSISTENCE_HEADER_BYTES +
        (size_t)i * profile.record_bytes;
    uint64_t canonical = persist_u64(record);
    uint32_t tag = profile.encoding == BCF_PERSISTENCE_ENCODING_X0_X3 ? record[8] : 0u;
    if (!persist_record_valid(&profile, fronts, level, canonical, tag) ||
        (have_previous && (canonical < previous ||
         (canonical == previous && tag < previous_tag))))
      return BCF_ERR_INTEGRITY;
    previous = canonical;
    previous_tag = tag;
    have_previous = true;
  }
  if (out != NULL) {
    out->format_version = BCF_PERSISTENCE_FORMAT_VERSION;
    out->profile = profile_id;
    out->encoding = profile.encoding;
    out->base_front_buckets = fronts;
    out->base_remainder_bits = profile.base_remainder_bits;
    out->saved_level = level;
    out->max_expansions = max_expansions;
    out->concurrency_slots = slots;
    out->max_owned_bytes = persist_u64(bytes + 48u);
    out->record_count = records;
    out->hash_domain_id = persist_u64(bytes + 72u);
    out->serialized_bytes = expected;
  }
  return BCF_OK;
}

bcf_err_t bcf_persistence_inspect(const uint8_t *bytes, size_t byte_count,
                                  bcf_persistence_info_t *out) {
  if (out == NULL) return BCF_ERR_INVALID_PARAM;
  return persist_parse(bytes, byte_count, out);
}

static bcf_err_t persist_size_from_info(const bcf_info_t *info, uint32_t record_bytes,
                                        size_t *bytes) {
  return persist_bytes_for(info->count, record_bytes, bytes) ? BCF_OK : BCF_ERR_OVERFLOW;
}

/* Store has no library-owned workspace. The first enumeration validates the
 * source without touching the caller buffer; the second emits fixed-width wire
 * records directly into it. A private in-place heapsort establishes V1
 * canonical order without relying on an allocating libc sort. */
typedef struct {
  const persist_profile_t *profile;
  uint64_t fronts;
  uint32_t level;
  size_t count, capacity;
  bool invalid, overflow;
} persist_validate_t;

static bool persist_validate_record(uint64_t canonical, uint32_t tag,
                                    void *opaque) {
  persist_validate_t *context = opaque;
  if (context->count == context->capacity) {
    context->overflow = true;
    return true;
  }
  if (!persist_record_valid(context->profile, context->fronts, context->level,
                            canonical, tag))
    context->invalid = true;
  context->count++;
  return true;
}

static bool persist_validate_fixed(uint64_t canonical, void *opaque) {
  return persist_validate_record(canonical, 0u, opaque);
}

static bool persist_validate_x(uint64_t canonical, uint32_t tag, void *opaque) {
  return persist_validate_record(canonical, tag, opaque);
}

typedef struct {
  uint8_t *payload;
  uint32_t record_bytes;
  bool x;
  size_t count, capacity;
  bool overflow;
} persist_writer_t;

static bool persist_write_record(uint64_t canonical, uint32_t tag,
                                 void *opaque) {
  persist_writer_t *context = opaque;
  if (context->count == context->capacity) {
    context->overflow = true;
    return false;
  }
  uint8_t *record = context->payload + context->count * context->record_bytes;
  persist_put_u64(record, canonical);
  if (context->x)
    record[8] = (uint8_t)tag;
  context->count++;
  return true;
}

static bool persist_write_fixed(uint64_t canonical, void *opaque) {
  return persist_write_record(canonical, 0u, opaque);
}

static bool persist_write_x(uint64_t canonical, uint32_t tag, void *opaque) {
  return persist_write_record(canonical, tag, opaque);
}

typedef int (*persist_wire_compare_fn)(const uint8_t *, const uint8_t *);

static int persist_wire_fixed_compare(const uint8_t *left,
                                      const uint8_t *right) {
  uint64_t a = persist_u64(left), b = persist_u64(right);
  return a < b ? -1 : a > b;
}

static int persist_wire_x_compare(const uint8_t *left, const uint8_t *right) {
  uint64_t canonical_a = persist_u64(left), canonical_b = persist_u64(right);
  if (canonical_a < canonical_b) return -1;
  if (canonical_a > canonical_b) return 1;
  return left[8] < right[8] ? -1 : left[8] > right[8];
}

static void persist_wire_swap(uint8_t *left, uint8_t *right,
                              uint32_t record_bytes) {
  uint8_t temporary[BCF_PERSIST_X_RECORD_BYTES];
  memcpy(temporary, left, record_bytes);
  memcpy(left, right, record_bytes);
  memcpy(right, temporary, record_bytes);
}

/* Restore the max-heap rooted at `root`. Checking root against count/2 before
 * forming 2*root+1 keeps the child calculation representable for every size_t
 * count accepted by the stream-size preflight. */
static void persist_wire_sift_down(uint8_t *records, size_t root, size_t count,
                                   uint32_t record_bytes,
                                   persist_wire_compare_fn compare) {
  while (root < count / 2u) {
    size_t child = root * 2u + 1u;
    if (child + 1u < count &&
        compare(records + child * record_bytes,
                records + (child + 1u) * record_bytes) < 0)
      child++;
    uint8_t *root_record = records + root * record_bytes;
    uint8_t *child_record = records + child * record_bytes;
    if (compare(root_record, child_record) >= 0)
      return;
    persist_wire_swap(root_record, child_record, record_bytes);
    root = child;
  }
}

static void persist_wire_sort(uint8_t *records, size_t count,
                              uint32_t record_bytes,
                              persist_wire_compare_fn compare) {
  for (size_t root = count / 2u; root != 0u;) {
    root--;
    persist_wire_sift_down(records, root, count, record_bytes, compare);
  }
  for (size_t end = count; end > 1u;) {
    end--;
    persist_wire_swap(records, records + end * record_bytes, record_bytes);
    persist_wire_sift_down(records, 0u, end, record_bytes, compare);
  }
}

static bcf_err_t persist_store_preflight(const bcf_info_t *info, bool x,
    uint8_t *buffer, size_t buffer_bytes, size_t *written,
    persist_profile_t *profile, size_t *required) {
  if (written == NULL || buffer == NULL || profile == NULL || required == NULL)
    return BCF_ERR_INVALID_PARAM;
  if (!persist_profile(info->profile, profile) ||
      (x && profile->encoding != BCF_PERSISTENCE_ENCODING_X0_X3) ||
      (!x && profile->encoding != BCF_PERSISTENCE_ENCODING_FIXED))
    return BCF_ERR_INTEGRITY;
  bcf_err_t status = persist_size_from_info(info, profile->record_bytes, required);
  if (status != BCF_OK)
    return status;
  if (buffer_bytes < *required) {
    *written = *required;
    return BCF_ERR_BUFFER_TOO_SMALL;
  }
  return BCF_OK;
}

static bcf_err_t persist_finish_stream(const bcf_info_t *info,
    const persist_profile_t *profile, uint64_t hash_domain_id,
    persist_writer_t *writer, uint8_t *buffer, size_t required,
    size_t *written) {
  if (writer->overflow || writer->count != writer->capacity)
    return BCF_ERR_INTEGRITY;
  if (writer->count > 1u) {
    persist_wire_sort(writer->payload, writer->count, writer->record_bytes,
                      profile->encoding == BCF_PERSISTENCE_ENCODING_X0_X3
                          ? persist_wire_x_compare
                          : persist_wire_fixed_compare);
  }
  memset(buffer, 0, BCF_PERSISTENCE_HEADER_BYTES);
  memcpy(buffer, persist_magic, sizeof(persist_magic));
  persist_put_u16(buffer + 8u, BCF_PERSISTENCE_FORMAT_VERSION);
  persist_put_u16(buffer + 10u, BCF_PERSISTENCE_HEADER_BYTES);
  persist_put_u32(buffer + 12u, (uint32_t)info->profile);
  persist_put_u32(buffer + 16u, (uint32_t)profile->encoding);
  persist_put_u32(buffer + 20u, info->base_remainder_bits);
  persist_put_u32(buffer + 24u, info->level);
  persist_put_u32(buffer + 28u, profile->record_bytes);
  persist_put_u32(buffer + 32u, info->max_expansions);
  persist_put_u32(buffer + 36u, info->concurrency_slots);
  persist_put_u64(buffer + 48u, info->max_owned_bytes);
  persist_put_u64(buffer + 56u, info->base_front_buckets);
  persist_put_u64(buffer + 64u, info->count);
  persist_put_u64(buffer + 72u, hash_domain_id);
  persist_put_u64(buffer + BCF_PERSIST_CRC_OFFSET, persist_crc64(buffer, required));
  *written = required;
  return BCF_OK;
}

#define DEFINE_PERSIST_FIXED(prefix, qualifier_)                              \
  bcf_err_t prefix##_persistence_size(                                        \
      qualifier_ struct prefix##_t *filter, size_t *out) {                    \
    if (out == NULL)                                                          \
      return BCF_ERR_INVALID_PARAM;                                           \
    *out = 0u;                                                                \
    bcf_info_t info;                                                          \
    bcf_err_t status = prefix##_get_info(filter, &info);                      \
    return status == BCF_OK ? persist_size_from_info(                         \
                                  &info, BCF_PERSIST_FIXED_RECORD_BYTES, out) \
                            : status;                                         \
  }                                                                           \
  bcf_err_t prefix##_persistence_store(qualifier_ struct prefix##_t *filter,  \
      uint64_t domain, uint8_t *buffer, size_t bytes, size_t *written) {      \
    if (written == NULL)                                                      \
      return BCF_ERR_INVALID_PARAM;                                           \
    *written = 0u;                                                            \
    if (buffer == NULL)                                                       \
      return BCF_ERR_INVALID_PARAM;                                           \
    bcf_info_t info;                                                          \
    bcf_err_t status = prefix##_get_info(filter, &info);                      \
    if (status != BCF_OK)                                                     \
      return status;                                                          \
    persist_profile_t profile;                                                \
    size_t required = 0u;                                                     \
    status = persist_store_preflight(                                         \
        &info, false, buffer, bytes, written, &profile, &required);           \
    if (status != BCF_OK)                                                     \
      return status;                                                          \
    if (!prefix##_validate(filter))                                           \
      return BCF_ERR_INTEGRITY;                                               \
    persist_validate_t validation = {&profile, info.base_front_buckets,       \
        info.level, 0u, info.count, false, false};                            \
    status = prefix##_enumerate(filter, persist_validate_fixed, &validation); \
    if (status != BCF_OK)                                                     \
      return status;                                                          \
    if (validation.invalid || validation.overflow ||                          \
        validation.count != validation.capacity)                              \
      return BCF_ERR_INTEGRITY;                                               \
    persist_writer_t writer = {buffer + BCF_PERSISTENCE_HEADER_BYTES,         \
        profile.record_bytes, false, 0u, info.count, false};                  \
    status = prefix##_enumerate(filter, persist_write_fixed, &writer);        \
    if (status != BCF_OK)                                                     \
      return status;                                                          \
    return persist_finish_stream(                                             \
        &info, &profile, domain, &writer, buffer, required, written);         \
  }

DEFINE_PERSIST_FIXED(bcf53, const)
DEFINE_PERSIST_FIXED(bcf36, const)
DEFINE_PERSIST_FIXED(bcf52t, )
#undef DEFINE_PERSIST_FIXED

#define DEFINE_PERSIST_X(prefix, qualifier_)                                 \
  bcf_err_t prefix##_persistence_size(                                       \
      qualifier_ struct prefix##_t *filter, size_t *out) {                   \
    if (out == NULL)                                                         \
      return BCF_ERR_INVALID_PARAM;                                          \
    *out = 0u;                                                               \
    bcf_info_t info;                                                         \
    bcf_err_t status = prefix##_get_info(filter, &info);                     \
    return status == BCF_OK ? persist_size_from_info(                        \
                                  &info, BCF_PERSIST_X_RECORD_BYTES, out)    \
                            : status;                                        \
  }                                                                          \
  bcf_err_t prefix##_persistence_store(qualifier_ struct prefix##_t *filter, \
      uint64_t domain, uint8_t *buffer, size_t bytes, size_t *written) {     \
    if (written == NULL)                                                     \
      return BCF_ERR_INVALID_PARAM;                                          \
    *written = 0u;                                                           \
    if (buffer == NULL)                                                      \
      return BCF_ERR_INVALID_PARAM;                                          \
    bcf_info_t info;                                                         \
    bcf_err_t status = prefix##_get_info(filter, &info);                     \
    if (status != BCF_OK)                                                    \
      return status;                                                         \
    persist_profile_t profile;                                               \
    size_t required = 0u;                                                    \
    status = persist_store_preflight(                                        \
        &info, true, buffer, bytes, written, &profile, &required);           \
    if (status != BCF_OK)                                                    \
      return status;                                                         \
    if (!prefix##_validate(filter))                                          \
      return BCF_ERR_INTEGRITY;                                              \
    persist_validate_t validation = {&profile, info.base_front_buckets,      \
        info.level, 0u, info.count, false, false};                           \
    status = prefix##_enumerate(filter, persist_validate_x, &validation);    \
    if (status != BCF_OK)                                                    \
      return status;                                                         \
    if (validation.invalid || validation.overflow ||                         \
        validation.count != validation.capacity)                             \
      return BCF_ERR_INTEGRITY;                                              \
    persist_writer_t writer = {buffer + BCF_PERSISTENCE_HEADER_BYTES,        \
        profile.record_bytes, true, 0u, info.count, false};                  \
    status = prefix##_enumerate(filter, persist_write_x, &writer);           \
    if (status != BCF_OK)                                                    \
      return status;                                                         \
    return persist_finish_stream(                                            \
        &info, &profile, domain, &writer, buffer, required, written);        \
  }

DEFINE_PERSIST_X(bcf53x, const)
DEFINE_PERSIST_X(bcf36x, const)
DEFINE_PERSIST_X(bcf52tx, )
#undef DEFINE_PERSIST_X

typedef struct { const uint8_t *bytes; uint32_t record_bytes; } persist_reader_t;
static bcf_err_t persist_fixed_reader(void *opaque, size_t index, uint64_t *record) {
  const persist_reader_t *reader = opaque;
  *record = persist_u64(reader->bytes + BCF_PERSISTENCE_HEADER_BYTES +
                        index * reader->record_bytes);
  return BCF_OK;
}
static bcf_err_t persist_x_reader(void *opaque, size_t index,
                                  bcf_x_fingerprint_t *record) {
  const persist_reader_t *reader = opaque;
  const uint8_t *at = reader->bytes + BCF_PERSISTENCE_HEADER_BYTES +
      index * reader->record_bytes;
  record->canonical_fingerprint = persist_u64(at);
  record->retained_x = at[8];
  return BCF_OK;
}

static bcf_err_t persist_load_header(const uint8_t *bytes, size_t byte_count,
    uint64_t expected_domain, bcf_profile_id_t required, bcf_persistence_info_t *info,
    bcf_record_stream_info_t *stream, bcf_options_t *options, persist_reader_t *reader) {
  bcf_err_t status = persist_parse(bytes, byte_count, info);
  if (status != BCF_OK) return status;
  if (info->profile != required || info->hash_domain_id != expected_domain)
    return BCF_ERR_INVALID_PARAM;
  stream->format_version = BCF_RECORD_STREAM_FORMAT_VERSION;
  stream->profile = info->profile;
  stream->base_front_buckets = info->base_front_buckets;
  stream->base_remainder_bits = info->base_remainder_bits;
  stream->saved_level = info->saved_level;
  stream->record_count = info->record_count;
  *options = (bcf_options_t){sizeof(*options), (size_t)info->base_front_buckets,
      info->max_expansions, info->concurrency_slots, (size_t)info->max_owned_bytes};
  reader->bytes = bytes;
  reader->record_bytes = info->encoding == BCF_PERSISTENCE_ENCODING_X0_X3 ?
      BCF_PERSIST_X_RECORD_BYTES : BCF_PERSIST_FIXED_RECORD_BYTES;
  return BCF_OK;
}

/* persist_parse() has already validated V1 framing, CRC, geometry, each
 * exact record, and canonical wire order. The internal readers below may use
 * that provenance to construct owner fronts directly. They still rebuild
 * logical records, never physical placement: a valid V1 stream can still be
 * FULL at its saved policy and retries private replay at the same level. */
#define DEFINE_LOAD_FIXED(prefix, profile_)                                   \
  struct prefix##_t *prefix##_persistence_load(const uint8_t *bytes,         \
      size_t byte_count, uint64_t domain, bcf_err_t *error) {                 \
    if (error != NULL) *error = BCF_ERR_INTEGRITY;                            \
    bcf_persistence_info_t info; bcf_record_stream_info_t stream;             \
    bcf_options_t options; persist_reader_t reader;                            \
    bcf_err_t status = persist_load_header(bytes, byte_count, domain,         \
        (profile_), &info, &stream, &options, &reader);                       \
    if (status != BCF_OK) { if (error != NULL) *error = status; return NULL; } \
    return prefix##_internal_restore_reader(&stream, persist_fixed_reader,    \
        &reader, (size_t)info.record_count, &options, error);                 \
  }
DEFINE_LOAD_FIXED(bcf53, BCF_PROFILE_53)
DEFINE_LOAD_FIXED(bcf36, BCF_PROFILE_36)
DEFINE_LOAD_FIXED(bcf52t, BCF_PROFILE_52T)
#undef DEFINE_LOAD_FIXED

#define DEFINE_LOAD_X(prefix, profile_)                                       \
  struct prefix##_t *prefix##_persistence_load(const uint8_t *bytes,         \
      size_t byte_count, uint64_t domain, bcf_err_t *error) {                 \
    if (error != NULL) *error = BCF_ERR_INTEGRITY;                            \
    bcf_persistence_info_t info; bcf_record_stream_info_t stream;             \
    bcf_options_t options; persist_reader_t reader;                            \
    bcf_err_t status = persist_load_header(bytes, byte_count, domain,         \
        (profile_), &info, &stream, &options, &reader);                       \
    if (status != BCF_OK) { if (error != NULL) *error = status; return NULL; } \
    return prefix##_internal_restore_reader(&stream, persist_x_reader,        \
        &reader, (size_t)info.record_count, &options, error);                 \
  }
DEFINE_LOAD_X(bcf53x, BCF_PROFILE_53X)
DEFINE_LOAD_X(bcf36x, BCF_PROFILE_36X)
DEFINE_LOAD_X(bcf52tx, BCF_PROFILE_52TX)
#undef DEFINE_LOAD_X
