#define _POSIX_C_SOURCE 200809L
#include "sscp.h"
#ifdef _WIN32
#include <windows.h>
uint64_t sscp_now_time(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER cnt;
    uint64_t ticks_per_sec = 1000ULL * (uint64_t)SSCP_TICK_SCALE;
    uint64_t q;
    uint64_t r;

    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&cnt);
    q = (uint64_t)cnt.QuadPart / (uint64_t)freq.QuadPart;
    r = (uint64_t)cnt.QuadPart % (uint64_t)freq.QuadPart;
    return (uint64_t)(q * ticks_per_sec +
                         (r * ticks_per_sec) / (uint64_t)freq.QuadPart);
}
#else
#include <time.h>
uint64_t sscp_now_time(void)
{
    struct timespec t;
    uint64_t scale = (uint64_t)SSCP_TICK_SCALE;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)((uint64_t)t.tv_sec * 1000ULL * scale +
                         ((uint64_t)t.tv_nsec * scale) / 1000000ULL);
}
#endif
