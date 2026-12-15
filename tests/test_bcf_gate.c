#include "../src/bcf_gate.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

enum { READERS = 8, READS = 10000, REPLACEMENTS = 400 };

typedef struct {
  bcf_gate_t gate;
  uint64_t *generation;
  atomic_bool start;
  atomic_uint readers;
} fixture_t;

static void *read_generations(void *opaque) {
  fixture_t *fixture = opaque;
  while (!atomic_load(&fixture->start)) {}
  for (unsigned i = 0; i < READS; ++i) {
    uint32_t lease = bcf_gate_enter(&fixture->gate);
    atomic_fetch_add(&fixture->readers, 1u);
    /* Both pointer acquisition and last dereference belong to the lease. */
    const uint64_t *generation = fixture->generation;
    assert(generation[1] == ~generation[0]);
    atomic_fetch_sub(&fixture->readers, 1u);
    bcf_gate_leave(&fixture->gate, lease);
  }
  return NULL;
}

static uint64_t *make_generation(uint64_t value) {
  uint64_t *generation = malloc(2u * sizeof(*generation));
  assert(generation != NULL);
  generation[0] = value;
  generation[1] = ~value;
  return generation;
}

static void exercise(uint32_t slots) {
  fixture_t fixture;
  assert(bcf_gate_init(&fixture.gate, slots));
  fixture.generation = make_generation(0u);
  atomic_init(&fixture.start, false);
  atomic_init(&fixture.readers, 0u);
  pthread_t readers[READERS];
  for (unsigned i = 0; i < READERS; ++i)
    assert(pthread_create(&readers[i], NULL, read_generations, &fixture) == 0);
  atomic_store(&fixture.start, true);
  for (unsigned i = 0; i < REPLACEMENTS; ++i) {
    bcf_gate_writer_lock(&fixture.gate);
    uint64_t *candidate = make_generation(i);
    bcf_gate_close_and_drain(&fixture.gate);
    assert(atomic_load(&fixture.readers) == 0u);
    if (i % 3u != 0u) {
      uint64_t *old = fixture.generation;
      fixture.generation = candidate;
      free(old);
    } else {
      /* A failed build must reopen the same generation. */
      free(candidate);
    }
    bcf_gate_reopen(&fixture.gate);
    bcf_gate_writer_unlock(&fixture.gate);
  }
  for (unsigned i = 0; i < READERS; ++i)
    assert(pthread_join(readers[i], NULL) == 0);
  free(fixture.generation);
  bcf_gate_destroy(&fixture.gate);
}

/* Stop an entrant at each lifetime boundary. No timeout or scheduler luck
 * establishes ordering: the condition variable drives each interleaving. */
typedef struct {
  bcf_gate_t gate;
  pthread_mutex_t mutex;
  pthread_cond_t condition;
  bcf_gate_test_phase_t stop;
  bool paused, resume, closed, drained, released;
  uint64_t *generation;
  uint64_t observed;
} schedule_t;

static void schedule_hook(bcf_gate_test_phase_t phase, void *opaque) {
  schedule_t *s = opaque;
  assert(pthread_mutex_lock(&s->mutex) == 0);
  if (phase == BCF_GATE_CLOSED) s->closed = true;
  if (phase == BCF_GATE_DRAINED) s->drained = true;
  if (phase == BCF_GATE_RELEASED) s->released = true;
  if (phase == s->stop && !s->paused) {
    s->paused = true;
    assert(pthread_cond_broadcast(&s->condition) == 0);
    while (!s->resume)
      assert(pthread_cond_wait(&s->condition, &s->mutex) == 0);
  }
  assert(pthread_cond_broadcast(&s->condition) == 0);
  assert(pthread_mutex_unlock(&s->mutex) == 0);
}

static void *scheduled_reader(void *opaque) {
  schedule_t *s = opaque;
  uint32_t lease = bcf_gate_enter(&s->gate);
  s->observed = s->generation[0];
  assert(s->generation[1] == ~s->observed);
  bcf_gate_leave(&s->gate, lease);
  return NULL;
}

static void *scheduled_writer(void *opaque) {
  schedule_t *s = opaque;
  bcf_gate_writer_lock(&s->gate);
  uint64_t *candidate = make_generation(2u);
  bcf_gate_close_and_drain(&s->gate);
  /* Keep admission closed until the late entrant has rejected its lease.
   * This also exercises a reservation arriving behind the writer's scan. */
  if (s->stop == BCF_GATE_BEFORE_RESERVE) {
    assert(pthread_mutex_lock(&s->mutex) == 0);
    while (!s->released)
      assert(pthread_cond_wait(&s->condition, &s->mutex) == 0);
    assert(pthread_mutex_unlock(&s->mutex) == 0);
  }
  free(s->generation);
  s->generation = candidate;
  bcf_gate_reopen(&s->gate);
  bcf_gate_writer_unlock(&s->gate);
  return NULL;
}

static void exercise_schedule(bcf_gate_test_phase_t stop) {
  schedule_t s = {.stop = stop};
  assert(bcf_gate_init(&s.gate, 1u));
  assert(pthread_mutex_init(&s.mutex, NULL) == 0);
  assert(pthread_cond_init(&s.condition, NULL) == 0);
  s.generation = make_generation(1u);
  bcf_gate_test_set_hook(schedule_hook, &s);
  pthread_t reader, writer;
  assert(pthread_create(&reader, NULL, scheduled_reader, &s) == 0);
  assert(pthread_mutex_lock(&s.mutex) == 0);
  while (!s.paused)
    assert(pthread_cond_wait(&s.condition, &s.mutex) == 0);
  assert(pthread_create(&writer, NULL, scheduled_writer, &s) == 0);
  while (!s.closed || (stop == BCF_GATE_BEFORE_RESERVE && !s.drained))
    assert(pthread_cond_wait(&s.condition, &s.mutex) == 0);
  if (stop != BCF_GATE_BEFORE_RESERVE)
    assert(!s.drained); /* A reserved/admitted entrant blocks reclamation. */
  s.resume = true;
  assert(pthread_cond_broadcast(&s.condition) == 0);
  assert(pthread_mutex_unlock(&s.mutex) == 0);
  assert(pthread_join(reader, NULL) == 0);
  assert(pthread_join(writer, NULL) == 0);
  bcf_gate_test_set_hook(NULL, NULL);
  assert(s.observed == (stop == BCF_GATE_ADMITTED ? 1u : 2u));
  free(s.generation);
  bcf_gate_destroy(&s.gate);
  assert(pthread_cond_destroy(&s.condition) == 0);
  assert(pthread_mutex_destroy(&s.mutex) == 0);
}

int main(void) {
  uint32_t count;
  size_t bytes;
  assert(bcf_gate_plan(0u, &count, &bytes));
  assert(count == 64u && bytes == 64u * sizeof(bcf_gate_slot_t));
  assert(!bcf_gate_plan(1u, NULL, &bytes));
  exercise_schedule(BCF_GATE_BEFORE_RESERVE);
  exercise_schedule(BCF_GATE_RESERVED);
  exercise_schedule(BCF_GATE_ADMITTED);
  exercise(1u);
  exercise(4u);
  exercise(0u);
  puts("BCF admission gate: replacement and rollback stress passed");
  return 0;
}
