# BCF logical persistence and recovery

The optional `bcf_filter_persistence.h` module writes a compact, versioned
little-endian record stream. It serializes logical records, retained-X tags,
and construction policy. It does not serialize bucket placement, locks,
pointers, or native object layout.

This is intentionally logical persistence, not a guaranteed-reloadable
physical checkpoint.

| Operation | Contract |
| --- | --- |
| `*_persistence_store()` | Validates and writes the complete logical stream to a caller-owned buffer. It does not allocate. |
| `bcf_persistence_inspect()` | Validates framing, canonical records, and declared geometry without allocating or attempting placement. |
| `*_persistence_load()` | Replays the stream under its saved policy and returns either a complete equivalent filter or `NULL` and an error. |

A successful load preserves every logical record, duplicate copy, and X tag.
It does not promise the source's physical packing. Consequently, a stream
written from a valid filter can later return `BCF_ERR_FULL` if canonical replay
cannot find placement within the saved policy. `BCF_ERR_ALLOC` remains possible
when memory is unavailable. Neither result makes the stream malformed.

## Application recovery

The application owns durable storage, the association between a stream and its
authoritative data generation, and recovery after a failed load. The
`hash_domain_id` binds a stream to the caller's hash/seed convention; it does
not establish that the stream matches a particular data snapshot.

Treat a failed load as an unavailable accelerator, not as recovery of an empty
filter. Continue from authoritative data without relying on BCF negatives, or
rebuild and publish a replacement filter after every insertion succeeds. A
successful load is a complete replacement; a failed load returns no partial
filter.

```c
bcf_err_t error;
struct bcf53_t *filter =
    bcf53_persistence_load(bytes, byte_count, hash_domain_id, &error);
if (filter == NULL) {
  /* Use authoritative data; rebuild before again using BCF negatives. */
}
```

Applications that require an acceptance check before committing a stream to
their own durable store can use the existing API: store into a temporary
caller-owned buffer, load those bytes, destroy the temporary filter on success,
then commit the bytes. This tests replay under the policy and resources
available at that moment. It is not a guarantee of later allocation success,
and it deliberately remains outside `*_persistence_store()` so ordinary store
remains allocation-free.

When rebuilding from original keys or hashes, use ordinary insertion. When
reconstructing an X filter from enumerated logical records, use exact replay so
the retained-X tags remain unchanged.
