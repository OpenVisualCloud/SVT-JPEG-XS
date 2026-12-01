/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "idwt-avx512.h"
#include <immintrin.h>
#include "Definitions.h"

/* Left-shift that avoids undefined behavior for negative values (C11 §6.5.7). */

uint32_t loop_short_lf32_hf16(uint32_t len, const int32_t** lf_ptr, const int16_t** hf_ptr, int32_t** out_ptr, int32_t* prev_even,
                              uint8_t shift) {
    const uint32_t batch = (len - 2) / 8;
    const __m128i two = _mm_set1_epi32(2);
    __m128i prev_vec = _mm_set1_epi32(*prev_even);

    for (uint32_t i = 0; i < batch; i++) {
        const __m128i lf_ = _mm_loadu_si128((__m128i*)(*lf_ptr + 1));
        const __m128i hf1_ = _mm_slli_epi32(_mm_cvtepi16_epi32(_mm_loadl_epi64((__m128i*)(*hf_ptr))), shift);
        const __m128i hf2_ = _mm_slli_epi32(_mm_cvtepi16_epi32(_mm_loadl_epi64((__m128i*)(*hf_ptr + 1))), shift);

        __m128i even = _mm_add_epi32(hf1_, hf2_);
        even = _mm_add_epi32(even, two);
        even = _mm_srai_epi32(even, 2);
        even = _mm_sub_epi32(lf_, even);

        const __m128i even_m1 = _mm_alignr_epi8(even, prev_vec, 12);

        //out[0] + out[2]
        __m128i odd = _mm_add_epi32(even_m1, even);
        odd = _mm_srai_epi32(odd, 1);
        odd = _mm_add_epi32(odd, hf1_);

        const __m128i unpack1 = _mm_unpacklo_epi32(even_m1, odd);
        const __m128i unpack2 = _mm_unpackhi_epi32(even_m1, odd);

        _mm_storeu_si128((__m128i*)(*out_ptr + 0), unpack1);
        _mm_storeu_si128((__m128i*)(*out_ptr + 4), unpack2);

        prev_vec = even;

        *out_ptr += 8;
        *lf_ptr += 4;
        *hf_ptr += 4;
    }
    *prev_even = _mm_extract_epi32(prev_vec, 3);
    return batch;
}

/* Compile-time shift_mode specialization (8, 0, 2 for >=2, 1) replaces 2-uop variable-XMM
 * vpslld with 1-uop immediate shifts on common Fq=8 / Fq=0 streams. For shift >= 2, both
 * hf1<<s and hf2<<s are multiples of 4 so ((hf1<<s + hf2<<s) + 2) >> 2 == (hf1 + hf2) << (s - 2). */
static SVT_ALWAYS_INLINE void idwt_horiz_lf32_hf16_loop_avx512(const int32_t** lf_p, const int16_t** hf_p, int32_t** out_p,
                                                               __m512i* prev_vec_p, int32_t simd_batch_512, uint8_t shift,
                                                               const int shift_mode) {
    assert(simd_batch_512 > 0);
    const int32_t* lf_ptr = *lf_p;
    const int16_t* hf_ptr = *hf_p;
    int32_t* out_ptr = *out_p;
    __m512i prev_vec = *prev_vec_p;

    const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
    const __m512i two = _mm512_set1_epi32(2);
    const uint8_t shift_m2 = (uint8_t)(shift - 2);

    __m512i hf1_raw = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf_ptr));
    const int32_t main_iters = simd_batch_512 - 1;
    for (int32_t i = 0; i < main_iters; i++) {
        const __m512i lf_v = _mm512_loadu_si512((const void*)(lf_ptr + 1));
        const __m512i hf_next_raw = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(hf_ptr + 16)));
        const __m512i hf2_raw = _mm512_alignr_epi32(hf_next_raw, hf1_raw, 1);
        __m512i hf1_s;
        __m512i even;
        if (shift_mode == 8) {
            hf1_s = _mm512_slli_epi32(hf1_raw, 8);
            even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0) {
            hf1_s = hf1_raw;
            even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift_mode == 2) {
            hf1_s = _mm512_slli_epi32(hf1_raw, shift);
            even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            hf1_s = _mm512_slli_epi32(hf1_raw, 1);
            const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
            even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
        }

        const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
        const __m512i odd = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, even), 1), hf1_s);

        _mm512_storeu_si512(out_ptr, _mm512_permutex2var_epi32(even_m1, interleave_lo, odd));
        _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));

        prev_vec = even;
        hf1_raw = hf_next_raw;

        out_ptr += 32;
        lf_ptr += 16;
        hf_ptr += 16;
    }
    /* Peeled final vector iteration: only hf_ptr[16] is needed past hf1_raw. */
    {
        const __m512i lf_v = _mm512_loadu_si512((const void*)(lf_ptr + 1));
        const __m512i hf_next_raw = _mm512_set1_epi32((int32_t)hf_ptr[16]);
        const __m512i hf2_raw = _mm512_alignr_epi32(hf_next_raw, hf1_raw, 1);
        __m512i hf1_s;
        __m512i even;
        if (shift_mode == 8) {
            hf1_s = _mm512_slli_epi32(hf1_raw, 8);
            even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0) {
            hf1_s = hf1_raw;
            even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift_mode == 2) {
            hf1_s = _mm512_slli_epi32(hf1_raw, shift);
            even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            hf1_s = _mm512_slli_epi32(hf1_raw, 1);
            const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
            even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
        }

        const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
        const __m512i odd = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, even), 1), hf1_s);

        _mm512_storeu_si512(out_ptr, _mm512_permutex2var_epi32(even_m1, interleave_lo, odd));
        _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));

        prev_vec = even;

        out_ptr += 32;
        lf_ptr += 16;
        hf_ptr += 16;
    }

    *lf_p = lf_ptr;
    *hf_p = hf_ptr;
    *out_p = out_ptr;
    *prev_vec_p = prev_vec;
}

void idwt_horizontal_line_lf32_hf16_avx512(const int32_t* lf_ptr, const int16_t* hf_ptr, int32_t* out_ptr, uint32_t len,
                                           uint8_t shift) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    /* UBSan fix: use LSHIFT32 to avoid UB when left-shifting negative wavelet coefficients. */
    int32_t prev_even = lf_ptr[0] - (((LSHIFT32(hf_ptr[0], shift)) + 1) >> 1);
    __m512i prev_vec = _mm512_set1_epi32(prev_even);

    int32_t simd_batch_512 = (len - 2) / 32;

    if (simd_batch_512 > 0) {
        if (shift == 8) {
            idwt_horiz_lf32_hf16_loop_avx512(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch_512, 8, 8);
        }
        else if (shift == 0) {
            idwt_horiz_lf32_hf16_loop_avx512(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch_512, 0, 0);
        }
        else if (shift >= 2) {
            idwt_horiz_lf32_hf16_loop_avx512(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch_512, shift, 2);
        }
        else {
            idwt_horiz_lf32_hf16_loop_avx512(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch_512, 1, 1);
        }
    }

    prev_even = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec, 3), 3);

    uint32_t leftover = len - simd_batch_512 * 32;
    if (leftover > 8) {
        leftover -= 8 * loop_short_lf32_hf16(leftover, &lf_ptr, &hf_ptr, &out_ptr, &prev_even, shift);
    }
    out_ptr[0] = prev_even;

    for (uint32_t i = 1; i < (leftover - 2); i += 2) {
        out_ptr[2] = lf_ptr[1] - (((LSHIFT32(hf_ptr[0], shift)) + LSHIFT32(hf_ptr[1], shift) + 2) >> 2);
        out_ptr[1] = LSHIFT32(hf_ptr[0], shift) + ((out_ptr[0] + out_ptr[2]) >> 1);
        lf_ptr++;
        hf_ptr++;
        out_ptr += 2;
    }

    if (len & 1) {
        out_ptr[2] = lf_ptr[1] - (((LSHIFT32(hf_ptr[0], shift)) + 1) >> 1);
        out_ptr[1] = LSHIFT32(hf_ptr[0], shift) + ((out_ptr[0] + out_ptr[2]) >> 1);
    }
    else { //!(len & 1)
        out_ptr[1] = LSHIFT32(hf_ptr[0], shift) + out_ptr[0];
    }
}

uint32_t loop_short_lf16_hf16(uint32_t len, const int16_t** lf_ptr, const int16_t** hf_ptr, int32_t** out_ptr, int32_t* prev_even,
                              uint8_t shift) {
    const uint32_t batch = (len - 2) / 8;
    const __m128i two = _mm_set1_epi32(2);
    __m128i prev_vec = _mm_set1_epi32(*prev_even);

    for (uint32_t i = 0; i < batch; i++) {
        const __m128i lf_ = _mm_slli_epi32(_mm_cvtepi16_epi32(_mm_loadl_epi64((__m128i*)(*lf_ptr + 1))), shift);
        const __m128i hf1_ = _mm_slli_epi32(_mm_cvtepi16_epi32(_mm_loadl_epi64((__m128i*)(*hf_ptr))), shift);
        const __m128i hf2_ = _mm_slli_epi32(_mm_cvtepi16_epi32(_mm_loadl_epi64((__m128i*)(*hf_ptr + 1))), shift);

        __m128i even = _mm_add_epi32(hf1_, hf2_);
        even = _mm_add_epi32(even, two);
        even = _mm_srai_epi32(even, 2);
        even = _mm_sub_epi32(lf_, even);

        const __m128i even_m1 = _mm_alignr_epi8(even, prev_vec, 12);

        //out[0] + out[2]
        __m128i odd = _mm_add_epi32(even_m1, even);
        odd = _mm_srai_epi32(odd, 1);
        odd = _mm_add_epi32(odd, hf1_);

        const __m128i unpack1 = _mm_unpacklo_epi32(even_m1, odd);
        const __m128i unpack2 = _mm_unpackhi_epi32(even_m1, odd);

        _mm_storeu_si128((__m128i*)(*out_ptr + 0), unpack1);
        _mm_storeu_si128((__m128i*)(*out_ptr + 4), unpack2);

        prev_vec = even;

        *out_ptr += 8;
        *lf_ptr += 4;
        *hf_ptr += 4;
    }
    *prev_even = _mm_extract_epi32(prev_vec, 3);
    return batch;
}

/* See idwt_horiz_lf32_hf16_loop_avx512 for shift_mode specialization and the s >= 2 identity. */
static SVT_ALWAYS_INLINE void idwt_horiz_lf16_hf16_loop_avx512(const int16_t** lf_p, const int16_t** hf_p, int32_t** out_p,
                                                               __m512i* prev_vec_p, int32_t simd_batch_512, uint8_t shift,
                                                               const int shift_mode) {
    assert(simd_batch_512 > 0);
    const int16_t* lf_ptr = *lf_p;
    const int16_t* hf_ptr = *hf_p;
    int32_t* out_ptr = *out_p;
    __m512i prev_vec = *prev_vec_p;

    const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
    const __m512i two = _mm512_set1_epi32(2);
    const uint8_t shift_m2 = (uint8_t)(shift - 2);

    __m512i hf1_raw = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf_ptr));
    const int32_t main_iters = simd_batch_512 - 1;
    for (int32_t i = 0; i < main_iters; i++) {
        const __m512i lf_raw = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(lf_ptr + 1)));
        const __m512i hf_next_raw = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(hf_ptr + 16)));
        const __m512i hf2_raw = _mm512_alignr_epi32(hf_next_raw, hf1_raw, 1);
        __m512i hf1_s;
        __m512i even;
        if (shift_mode == 8) {
            const __m512i lf_s = _mm512_slli_epi32(lf_raw, 8);
            hf1_s = _mm512_slli_epi32(hf1_raw, 8);
            even = _mm512_sub_epi32(lf_s, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0) {
            hf1_s = hf1_raw;
            even = _mm512_sub_epi32(lf_raw, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift_mode == 2) {
            const __m512i lf_s = _mm512_slli_epi32(lf_raw, shift);
            hf1_s = _mm512_slli_epi32(hf1_raw, shift);
            even = _mm512_sub_epi32(lf_s, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            const __m512i lf_s = _mm512_slli_epi32(lf_raw, 1);
            hf1_s = _mm512_slli_epi32(hf1_raw, 1);
            const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
            even = _mm512_sub_epi32(lf_s, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
        }

        const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
        const __m512i odd = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, even), 1), hf1_s);

        _mm512_storeu_si512(out_ptr, _mm512_permutex2var_epi32(even_m1, interleave_lo, odd));
        _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));

        prev_vec = even;
        hf1_raw = hf_next_raw;

        out_ptr += 32;
        lf_ptr += 16;
        hf_ptr += 16;
    }
    /* Peeled final vector iteration: only hf_ptr[16] is needed past hf1_raw. */
    {
        const __m512i lf_raw = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(lf_ptr + 1)));
        const __m512i hf_next_raw = _mm512_set1_epi32((int32_t)hf_ptr[16]);
        const __m512i hf2_raw = _mm512_alignr_epi32(hf_next_raw, hf1_raw, 1);
        __m512i hf1_s;
        __m512i even;
        if (shift_mode == 8) {
            const __m512i lf_s = _mm512_slli_epi32(lf_raw, 8);
            hf1_s = _mm512_slli_epi32(hf1_raw, 8);
            even = _mm512_sub_epi32(lf_s, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0) {
            hf1_s = hf1_raw;
            even = _mm512_sub_epi32(lf_raw, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift_mode == 2) {
            const __m512i lf_s = _mm512_slli_epi32(lf_raw, shift);
            hf1_s = _mm512_slli_epi32(hf1_raw, shift);
            even = _mm512_sub_epi32(lf_s, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            const __m512i lf_s = _mm512_slli_epi32(lf_raw, 1);
            hf1_s = _mm512_slli_epi32(hf1_raw, 1);
            const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
            even = _mm512_sub_epi32(lf_s, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
        }

        const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
        const __m512i odd = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, even), 1), hf1_s);

        _mm512_storeu_si512(out_ptr, _mm512_permutex2var_epi32(even_m1, interleave_lo, odd));
        _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));

        prev_vec = even;

        out_ptr += 32;
        lf_ptr += 16;
        hf_ptr += 16;
    }

    *lf_p = lf_ptr;
    *hf_p = hf_ptr;
    *out_p = out_ptr;
    *prev_vec_p = prev_vec;
}

void idwt_horizontal_line_lf16_hf16_avx512(const int16_t* lf_ptr, const int16_t* hf_ptr, int32_t* out_ptr, uint32_t len,
                                           uint8_t shift) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    /* UBSan fix: use LSHIFT32 to avoid UB when left-shifting negative wavelet coefficients. */
    int32_t prev_even = LSHIFT32(lf_ptr[0], shift) - (((LSHIFT32(hf_ptr[0], shift)) + 1) >> 1);
    __m512i prev_vec = _mm512_set1_epi32(prev_even);

    int32_t simd_batch_512 = (len - 2) / 32;

    if (simd_batch_512 > 0) {
        if (shift == 8) {
            idwt_horiz_lf16_hf16_loop_avx512(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch_512, 8, 8);
        }
        else if (shift == 0) {
            idwt_horiz_lf16_hf16_loop_avx512(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch_512, 0, 0);
        }
        else if (shift >= 2) {
            idwt_horiz_lf16_hf16_loop_avx512(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch_512, shift, 2);
        }
        else {
            idwt_horiz_lf16_hf16_loop_avx512(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch_512, 1, 1);
        }
    }

    prev_even = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec, 3), 3);

    uint32_t leftover = len - simd_batch_512 * 32;
    if (leftover > 8) {
        leftover -= 8 * loop_short_lf16_hf16(leftover, &lf_ptr, &hf_ptr, &out_ptr, &prev_even, shift);
    }
    out_ptr[0] = prev_even;

    for (uint32_t i = 1; i < (leftover - 2); i += 2) {
        out_ptr[2] = LSHIFT32(lf_ptr[1], shift) - (((LSHIFT32(hf_ptr[0], shift)) + LSHIFT32(hf_ptr[1], shift) + 2) >> 2);
        out_ptr[1] = LSHIFT32(hf_ptr[0], shift) + ((out_ptr[0] + out_ptr[2]) >> 1);
        lf_ptr++;
        hf_ptr++;
        out_ptr += 2;
    }

    if (len & 1) {
        out_ptr[2] = LSHIFT32(lf_ptr[1], shift) - (((LSHIFT32(hf_ptr[0], shift)) + 1) >> 1);
        out_ptr[1] = LSHIFT32(hf_ptr[0], shift) + ((out_ptr[0] + out_ptr[2]) >> 1);
    }
    else { //!(len & 1)
        out_ptr[1] = LSHIFT32(hf_ptr[0], shift) + out_ptr[0];
    }
}

void idwt_vertical_line_avx512(const int32_t* in_lf, const int32_t* in_hf0, const int32_t* in_hf1, int32_t* out[4], uint32_t len,
                               int32_t first_precinct, int32_t last_precinct, int32_t height) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    uint32_t i = 0;
    uint32_t simd_batch = len / 16;
    uint32_t simd_leftover = len % 16;
    const __m512i one = _mm512_set1_epi32(1);
    const __m512i two = _mm512_set1_epi32(2);

    //Corner case: height is equal to 2
    if (height == 2) {
        int32_t* out_2 = out[2];
        int32_t* out_3 = out[3];
        for (; i < simd_batch; i++) {
            __m512i lf = _mm512_loadu_si512(in_lf);
            __m512i hf1 = _mm512_loadu_si512(in_hf1);

            //out_2[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            __m512i out2 = _mm512_add_epi32(hf1, one);
            out2 = _mm512_srai_epi32(out2, 1);
            out2 = _mm512_sub_epi32(lf, out2);

            //out_3[0] = in_hf1[0] + (out_2[0]);
            __m512i out3 = _mm512_add_epi32(hf1, out2);

            _mm512_storeu_si512(out_2, out2);
            _mm512_storeu_si512(out_3, out3);
            out_2 += 16;
            out_3 += 16;
            in_lf += 16;
            in_hf1 += 16;
        }
        for (i = 0; i < simd_leftover; i++) {
            out_2[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            out_3[0] = in_hf1[0] + (out_2[0]);
            out_2++;
            out_3++;
            in_lf++;
            in_hf1++;
        }
        return;
    }
    //Corner case: first precinct in component
    if (first_precinct) {
        int32_t* out_2 = out[2];
        for (; i < simd_batch; i++) {
            __m512i lf = _mm512_loadu_si512(in_lf);
            __m512i hf1 = _mm512_loadu_si512(in_hf1);

            //out_2[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            __m512i out2 = _mm512_add_epi32(hf1, one);
            out2 = _mm512_srai_epi32(out2, 1);
            out2 = _mm512_sub_epi32(lf, out2);

            _mm512_storeu_si512(out_2, out2);
            out_2 += 16;
            in_lf += 16;
            in_hf1 += 16;
        }
        for (i = 0; i < simd_leftover; i++) {
            out_2[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            out_2++;
            in_lf++;
            in_hf1++;
        }
        return;
    }
    //Corner case: last precinct in component, height odd
    if (last_precinct && (height & 1)) {
        int32_t* out_0 = out[0];
        int32_t* out_1 = out[1];
        int32_t* out_2 = out[2];
        for (; i < simd_batch; i++) {
            __m512i lf = _mm512_loadu_si512(in_lf);
            __m512i hf0 = _mm512_loadu_si512(in_hf0);

            //out_2[0] = in_lf[0] - ((in_hf0[0] + 1) >> 1);
            __m512i out2 = _mm512_add_epi32(hf0, one);
            out2 = _mm512_srai_epi32(out2, 1);
            out2 = _mm512_sub_epi32(lf, out2);

            //out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
            __m512i out0 = _mm512_loadu_si512(out_0);
            __m512i out1 = _mm512_add_epi32(out0, out2);
            out1 = _mm512_srai_epi32(out1, 1);
            out1 = _mm512_add_epi32(out1, hf0);

            _mm512_storeu_si512(out_2, out2);
            _mm512_storeu_si512(out_1, out1);
            out_0 += 16;
            out_1 += 16;
            out_2 += 16;
            in_lf += 16;
            in_hf0 += 16;
        }

        for (i = 0; i < simd_leftover; i++) {
            out_2[0] = in_lf[0] - ((in_hf0[0] + 1) >> 1);
            out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
            out_0++;
            out_1++;
            out_2++;
            in_lf++;
            in_hf0++;
        }
        return;
    }
    //Corner case: last precinct in component, height even
    if (last_precinct && (!(height & 1))) {
        int32_t* out_0 = out[0];
        int32_t* out_1 = out[1];
        int32_t* out_2 = out[2];
        int32_t* out_3 = out[3];
        for (; i < simd_batch; i++) {
            __m512i lf = _mm512_loadu_si512(in_lf);
            __m512i hf0 = _mm512_loadu_si512(in_hf0);
            __m512i hf1 = _mm512_loadu_si512(in_hf1);

            //out_2[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
            __m512i out2 = _mm512_add_epi32(hf0, hf1);
            out2 = _mm512_add_epi32(out2, two);
            out2 = _mm512_srai_epi32(out2, 2);
            out2 = _mm512_sub_epi32(lf, out2);

            //out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
            __m512i out0 = _mm512_loadu_si512(out_0);
            __m512i out1 = _mm512_add_epi32(out0, out2);
            out1 = _mm512_srai_epi32(out1, 1);
            out1 = _mm512_add_epi32(out1, hf0);

            //out_3[0] = in_hf1[0] + (out_2[0]);
            __m512i out3 = _mm512_add_epi32(hf1, out2);

            _mm512_storeu_si512(out_2, out2);
            _mm512_storeu_si512(out_1, out1);
            _mm512_storeu_si512(out_3, out3);

            out_0 += 16;
            out_1 += 16;
            out_2 += 16;
            out_3 += 16;
            in_lf += 16;
            in_hf0 += 16;
            in_hf1 += 16;
        }

        for (i = 0; i < simd_leftover; i++) {
            out_2[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
            out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
            out_3[0] = in_hf1[0] + (out_2[0]);

            out_0++;
            out_1++;
            out_2++;
            out_3++;
            in_lf++;
            in_hf0++;
            in_hf1++;
        }
        return;
    }
    int32_t* out_0 = out[0];
    int32_t* out_1 = out[1];
    int32_t* out_2 = out[2];
    for (; i < simd_batch; i++) {
        __m512i lf = _mm512_loadu_si512(in_lf);
        __m512i hf0 = _mm512_loadu_si512(in_hf0);
        __m512i hf1 = _mm512_loadu_si512(in_hf1);

        //out_2[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
        __m512i out2 = _mm512_add_epi32(hf0, hf1);
        out2 = _mm512_add_epi32(out2, two);
        out2 = _mm512_srai_epi32(out2, 2);
        out2 = _mm512_sub_epi32(lf, out2);

        //out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
        __m512i out0 = _mm512_loadu_si512(out_0);
        __m512i out1 = _mm512_add_epi32(out0, out2);
        out1 = _mm512_srai_epi32(out1, 1);
        out1 = _mm512_add_epi32(out1, hf0);

        _mm512_storeu_si512(out_2, out2);
        _mm512_storeu_si512(out_1, out1);

        out_0 += 16;
        out_1 += 16;
        out_2 += 16;
        in_lf += 16;
        in_hf0 += 16;
        in_hf1 += 16;
    }

    for (i = 0; i < simd_leftover; i++) {
        out_2[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
        out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
        out_0++;
        out_1++;
        out_2++;
        in_lf++;
        in_hf0++;
        in_hf1++;
    }
}

void idwt_vertical_line_recalc_avx512(const int32_t* in_lf, const int32_t* in_hf0, const int32_t* in_hf1, int32_t* out[4],
                                      uint32_t len, uint32_t precinct_line_idx) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    uint32_t i = 0;
    uint32_t simd_batch = len / 16;
    uint32_t simd_leftover = len % 16;
    const __m512i one = _mm512_set1_epi32(1);
    const __m512i two = _mm512_set1_epi32(2);

    int32_t* out_0 = out[0];
    if (precinct_line_idx > 1) {
        for (; i < simd_batch; i++) {
            __m512i lf = _mm512_loadu_si512(in_lf);
            __m512i hf0 = _mm512_loadu_si512(in_hf0);
            __m512i hf1 = _mm512_loadu_si512(in_hf1);

            //out_0[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
            __m512i out0 = _mm512_add_epi32(hf0, hf1);
            out0 = _mm512_add_epi32(out0, two);
            out0 = _mm512_srai_epi32(out0, 2);
            out0 = _mm512_sub_epi32(lf, out0);
            _mm512_storeu_si512(out_0, out0);
            out_0 += 16;
            in_lf += 16;
            in_hf0 += 16;
            in_hf1 += 16;
        }

        for (i = 0; i < simd_leftover; i++) {
            out_0[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
            out_0++;
            in_lf++;
            in_hf0++;
            in_hf1++;
        }
    }
    else {
        for (; i < simd_batch; i++) {
            __m512i lf = _mm512_loadu_si512(in_lf);
            __m512i hf1 = _mm512_loadu_si512(in_hf1);

            //out_0[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            __m512i out0 = _mm512_add_epi32(hf1, one);
            out0 = _mm512_srai_epi32(out0, 1);
            out0 = _mm512_sub_epi32(lf, out0);
            _mm512_storeu_si512(out_0, out0);
            out_0 += 16;
            in_lf += 16;
            in_hf1 += 16;
        }

        for (i = 0; i < simd_leftover; i++) {
            out_0[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            out_0++;
            in_lf++;
            in_hf1++;
        }
    }
}

/* Unrolled 32-pixel vertical IDWT + 8-bit linear output loop with compile-time dzeta_imm
 * specialization (12 for Bw=20/8-bit, -1 for generic runtime shift) to emit immediate vpsrad. */
static SVT_ALWAYS_INLINE uint32_t idwt_vert_out_8bit_loop_avx512(const int32_t* in_lf, const int32_t* in_hf0,
                                                                 const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2,
                                                                 uint8_t* img_odd, uint8_t* img_even, uint32_t len, int32_t dzeta,
                                                                 __m512i round_v, __m512i max_v, const int dzeta_imm) {
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    uint32_t x = 0;
    for (; x + 32 <= len; x += 32) {
        const __m512i lf0 = _mm512_loadu_si512((const void*)(in_lf + x));
        const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
        const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
        const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        const __m512i even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
        const __m512i odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
        _mm512_storeu_si512((void*)(out2 + x), even0);

        const __m512i lf1 = _mm512_loadu_si512((const void*)(in_lf + x + 16));
        const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
        const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
        const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
        const __m512i even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
        const __m512i odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
        _mm512_storeu_si512((void*)(out2 + x + 16), even1);

        const __m512i s_vo0 = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta);
        const __m512i s_ve0 = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta);
        const __m512i s_vo1 = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta);
        const __m512i s_ve1 = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta);

        const __m512i vo0 = _mm512_max_epi32(_mm512_min_epi32(s_vo0, max_v), zero_v);
        const __m512i ve0 = _mm512_max_epi32(_mm512_min_epi32(s_ve0, max_v), zero_v);
        const __m512i vo1 = _mm512_max_epi32(_mm512_min_epi32(s_vo1, max_v), zero_v);
        const __m512i ve1 = _mm512_max_epi32(_mm512_min_epi32(s_ve1, max_v), zero_v);

        const __m256i po = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm512_cvtepi32_epi8(vo0)),
                                                   _mm512_cvtepi32_epi8(vo1),
                                                   1);
        const __m256i pe = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm512_cvtepi32_epi8(ve0)),
                                                   _mm512_cvtepi32_epi8(ve1),
                                                   1);
        _mm256_storeu_si256((__m256i*)(img_odd + x), po);
        _mm256_storeu_si256((__m256i*)(img_even + x), pe);
    }
    return x;
}

void idwt_vertical_line_output_8bit_avx512(const int32_t* in_lf, const int32_t* in_hf0, const int32_t* in_hf1,
                                           const int32_t* in_out0, int32_t* out2, uint8_t* img_odd, uint8_t* img_even,
                                           uint32_t len, uint32_t bw, uint32_t depth) {
    const int32_t dzeta = (int32_t)(bw - depth);
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i round_v = _mm512_set1_epi32((int32_t)round);
    const __m512i zero_v = _mm512_setzero_si512();
    const __m512i max_v = _mm512_set1_epi32(m);

    uint32_t x = (dzeta == 12)
        ? idwt_vert_out_8bit_loop_avx512(in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 12, round_v, max_v, 12)
        : idwt_vert_out_8bit_loop_avx512(in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, -1);
    for (; x + 16 <= len; x += 16) {
        const __m512i lf = _mm512_loadu_si512((const void*)(in_lf + x));
        const __m512i hf0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
        const __m512i hf1 = _mm512_loadu_si512((const void*)(in_hf1 + x));
        const __m512i out0 = _mm512_loadu_si512((const void*)(in_out0 + x));

        const __m512i even = _mm512_sub_epi32(lf, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0, hf1), two), 2));
        const __m512i odd = _mm512_add_epi32(hf0, _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1));
        _mm512_storeu_si512((void*)(out2 + x), even);

        __m512i vo = _mm512_srai_epi32(_mm512_add_epi32(odd, round_v), dzeta);
        __m512i ve = _mm512_srai_epi32(_mm512_add_epi32(even, round_v), dzeta);
        vo = _mm512_max_epi32(_mm512_min_epi32(vo, max_v), zero_v);
        ve = _mm512_max_epi32(_mm512_min_epi32(ve, max_v), zero_v);
        _mm_storeu_si128((__m128i*)(img_odd + x), _mm512_cvtepi32_epi8(vo));
        _mm_storeu_si128((__m128i*)(img_even + x), _mm512_cvtepi32_epi8(ve));
    }
    if (x < len) {
        const __mmask16 km = (__mmask16)((1u << (len - x)) - 1);
        const __m512i lf = _mm512_maskz_loadu_epi32(km, in_lf + x);
        const __m512i hf0 = _mm512_maskz_loadu_epi32(km, in_hf0 + x);
        const __m512i hf1 = _mm512_maskz_loadu_epi32(km, in_hf1 + x);
        const __m512i out0 = _mm512_maskz_loadu_epi32(km, in_out0 + x);

        const __m512i even = _mm512_sub_epi32(lf, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0, hf1), two), 2));
        const __m512i odd = _mm512_add_epi32(hf0, _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1));
        _mm512_mask_storeu_epi32(out2 + x, km, even);

        __m512i vo = _mm512_srai_epi32(_mm512_add_epi32(odd, round_v), dzeta);
        __m512i ve = _mm512_srai_epi32(_mm512_add_epi32(even, round_v), dzeta);
        vo = _mm512_max_epi32(_mm512_min_epi32(vo, max_v), zero_v);
        ve = _mm512_max_epi32(_mm512_min_epi32(ve, max_v), zero_v);
        _mm512_mask_cvtepi32_storeu_epi8(img_odd + x, km, vo);
        _mm512_mask_cvtepi32_storeu_epi8(img_even + x, km, ve);
    }
}

/* Unrolled 32-pixel vertical IDWT + 16-bit linear output loop with compile-time dzeta_imm
 * (10 for Bw=20/10-bit, 8 for Bw=20/12-bit, -1 generic) and has_msb specialization. */
static SVT_ALWAYS_INLINE uint32_t idwt_vert_out_16bit_loop_avx512(const int32_t* in_lf, const int32_t* in_hf0,
                                                                  const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2,
                                                                  uint16_t* img_odd, uint16_t* img_even, uint32_t len,
                                                                  int32_t dzeta, __m512i round_v, __m512i max_v,
                                                                  int32_t msb_shift, const int dzeta_imm, const int has_msb) {
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    uint32_t x = 0;
    for (; x + 32 <= len; x += 32) {
        const __m512i lf0 = _mm512_loadu_si512((const void*)(in_lf + x));
        const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
        const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
        const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        const __m512i even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
        const __m512i odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
        _mm512_storeu_si512((void*)(out2 + x), even0);

        const __m512i lf1 = _mm512_loadu_si512((const void*)(in_lf + x + 16));
        const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
        const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
        const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
        const __m512i even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
        const __m512i odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
        _mm512_storeu_si512((void*)(out2 + x + 16), even1);

        const __m512i s_vo0 = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta);
        const __m512i s_ve0 = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta);
        const __m512i s_vo1 = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta);
        const __m512i s_ve1 = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta);

        const __m512i vo0 = _mm512_max_epi32(_mm512_min_epi32(s_vo0, max_v), zero_v);
        const __m512i ve0 = _mm512_max_epi32(_mm512_min_epi32(s_ve0, max_v), zero_v);
        const __m512i vo1 = _mm512_max_epi32(_mm512_min_epi32(s_vo1, max_v), zero_v);
        const __m512i ve1 = _mm512_max_epi32(_mm512_min_epi32(s_ve1, max_v), zero_v);

        __m512i po = _mm512_inserti64x4(_mm512_castsi256_si512(_mm512_cvtepi32_epi16(vo0)), _mm512_cvtepi32_epi16(vo1), 1);
        __m512i pe = _mm512_inserti64x4(_mm512_castsi256_si512(_mm512_cvtepi32_epi16(ve0)), _mm512_cvtepi32_epi16(ve1), 1);
        if (has_msb) {
            po = _mm512_slli_epi16(po, msb_shift);
            pe = _mm512_slli_epi16(pe, msb_shift);
        }
        _mm512_storeu_si512((void*)(img_odd + x), po);
        _mm512_storeu_si512((void*)(img_even + x), pe);
    }
    return x;
}

void idwt_vertical_line_output_16bit_avx512(const int32_t* in_lf, const int32_t* in_hf0, const int32_t* in_hf1,
                                            const int32_t* in_out0, int32_t* out2, uint16_t* img_odd, uint16_t* img_even,
                                            uint32_t len, uint32_t bw, uint32_t depth, uint8_t msb_aligned) {
    const int32_t dzeta = (int32_t)(bw - depth);
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = msb_aligned ? (int32_t)(16u - depth) : 0;
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i round_v = _mm512_set1_epi32((int32_t)round);
    const __m512i zero_v = _mm512_setzero_si512();
    const __m512i max_v = _mm512_set1_epi32(m);

    uint32_t x;
    if (msb_shift == 0) {
        if (dzeta == 10) {
            x = idwt_vert_out_16bit_loop_avx512(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 10, round_v, max_v, 0, 10, 0);
        }
        else if (dzeta == 8) {
            x = idwt_vert_out_16bit_loop_avx512(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 8, round_v, max_v, 0, 8, 0);
        }
        else {
            x = idwt_vert_out_16bit_loop_avx512(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, 0, -1, 0);
        }
    }
    else {
        x = idwt_vert_out_16bit_loop_avx512(
            in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, msb_shift, -1, 1);
    }
    for (; x + 16 <= len; x += 16) {
        const __m512i lf = _mm512_loadu_si512((const void*)(in_lf + x));
        const __m512i hf0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
        const __m512i hf1 = _mm512_loadu_si512((const void*)(in_hf1 + x));
        const __m512i out0 = _mm512_loadu_si512((const void*)(in_out0 + x));

        const __m512i even = _mm512_sub_epi32(lf, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0, hf1), two), 2));
        const __m512i odd = _mm512_add_epi32(hf0, _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1));
        _mm512_storeu_si512((void*)(out2 + x), even);

        __m512i vo = _mm512_srai_epi32(_mm512_add_epi32(odd, round_v), dzeta);
        __m512i ve = _mm512_srai_epi32(_mm512_add_epi32(even, round_v), dzeta);
        vo = _mm512_max_epi32(_mm512_min_epi32(vo, max_v), zero_v);
        ve = _mm512_max_epi32(_mm512_min_epi32(ve, max_v), zero_v);
        __m256i po = _mm512_cvtepi32_epi16(vo);
        __m256i pe = _mm512_cvtepi32_epi16(ve);
        if (msb_shift) {
            po = _mm256_slli_epi16(po, msb_shift);
            pe = _mm256_slli_epi16(pe, msb_shift);
        }
        _mm256_storeu_si256((__m256i*)(img_odd + x), po);
        _mm256_storeu_si256((__m256i*)(img_even + x), pe);
    }
    if (x < len) {
        const __mmask16 km = (__mmask16)((1u << (len - x)) - 1);
        const __m512i lf = _mm512_maskz_loadu_epi32(km, in_lf + x);
        const __m512i hf0 = _mm512_maskz_loadu_epi32(km, in_hf0 + x);
        const __m512i hf1 = _mm512_maskz_loadu_epi32(km, in_hf1 + x);
        const __m512i out0 = _mm512_maskz_loadu_epi32(km, in_out0 + x);

        const __m512i even = _mm512_sub_epi32(lf, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0, hf1), two), 2));
        const __m512i odd = _mm512_add_epi32(hf0, _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1));
        _mm512_mask_storeu_epi32(out2 + x, km, even);

        __m512i vo = _mm512_srai_epi32(_mm512_add_epi32(odd, round_v), dzeta);
        __m512i ve = _mm512_srai_epi32(_mm512_add_epi32(even, round_v), dzeta);
        vo = _mm512_max_epi32(_mm512_min_epi32(vo, max_v), zero_v);
        ve = _mm512_max_epi32(_mm512_min_epi32(ve, max_v), zero_v);
        __m256i po = _mm512_cvtepi32_epi16(vo);
        __m256i pe = _mm512_cvtepi32_epi16(ve);
        if (msb_shift) {
            po = _mm256_slli_epi16(po, msb_shift);
            pe = _mm256_slli_epi16(pe, msb_shift);
        }
        _mm256_mask_storeu_epi16(img_odd + x, km, po);
        _mm256_mask_storeu_epi16(img_even + x, km, pe);
    }
}

/* Fused interior V2 vertical 5/3 IDWT + inverse RCT + linear 8-bit output scaling loop.
 * SVT_ALWAYS_INLINE ensures the 26-argument helper is inlined and dzeta_imm (12 vs generic) is
 * folded at compile time even under -O2. */
static SVT_ALWAYS_INLINE uint32_t idwt_vert_rct_out_8bit_loop_avx512(
    const int32_t* lf0, const int32_t* lf1, const int32_t* lf2, const int32_t* h0_0, const int32_t* h0_1, const int32_t* h0_2,
    const int32_t* h1_0, const int32_t* h1_1, const int32_t* h1_2, const int32_t* p0_0, const int32_t* p0_1, const int32_t* p0_2,
    int32_t* o2_0, int32_t* o2_1, int32_t* o2_2, uint8_t* io0, uint8_t* io1, uint8_t* io2, uint8_t* ie0, uint8_t* ie1,
    uint8_t* ie2, uint32_t len, int32_t dzeta, __m512i round_v, __m512i max_v, const int dzeta_imm) {
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    uint32_t x = 0;
    for (; x + 16 <= len; x += 16) {
        const __m512i hc0 = _mm512_loadu_si512((const void*)(h0_0 + x));
        const __m512i e0 = _mm512_sub_epi32(
            _mm512_loadu_si512((const void*)(lf0 + x)),
            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hc0, _mm512_loadu_si512((const void*)(h1_0 + x))), two), 2));
        const __m512i d0 = _mm512_add_epi32(
            hc0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(p0_0 + x)), e0), 1));
        _mm512_storeu_si512((void*)(o2_0 + x), e0);

        const __m512i hc1 = _mm512_loadu_si512((const void*)(h0_1 + x));
        const __m512i e1 = _mm512_sub_epi32(
            _mm512_loadu_si512((const void*)(lf1 + x)),
            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hc1, _mm512_loadu_si512((const void*)(h1_1 + x))), two), 2));
        const __m512i d1 = _mm512_add_epi32(
            hc1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(p0_1 + x)), e1), 1));
        _mm512_storeu_si512((void*)(o2_1 + x), e1);

        const __m512i hc2 = _mm512_loadu_si512((const void*)(h0_2 + x));
        const __m512i e2 = _mm512_sub_epi32(
            _mm512_loadu_si512((const void*)(lf2 + x)),
            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hc2, _mm512_loadu_si512((const void*)(h1_2 + x))), two), 2));
        const __m512i d2 = _mm512_add_epi32(
            hc2, _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(p0_2 + x)), e2), 1));
        _mm512_storeu_si512((void*)(o2_2 + x), e2);

        const __m512i og = _mm512_sub_epi32(d0, _mm512_srai_epi32(_mm512_add_epi32(d1, d2), 2));
        const __m512i or_ = _mm512_add_epi32(og, d2);
        const __m512i ob = _mm512_add_epi32(og, d1);
        const __m512i sor = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(or_, round_v), (unsigned int)dzeta_imm)
                                           : _mm512_srai_epi32(_mm512_add_epi32(or_, round_v), (unsigned int)dzeta);
        const __m512i sog = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(og, round_v), (unsigned int)dzeta_imm)
                                           : _mm512_srai_epi32(_mm512_add_epi32(og, round_v), (unsigned int)dzeta);
        const __m512i sob = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(ob, round_v), (unsigned int)dzeta_imm)
                                           : _mm512_srai_epi32(_mm512_add_epi32(ob, round_v), (unsigned int)dzeta);
        _mm_storeu_si128((__m128i*)(io0 + x), _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(sor, max_v), zero_v)));
        _mm_storeu_si128((__m128i*)(io1 + x), _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(sog, max_v), zero_v)));
        _mm_storeu_si128((__m128i*)(io2 + x), _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(sob, max_v), zero_v)));

        const __m512i eg = _mm512_sub_epi32(e0, _mm512_srai_epi32(_mm512_add_epi32(e1, e2), 2));
        const __m512i er = _mm512_add_epi32(eg, e2);
        const __m512i eb = _mm512_add_epi32(eg, e1);
        const __m512i ser = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(er, round_v), (unsigned int)dzeta_imm)
                                           : _mm512_srai_epi32(_mm512_add_epi32(er, round_v), (unsigned int)dzeta);
        const __m512i seg = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(eg, round_v), (unsigned int)dzeta_imm)
                                           : _mm512_srai_epi32(_mm512_add_epi32(eg, round_v), (unsigned int)dzeta);
        const __m512i seb = dzeta_imm >= 0 ? _mm512_srai_epi32(_mm512_add_epi32(eb, round_v), (unsigned int)dzeta_imm)
                                           : _mm512_srai_epi32(_mm512_add_epi32(eb, round_v), (unsigned int)dzeta);
        _mm_storeu_si128((__m128i*)(ie0 + x), _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(ser, max_v), zero_v)));
        _mm_storeu_si128((__m128i*)(ie1 + x), _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(seg, max_v), zero_v)));
        _mm_storeu_si128((__m128i*)(ie2 + x), _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(seb, max_v), zero_v)));
    }
    return x;
}

void idwt_vertical_line_rct_output_8bit_avx512(const int32_t* in_lf[3], const int32_t* in_hf0[3], const int32_t* in_hf1[3],
                                               const int32_t* in_out0[3], int32_t* out2[3], uint8_t* img_odd[3],
                                               uint8_t* img_even[3], uint32_t len, uint32_t bw, uint32_t depth) {
    const int32_t dzeta = (int32_t)(bw - depth);
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i round_v = _mm512_set1_epi32((int32_t)round);
    const __m512i zero_v = _mm512_setzero_si512();
    const __m512i max_v = _mm512_set1_epi32(m);

    const int32_t *lf0 = in_lf[0], *lf1 = in_lf[1], *lf2 = in_lf[2];
    const int32_t *h0_0 = in_hf0[0], *h0_1 = in_hf0[1], *h0_2 = in_hf0[2];
    const int32_t *h1_0 = in_hf1[0], *h1_1 = in_hf1[1], *h1_2 = in_hf1[2];
    const int32_t *p0_0 = in_out0[0], *p0_1 = in_out0[1], *p0_2 = in_out0[2];
    int32_t *o2_0 = out2[0], *o2_1 = out2[1], *o2_2 = out2[2];
    uint8_t *io0 = img_odd[0], *io1 = img_odd[1], *io2 = img_odd[2];
    uint8_t *ie0 = img_even[0], *ie1 = img_even[1], *ie2 = img_even[2];

    uint32_t x = (dzeta == 12)
        ? idwt_vert_rct_out_8bit_loop_avx512(
              lf0, lf1, lf2, h0_0, h0_1, h0_2, h1_0, h1_1, h1_2, p0_0, p0_1, p0_2, o2_0, o2_1, o2_2, io0, io1, io2, ie0, ie1, ie2,
              len, 12, round_v, max_v, 12)
        : idwt_vert_rct_out_8bit_loop_avx512(
              lf0, lf1, lf2, h0_0, h0_1, h0_2, h1_0, h1_1, h1_2, p0_0, p0_1, p0_2, o2_0, o2_1, o2_2, io0, io1, io2, ie0, ie1, ie2,
              len, dzeta, round_v, max_v, -1);
    if (x < len) {
        const __mmask16 km = (__mmask16)((1u << (len - x)) - 1);
        const __m512i e0 = _mm512_sub_epi32(_mm512_maskz_loadu_epi32(km, lf0 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_0 + x),
                                                                                               _mm512_maskz_loadu_epi32(km, h1_0 + x)),
                                                                               two),
                                                              2));
        const __m512i d0 = _mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_0 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, p0_0 + x), e0), 1));
        _mm512_mask_storeu_epi32(o2_0 + x, km, e0);

        const __m512i e1 = _mm512_sub_epi32(_mm512_maskz_loadu_epi32(km, lf1 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_1 + x),
                                                                                               _mm512_maskz_loadu_epi32(km, h1_1 + x)),
                                                                               two),
                                                              2));
        const __m512i d1 = _mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_1 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, p0_1 + x), e1), 1));
        _mm512_mask_storeu_epi32(o2_1 + x, km, e1);

        const __m512i e2 = _mm512_sub_epi32(_mm512_maskz_loadu_epi32(km, lf2 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_2 + x),
                                                                                               _mm512_maskz_loadu_epi32(km, h1_2 + x)),
                                                                               two),
                                                              2));
        const __m512i d2 = _mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_2 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, p0_2 + x), e2), 1));
        _mm512_mask_storeu_epi32(o2_2 + x, km, e2);

        const __m512i og = _mm512_sub_epi32(d0, _mm512_srai_epi32(_mm512_add_epi32(d1, d2), 2));
        const __m512i or_ = _mm512_add_epi32(og, d2);
        const __m512i ob = _mm512_add_epi32(og, d1);
        _mm512_mask_cvtepi32_storeu_epi8(
            io0 + x, km, _mm512_max_epi32(_mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(or_, round_v), dzeta), max_v), zero_v));
        _mm512_mask_cvtepi32_storeu_epi8(
            io1 + x, km, _mm512_max_epi32(_mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(og, round_v), dzeta), max_v), zero_v));
        _mm512_mask_cvtepi32_storeu_epi8(
            io2 + x, km, _mm512_max_epi32(_mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(ob, round_v), dzeta), max_v), zero_v));

        const __m512i eg = _mm512_sub_epi32(e0, _mm512_srai_epi32(_mm512_add_epi32(e1, e2), 2));
        const __m512i er = _mm512_add_epi32(eg, e2);
        const __m512i eb = _mm512_add_epi32(eg, e1);
        _mm512_mask_cvtepi32_storeu_epi8(
            ie0 + x, km, _mm512_max_epi32(_mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(er, round_v), dzeta), max_v), zero_v));
        _mm512_mask_cvtepi32_storeu_epi8(
            ie1 + x, km, _mm512_max_epi32(_mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(eg, round_v), dzeta), max_v), zero_v));
        _mm512_mask_cvtepi32_storeu_epi8(
            ie2 + x, km, _mm512_max_epi32(_mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(eb, round_v), dzeta), max_v), zero_v));
    }
}

/* Fused interior V2 vertical 5/3 IDWT + inverse RCT + linear 16-bit output scaling (with optional
 * MSB alignment) for all three components simultaneously. */
void idwt_vertical_line_rct_output_16bit_avx512(const int32_t* in_lf[3], const int32_t* in_hf0[3], const int32_t* in_hf1[3],
                                                const int32_t* in_out0[3], int32_t* out2[3], uint16_t* img_odd[3],
                                                uint16_t* img_even[3], uint32_t len, uint32_t bw, uint32_t depth,
                                                uint8_t msb_aligned) {
    const int32_t dzeta = (int32_t)(bw - depth);
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = msb_aligned ? (int32_t)(16u - depth) : 0;
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i round_v = _mm512_set1_epi32((int32_t)round);
    const __m512i zero_v = _mm512_setzero_si512();
    const __m512i max_v = _mm512_set1_epi32(m);

    const int32_t *lf0 = in_lf[0], *lf1 = in_lf[1], *lf2 = in_lf[2];
    const int32_t *h0_0 = in_hf0[0], *h0_1 = in_hf0[1], *h0_2 = in_hf0[2];
    const int32_t *h1_0 = in_hf1[0], *h1_1 = in_hf1[1], *h1_2 = in_hf1[2];
    const int32_t *p0_0 = in_out0[0], *p0_1 = in_out0[1], *p0_2 = in_out0[2];
    int32_t *o2_0 = out2[0], *o2_1 = out2[1], *o2_2 = out2[2];
    uint16_t *io0 = img_odd[0], *io1 = img_odd[1], *io2 = img_odd[2];
    uint16_t *ie0 = img_even[0], *ie1 = img_even[1], *ie2 = img_even[2];

    uint32_t x = 0;
    for (; x + 16 <= len; x += 16) {
        const __m512i e0 = _mm512_sub_epi32(_mm512_loadu_si512((const void*)(lf0 + x)),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(h0_0 + x)),
                                                                                               _mm512_loadu_si512((const void*)(h1_0 + x))),
                                                                               two),
                                                              2));
        const __m512i d0 = _mm512_add_epi32(_mm512_loadu_si512((const void*)(h0_0 + x)),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(p0_0 + x)), e0), 1));
        _mm512_storeu_si512((void*)(o2_0 + x), e0);

        const __m512i e1 = _mm512_sub_epi32(_mm512_loadu_si512((const void*)(lf1 + x)),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(h0_1 + x)),
                                                                                               _mm512_loadu_si512((const void*)(h1_1 + x))),
                                                                               two),
                                                              2));
        const __m512i d1 = _mm512_add_epi32(_mm512_loadu_si512((const void*)(h0_1 + x)),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(p0_1 + x)), e1), 1));
        _mm512_storeu_si512((void*)(o2_1 + x), e1);

        const __m512i e2 = _mm512_sub_epi32(_mm512_loadu_si512((const void*)(lf2 + x)),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(h0_2 + x)),
                                                                                               _mm512_loadu_si512((const void*)(h1_2 + x))),
                                                                               two),
                                                              2));
        const __m512i d2 = _mm512_add_epi32(_mm512_loadu_si512((const void*)(h0_2 + x)),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)(p0_2 + x)), e2), 1));
        _mm512_storeu_si512((void*)(o2_2 + x), e2);

        const __m512i og = _mm512_sub_epi32(d0, _mm512_srai_epi32(_mm512_add_epi32(d1, d2), 2));
        const __m512i or_ = _mm512_add_epi32(og, d2);
        const __m512i ob = _mm512_add_epi32(og, d1);
        __m256i po0 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(or_, round_v), dzeta), max_v), zero_v));
        __m256i po1 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(og, round_v), dzeta), max_v), zero_v));
        __m256i po2 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(ob, round_v), dzeta), max_v), zero_v));

        const __m512i eg = _mm512_sub_epi32(e0, _mm512_srai_epi32(_mm512_add_epi32(e1, e2), 2));
        const __m512i er = _mm512_add_epi32(eg, e2);
        const __m512i eb = _mm512_add_epi32(eg, e1);
        __m256i pe0 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(er, round_v), dzeta), max_v), zero_v));
        __m256i pe1 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(eg, round_v), dzeta), max_v), zero_v));
        __m256i pe2 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(eb, round_v), dzeta), max_v), zero_v));

        if (msb_shift) {
            po0 = _mm256_slli_epi16(po0, msb_shift);
            po1 = _mm256_slli_epi16(po1, msb_shift);
            po2 = _mm256_slli_epi16(po2, msb_shift);
            pe0 = _mm256_slli_epi16(pe0, msb_shift);
            pe1 = _mm256_slli_epi16(pe1, msb_shift);
            pe2 = _mm256_slli_epi16(pe2, msb_shift);
        }
        _mm256_storeu_si256((__m256i*)(io0 + x), po0);
        _mm256_storeu_si256((__m256i*)(io1 + x), po1);
        _mm256_storeu_si256((__m256i*)(io2 + x), po2);
        _mm256_storeu_si256((__m256i*)(ie0 + x), pe0);
        _mm256_storeu_si256((__m256i*)(ie1 + x), pe1);
        _mm256_storeu_si256((__m256i*)(ie2 + x), pe2);
    }
    if (x < len) {
        const __mmask16 km = (__mmask16)((1u << (len - x)) - 1);
        const __m512i e0 = _mm512_sub_epi32(_mm512_maskz_loadu_epi32(km, lf0 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_0 + x),
                                                                                               _mm512_maskz_loadu_epi32(km, h1_0 + x)),
                                                                               two),
                                                              2));
        const __m512i d0 = _mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_0 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, p0_0 + x), e0), 1));
        _mm512_mask_storeu_epi32(o2_0 + x, km, e0);

        const __m512i e1 = _mm512_sub_epi32(_mm512_maskz_loadu_epi32(km, lf1 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_1 + x),
                                                                                               _mm512_maskz_loadu_epi32(km, h1_1 + x)),
                                                                               two),
                                                              2));
        const __m512i d1 = _mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_1 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, p0_1 + x), e1), 1));
        _mm512_mask_storeu_epi32(o2_1 + x, km, e1);

        const __m512i e2 = _mm512_sub_epi32(_mm512_maskz_loadu_epi32(km, lf2 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_2 + x),
                                                                                               _mm512_maskz_loadu_epi32(km, h1_2 + x)),
                                                                               two),
                                                              2));
        const __m512i d2 = _mm512_add_epi32(_mm512_maskz_loadu_epi32(km, h0_2 + x),
                                            _mm512_srai_epi32(_mm512_add_epi32(_mm512_maskz_loadu_epi32(km, p0_2 + x), e2), 1));
        _mm512_mask_storeu_epi32(o2_2 + x, km, e2);

        const __m512i og = _mm512_sub_epi32(d0, _mm512_srai_epi32(_mm512_add_epi32(d1, d2), 2));
        const __m512i or_ = _mm512_add_epi32(og, d2);
        const __m512i ob = _mm512_add_epi32(og, d1);
        __m256i po0 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(or_, round_v), dzeta), max_v), zero_v));
        __m256i po1 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(og, round_v), dzeta), max_v), zero_v));
        __m256i po2 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(ob, round_v), dzeta), max_v), zero_v));

        const __m512i eg = _mm512_sub_epi32(e0, _mm512_srai_epi32(_mm512_add_epi32(e1, e2), 2));
        const __m512i er = _mm512_add_epi32(eg, e2);
        const __m512i eb = _mm512_add_epi32(eg, e1);
        __m256i pe0 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(er, round_v), dzeta), max_v), zero_v));
        __m256i pe1 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(eg, round_v), dzeta), max_v), zero_v));
        __m256i pe2 = _mm512_cvtepi32_epi16(_mm512_max_epi32(
            _mm512_min_epi32(_mm512_srai_epi32(_mm512_add_epi32(eb, round_v), dzeta), max_v), zero_v));

        if (msb_shift) {
            po0 = _mm256_slli_epi16(po0, msb_shift);
            po1 = _mm256_slli_epi16(po1, msb_shift);
            po2 = _mm256_slli_epi16(po2, msb_shift);
            pe0 = _mm256_slli_epi16(pe0, msb_shift);
            pe1 = _mm256_slli_epi16(pe1, msb_shift);
            pe2 = _mm256_slli_epi16(pe2, msb_shift);
        }
        _mm256_mask_storeu_epi16(io0 + x, km, po0);
        _mm256_mask_storeu_epi16(io1 + x, km, po1);
        _mm256_mask_storeu_epi16(io2 + x, km, po2);
        _mm256_mask_storeu_epi16(ie0 + x, km, pe0);
        _mm256_mask_storeu_epi16(ie1 + x, km, pe1);
        _mm256_mask_storeu_epi16(ie2 + x, km, pe2);
    }
}
