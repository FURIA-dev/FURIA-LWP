/* Force-included when building the recorder with MinGW (msvcrt has no
 * timespec_get; the engine only uses it for its frame statistics). */
#include <time.h>
#include <sys/time.h>
#ifndef TIME_UTC
#define TIME_UTC 1
static inline int timespec_get(struct timespec* ts, int base)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    ts->tv_sec = tv.tv_sec; ts->tv_nsec = tv.tv_usec * 1000L;
    return base;
}
#endif
