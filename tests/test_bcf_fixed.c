#include "bcf_fixed_cases.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
  if (argc == 1) {
    if (bcf_case_36(argc, argv))
      return 1;
    return bcf_case_53();
  }
  if (argc == 2 && !strcmp(argv[1], "bcf53"))
    return bcf_case_53();
  if (!strcmp(argv[1], "bcf36"))
    return bcf_case_36(argc - 1, argv + 1);
  fprintf(stderr, "Usage: %s [bcf53 | bcf36 [--queries|--queries-only N]]\n",
          argv[0]);
  return 2;
}
