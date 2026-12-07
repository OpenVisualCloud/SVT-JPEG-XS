/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef _DEFINITIONS_H_
#define _DEFINITIONS_H_
#include "SvtJpegxs.h"
#include "SvtJpegxsEnc.h"
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GROUP_SIZE              4
#define SIGNIFICANCE_GROUP_SIZE 8

#ifdef _WIN32
#define INLINE __inline
#elif __GNUC__
#define INLINE __inline__
#else
#define INLINE
#endif

// Forces inlining of compile-time-specialized SIMD helpers so constant parameters
// (shift modes, dequantization flags, etc.) are always folded even at -O2.
#if defined(_MSC_VER)
#define SVT_ALWAYS_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define SVT_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define SVT_ALWAYS_INLINE INLINE
#endif

#ifdef _WIN32
#define FOPEN(f, s, m) fopen_s(&f, s, m)
#else
#define FOPEN(f, s, m) f = fopen(s, m)
#endif

// Atomic load/store for 32-bit values shared between threads without a mutex.
// Uses compiler intrinsics to suppress ThreadSanitizer false positives and
// ensure proper memory ordering on weakly-ordered architectures.
// SVT_ATOMIC_FETCH_ADD32 returns the value before the addition and orders both ways
// (acquire and release). Other compilers get it from C11 <stdatomic.h>; a plain increment
// would silently break the callers, so without C11 atomics they fail to build instead.
#if defined(__GNUC__) || defined(__clang__)
#define SVT_ATOMIC_LOAD32(ptr)            __atomic_load_n((ptr), __ATOMIC_ACQUIRE)
#define SVT_ATOMIC_STORE32(ptr, val)      __atomic_store_n((ptr), (val), __ATOMIC_RELEASE)
#define SVT_ATOMIC_FETCH_ADD32(ptr, val)  __atomic_fetch_add((ptr), (val), __ATOMIC_ACQ_REL)
#elif defined(_WIN32)
#include <intrin.h>
#define SVT_ATOMIC_LOAD32(ptr)            (*(volatile uint32_t *)(ptr))
#define SVT_ATOMIC_STORE32(ptr, val)      _InterlockedExchange((volatile long *)(ptr), (long)(val))
#define SVT_ATOMIC_FETCH_ADD32(ptr, val)  ((uint32_t)_InterlockedExchangeAdd((volatile long *)(ptr), (long)(val)))
#else
#define SVT_ATOMIC_LOAD32(ptr)       (*(volatile uint32_t *)(ptr))
#define SVT_ATOMIC_STORE32(ptr, val) (*(volatile uint32_t *)(ptr) = (val))
#if !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
#define SVT_ATOMIC_FETCH_ADD32(ptr, val) \
    ((uint32_t)atomic_fetch_add_explicit((_Atomic uint32_t *)(ptr), (uint32_t)(val), memory_order_acq_rel))
#endif
#endif

#if (defined(__GNUC__) && __GNUC__) || defined(__SUNPRO_C)
#define DECLARE_ALIGNED(n, typ, val) typ val __attribute__((aligned(n)))
#elif defined(_WIN32)
#define DECLARE_ALIGNED(n, typ, val) __declspec(align(n)) typ val
#else
#warning No alignment directives known for this compiler.
#define DECLARE_ALIGNED(n, typ, val) typ val
#endif

// Marks a function as needing BMI2 (PDEP/PEXT) without requiring the whole translation
// unit to be built with -mbmi2. GNU/Clang support per-function target attributes; other
// compilers (MSVC) do not, but also do not gate <immintrin.h> intrinsics behind /arch, so
// the function compiles fine there without it.
#if defined(__GNUC__) || defined(__clang__)
#define TARGET_BMI2 __attribute__((target("bmi2")))
#else
#define TARGET_BMI2
#endif

// BMI2 with POPCNT, for the sign kernel that places the signs with PDEP and counts them with POPCNT.
#if defined(__GNUC__) || defined(__clang__)
#define TARGET_BMI2_POPCNT __attribute__((target("bmi2,popcnt")))
#else
#define TARGET_BMI2_POPCNT
#endif

// The same for the byte compress and permute of AVX512_VBMI2 and AVX512_VBMI, which the
// AVX-512 directory is not built with: only a few kernels use them, behind a host check.
#if defined(__GNUC__) || defined(__clang__)
#define TARGET_AVX512_VBMI2 __attribute__((target("avx512vbmi,avx512vbmi2")))
#else
#define TARGET_AVX512_VBMI2
#endif

/* 64-bit byte swap: big-endian bitstream words to and from host order. */
#if defined(_MSC_VER)
#include <stdlib.h>
#define SVT_BSWAP64(x) _byteswap_uint64(x)
#else
#define SVT_BSWAP64(x) __builtin_bswap64(x)
#endif

// GFNI (with the EVEX forms of AVX-512) plus BMI2, for the group packing kernels behind a host check.
#if defined(__GNUC__) || defined(__clang__)
#define TARGET_GFNI_BMI2 __attribute__((target("gfni,bmi2")))
#else
#define TARGET_GFNI_BMI2
#endif

// GFNI plus BMI2 and POPCNT, for decoder unpack kernels that combine GFNI bit-transpose with
// BMI2 PEXT fallbacks and POPCNT active-group counting behind a host check.
#if defined(__GNUC__) || defined(__clang__)
#define TARGET_GFNI_BMI2_POPCNT __attribute__((target("gfni,bmi2,popcnt")))
#define TARGET_GFNI_VBMI_BMI2_POPCNT __attribute__((target("gfni,avx512vbmi,bmi2,popcnt")))
#else
#define TARGET_GFNI_BMI2_POPCNT
#define TARGET_GFNI_VBMI_BMI2_POPCNT
#endif

/* This is a 32 bit pointer and is aligned on a 32 bit word boundary.
*/
typedef void *void_ptr;

/** The Handle_t type is used to define OS object handles for threads,
semaphores, mutexs, etc.
*/
typedef void *Handle_t;

/**
object_ptr is a void_ptr to the object being constructed.
object_init_data_ptr is a void_ptr to a data structure used to initialize the
object.
*/
typedef SvtJxsErrorType_t (*Creator_t)(void_ptr *object_dbl_ptr, void_ptr object_init_data_ptr);

typedef enum PointerType {
    POINTER_TYPE_N_PTR = 0,     // malloc'd pointer
    POINTER_TYPE_C_PTR = 1,     // calloc'd pointer
    POINTER_TYPE_A_PTR = 2,     // malloc'd pointer aligned
    POINTER_TYPE_MUTEX = 3,     // mutex
    POINTER_TYPE_SEMAPHORE = 4, // semaphore
    POINTER_TYPE_THREAD = 5,    // thread handle
    POINTER_TYPE_NUM,
} PointerType_t;

#define ALVALUE 64

#define SVT_CREATE_SEMAPHORE(pointer, initial_count, max_count)       \
    do {                                                              \
        pointer = svt_jxs_create_semaphore(initial_count, max_count); \
        SVT_ADD_MEM(pointer, 1, POINTER_TYPE_SEMAPHORE);              \
    } while (0)

#define SVT_DESTROY_SEMAPHORE(pointer)                             \
    do {                                                           \
        if (pointer) {                                             \
            svt_jxs_destroy_semaphore(pointer);                    \
            SVT_REMOVE_MEM_ENTRY(pointer, POINTER_TYPE_SEMAPHORE); \
            pointer = NULL;                                        \
        }                                                          \
    } while (0)

#define SVT_CREATE_MUTEX(pointer)                    \
    do {                                             \
        pointer = svt_jxs_create_mutex();            \
        SVT_ADD_MEM(pointer, 1, POINTER_TYPE_MUTEX); \
    } while (0)

#define SVT_DESTROY_MUTEX(pointer)                             \
    do {                                                       \
        if (pointer) {                                         \
            svt_jxs_destroy_mutex(pointer);                    \
            SVT_REMOVE_MEM_ENTRY(pointer, POINTER_TYPE_MUTEX); \
            pointer = NULL;                                    \
        }                                                      \
    } while (0)

// Common Macros
#define UNUSED(x) (void)(x)

/* Left-shift that avoids undefined behavior for negative values (C11 §6.5.7).
 * Cast to unsigned before shifting so that left-shifting a negative value is
 * well-defined (unsigned shift, §6.5.7¶4).  Bits shifted out are intentionally
 * discarded — this is NOT overflow, just a bit-reinterpretation pattern used
 * throughout the wavelet transform.  Do NOT widen to uint64_t here: it causes
 * GCC/Clang to emit 64-bit shifts in the IDWT inner loop (~6-9% regression). */
#define LSHIFT32(val, s) ((int32_t)((uint32_t)(int32_t)(val) << (s)))

#ifdef __cplusplus
}
#endif
#endif // _DEFINITIONS_H_
