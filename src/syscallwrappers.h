#pragma once

#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
uint64_t fuzz_clock_ns(void);
void fuzz_clock_set(uint64_t ns);
#endif

int obtainrandom(void *buf, size_t buflen, unsigned int flags);
void obtainsystime(struct timespec *ts);
