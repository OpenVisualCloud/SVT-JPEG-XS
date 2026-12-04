/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef _SVT_UTILITY_H_
#define _SVT_UTILITY_H_

#include "Definitions.h"
#include "common_dsp_rtcd.h"
#ifdef _WIN32
#include <sys/timeb.h>
#endif
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif
#ifdef __cplusplus
extern "C" {
#endif
#include <time.h>

void assert_err(uint32_t condition, char* err_msg);
////**************************************************
//// MACROS
////**************************************************
#define MAX(x, y) ((x) > (y) ? (x) : (y))
#define MIN(x, y) ((x) < (y) ? (x) : (y))

#define DIV_ROUND_UP(val, round)   (((val) + (round)-1) / (round))
#define DIV_ROUND_DOWN(val, round) ((val) / (round))

/* Index of the lowest set bit. The wrapper exists for MSVC, which has no
 * __builtin_ctzll. TZCNT cannot be assumed either - BMI1 is not enabled for
 * every target - but BSF returns the same index for a non-zero mask. */
static INLINE uint32_t svt_first_set_bit(uint64_t mask) {
    assert(mask != 0);
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctzll(mask);
#elif defined(_MSC_VER)
    unsigned long index;
    _BitScanForward64(&index, mask);
    return (uint32_t)index;
#else
    uint32_t index = 0;
    while ((mask & 1ULL) == 0) {
        mask >>= 1;
        index++;
    }
    return index;
#endif
}

/* Floor(log2(x)) for x > 0, and 0 for x == 0. Compiles to OR+BSR on x86-64
 * (SSE2 baseline, no BMI/LZCNT required) and CLZ on AArch64. */
static INLINE uint32_t svt_log2_32_fast(uint32_t x) {
    x |= 1u;
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)(31 - __builtin_clz(x));
#elif defined(_MSC_VER)
    unsigned long index;
    _BitScanReverse(&index, (unsigned long)x);
    return (uint32_t)index;
#else
    uint32_t log = 0;
    for (int32_t i = 4; i >= 0; --i) {
        const uint32_t shift = (1u << i);
        const uint32_t n = x >> shift;
        if (n != 0) {
            x = n;
            log += shift;
        }
    }
    return log;
#endif
}

static INLINE void get_current_time(uint64_t* const seconds, uint64_t* const mseconds) {
#ifdef _WIN32
    struct _timeb curr_time;
    _ftime_s(&curr_time);
    *seconds = (uint64_t)curr_time.time;
    *mseconds = (uint64_t)curr_time.millitm;
#elif defined(CLOCK_MONOTONIC) && !defined(OLD_MACOS)
    struct timespec curr_time;
    clock_gettime(CLOCK_MONOTONIC, &curr_time);
    *seconds = (uint64_t)curr_time.tv_sec;
    *mseconds = (uint64_t)curr_time.tv_nsec / 1000000UL;
#else
    struct timeval curr_time;
    gettimeofday(&curr_time, NULL);
    *seconds = (uint64_t)curr_time.tv_sec;
    *mseconds = (uint64_t)curr_time.tv_usec / 1000UL;
#endif
}

static INLINE double compute_elapsed_time_in_ms(const uint64_t start_seconds, const uint64_t start_mseconds,
                                                const uint64_t finish_seconds, const uint64_t finish_mseconds) {
    const int64_t s_diff = (int64_t)finish_seconds - (int64_t)start_seconds,
                  m_diff = (int64_t)finish_mseconds - (int64_t)start_mseconds;
    return (double)s_diff * 1000.0 + (double)m_diff;
}

#ifdef __cplusplus
}
#endif

#endif /*_SVT_UTILITY_H_*/
