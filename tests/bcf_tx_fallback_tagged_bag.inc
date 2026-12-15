/* Reuse the managed schedule fixture and its independently enumerated bag. */
static void check_fallback_bag(bool first_pending_full, bool raw_pending) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  size_t count = 0u;
  while (bcf_x_table_replay(filter->state.table, split_key(count), 0u) == BCF_OK)
    ++count;
  assert(count > 0u && count + 1u < MANAGED_HISTORY_MAX_RECORDS);
  managed_history_snapshot_t expected, actual;
  assert(managed_history_snapshot(filter, true, &expected));
  assert(expected.count == count);
  const uintptr_t old_identity = (uintptr_t)filter->state.table;

  if (first_pending_full)
    bcf_managed_test_force_pending_error(true, BCF_ERR_FULL);
  else
    bcf_x_test_force_generation_migrate_error(count + 1u, BCF_ERR_INTEGRITY);

  uint32_t width = 0u;
  if (raw_pending) {
    bcf_x_insert_info_t info;
    assert(bcf52tx_insert(filter, 0u, &info) == BCF_OK);
    width = info.retained_x;
    assert(info.preferred_x == 1u && width <= info.preferred_x);
  } else {
    assert(bcf52tx_reinsert(filter, 0u, 0u) == BCF_OK);
  }
  bcf_x_test_force_generation_migrate_error(0u, BCF_OK);
  assert((uintptr_t)filter->state.table != old_identity);
  assert(filter->state.table->level == 1u);
  assert(!atomic_load_explicit(&filter->gate.closed, memory_order_seq_cst));
  assert(bcf52tx_validate(filter));
  assert(managed_history_snapshot(filter, true, &actual));
  /* Zero decodes to zero in every supported width; RAW may retain any width. */
  expected.records[expected.count++] = (managed_history_record_t){
      .fingerprint = 0u, .retained_x = width};
  qsort(expected.records, expected.count, sizeof(expected.records[0]),
        managed_history_record_compare);
  assert(managed_history_snapshot_equal(&expected, &actual));
  bcf52tx_destroy(filter);
}

int bcf_case_tx_fallback_tagged_bag(void) {
  for (unsigned full = 0u; full != 2u; ++full)
    for (unsigned raw = 0u; raw != 2u; ++raw)
      check_fallback_bag(full != 0u, raw != 0u);
  puts("PASS direct-FULL and pending-FULL, RAW and REPLAY tagged bags");
  return 0;
}
