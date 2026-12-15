#include "bcf_native_cases.h"
#include "draugr/bcf_internal.h"
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned checks;

static void require(int condition, const char *message) {
  if (!condition) {
    fprintf(stderr, "retry counter: %s\n", message);
    exit(1);
  }
  ++checks;
}

static int expected_next(int before) {
  const int64_t wide = (int64_t)before + 1;
  return wide > INT_MAX ? INT_MAX : (int)wide;
}

int bcf_case_lock_retry_counter(void) {
  static const int seeds[] = {0, 1, 15, INT_MAX / 2,
                             INT_MAX - 2, INT_MAX - 1, INT_MAX};
  for (unsigned seed = 0; seed < sizeof seeds / sizeof seeds[0]; ++seed) {
    require(bcf_test_bcf52t_retry_increment(seeds[seed]) == expected_next(seeds[seed]),
            "boundary step must increment or saturate");
    for (unsigned bit = 0; bit < 8; ++bit) {
      const uint8_t mask = (uint8_t)(1u << bit);
      for (unsigned value = 0; value < 256; ++value) {
        uint8_t byte = (uint8_t)value;
        const uint8_t original = byte;
        int retries = seeds[seed];
        const bool acquired = bcf_test_bcf52t_try_lock_byte(&byte, mask);
        if (!acquired)
          retries = bcf_test_bcf52t_retry_increment(retries);
        require(retries == (acquired ? seeds[seed] : expected_next(seeds[seed])),
                "successful acquisition must not increment the failure count");
        if (acquired) {
          require((original & mask) == 0 && byte == (uint8_t)(original | mask),
                  "successful acquisition must preserve payload bits");
          bcf_test_bcf52t_unlock_byte(&byte, mask);
        }
        require(byte == original, "failed try or completed handoff must preserve the byte");
      }
    }
  }
  volatile int saturated = INT_MAX;
  for (unsigned attempt = 0; attempt < 1024; ++attempt)
    saturated = bcf_test_bcf52t_retry_increment(saturated);
  require(saturated == INT_MAX, "prolonged saturation must remain defined");
  printf("PASS retry counter checks=%u\n", checks);
  return 0;
}
