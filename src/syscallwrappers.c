#define _GNU_SOURCE 1

#include "syscallwrappers.h"
#include "error.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/random.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
__attribute__((weak)) uint64_t fuzz_clock_ns(void) {
	struct timeval currenttime;
	gettimeofday(&currenttime, NULL);
	return (uint64_t)currenttime.tv_sec * 1000000000ULL + (uint64_t)currenttime.tv_usec * 1000ULL;
}

__attribute__((weak)) void fuzz_clock_set(uint64_t ns) { (void)ns; }
#endif

void obtainsystime(struct timespec *ts) {
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
	uint64_t ns = fuzz_clock_ns();
	ts->tv_sec = (time_t)(ns / 1000000000ULL);
	ts->tv_nsec = (long)(ns % 1000000000ULL);
#else
	struct timeval currenttime;
	gettimeofday(&currenttime, NULL);
	ts->tv_sec = currenttime.tv_sec;
	ts->tv_nsec = currenttime.tv_usec * 1000;
#endif
}

int obtainrandom(void *buf, size_t buflen, unsigned int flags) {
	size_t done = 0;
#if !defined(SYS_getrandom)
	int urandom = open("/dev/urandom", O_RDONLY);
	if (urandom < 0) {
		exit_error("Failed to open /dev/urandom.");
	}
#endif
	while (done < buflen) {
#if defined(SYS_getrandom)
		ssize_t rc = syscall(SYS_getrandom, (uint8_t *)buf + done, buflen - done, flags);
		if (rc == -1) {
			if (errno != ENOSYS) {
				exit_error("syscall SYS_getrandom.");
			}
			perror("syscall SYS_getrandom failed. retrying");
			continue;
		}
#else
		ssize_t rc = read(urandom, (uint8_t *)buf + done, buflen - done);
		if (rc < 0) {
			perror("reading /dev/urandom failed. retrying");
			continue;
		}
#endif
		if (rc == 0) {
			exit_error("no random bytes available");
		}
		done += (size_t)rc;
	}
#if !defined(SYS_getrandom)
	close(urandom);
#endif
	return 0;
}
