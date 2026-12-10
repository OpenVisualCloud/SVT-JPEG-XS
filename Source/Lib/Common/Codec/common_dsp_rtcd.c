/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#define RTCD_C
#include "common_dsp_rtcd.h"
#include "V210.h"

#ifdef ARCH_X86_64
// for get_cpu_flags
#include "cpuinfo.h"
#if defined(HAVE_APX_F) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#endif
#include "V210_avx2.h"
#include "V210_avx512.h"
#endif

#ifdef _WIN32
#include <windows.h>
static SRWLOCK rtcd_fill_lock = SRWLOCK_INIT;
static void rtcd_lock(void) {
    AcquireSRWLockExclusive(&rtcd_fill_lock);
}
static void rtcd_unlock(void) {
    ReleaseSRWLockExclusive(&rtcd_fill_lock);
}
#else
#include <pthread.h>
static pthread_mutex_t rtcd_fill_lock = PTHREAD_MUTEX_INITIALIZER;
static void rtcd_lock(void) {
    pthread_mutex_lock(&rtcd_fill_lock);
}
static void rtcd_unlock(void) {
    pthread_mutex_unlock(&rtcd_fill_lock);
}
#endif

int svt_jxs_rtcd_begin_fill(RtcdTableState *table, CPU_FLAGS flags) {
    rtcd_lock();
    if (table->filled && table->flags == flags) {
        rtcd_unlock();
        return 0;
    }
    return 1;
}

void svt_jxs_rtcd_end_fill(RtcdTableState *table, CPU_FLAGS flags) {
    table->flags = flags;
    table->filled = 1;
    rtcd_unlock();
}

/**************************************
 * Instruction Set Support
 **************************************/
#ifdef ARCH_X86_64
CPU_FLAGS get_cpu_flags() {
    CPU_FLAGS flags = 0;

    // safe to call multiple times, and thread safe
    // also correctly checks whether the OS saves AVX(2|512) registers
    cpuinfo_initialize();

    flags |= cpuinfo_has_x86_mmx() ? CPU_FLAGS_MMX : 0;
    flags |= cpuinfo_has_x86_sse() ? CPU_FLAGS_SSE : 0;
    flags |= cpuinfo_has_x86_sse2() ? CPU_FLAGS_SSE2 : 0;
    flags |= cpuinfo_has_x86_sse3() ? CPU_FLAGS_SSE3 : 0;
    flags |= cpuinfo_has_x86_ssse3() ? CPU_FLAGS_SSSE3 : 0;
    flags |= cpuinfo_has_x86_sse4_1() ? CPU_FLAGS_SSE4_1 : 0;
    flags |= cpuinfo_has_x86_sse4_2() ? CPU_FLAGS_SSE4_2 : 0;
    flags |= cpuinfo_has_x86_popcnt() ? CPU_FLAGS_POPCNT : 0;
    flags |= cpuinfo_has_x86_bmi2() ? CPU_FLAGS_BMI2 : 0;

    flags |= cpuinfo_has_x86_avx() ? CPU_FLAGS_AVX : 0;
    flags |= cpuinfo_has_x86_avx2() ? CPU_FLAGS_AVX2 : 0;

    flags |= cpuinfo_has_x86_avx512f() ? CPU_FLAGS_AVX512F : 0;
    flags |= cpuinfo_has_x86_avx512dq() ? CPU_FLAGS_AVX512DQ : 0;
    flags |= cpuinfo_has_x86_avx512cd() ? CPU_FLAGS_AVX512CD : 0;
    flags |= cpuinfo_has_x86_avx512bw() ? CPU_FLAGS_AVX512BW : 0;
    flags |= cpuinfo_has_x86_avx512vl() ? CPU_FLAGS_AVX512VL : 0;

    return flags;
}

int host_has_avx512_vbmi2(void) {
    cpuinfo_initialize();
    return cpuinfo_has_x86_avx512vbmi() && cpuinfo_has_x86_avx512vbmi2();
}

int host_has_gfni(void) {
    cpuinfo_initialize();
    return cpuinfo_has_x86_gfni();
}

int host_has_apxf(void) {
#if defined(HAVE_APX_F) && (defined(__GNUC__) || defined(__clang__))
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v >= 0) {
        return v;
    }
    int ok = 0;
    if (__get_cpuid_max(0, NULL) >= 7) {
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        __cpuid_count(1, 0, eax, ebx, ecx, edx);
        if ((ecx >> 27) & 1u) {
            __cpuid_count(7, 0, eax, ebx, ecx, edx);
            if (eax >= 1) {
                __cpuid_count(7, 1, eax, ebx, ecx, edx);
                if ((edx >> 21) & 1u) {
                    uint32_t xlo = 0, xhi = 0;
                    __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
                    if ((xlo >> 19) & 1u) {
                        ok = 1;
                    }
                }
            }
        }
    }
    __atomic_store_n(&cached, ok, __ATOMIC_RELAXED);
    return ok;
#else
    return 0;
#endif
}
#elif defined(ARCH_AARCH64)
int host_has_avx512_vbmi2(void) {
    return 0;
}

int host_has_gfni(void) {
    return 0;
}

int host_has_apxf(void) {
    return 0;
}

CPU_FLAGS get_cpu_flags() {
    /* Advanced SIMD is part of the AArch64 baseline: there is nothing to probe.
     * Optional extensions (dotprod, i8mm, SVE) would be asked about here. */
    return CPU_FLAGS_NEON;
}
#else
int host_has_avx512_vbmi2(void) {
    return 0;
}

int host_has_gfni(void) {
    return 0;
}

int host_has_apxf(void) {
    return 0;
}

CPU_FLAGS get_cpu_flags() {
    return CPU_FLAGS_C;
}
#endif /*ARCH_X86_64*/

#ifdef ARCH_X86_64
#define SET_FUNCTIONS_X86(ptr, c, mmx, sse, sse2, sse3, ssse3, sse4_1, sse4_2, avx, avx2, avx512) \
    if (((uintptr_t)NULL != (uintptr_t)mmx) && (flags & CPU_FLAGS_MMX))                           \
        ptr = mmx;                                                                                \
    if (((uintptr_t)NULL != (uintptr_t)sse) && (flags & CPU_FLAGS_SSE))                           \
        ptr = sse;                                                                                \
    if (((uintptr_t)NULL != (uintptr_t)sse2) && (flags & CPU_FLAGS_SSE2))                         \
        ptr = sse2;                                                                               \
    if (((uintptr_t)NULL != (uintptr_t)sse3) && (flags & CPU_FLAGS_SSE3))                         \
        ptr = sse3;                                                                               \
    if (((uintptr_t)NULL != (uintptr_t)ssse3) && (flags & CPU_FLAGS_SSSE3))                       \
        ptr = ssse3;                                                                              \
    if (((uintptr_t)NULL != (uintptr_t)sse4_1) && (flags & CPU_FLAGS_SSE4_1))                     \
        ptr = sse4_1;                                                                             \
    if (((uintptr_t)NULL != (uintptr_t)sse4_2) && (flags & CPU_FLAGS_SSE4_2))                     \
        ptr = sse4_2;                                                                             \
    if (((uintptr_t)NULL != (uintptr_t)avx) && (flags & CPU_FLAGS_AVX))                           \
        ptr = avx;                                                                                \
    if (((uintptr_t)NULL != (uintptr_t)avx2) && (flags & CPU_FLAGS_AVX2))                         \
        ptr = avx2;                                                                               \
    if (((uintptr_t)NULL != (uintptr_t)avx512) && (flags & CPU_FLAGS_AVX512F))                    \
        ptr = avx512;
#else /* ARCH_X86_64 */
#define SET_FUNCTIONS_X86(ptr, c, mmx, sse, sse2, sse3, ssse3, sse4_1, sse4_2, avx, avx2, avx512)
#endif /* ARCH_X86_64 */

#define SET_FUNCTIONS(ptr, c, mmx, sse, sse2, sse3, ssse3, sse4_1, sse4_2, avx, avx2, avx512)     \
    do {                                                                                          \
        if (check_pointer_was_set && ptr != 0) {                                                  \
            printf("Error: %s:%i: Pointer \"%s\" is set before!\n", __FILE__, __LINE__, #ptr);    \
            assert(0);                                                                            \
        }                                                                                         \
        if ((uintptr_t)NULL == (uintptr_t)c) {                                                    \
            printf("Error: %s:%i: Pointer \"%s\" on C is NULL!\n", __FILE__, __LINE__, #ptr);     \
            assert(0);                                                                            \
        }                                                                                         \
        ptr = c;                                                                                  \
        SET_FUNCTIONS_X86(ptr, c, mmx, sse, sse2, sse3, ssse3, sse4_1, sse4_2, avx, avx2, avx512) \
    } while (0)

/* Macros SET_* use local variable CPU_FLAGS flags and Bool
 * check_pointer_was_set */
#define SET_ONLY_C(ptr, c)                                  SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
#define SET_SSSE3(ptr, c, ssse3)                            SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, ssse3, 0, 0, 0, 0, 0)
#define SET_SSSE3_AVX2(ptr, c, ssse3, avx2)                 SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, ssse3, 0, 0, 0, avx2, 0)
#define SET_SSE41(ptr, c, sse4_1)                           SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, sse4_1, 0, 0, 0, 0)
#define SET_SSE41_AVX2(ptr, c, sse4_1, avx2)                SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, sse4_1, 0, 0, avx2, 0)
#define SET_SSE41_AVX2_AVX512(ptr, c, sse4_1, avx2, avx512) SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, sse4_1, 0, 0, avx2, avx512)
#define SET_AVX2(ptr, c, avx2)                              SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, 0, 0, 0, avx2, 0)
#define SET_AVX2_AVX512(ptr, c, avx2, avx512)               SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, 0, 0, 0, avx2, avx512)

void setup_common_rtcd_internal(CPU_FLAGS flags) {
    static RtcdTableState table_state;
    /** Should be done during library initialization,
      but for safe limiting CPU flags again. */
    const CPU_FLAGS host_flags = get_cpu_flags();
    flags &= host_flags;
#ifdef ARCH_X86_64
    /* As in the encoder and decoder tables: the AVX-512 kernels are built with -mavx512bw, -mavx512dq, -mavx512vl
     * and -mbmi2 for the whole directory, so the compiler is free to emit those instructions anywhere in them.
     * Without a processor to back them the whole tier has to stay unused. The test is on the host, not on the
     * caller's request. */
    const CPU_FLAGS avx512_req = CPU_FLAGS_BMI2 | CPU_FLAGS_AVX512BW | CPU_FLAGS_AVX512DQ | CPU_FLAGS_AVX512VL;
    if ((host_flags & avx512_req) != avx512_req) {
        flags &= ~(CPU_FLAGS)CPU_FLAGS_AVX512F;
    }
#endif
    // to use C: flags=0

    /* The table is process-wide, and another encoder or decoder can be using it. See svt_jxs_rtcd_begin_fill. */
    if (!svt_jxs_rtcd_begin_fill(&table_state, flags)) {
        return;
    }
    /* Avoid check that pointer is set double, after first setup. */
    const uint8_t check_pointer_was_set = !table_state.filled;

    SET_ONLY_C(svt_log2_32, log2_32_c);
    SET_AVX2_AVX512(convert_packed_to_planar_v210,
                    convert_packed_to_planar_v210_c,
                    convert_packed_to_planar_v210_avx2,
                    convert_packed_to_planar_v210_avx512);
    SET_AVX2_AVX512(convert_planar_to_packed_v210,
                    convert_planar_to_packed_v210_c,
                    convert_planar_to_packed_v210_avx2,
                    convert_planar_to_packed_v210_avx512);
    svt_jxs_rtcd_end_fill(&table_state, flags);
}
