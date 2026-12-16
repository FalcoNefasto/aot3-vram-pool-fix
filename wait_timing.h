#ifndef AOT3_WAIT_TIMING_H
#define AOT3_WAIT_TIMING_H

#include <stdint.h>

// Convert a QueryPerformanceCounter tick delta to microseconds.
// Non-positive input or invalid frequency yields 0; oversized results clamp.
static inline uint32_t waitTicksToMicros(int64_t ticks, int64_t freq) {
    if (ticks <= 0 || freq <= 0) return 0;
    const uint64_t t = (uint64_t)ticks;
    const uint64_t f = (uint64_t)freq;
    const uint64_t whole = t / f;
    // 0xffffffff us is ~4294.967 s; avoid overflow before the final clamp.
    if (whole > 4294ULL) return 0xffffffffu;
    const uint64_t rem = t % f;
    const uint64_t fracUs = (uint64_t)((double)rem * 1000000.0 / (double)f);
    const uint64_t us = whole * 1000000ULL + fracUs;
    if (us > 0xffffffffULL) return 0xffffffffu;
    return (uint32_t)us;
}

#endif
