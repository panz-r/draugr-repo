#ifndef BCF_MANAGEMENT_CASES_H
#define BCF_MANAGEMENT_CASES_H

#include <stdbool.h>

int bcf_case_policy(void);
int bcf_case_managed(void);
int bcf_case_persistence(bool dense);

#endif
