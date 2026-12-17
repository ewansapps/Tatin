#pragma once
#include <sys/types.h>
struct timespec { time_t tv_sec; long tv_nsec; };
struct timeval { time_t tv_sec; int tv_usec; };
typedef enum { CLOCK_REALTIME = 0, CLOCK_MONOTONIC = 6, CLOCK_UPTIME_RAW = 8 } clockid_t;
time_t time(time_t *); int clock_gettime(clockid_t, struct timespec *); int nanosleep(const struct timespec *, struct timespec *);
