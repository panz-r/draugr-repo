#ifndef ECRD_ALLOC_TRACKER_H
#define ECRD_ALLOC_TRACKER_H

#include <stddef.h>

void ecrd_alloc_tracker_begin(void);
void ecrd_alloc_tracker_end(void);
size_t ecrd_alloc_tracker_peak_bytes(void);

#endif
