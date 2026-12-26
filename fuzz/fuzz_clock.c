#include "fuzz_clock.h"
#include "syscallwrappers.h"

#include <stddef.h>
#include <stdint.h>

static uint64_t clock_base_ns = 1700000000000000000ULL;
static uint64_t clock_ticks;

void fuzz_clock_set(uint64_t ns) {
  clock_base_ns = ns;
  clock_ticks = 0;
}

uint64_t fuzz_clock_ns(void) {
  clock_ticks++;
  return clock_base_ns + clock_ticks * 1000000ULL;
}

void fuzz_clock_init(const uint8_t *data, size_t size) {
  uint64_t seed = 0;
  for (size_t i = 0; i < size && i < 8; ++i)
    seed |= (uint64_t)data[i] << (8 * i);
  fuzz_clock_set(1700000000000000000ULL + (seed % 86400000000000ULL));
}
