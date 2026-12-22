#pragma once
#if defined(_WIN32) && defined(STW_PROFILE)
#include <stdint.h>
extern int64_t draw_time[10];
static inline int64_t draw_now(void) {
    LARGE_INTEGER n;
    QueryPerformanceCounter(&n);
    return n.QuadPart;
}
#define PROFILE_BEGIN(name) int64_t name = draw_now()
#define PROFILE_STEP(name,i) do { int64_t end_time = draw_now(); draw_time[i] += end_time - name; name = end_time; } while (0)
#else
#define PROFILE_BEGIN(name)
#define PROFILE_STEP(name,i)
#endif
