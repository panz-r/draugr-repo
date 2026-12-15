#include "bcf_management_cases.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
  if (argc == 1) {
    if (bcf_case_policy() || bcf_case_managed())
      return 1;
    return bcf_case_persistence(false);
  }
  if (argc == 2) {
    if (!strcmp(argv[1], "policy"))
      return bcf_case_policy();
    if (!strcmp(argv[1], "managed"))
      return bcf_case_managed();
    if (!strcmp(argv[1], "persistence"))
      return bcf_case_persistence(false);
    if (!strcmp(argv[1], "--dense-reconstruction"))
      return bcf_case_persistence(true);
  }
  fprintf(stderr, "Usage: %s [policy|managed|persistence|--dense-reconstruction]\n",
          argv[0]);
  return 2;
}
