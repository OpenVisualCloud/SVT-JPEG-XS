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

/* Single-iteration AVX-512 even-width tail covering rem = len - full_32*32 pixels
 * (rem even, 4 <= rem <= 32, so 2 <= half <= 16 pairs). Eliminates 128-bit SSE
 * loop_short_* and scalar tail (and their 16B->64B store-forwarding stalls) on all
 * standard even widths (60, 120, 240, 480, 960, 1920, ...). */
static INLINE void idwt_horiz_lf32_hf16_even_tail_avx512(const int32_t* lf_ptr, const int16_t* hf_ptr, int32_t* out_ptr,
                                                         __m512i prev_vec, uint32_t rem, uint8_t shift) {
    const uint32_t half = rem >> 1;
    const __mmask16 lf_mask = (__mmask16)((1u << (half - 1u)) - 1u);
    const __mmask16 hf_mask = (half == 16u) ? (__mmask16)0xFFFFu : (__mmask16)((1u << half) - 1u);
    const __mmask16 last_lane = (__mmask16)(1u << (half - 1u));
    const __m512i zero = _mm512_setzero_si512();
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);

    const __m512i lf_v = _mm512_maskz_loadu_epi32(lf_mask, lf_ptr + 1);
    const __m512i hf1_raw = _mm512_cvtepi16_epi32(_mm256_maskz_loadu_epi16(hf_mask, hf_ptr));
    const __m512i hf2_raw = _mm512_alignr_epi32(zero, hf1_raw, 1);

    __m512i hf1_s;
    __m512i even;
    if (shift == 8) {
        hf1_s = _mm512_slli_epi32(hf1_raw, 8);
        even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
    }
    else if (shift == 0) {
        hf1_s = hf1_raw;
        even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
    }
    else if (shift >= 2) {
        hf1_s = _mm512_slli_epi32(hf1_raw, shift);
        even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), (unsigned int)(shift - 2u)));
    }
    else {
        hf1_s = _mm512_slli_epi32(hf1_raw, 1);
        const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
        even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
    }

    const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
    /* Mirror lane (half-2) into lane (half-1) so odd[half-1] = hf1_s[half-1] + ((even + even) >> 1) == hf1_s + even
     * (valid for |even| < 2^30; valid JPEG-XS bitstreams cap hdr_Fq <= 8 so |even| < 2^26). */
    const __m512i even_bnd = _mm512_mask_mov_epi32(even, last_lane, even_m1);
    const __m512i odd = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, even_bnd), 1), hf1_s);

    const __m512i lo = _mm512_permutex2var_epi32(even_m1, interleave_lo, odd);
    if (rem == 32u) {
        _mm512_storeu_si512(out_ptr, lo);
        _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
    }
    else if (rem >= 16u) {
        _mm512_storeu_si512(out_ptr, lo);
        if (rem > 16u) {
            const __mmask16 hi_m = (__mmask16)((1u << (rem - 16u)) - 1u);
            _mm512_mask_storeu_epi32(out_ptr + 16, hi_m, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
        }
    }
    else {
        const __mmask16 lo_m = (__mmask16)((1u << rem) - 1u);
        _mm512_mask_storeu_epi32(out_ptr, lo_m, lo);
    }
}

void idwt_horizontal_line_lf32_hf16_avx512(const int32_t* lf_ptr, const int16_t* hf_ptr, int32_t* out_ptr, uint32_t len,
                                           uint8_t shift) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    if (!hf_ptr) {
        const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
        const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
        int32_t prev_even = lf_ptr[0];
        __m512i prev_vec = _mm512_set1_epi32(prev_even);
        int32_t simd_batch_512 = (int32_t)((len - 2) / 32);
        for (int32_t i = 0; i < simd_batch_512; i++) {
            const __m512i even = _mm512_loadu_si512((const void*)(lf_ptr + 1));
            const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
            const __m512i odd = _mm512_srai_epi32(_mm512_add_epi32(even_m1, even), 1);
            _mm512_storeu_si512(out_ptr, _mm512_permutex2var_epi32(even_m1, interleave_lo, odd));
            _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
            prev_vec = even;
            out_ptr += 32;
            lf_ptr += 16;
        }
        uint32_t leftover = len - (uint32_t)simd_batch_512 * 32u;
        prev_even = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec, 3), 3);
        out_ptr[0] = prev_even;
        for (uint32_t i = 1; i + 2 < leftover; i += 2) {
            out_ptr[2] = lf_ptr[1];
            out_ptr[1] = (out_ptr[0] + out_ptr[2]) >> 1;
            lf_ptr++;
            out_ptr += 2;
        }
        if (len & 1) {
            out_ptr[2] = lf_ptr[1];
            out_ptr[1] = (out_ptr[0] + out_ptr[2]) >> 1;
        }
        else {
            out_ptr[1] = out_ptr[0];
        }
        return;
    }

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

    uint32_t leftover = len - (uint32_t)simd_batch_512 * 32u;
    if ((len & 1u) == 0 && leftover >= 4u) {
        idwt_horiz_lf32_hf16_even_tail_avx512(lf_ptr, hf_ptr, out_ptr, prev_vec, leftover, shift);
        return;
    }

    prev_even = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec, 3), 3);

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

/* Single-iteration AVX-512 even-width tail covering rem = len - full_32*32 pixels
 * (rem even, 4 <= rem <= 32, so 2 <= half <= 16 pairs). */
static INLINE void idwt_horiz_lf16_hf16_even_tail_avx512(const int16_t* lf_ptr, const int16_t* hf_ptr, int32_t* out_ptr,
                                                         __m512i prev_vec, uint32_t rem, uint8_t shift) {
    const uint32_t half = rem >> 1;
    const __mmask16 lf_mask = (__mmask16)((1u << (half - 1u)) - 1u);
    const __mmask16 hf_mask = (half == 16u) ? (__mmask16)0xFFFFu : (__mmask16)((1u << half) - 1u);
    const __mmask16 last_lane = (__mmask16)(1u << (half - 1u));
    const __m512i zero = _mm512_setzero_si512();
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);

    const __m512i lf_raw = _mm512_cvtepi16_epi32(_mm256_maskz_loadu_epi16(lf_mask, lf_ptr + 1));
    const __m512i hf1_raw = _mm512_cvtepi16_epi32(_mm256_maskz_loadu_epi16(hf_mask, hf_ptr));
    const __m512i hf2_raw = _mm512_alignr_epi32(zero, hf1_raw, 1);

    __m512i hf1_s;
    __m512i even;
    if (shift == 8) {
        const __m512i lf_s = _mm512_slli_epi32(lf_raw, 8);
        hf1_s = _mm512_slli_epi32(hf1_raw, 8);
        even = _mm512_sub_epi32(lf_s, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
    }
    else if (shift == 0) {
        hf1_s = hf1_raw;
        even = _mm512_sub_epi32(lf_raw, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
    }
    else if (shift >= 2) {
        const __m512i lf_s = _mm512_slli_epi32(lf_raw, shift);
        hf1_s = _mm512_slli_epi32(hf1_raw, shift);
        even = _mm512_sub_epi32(lf_s, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), (unsigned int)(shift - 2u)));
    }
    else {
        const __m512i lf_s = _mm512_slli_epi32(lf_raw, 1);
        hf1_s = _mm512_slli_epi32(hf1_raw, 1);
        const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
        even = _mm512_sub_epi32(lf_s, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
    }

    const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
    const __m512i even_bnd = _mm512_mask_mov_epi32(even, last_lane, even_m1);
    const __m512i odd = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, even_bnd), 1), hf1_s);

    const __m512i lo = _mm512_permutex2var_epi32(even_m1, interleave_lo, odd);
    if (rem == 32u) {
        _mm512_storeu_si512(out_ptr, lo);
        _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
    }
    else if (rem >= 16u) {
        _mm512_storeu_si512(out_ptr, lo);
        if (rem > 16u) {
            const __mmask16 hi_m = (__mmask16)((1u << (rem - 16u)) - 1u);
            _mm512_mask_storeu_epi32(out_ptr + 16, hi_m, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
        }
    }
    else {
        const __mmask16 lo_m = (__mmask16)((1u << rem) - 1u);
        _mm512_mask_storeu_epi32(out_ptr, lo_m, lo);
    }
}

void idwt_horizontal_line_lf16_hf16_avx512(const int16_t* lf_ptr, const int16_t* hf_ptr, int32_t* out_ptr, uint32_t len,
                                           uint8_t shift) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    if (!hf_ptr) {
        int32_t prev_even = LSHIFT32(lf_ptr[0], shift);
        __m512i prev_vec = _mm512_set1_epi32(prev_even);
        const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
        const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
        const int32_t simd_batch_512 = (int32_t)((len - 2u) / 32u);
        if (shift == 8) {
            for (int32_t i = 0; i < simd_batch_512; i++) {
                const __m512i even = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(lf_ptr + 1))), 8);
                const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
                const __m512i odd = _mm512_srai_epi32(_mm512_add_epi32(even_m1, even), 1);
                _mm512_storeu_si512(out_ptr, _mm512_permutex2var_epi32(even_m1, interleave_lo, odd));
                _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
                prev_vec = even;
                out_ptr += 32;
                lf_ptr += 16;
            }
        }
        else if (shift == 0) {
            for (int32_t i = 0; i < simd_batch_512; i++) {
                const __m512i even = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(lf_ptr + 1)));
                const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
                const __m512i odd = _mm512_srai_epi32(_mm512_add_epi32(even_m1, even), 1);
                _mm512_storeu_si512(out_ptr, _mm512_permutex2var_epi32(even_m1, interleave_lo, odd));
                _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
                prev_vec = even;
                out_ptr += 32;
                lf_ptr += 16;
            }
        }
        else {
            for (int32_t i = 0; i < simd_batch_512; i++) {
                const __m512i even =
                    _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(lf_ptr + 1))), shift);
                const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
                const __m512i odd = _mm512_srai_epi32(_mm512_add_epi32(even_m1, even), 1);
                _mm512_storeu_si512(out_ptr, _mm512_permutex2var_epi32(even_m1, interleave_lo, odd));
                _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
                prev_vec = even;
                out_ptr += 32;
                lf_ptr += 16;
            }
        }
        const uint32_t leftover = len - (uint32_t)simd_batch_512 * 32u;
        if ((len & 1u) == 0 && leftover >= 4u) {
            const uint32_t half = leftover >> 1;
            const __mmask16 lf_mask = (__mmask16)((1u << (half - 1u)) - 1u);
            const __mmask16 last_lane = (__mmask16)(1u << (half - 1u));
            const __m512i lf_raw = _mm512_cvtepi16_epi32(_mm256_maskz_loadu_epi16(lf_mask, lf_ptr + 1));
            const __m512i even = (shift == 8) ? _mm512_slli_epi32(lf_raw, 8)
                                              : (shift == 0 ? lf_raw : _mm512_slli_epi32(lf_raw, shift));
            const __m512i even_m1 = _mm512_alignr_epi32(even, prev_vec, 15);
            const __m512i even_bnd = _mm512_mask_mov_epi32(even, last_lane, even_m1);
            const __m512i odd = _mm512_srai_epi32(_mm512_add_epi32(even_m1, even_bnd), 1);
            const __m512i lo = _mm512_permutex2var_epi32(even_m1, interleave_lo, odd);
            if (leftover == 32u) {
                _mm512_storeu_si512(out_ptr, lo);
                _mm512_storeu_si512(out_ptr + 16, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
            }
            else if (leftover >= 16u) {
                _mm512_storeu_si512(out_ptr, lo);
                if (leftover > 16u) {
                    const __mmask16 hi_m = (__mmask16)((1u << (leftover - 16u)) - 1u);
                    _mm512_mask_storeu_epi32(out_ptr + 16, hi_m, _mm512_permutex2var_epi32(even_m1, interleave_hi, odd));
                }
            }
            else {
                const __mmask16 lo_m = (__mmask16)((1u << leftover) - 1u);
                _mm512_mask_storeu_epi32(out_ptr, lo_m, lo);
            }
            return;
        }
        prev_even = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec, 3), 3);
        out_ptr[0] = prev_even;
        for (uint32_t i = 1; i + 2 < leftover; i += 2) {
            out_ptr[2] = LSHIFT32(lf_ptr[1], shift);
            out_ptr[1] = (out_ptr[0] + out_ptr[2]) >> 1;
            lf_ptr++;
            out_ptr += 2;
        }
        if (len & 1u) {
            out_ptr[2] = LSHIFT32(lf_ptr[1], shift);
            out_ptr[1] = (out_ptr[0] + out_ptr[2]) >> 1;
        }
        else {
            out_ptr[1] = out_ptr[0];
        }
        return;
    }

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

    uint32_t leftover = len - (uint32_t)simd_batch_512 * 32u;
    if ((len & 1u) == 0 && leftover >= 4u) {
        idwt_horiz_lf16_hf16_even_tail_avx512(lf_ptr, hf_ptr, out_ptr, prev_vec, leftover, shift);
        return;
    }

    prev_even = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec, 3), 3);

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
    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    if (!in_hf0 || !in_hf1) {
        for (; i < simd_batch; i++) {
            __m512i lf = _mm512_loadu_si512(in_lf);
            __m512i out0 = _mm512_loadu_si512(out_0);
            __m512i out1 = _mm512_srai_epi32(_mm512_add_epi32(out0, lf), 1);
            _mm512_storeu_si512(out_2, lf);
            _mm512_storeu_si512(out_1, out1);
            out_0 += 16;
            out_1 += 16;
            out_2 += 16;
            in_lf += 16;
        }
        for (i = 0; i < simd_leftover; i++) {
            out_2[0] = in_lf[0];
            out_1[0] = (out_0[0] + in_lf[0]) >> 1;
            out_0++;
            out_1++;
            out_2++;
            in_lf++;
        }
        return;
    }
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
                                                                 __m512i round_v, __m512i max_v, const int dzeta_imm,
                                                                 const int zero_vhf) {
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    uint32_t x = 0;
    for (; x + 32 <= len; x += 32) {
        const __m512i lf0 = _mm512_loadu_si512((const void*)(in_lf + x));
        const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        __m512i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
            const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
            even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x), even0);

        const __m512i lf1 = _mm512_loadu_si512((const void*)(in_lf + x + 16));
        const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
        __m512i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
            const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
            even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
        }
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

    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    const int zero_vhf = (!in_hf0 || !in_hf1);
    uint32_t x;
    if (zero_vhf) {
        x = (dzeta == 12)
            ? idwt_vert_out_8bit_loop_avx512(in_lf, NULL, NULL, in_out0, out2, img_odd, img_even, len, 12, round_v, max_v, 12, 1)
            : idwt_vert_out_8bit_loop_avx512(in_lf, NULL, NULL, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, -1, 1);
    }
    else {
        x = (dzeta == 12)
            ? idwt_vert_out_8bit_loop_avx512(in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 12, round_v, max_v, 12, 0)
            : idwt_vert_out_8bit_loop_avx512(in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, -1, 0);
    }
    for (; x + 16 <= len; x += 16) {
        const __m512i lf = _mm512_loadu_si512((const void*)(in_lf + x));
        const __m512i out0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        __m512i even, odd;
        if (zero_vhf) {
            even = lf;
            odd = _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1);
        }
        else {
            const __m512i hf0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
            const __m512i hf1 = _mm512_loadu_si512((const void*)(in_hf1 + x));
            even = _mm512_sub_epi32(lf, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0, hf1), two), 2));
            odd = _mm512_add_epi32(hf0, _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1));
        }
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
        const __m512i out0 = _mm512_maskz_loadu_epi32(km, in_out0 + x);
        __m512i even, odd;
        if (zero_vhf) {
            even = lf;
            odd = _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1);
        }
        else {
            const __m512i hf0 = _mm512_maskz_loadu_epi32(km, in_hf0 + x);
            const __m512i hf1 = _mm512_maskz_loadu_epi32(km, in_hf1 + x);
            even = _mm512_sub_epi32(lf, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0, hf1), two), 2));
            odd = _mm512_add_epi32(hf0, _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1));
        }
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
                                                                  int32_t msb_shift, const int dzeta_imm, const int has_msb,
                                                                  const int zero_vhf) {
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    uint32_t x = 0;
    for (; x + 32 <= len; x += 32) {
        const __m512i lf0 = _mm512_loadu_si512((const void*)(in_lf + x));
        const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        __m512i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
            const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
            even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x), even0);

        const __m512i lf1 = _mm512_loadu_si512((const void*)(in_lf + x + 16));
        const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
        __m512i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
            const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
            even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
        }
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
            po = _mm512_slli_epi16(po, (unsigned int)msb_shift);
            pe = _mm512_slli_epi16(pe, (unsigned int)msb_shift);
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

    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    const int zero_vhf = (!in_hf0 || !in_hf1);
    uint32_t x;
    if (zero_vhf) {
        if (msb_shift == 0 && dzeta == 10) {
            x = idwt_vert_out_16bit_loop_avx512(
                in_lf, NULL, NULL, in_out0, out2, img_odd, img_even, len, 10, round_v, max_v, 0, 10, 0, 1);
        }
        else {
            x = idwt_vert_out_16bit_loop_avx512(
                in_lf, NULL, NULL, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, msb_shift, -1, msb_shift != 0, 1);
        }
    }
    else if (msb_shift == 0) {
        if (dzeta == 10) {
            x = idwt_vert_out_16bit_loop_avx512(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 10, round_v, max_v, 0, 10, 0, 0);
        }
        else if (dzeta == 8) {
            x = idwt_vert_out_16bit_loop_avx512(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 8, round_v, max_v, 0, 8, 0, 0);
        }
        else {
            x = idwt_vert_out_16bit_loop_avx512(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, 0, -1, 0, 0);
        }
    }
    else {
        x = idwt_vert_out_16bit_loop_avx512(
            in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, msb_shift, -1, 1, 0);
    }
    for (; x + 16 <= len; x += 16) {
        const __m512i lf = _mm512_loadu_si512((const void*)(in_lf + x));
        const __m512i out0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        __m512i even, odd;
        if (zero_vhf) {
            even = lf;
            odd = _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1);
        }
        else {
            const __m512i hf0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
            const __m512i hf1 = _mm512_loadu_si512((const void*)(in_hf1 + x));
            even = _mm512_sub_epi32(lf, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0, hf1), two), 2));
            odd = _mm512_add_epi32(hf0, _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1));
        }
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
        const __m512i out0 = _mm512_maskz_loadu_epi32(km, in_out0 + x);
        __m512i even, odd;
        if (zero_vhf) {
            even = lf;
            odd = _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1);
        }
        else {
            const __m512i hf0 = _mm512_maskz_loadu_epi32(km, in_hf0 + x);
            const __m512i hf1 = _mm512_maskz_loadu_epi32(km, in_hf1 + x);
            even = _mm512_sub_epi32(lf, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0, hf1), two), 2));
            odd = _mm512_add_epi32(hf0, _mm512_srai_epi32(_mm512_add_epi32(out0, even), 1));
        }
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

static INLINE void idwt_vert_out_scalar_8bit_avx512(int32_t lf_val, uint32_t x, const int32_t* in_hf0, const int32_t* in_hf1,
                                                    const int32_t* in_out0, int32_t* out2, uint8_t* img_odd, uint8_t* img_even,
                                                    int32_t round, int32_t dzeta, int32_t m) {
    const int32_t h0 = in_hf0 ? in_hf0[x] : 0;
    const int32_t h1 = in_hf1 ? in_hf1[x] : 0;
    const int32_t even = lf_val - ((h0 + h1 + 2) >> 2);
    const int32_t odd = h0 + ((in_out0[x] + even) >> 1);
    out2[x] = even;
    const int32_t vo = (odd + round) >> dzeta;
    const int32_t ve = (even + round) >> dzeta;
    img_odd[x] = (uint8_t)(vo < 0 ? 0 : (vo > m ? m : vo));
    img_even[x] = (uint8_t)(ve < 0 ? 0 : (ve > m ? m : ve));
}

static INLINE void idwt_vert_out_scalar_16bit_avx512(int32_t lf_val, uint32_t x, const int32_t* in_hf0, const int32_t* in_hf1,
                                                     const int32_t* in_out0, int32_t* out2, uint16_t* img_odd, uint16_t* img_even,
                                                     int32_t round, int32_t dzeta, int32_t m, int32_t msb_shift) {
    const int32_t h0 = in_hf0 ? in_hf0[x] : 0;
    const int32_t h1 = in_hf1 ? in_hf1[x] : 0;
    const int32_t even = lf_val - ((h0 + h1 + 2) >> 2);
    const int32_t odd = h0 + ((in_out0[x] + even) >> 1);
    out2[x] = even;
    const int32_t vo = (odd + round) >> dzeta;
    const int32_t ve = (even + round) >> dzeta;
    img_odd[x] = (uint16_t)((uint32_t)(vo < 0 ? 0 : (vo > m ? m : vo)) << msb_shift);
    img_even[x] = (uint16_t)((uint32_t)(ve < 0 ? 0 : (ve > m ? m : ve)) << msb_shift);
}

/* Fused horizontal LF32/HF16 IDWT + interior V2 vertical IDWT + 8-bit linear output on AVX-512.
 * Keeps the 32-pixel horizontal LF output in ZMM registers (lf0, lf1), eliminating the intermediate
 * lf_l0 scratch buffer write and read (256 bytes/32 pixels).
 * When exact_even != 0 (len is a multiple of 32), the peeled final vector iteration covers the
 * even right boundary directly (duplicating h_even[14] into lane 15 so odd[15] = hf[15]<<s + even[14])
 * with zero scalar tail. */
#if defined(__GNUC__) || defined(__clang__)
#define IDWT_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define IDWT_NOINLINE __declspec(noinline)
#else
#define IDWT_NOINLINE
#endif

static SVT_ALWAYS_INLINE void idwt_hv_out_8bit_loop_avx512(const int32_t** lf_p, const int16_t** hf_p, const int32_t* in_hf0,
                                                           const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2,
                                                           uint8_t* img_odd, uint8_t* img_even, __m512i* prev_vec_p,
                                                           int32_t simd_batch_512, uint8_t shift, int32_t dzeta, __m512i round_v,
                                                           __m512i max_v, const int shift_mode, const int dzeta_imm,
                                                           const int exact_even, const int zero_hhf, const int zero_vhf) {
    assert(simd_batch_512 > 0);
    const int32_t* lf_ptr = *lf_p;
    const int16_t* hf_ptr = *hf_p;
    __m512i prev_vec = *prev_vec_p;

    const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
    const __m512i dup14_idx = _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 14);
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    const uint8_t shift_m2 = (uint8_t)(shift - 2);

    __m512i hf1_raw = zero_hhf ? zero_v : _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf_ptr));
    const int32_t main_iters = simd_batch_512 - 1;
    uint32_t x = 0;
    for (int32_t i = 0; i < main_iters; i++) {
        const __m512i lf_v = _mm512_loadu_si512((const void*)(lf_ptr + 1));
        __m512i h_even, h_odd;
        if (zero_hhf) {
            h_even = lf_v;
            const __m512i even_m1 = _mm512_alignr_epi32(h_even, prev_vec, 15);
            h_odd = _mm512_srai_epi32(_mm512_add_epi32(even_m1, h_even), 1);
            prev_vec = h_even;
            const __m512i lf0 = _mm512_permutex2var_epi32(even_m1, interleave_lo, h_odd);
            const __m512i lf1 = _mm512_permutex2var_epi32(even_m1, interleave_hi, h_odd);
            __m512i even0, odd0, even1, odd1;
            const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
            if (zero_vhf) {
                even0 = lf0;
                odd0 = _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1);
            }
            else {
                const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
                const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
                even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
                odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
            }
            _mm512_storeu_si512((void*)(out2 + x), even0);
            const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
            if (zero_vhf) {
                even1 = lf1;
                odd1 = _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1);
            }
            else {
                const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
                const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
                even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
                odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
            }
            _mm512_storeu_si512((void*)(out2 + x + 16), even1);
            const __m512i s_vo0 = dzeta_imm == 0 ? _mm512_add_epi32(odd0, round_v)
                : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta_imm)
                                                 : _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta);
            const __m512i s_ve0 = dzeta_imm == 0 ? _mm512_add_epi32(even0, round_v)
                : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta_imm)
                                                 : _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta);
            const __m512i s_vo1 = dzeta_imm == 0 ? _mm512_add_epi32(odd1, round_v)
                : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta_imm)
                                                 : _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta);
            const __m512i s_ve1 = dzeta_imm == 0 ? _mm512_add_epi32(even1, round_v)
                : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta_imm)
                                                 : _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta);
            const __m512i vo0 = _mm512_max_epi32(_mm512_min_epi32(s_vo0, max_v), zero_v);
            const __m512i ve0 = _mm512_max_epi32(_mm512_min_epi32(s_ve0, max_v), zero_v);
            const __m512i vo1 = _mm512_max_epi32(_mm512_min_epi32(s_vo1, max_v), zero_v);
            const __m512i ve1 = _mm512_max_epi32(_mm512_min_epi32(s_ve1, max_v), zero_v);
            const __m256i po = _mm256_inserti128_si256(
                _mm256_castsi128_si256(_mm512_cvtepi32_epi8(vo0)), _mm512_cvtepi32_epi8(vo1), 1);
            const __m256i pe = _mm256_inserti128_si256(
                _mm256_castsi128_si256(_mm512_cvtepi32_epi8(ve0)), _mm512_cvtepi32_epi8(ve1), 1);
            _mm256_storeu_si256((__m256i*)(img_odd + x), po);
            _mm256_storeu_si256((__m256i*)(img_even + x), pe);
            x += 32;
            lf_ptr += 16;
            continue;
        }
        const __m512i hf_next_raw = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(hf_ptr + 16)));
        const __m512i hf2_raw = _mm512_alignr_epi32(hf_next_raw, hf1_raw, 1);
        __m512i hf1_s;
        if (shift_mode == 8) {
            hf1_s = _mm512_slli_epi32(hf1_raw, 8);
            h_even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0 || (shift_mode < 0 && shift == 0)) {
            hf1_s = hf1_raw;
            h_even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift >= 2) {
            hf1_s = _mm512_slli_epi32(hf1_raw, shift);
            h_even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            hf1_s = _mm512_slli_epi32(hf1_raw, 1);
            const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
            h_even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
        }

        const __m512i even_m1 = _mm512_alignr_epi32(h_even, prev_vec, 15);
        h_odd = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, h_even), 1), hf1_s);
        prev_vec = h_even;
        hf1_raw = hf_next_raw;

        const __m512i lf0 = _mm512_permutex2var_epi32(even_m1, interleave_lo, h_odd);
        const __m512i lf1 = _mm512_permutex2var_epi32(even_m1, interleave_hi, h_odd);

        const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        __m512i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
            const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
            even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x), even0);

        const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
        __m512i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
            const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
            even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x + 16), even1);

        const __m512i s_vo0 = dzeta_imm == 0 ? _mm512_add_epi32(odd0, round_v)
            : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta);
        const __m512i s_ve0 = dzeta_imm == 0 ? _mm512_add_epi32(even0, round_v)
            : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta);
        const __m512i s_vo1 = dzeta_imm == 0 ? _mm512_add_epi32(odd1, round_v)
            : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta);
        const __m512i s_ve1 = dzeta_imm == 0 ? _mm512_add_epi32(even1, round_v)
            : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta);

        const __m512i vo0 = _mm512_max_epi32(_mm512_min_epi32(s_vo0, max_v), zero_v);
        const __m512i ve0 = _mm512_max_epi32(_mm512_min_epi32(s_ve0, max_v), zero_v);
        const __m512i vo1 = _mm512_max_epi32(_mm512_min_epi32(s_vo1, max_v), zero_v);
        const __m512i ve1 = _mm512_max_epi32(_mm512_min_epi32(s_ve1, max_v), zero_v);

        const __m256i po = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm512_cvtepi32_epi8(vo0)), _mm512_cvtepi32_epi8(vo1), 1);
        const __m256i pe = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm512_cvtepi32_epi8(ve0)), _mm512_cvtepi32_epi8(ve1), 1);
        _mm256_storeu_si256((__m256i*)(img_odd + x), po);
        _mm256_storeu_si256((__m256i*)(img_even + x), pe);

        x += 32;
        lf_ptr += 16;
        hf_ptr += 16;
    }

    /* Peeled final vector iteration. */
    {
        const __m512i lf_v = exact_even ? _mm512_maskz_loadu_epi32((__mmask16)0x7FFFu, lf_ptr + 1)
                                        : _mm512_loadu_si512((const void*)(lf_ptr + 1));
        __m512i hf1_s = zero_v;
        __m512i h_even;
        if (zero_hhf) {
            h_even = lf_v;
        }
        else {
            const __m512i hf_next_raw = exact_even ? zero_v : _mm512_set1_epi32((int32_t)hf_ptr[16]);
            const __m512i hf2_raw = _mm512_alignr_epi32(hf_next_raw, hf1_raw, 1);
            if (shift_mode == 8) {
                hf1_s = _mm512_slli_epi32(hf1_raw, 8);
                h_even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
            }
            else if (shift_mode == 0 || (shift_mode < 0 && shift == 0)) {
                hf1_s = hf1_raw;
                h_even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
            }
            else if (shift >= 2) {
                hf1_s = _mm512_slli_epi32(hf1_raw, shift);
                h_even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), shift_m2));
            }
            else {
                hf1_s = _mm512_slli_epi32(hf1_raw, 1);
                const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
                h_even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
            }
        }
        if (exact_even) {
            h_even = _mm512_permutexvar_epi32(dup14_idx, h_even);
        }

        const __m512i even_m1 = _mm512_alignr_epi32(h_even, prev_vec, 15);
        const __m512i h_odd = zero_hhf ? _mm512_srai_epi32(_mm512_add_epi32(even_m1, h_even), 1)
                                       : _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, h_even), 1), hf1_s);
        prev_vec = h_even;

        const __m512i lf0 = _mm512_permutex2var_epi32(even_m1, interleave_lo, h_odd);
        const __m512i lf1 = _mm512_permutex2var_epi32(even_m1, interleave_hi, h_odd);

        const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        __m512i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
            const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
            even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x), even0);

        const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
        __m512i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
            const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
            even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x + 16), even1);

        const __m512i s_vo0 = dzeta_imm == 0 ? _mm512_add_epi32(odd0, round_v)
            : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta);
        const __m512i s_ve0 = dzeta_imm == 0 ? _mm512_add_epi32(even0, round_v)
            : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta);
        const __m512i s_vo1 = dzeta_imm == 0 ? _mm512_add_epi32(odd1, round_v)
            : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta);
        const __m512i s_ve1 = dzeta_imm == 0 ? _mm512_add_epi32(even1, round_v)
            : dzeta_imm > 0                  ? _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta_imm)
                                             : _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta);

        const __m512i vo0 = _mm512_max_epi32(_mm512_min_epi32(s_vo0, max_v), zero_v);
        const __m512i ve0 = _mm512_max_epi32(_mm512_min_epi32(s_ve0, max_v), zero_v);
        const __m512i vo1 = _mm512_max_epi32(_mm512_min_epi32(s_vo1, max_v), zero_v);
        const __m512i ve1 = _mm512_max_epi32(_mm512_min_epi32(s_ve1, max_v), zero_v);

        const __m256i po = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm512_cvtepi32_epi8(vo0)), _mm512_cvtepi32_epi8(vo1), 1);
        const __m256i pe = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm512_cvtepi32_epi8(ve0)), _mm512_cvtepi32_epi8(ve1), 1);
        _mm256_storeu_si256((__m256i*)(img_odd + x), po);
        _mm256_storeu_si256((__m256i*)(img_even + x), pe);

        lf_ptr += 16;
        if (!zero_hhf) {
            hf_ptr += 16;
        }
    }

    *lf_p = lf_ptr;
    *hf_p = hf_ptr;
    *prev_vec_p = prev_vec;
}

static IDWT_NOINLINE void idwt_hv_out_8bit_cold_avx512(const int32_t* lf_ptr, const int16_t* hf_ptr, const int32_t* in_hf0,
                                                       const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2,
                                                       uint8_t* img_odd, uint8_t* img_even, uint32_t len, uint8_t shift,
                                                       int32_t dzeta, int32_t round, int32_t m, int32_t prev_even,
                                                       __m512i prev_vec, __m512i round_v, __m512i max_v) {
    const int zero_hhf = (hf_ptr == NULL);
    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    const int zero_vhf = (!in_hf0 || !in_hf1);
    if ((len & 31u) == 0 && len >= 32 && shift == 0 && dzeta == 0) {
        const int32_t vec_iters = (int32_t)(len >> 5);
        if (zero_vhf) {
            idwt_hv_out_8bit_loop_avx512(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                         vec_iters, 0, 0, round_v, max_v, 0, 0, 1, zero_hhf, 1);
        }
        else {
            idwt_hv_out_8bit_loop_avx512(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                         vec_iters, 0, 0, round_v, max_v, 0, 0, 1, zero_hhf, 0);
        }
        return;
    }

    const int32_t simd_batch_512 = (int32_t)((len - 2) / 32);
    if (simd_batch_512 > 0) {
        if (zero_vhf) {
            idwt_hv_out_8bit_loop_avx512(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                         simd_batch_512, shift, dzeta, round_v, max_v, -1, -1, 0, zero_hhf, 1);
        }
        else {
            idwt_hv_out_8bit_loop_avx512(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                         simd_batch_512, shift, dzeta, round_v, max_v, -1, -1, 0, zero_hhf, 0);
        }
        prev_even = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec, 3), 3);
    }

    uint32_t x = (uint32_t)simd_batch_512 * 32u;
    idwt_vert_out_scalar_8bit_avx512(prev_even, x, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    for (; x + 3 < len; x += 2) {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t h1 = hf_ptr ? LSHIFT32(hf_ptr[1], shift) : 0;
        const int32_t next_even = lf_ptr[1] - ((h0 + h1 + 2) >> 2);
        const int32_t odd_val = h0 + ((prev_even + next_even) >> 1);
        idwt_vert_out_scalar_8bit_avx512(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        idwt_vert_out_scalar_8bit_avx512(next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        prev_even = next_even;
        lf_ptr++;
        if (hf_ptr) {
            hf_ptr++;
        }
    }
    if (len & 1) {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t next_even = lf_ptr[1] - ((h0 + 1) >> 1);
        const int32_t odd_val = h0 + ((prev_even + next_even) >> 1);
        idwt_vert_out_scalar_8bit_avx512(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        idwt_vert_out_scalar_8bit_avx512(next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
    else {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t odd_val = h0 + prev_even;
        idwt_vert_out_scalar_8bit_avx512(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
}

void idwt_horiz_lf32_hf16_vert_output_8bit_avx512(const int32_t* lf_ptr, const int16_t* hf_ptr, const int32_t* in_hf0,
                                                  const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2, uint8_t* img_odd,
                                                  uint8_t* img_even, uint32_t len, uint8_t shift, uint32_t bw, uint32_t depth) {
    assert(len >= 2);
    const int32_t dzeta = (int32_t)(bw - depth);
    const int32_t round = (int32_t)(((1u << bw) >> 1) + ((1u << dzeta) >> 1));
    const int32_t m = (1 << depth) - 1;
    const __m512i round_v = _mm512_set1_epi32(round);
    const __m512i max_v = _mm512_set1_epi32(m);

    int32_t prev_even = hf_ptr ? (lf_ptr[0] - (((LSHIFT32(hf_ptr[0], shift)) + 1) >> 1)) : lf_ptr[0];
    __m512i prev_vec = _mm512_set1_epi32(prev_even);

    if ((len & 31u) == 0 && len >= 32 && shift == 8 && dzeta == 12) {
        const int32_t vec_iters = (int32_t)(len >> 5);
        assert((in_hf0 == NULL) == (in_hf1 == NULL));
        /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
        if (!in_hf0 || !in_hf1) {
            if (!hf_ptr) {
                idwt_hv_out_8bit_loop_avx512(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                             vec_iters, 8, 12, round_v, max_v, 8, 12, 1, 1, 1);
            }
            else {
                idwt_hv_out_8bit_loop_avx512(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                             vec_iters, 8, 12, round_v, max_v, 8, 12, 1, 0, 1);
            }
            return;
        }
        if (!hf_ptr) {
            idwt_hv_out_8bit_loop_avx512(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                         vec_iters, 8, 12, round_v, max_v, 8, 12, 1, 1, 0);
            return;
        }
        idwt_hv_out_8bit_loop_avx512(&lf_ptr,
                                     &hf_ptr,
                                     in_hf0,
                                     in_hf1,
                                     in_out0,
                                     out2,
                                     img_odd,
                                     img_even,
                                     &prev_vec,
                                     vec_iters,
                                     8,
                                     12,
                                     round_v,
                                     max_v,
                                     8,
                                     12,
                                     1,
                                     0,
                                     0);
        return;
    }

    idwt_hv_out_8bit_cold_avx512(lf_ptr,
                                 hf_ptr,
                                 in_hf0,
                                 in_hf1,
                                 in_out0,
                                 out2,
                                 img_odd,
                                 img_even,
                                 len,
                                 shift,
                                 dzeta,
                                 round,
                                 m,
                                 prev_even,
                                 prev_vec,
                                 round_v,
                                 max_v);
}

static SVT_ALWAYS_INLINE void idwt_hv_out_16bit_loop_avx512(const int32_t** lf_p, const int16_t** hf_p, const int32_t* in_hf0,
                                                            const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2,
                                                            uint16_t* img_odd, uint16_t* img_even, __m512i* prev_vec_p,
                                                            int32_t simd_batch_512, uint8_t shift, int32_t dzeta, __m512i round_v,
                                                            __m512i max_v, int32_t msb_shift, const int shift_mode,
                                                            const int dzeta_imm, const int has_msb, const int exact_even,
                                                            const int zero_hhf, const int zero_vhf) {
    assert(simd_batch_512 > 0);
    const int32_t* lf_ptr = *lf_p;
    const int16_t* hf_ptr = *hf_p;
    __m512i prev_vec = *prev_vec_p;

    const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
    const __m512i dup14_idx = _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 14);
    const __m512i pack_perm = _mm512_setr_epi64(0, 2, 4, 6, 1, 3, 5, 7);
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    const uint8_t shift_m2 = (uint8_t)(shift - 2);

    __m512i hf1_raw = zero_hhf ? zero_v : _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf_ptr));
    const int32_t main_iters = simd_batch_512 - 1;
    uint32_t x = 0;
    for (int32_t i = 0; i < main_iters; i++) {
        const __m512i lf_v = _mm512_loadu_si512((const void*)(lf_ptr + 1));
        __m512i h_even, h_odd;
        if (zero_hhf) {
            h_even = lf_v;
            const __m512i even_m1 = _mm512_alignr_epi32(h_even, prev_vec, 15);
            h_odd = _mm512_srai_epi32(_mm512_add_epi32(even_m1, h_even), 1);
            prev_vec = h_even;
            const __m512i lf0 = _mm512_permutex2var_epi32(even_m1, interleave_lo, h_odd);
            const __m512i lf1 = _mm512_permutex2var_epi32(even_m1, interleave_hi, h_odd);
            const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
            __m512i even0, odd0;
            if (zero_vhf) {
                even0 = lf0;
                odd0 = _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1);
            }
            else {
                const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
                const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
                even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
                odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
            }
            _mm512_storeu_si512((void*)(out2 + x), even0);
            const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
            __m512i even1, odd1;
            if (zero_vhf) {
                even1 = lf1;
                odd1 = _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1);
            }
            else {
                const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
                const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
                even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
                odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
            }
            _mm512_storeu_si512((void*)(out2 + x + 16), even1);
            const __m512i s_vo0 = dzeta_imm == 0
                ? _mm512_add_epi32(odd0, round_v)
                : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta_imm)
                                 : _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta));
            const __m512i s_ve0 = dzeta_imm == 0
                ? _mm512_add_epi32(even0, round_v)
                : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta_imm)
                                 : _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta));
            const __m512i s_vo1 = dzeta_imm == 0
                ? _mm512_add_epi32(odd1, round_v)
                : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta_imm)
                                 : _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta));
            const __m512i s_ve1 = dzeta_imm == 0
                ? _mm512_add_epi32(even1, round_v)
                : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta_imm)
                                 : _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta));
            __m512i po = _mm512_permutexvar_epi64(
                pack_perm, _mm512_packus_epi32(_mm512_min_epi32(s_vo0, max_v), _mm512_min_epi32(s_vo1, max_v)));
            __m512i pe = _mm512_permutexvar_epi64(
                pack_perm, _mm512_packus_epi32(_mm512_min_epi32(s_ve0, max_v), _mm512_min_epi32(s_ve1, max_v)));
            if (has_msb) {
                po = _mm512_slli_epi16(po, (unsigned int)msb_shift);
                pe = _mm512_slli_epi16(pe, (unsigned int)msb_shift);
            }
            _mm512_storeu_si512((void*)(img_odd + x), po);
            _mm512_storeu_si512((void*)(img_even + x), pe);
            x += 32;
            lf_ptr += 16;
            continue;
        }
        const __m512i hf_next_raw = _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(hf_ptr + 16)));
        const __m512i hf2_raw = _mm512_alignr_epi32(hf_next_raw, hf1_raw, 1);
        __m512i hf1_s;
        if (shift_mode == 8) {
            hf1_s = _mm512_slli_epi32(hf1_raw, 8);
            h_even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0 || (shift_mode < 0 && shift == 0)) {
            hf1_s = hf1_raw;
            h_even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift >= 2) {
            hf1_s = _mm512_slli_epi32(hf1_raw, shift);
            h_even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            hf1_s = _mm512_slli_epi32(hf1_raw, 1);
            const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
            h_even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
        }

        const __m512i even_m1 = _mm512_alignr_epi32(h_even, prev_vec, 15);
        h_odd = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, h_even), 1), hf1_s);
        prev_vec = h_even;
        hf1_raw = hf_next_raw;

        const __m512i lf0 = _mm512_permutex2var_epi32(even_m1, interleave_lo, h_odd);
        const __m512i lf1 = _mm512_permutex2var_epi32(even_m1, interleave_hi, h_odd);

        const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        __m512i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
            const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
            even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x), even0);

        const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
        __m512i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
            const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
            even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x + 16), even1);

        const __m512i s_vo0 = dzeta_imm == 0
            ? _mm512_add_epi32(odd0, round_v)
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta_imm)
                             : _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta));
        const __m512i s_ve0 = dzeta_imm == 0
            ? _mm512_add_epi32(even0, round_v)
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta_imm)
                             : _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta));
        const __m512i s_vo1 = dzeta_imm == 0
            ? _mm512_add_epi32(odd1, round_v)
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta_imm)
                             : _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta));
        const __m512i s_ve1 = dzeta_imm == 0
            ? _mm512_add_epi32(even1, round_v)
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta_imm)
                             : _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta));

        __m512i po = _mm512_permutexvar_epi64(
            pack_perm, _mm512_packus_epi32(_mm512_min_epi32(s_vo0, max_v), _mm512_min_epi32(s_vo1, max_v)));
        __m512i pe = _mm512_permutexvar_epi64(
            pack_perm, _mm512_packus_epi32(_mm512_min_epi32(s_ve0, max_v), _mm512_min_epi32(s_ve1, max_v)));
        if (has_msb) {
            po = _mm512_slli_epi16(po, (unsigned int)msb_shift);
            pe = _mm512_slli_epi16(pe, (unsigned int)msb_shift);
        }
        _mm512_storeu_si512((void*)(img_odd + x), po);
        _mm512_storeu_si512((void*)(img_even + x), pe);

        x += 32;
        lf_ptr += 16;
        hf_ptr += 16;
    }

    /* Peeled final vector iteration. */
    {
        const __m512i lf_v = exact_even ? _mm512_maskz_loadu_epi32((__mmask16)0x7FFFu, lf_ptr + 1)
                                        : _mm512_loadu_si512((const void*)(lf_ptr + 1));
        __m512i hf1_s = zero_v;
        __m512i h_even;
        if (zero_hhf) {
            h_even = lf_v;
        }
        else {
            const __m512i hf_next_raw = exact_even ? zero_v : _mm512_set1_epi32((int32_t)hf_ptr[16]);
            const __m512i hf2_raw = _mm512_alignr_epi32(hf_next_raw, hf1_raw, 1);
            if (shift_mode == 8) {
                hf1_s = _mm512_slli_epi32(hf1_raw, 8);
                h_even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), 6));
            }
            else if (shift_mode == 0 || (shift_mode < 0 && shift == 0)) {
                hf1_s = hf1_raw;
                h_even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), two), 2));
            }
            else if (shift >= 2) {
                hf1_s = _mm512_slli_epi32(hf1_raw, shift);
                h_even = _mm512_sub_epi32(lf_v, _mm512_slli_epi32(_mm512_add_epi32(hf1_raw, hf2_raw), shift_m2));
            }
            else {
                hf1_s = _mm512_slli_epi32(hf1_raw, 1);
                const __m512i hf2_s = _mm512_slli_epi32(hf2_raw, 1);
                h_even = _mm512_sub_epi32(lf_v, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s, hf2_s), two), 2));
            }
        }
        if (exact_even) {
            h_even = _mm512_permutexvar_epi32(dup14_idx, h_even);
        }

        const __m512i even_m1 = _mm512_alignr_epi32(h_even, prev_vec, 15);
        const __m512i h_odd = zero_hhf ? _mm512_srai_epi32(_mm512_add_epi32(even_m1, h_even), 1)
                                       : _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(even_m1, h_even), 1), hf1_s);
        prev_vec = h_even;

        const __m512i lf0 = _mm512_permutex2var_epi32(even_m1, interleave_lo, h_odd);
        const __m512i lf1 = _mm512_permutex2var_epi32(even_m1, interleave_hi, h_odd);

        const __m512i out0_0 = _mm512_loadu_si512((const void*)(in_out0 + x));
        __m512i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m512i hf0_0 = _mm512_loadu_si512((const void*)(in_hf0 + x));
            const __m512i hf1_0 = _mm512_loadu_si512((const void*)(in_hf1 + x));
            even0 = _mm512_sub_epi32(lf0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm512_add_epi32(hf0_0, _mm512_srai_epi32(_mm512_add_epi32(out0_0, even0), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x), even0);

        const __m512i out0_1 = _mm512_loadu_si512((const void*)(in_out0 + x + 16));
        __m512i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m512i hf0_1 = _mm512_loadu_si512((const void*)(in_hf0 + x + 16));
            const __m512i hf1_1 = _mm512_loadu_si512((const void*)(in_hf1 + x + 16));
            even1 = _mm512_sub_epi32(lf1, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm512_add_epi32(hf0_1, _mm512_srai_epi32(_mm512_add_epi32(out0_1, even1), 1));
        }
        _mm512_storeu_si512((void*)(out2 + x + 16), even1);

        const __m512i s_vo0 = dzeta_imm == 0
            ? _mm512_add_epi32(odd0, round_v)
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta_imm)
                             : _mm512_srai_epi32(_mm512_add_epi32(odd0, round_v), (unsigned int)dzeta));
        const __m512i s_ve0 = dzeta_imm == 0
            ? _mm512_add_epi32(even0, round_v)
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta_imm)
                             : _mm512_srai_epi32(_mm512_add_epi32(even0, round_v), (unsigned int)dzeta));
        const __m512i s_vo1 = dzeta_imm == 0
            ? _mm512_add_epi32(odd1, round_v)
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta_imm)
                             : _mm512_srai_epi32(_mm512_add_epi32(odd1, round_v), (unsigned int)dzeta));
        const __m512i s_ve1 = dzeta_imm == 0
            ? _mm512_add_epi32(even1, round_v)
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta_imm)
                             : _mm512_srai_epi32(_mm512_add_epi32(even1, round_v), (unsigned int)dzeta));

        __m512i po = _mm512_permutexvar_epi64(
            pack_perm, _mm512_packus_epi32(_mm512_min_epi32(s_vo0, max_v), _mm512_min_epi32(s_vo1, max_v)));
        __m512i pe = _mm512_permutexvar_epi64(
            pack_perm, _mm512_packus_epi32(_mm512_min_epi32(s_ve0, max_v), _mm512_min_epi32(s_ve1, max_v)));
        if (has_msb) {
            po = _mm512_slli_epi16(po, (unsigned int)msb_shift);
            pe = _mm512_slli_epi16(pe, (unsigned int)msb_shift);
        }
        _mm512_storeu_si512((void*)(img_odd + x), po);
        _mm512_storeu_si512((void*)(img_even + x), pe);

        lf_ptr += 16;
        if (!zero_hhf) {
            hf_ptr += 16;
        }
    }

    *lf_p = lf_ptr;
    *hf_p = hf_ptr;
    *prev_vec_p = prev_vec;
}

static IDWT_NOINLINE void idwt_hv_out_16bit_lossless_avx512(const int32_t* lf_ptr, const int16_t* hf_ptr, const int32_t* in_hf0,
                                                            const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2,
                                                            uint16_t* img_odd, uint16_t* img_even, __m512i prev_vec,
                                                            int32_t vec_iters, __m512i round_v, __m512i max_v) {
    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    if (!in_hf0 || !in_hf1) {
        idwt_hv_out_16bit_loop_avx512(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                      vec_iters, 0, 0, round_v, max_v, 0, 0, 0, 0, 1, hf_ptr == NULL, 1);
    }
    else {
        idwt_hv_out_16bit_loop_avx512(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                      vec_iters, 0, 0, round_v, max_v, 0, 0, 0, 0, 1, hf_ptr == NULL, 0);
    }
}

static IDWT_NOINLINE void idwt_hv_out_16bit_cold_avx512(const int32_t* lf_ptr, const int16_t* hf_ptr, const int32_t* in_hf0,
                                                        const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2,
                                                        uint16_t* img_odd, uint16_t* img_even, uint32_t len, uint8_t shift,
                                                        int32_t dzeta, int32_t round, int32_t m, int32_t msb_shift,
                                                        int32_t prev_even, __m512i prev_vec, __m512i round_v, __m512i max_v) {
    const int zero_hhf = (hf_ptr == NULL);
    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    const int zero_vhf = (!in_hf0 || !in_hf1);
    const int32_t simd_batch_512 = (int32_t)((len - 2) / 32);
    if (simd_batch_512 > 0) {
        if (zero_vhf) {
            idwt_hv_out_16bit_loop_avx512(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                          simd_batch_512, shift, dzeta, round_v, max_v, msb_shift, -1, -1, msb_shift != 0,
                                          0, zero_hhf, 1);
        }
        else {
            idwt_hv_out_16bit_loop_avx512(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                          simd_batch_512, shift, dzeta, round_v, max_v, msb_shift, -1, -1, msb_shift != 0,
                                          0, zero_hhf, 0);
        }
        prev_even = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec, 3), 3);
    }

    uint32_t x = (uint32_t)simd_batch_512 * 32u;
    idwt_vert_out_scalar_16bit_avx512(prev_even, x, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    for (; x + 3 < len; x += 2) {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t h1 = hf_ptr ? LSHIFT32(hf_ptr[1], shift) : 0;
        const int32_t next_even = lf_ptr[1] - ((h0 + h1 + 2) >> 2);
        const int32_t odd_val = h0 + ((prev_even + next_even) >> 1);
        idwt_vert_out_scalar_16bit_avx512(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        idwt_vert_out_scalar_16bit_avx512(
            next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        prev_even = next_even;
        lf_ptr++;
        if (hf_ptr) {
            hf_ptr++;
        }
    }
    if (len & 1) {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t next_even = lf_ptr[1] - ((h0 + 1) >> 1);
        const int32_t odd_val = h0 + ((prev_even + next_even) >> 1);
        idwt_vert_out_scalar_16bit_avx512(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        idwt_vert_out_scalar_16bit_avx512(
            next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
    else {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t odd_val = h0 + prev_even;
        idwt_vert_out_scalar_16bit_avx512(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
}

void idwt_horiz_lf32_hf16_vert_output_16bit_avx512(const int32_t* lf_ptr, const int16_t* hf_ptr, const int32_t* in_hf0,
                                                   const int32_t* in_hf1, const int32_t* in_out0, int32_t* out2,
                                                   uint16_t* img_odd, uint16_t* img_even, uint32_t len, uint8_t shift,
                                                   uint32_t bw, uint32_t depth, uint8_t msb_aligned) {
    assert(len >= 2);
    const int32_t dzeta = (int32_t)(bw - depth);
    const int32_t round = (int32_t)(((1u << bw) >> 1) + ((1u << dzeta) >> 1));
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = msb_aligned ? (int32_t)(16u - depth) : 0;
    const __m512i round_v = _mm512_set1_epi32(round);
    const __m512i max_v = _mm512_set1_epi32(m);

    int32_t prev_even = hf_ptr ? (lf_ptr[0] - (((LSHIFT32(hf_ptr[0], shift)) + 1) >> 1)) : lf_ptr[0];
    __m512i prev_vec = _mm512_set1_epi32(prev_even);

    if ((len & 31u) == 0 && len >= 32 && !msb_shift) {
        const int32_t vec_iters = (int32_t)(len >> 5);
        if (shift == 8 && dzeta == 10) {
            assert((in_hf0 == NULL) == (in_hf1 == NULL));
            /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
            if (!in_hf0 || !in_hf1) {
                if (!hf_ptr) {
                    idwt_hv_out_16bit_loop_avx512(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                                  vec_iters, 8, 10, round_v, max_v, 0, 8, 10, 0, 1, 1, 1);
                }
                else {
                    idwt_hv_out_16bit_loop_avx512(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                                  vec_iters, 8, 10, round_v, max_v, 0, 8, 10, 0, 1, 0, 1);
                }
                return;
            }
            if (!hf_ptr) {
                idwt_hv_out_16bit_loop_avx512(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                              vec_iters, 8, 10, round_v, max_v, 0, 8, 10, 0, 1, 1, 0);
                return;
            }
            idwt_hv_out_16bit_loop_avx512(&lf_ptr,
                                          &hf_ptr,
                                          in_hf0,
                                          in_hf1,
                                          in_out0,
                                          out2,
                                          img_odd,
                                          img_even,
                                          &prev_vec,
                                          vec_iters,
                                          8,
                                          10,
                                          round_v,
                                          max_v,
                                          0,
                                          8,
                                          10,
                                          0,
                                          1,
                                          0,
                                          0);
            return;
        }
        if (shift == 0 && dzeta == 0) {
            idwt_hv_out_16bit_lossless_avx512(
                lf_ptr, hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, prev_vec, vec_iters, round_v, max_v);
            return;
        }
    }

    idwt_hv_out_16bit_cold_avx512(lf_ptr,
                                  hf_ptr,
                                  in_hf0,
                                  in_hf1,
                                  in_out0,
                                  out2,
                                  img_odd,
                                  img_even,
                                  len,
                                  shift,
                                  dzeta,
                                  round,
                                  m,
                                  msb_shift,
                                  prev_even,
                                  prev_vec,
                                  round_v,
                                  max_v);
}

static INLINE void idwt_vert_rct_out_scalar_8bit_avx512(const int32_t lf_val[3], uint32_t x, const int32_t* in_hf0[3],
                                                        const int32_t* in_hf1[3], const int32_t* in_out0[3], int32_t* out2[3],
                                                        uint8_t* img_odd[3], uint8_t* img_even[3], int32_t round, int32_t dzeta,
                                                        int32_t m) {
    const int32_t h0_0 = in_hf0[0] ? in_hf0[0][x] : 0;
    const int32_t h1_0 = in_hf1[0] ? in_hf1[0][x] : 0;
    const int32_t e0 = lf_val[0] - ((h0_0 + h1_0 + 2) >> 2);
    const int32_t d0 = h0_0 + ((in_out0[0][x] + e0) >> 1);
    out2[0][x] = e0;
    const int32_t h0_1 = in_hf0[1] ? in_hf0[1][x] : 0;
    const int32_t h1_1 = in_hf1[1] ? in_hf1[1][x] : 0;
    const int32_t e1 = lf_val[1] - ((h0_1 + h1_1 + 2) >> 2);
    const int32_t d1 = h0_1 + ((in_out0[1][x] + e1) >> 1);
    out2[1][x] = e1;
    const int32_t h0_2 = in_hf0[2] ? in_hf0[2][x] : 0;
    const int32_t h1_2 = in_hf1[2] ? in_hf1[2][x] : 0;
    const int32_t e2 = lf_val[2] - ((h0_2 + h1_2 + 2) >> 2);
    const int32_t d2 = h0_2 + ((in_out0[2][x] + e2) >> 1);
    out2[2][x] = e2;

    const int32_t og = d0 - ((d1 + d2) >> 2);
    const int32_t or_ = og + d2;
    const int32_t ob = og + d1;
    int32_t vo0 = (or_ + round) >> dzeta;
    int32_t vo1 = (og + round) >> dzeta;
    int32_t vo2 = (ob + round) >> dzeta;
    img_odd[0][x] = (uint8_t)(vo0 < 0 ? 0 : (vo0 > m ? m : vo0));
    img_odd[1][x] = (uint8_t)(vo1 < 0 ? 0 : (vo1 > m ? m : vo1));
    img_odd[2][x] = (uint8_t)(vo2 < 0 ? 0 : (vo2 > m ? m : vo2));

    const int32_t eg = e0 - ((e1 + e2) >> 2);
    const int32_t er = eg + e2;
    const int32_t eb = eg + e1;
    int32_t ve0 = (er + round) >> dzeta;
    int32_t ve1 = (eg + round) >> dzeta;
    int32_t ve2 = (eb + round) >> dzeta;
    img_even[0][x] = (uint8_t)(ve0 < 0 ? 0 : (ve0 > m ? m : ve0));
    img_even[1][x] = (uint8_t)(ve1 < 0 ? 0 : (ve1 > m ? m : ve1));
    img_even[2][x] = (uint8_t)(ve2 < 0 ? 0 : (ve2 > m ? m : ve2));
}

static INLINE void idwt_vert_rct_out_scalar_16bit_avx512(const int32_t lf_val[3], uint32_t x, const int32_t* in_hf0[3],
                                                         const int32_t* in_hf1[3], const int32_t* in_out0[3], int32_t* out2[3],
                                                         uint16_t* img_odd[3], uint16_t* img_even[3], int32_t round,
                                                         int32_t dzeta, int32_t m, int32_t msb_shift) {
    const int32_t h0_0 = in_hf0[0] ? in_hf0[0][x] : 0;
    const int32_t h1_0 = in_hf1[0] ? in_hf1[0][x] : 0;
    const int32_t e0 = lf_val[0] - ((h0_0 + h1_0 + 2) >> 2);
    const int32_t d0 = h0_0 + ((in_out0[0][x] + e0) >> 1);
    out2[0][x] = e0;
    const int32_t h0_1 = in_hf0[1] ? in_hf0[1][x] : 0;
    const int32_t h1_1 = in_hf1[1] ? in_hf1[1][x] : 0;
    const int32_t e1 = lf_val[1] - ((h0_1 + h1_1 + 2) >> 2);
    const int32_t d1 = h0_1 + ((in_out0[1][x] + e1) >> 1);
    out2[1][x] = e1;
    const int32_t h0_2 = in_hf0[2] ? in_hf0[2][x] : 0;
    const int32_t h1_2 = in_hf1[2] ? in_hf1[2][x] : 0;
    const int32_t e2 = lf_val[2] - ((h0_2 + h1_2 + 2) >> 2);
    const int32_t d2 = h0_2 + ((in_out0[2][x] + e2) >> 1);
    out2[2][x] = e2;

    const int32_t og = d0 - ((d1 + d2) >> 2);
    const int32_t or_ = og + d2;
    const int32_t ob = og + d1;
    int32_t vo0 = (or_ + round) >> dzeta;
    int32_t vo1 = (og + round) >> dzeta;
    int32_t vo2 = (ob + round) >> dzeta;
    img_odd[0][x] = (uint16_t)((uint32_t)(vo0 < 0 ? 0 : (vo0 > m ? m : vo0)) << msb_shift);
    img_odd[1][x] = (uint16_t)((uint32_t)(vo1 < 0 ? 0 : (vo1 > m ? m : vo1)) << msb_shift);
    img_odd[2][x] = (uint16_t)((uint32_t)(vo2 < 0 ? 0 : (vo2 > m ? m : vo2)) << msb_shift);

    const int32_t eg = e0 - ((e1 + e2) >> 2);
    const int32_t er = eg + e2;
    const int32_t eb = eg + e1;
    int32_t ve0 = (er + round) >> dzeta;
    int32_t ve1 = (eg + round) >> dzeta;
    int32_t ve2 = (eb + round) >> dzeta;
    img_even[0][x] = (uint16_t)((uint32_t)(ve0 < 0 ? 0 : (ve0 > m ? m : ve0)) << msb_shift);
    img_even[1][x] = (uint16_t)((uint32_t)(ve1 < 0 ? 0 : (ve1 > m ? m : ve1)) << msb_shift);
    img_even[2][x] = (uint16_t)((uint32_t)(ve2 < 0 ? 0 : (ve2 > m ? m : ve2)) << msb_shift);
}

#define IDWT_HV_RCT_COMP_AVX512(lf_v, hf_ptr_, hf1_raw_, prev_v, h0p, h1p, p0p, o2p, ea, da, eb, db, is_last, is_exact_end)      \
    do {                                                                                                                         \
        __m512i he_, em1_, ho_;                                                                                                  \
        if (all_dense || (hf_ptr_) != NULL) {                                                                                    \
            const __m512i hfn_ = (is_last)                                                                                       \
                ? ((is_exact_end) ? zero_v : _mm512_set1_epi32((int32_t)(hf_ptr_)[16]))                                          \
                : _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)((hf_ptr_) + 16)));                                   \
            const __m512i hf2_raw_ = _mm512_alignr_epi32(hfn_, (hf1_raw_), 1);                                                   \
            __m512i hf1_s_;                                                                                                      \
            if (shift_mode == 8) {                                                                                               \
                hf1_s_ = _mm512_slli_epi32((hf1_raw_), 8);                                                                       \
                he_ = _mm512_sub_epi32((lf_v), _mm512_slli_epi32(_mm512_add_epi32((hf1_raw_), hf2_raw_), 6));                    \
            }                                                                                                                    \
            else if (shift_mode == 0 || shift == 0) {                                                                            \
                hf1_s_ = (hf1_raw_);                                                                                             \
                he_ = _mm512_sub_epi32((lf_v),                                                                                   \
                                       _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32((hf1_raw_), hf2_raw_), two), 2));     \
            }                                                                                                                    \
            else if (shift >= 2) {                                                                                               \
                hf1_s_ = _mm512_slli_epi32((hf1_raw_), shift);                                                                   \
                he_ = _mm512_sub_epi32((lf_v), _mm512_slli_epi32(_mm512_add_epi32((hf1_raw_), hf2_raw_), shift_m2));             \
            }                                                                                                                    \
            else {                                                                                                               \
                hf1_s_ = _mm512_slli_epi32((hf1_raw_), 1);                                                                       \
                const __m512i hf2_s_ = _mm512_slli_epi32(hf2_raw_, 1);                                                           \
                he_ = _mm512_sub_epi32((lf_v), _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf1_s_, hf2_s_), two), 2));   \
            }                                                                                                                    \
            if (is_exact_end) {                                                                                                  \
                he_ = _mm512_permutexvar_epi32(dup14_idx, he_);                                                                  \
            }                                                                                                                    \
            em1_ = _mm512_alignr_epi32(he_, (prev_v), 15);                                                                       \
            ho_ = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(em1_, he_), 1), hf1_s_);                                   \
            if (!(is_last)) {                                                                                                    \
                (hf1_raw_) = hfn_;                                                                                               \
            }                                                                                                                    \
            (hf_ptr_) += 16;                                                                                                     \
        }                                                                                                                        \
        else {                                                                                                                   \
            he_ = (lf_v);                                                                                                        \
            if (is_exact_end) {                                                                                                  \
                he_ = _mm512_permutexvar_epi32(dup14_idx, he_);                                                                  \
            }                                                                                                                    \
            em1_ = _mm512_alignr_epi32(he_, (prev_v), 15);                                                                       \
            ho_ = _mm512_srai_epi32(_mm512_add_epi32(em1_, he_), 1);                                                             \
        }                                                                                                                        \
        (prev_v) = he_;                                                                                                          \
        const __m512i lfa_ = _mm512_permutex2var_epi32(em1_, interleave_lo, ho_);                                                \
        const __m512i lfb_ = _mm512_permutex2var_epi32(em1_, interleave_hi, ho_);                                                \
        if (all_dense || (h0p) != NULL) {                                                                                        \
            const __m512i hc_a_ = _mm512_loadu_si512((const void*)((h0p) + x));                                                  \
            (ea) = _mm512_sub_epi32(                                                                                             \
                lfa_,                                                                                                            \
                _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hc_a_, _mm512_loadu_si512((const void*)((h1p) + x))), two),  \
                                  2));                                                                                           \
            (da) = _mm512_add_epi32(                                                                                             \
                hc_a_, _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)((p0p) + x)), (ea)), 1));              \
            _mm512_storeu_si512((void*)((o2p) + x), (ea));                                                                       \
            const __m512i hc_b_ = _mm512_loadu_si512((const void*)((h0p) + x + 16));                                             \
            (eb) = _mm512_sub_epi32(                                                                                             \
                lfb_,                                                                                                            \
                _mm512_srai_epi32(                                                                                               \
                    _mm512_add_epi32(_mm512_add_epi32(hc_b_, _mm512_loadu_si512((const void*)((h1p) + x + 16))), two), 2));      \
            (db) = _mm512_add_epi32(                                                                                             \
                hc_b_, _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)((p0p) + x + 16)), (eb)), 1));         \
            _mm512_storeu_si512((void*)((o2p) + x + 16), (eb));                                                                  \
        }                                                                                                                        \
        else {                                                                                                                   \
            (ea) = lfa_;                                                                                                         \
            (da) = _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)((p0p) + x)), (ea)), 1);                   \
            _mm512_storeu_si512((void*)((o2p) + x), (ea));                                                                       \
            (eb) = lfb_;                                                                                                         \
            (db) = _mm512_srai_epi32(_mm512_add_epi32(_mm512_loadu_si512((const void*)((p0p) + x + 16)), (eb)), 1);              \
            _mm512_storeu_si512((void*)((o2p) + x + 16), (eb));                                                                  \
        }                                                                                                                        \
    } while (0)

#define IDWT_RCT_OUT_PAIR_8BIT_AVX512(a0, a1, a2, b0, b1, b2, dst0, dst1, dst2)                                        \
    do {                                                                                                               \
        const __m512i ga_ = _mm512_sub_epi32((a0), _mm512_srai_epi32(_mm512_add_epi32((a1), (a2)), 2));                \
        const __m512i ra_ = _mm512_add_epi32(ga_, (a2));                                                               \
        const __m512i ba_ = _mm512_add_epi32(ga_, (a1));                                                               \
        const __m512i gb_ = _mm512_sub_epi32((b0), _mm512_srai_epi32(_mm512_add_epi32((b1), (b2)), 2));                \
        const __m512i rb_ = _mm512_add_epi32(gb_, (b2));                                                               \
        const __m512i bb_ = _mm512_add_epi32(gb_, (b1));                                                               \
        const __m512i sra_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(ra_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(ra_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(ra_, round_v), (unsigned int)dzeta));                \
        const __m512i sga_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(ga_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(ga_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(ga_, round_v), (unsigned int)dzeta));                \
        const __m512i sba_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(ba_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(ba_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(ba_, round_v), (unsigned int)dzeta));                \
        const __m512i srb_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(rb_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(rb_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(rb_, round_v), (unsigned int)dzeta));                \
        const __m512i sgb_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(gb_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(gb_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(gb_, round_v), (unsigned int)dzeta));                \
        const __m512i sbb_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(bb_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(bb_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(bb_, round_v), (unsigned int)dzeta));                \
        const __m128i pr_a_ = _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(sra_, max_v), zero_v));           \
        const __m128i pg_a_ = _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(sga_, max_v), zero_v));           \
        const __m128i pb_a_ = _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(sba_, max_v), zero_v));           \
        const __m128i pr_b_ = _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(srb_, max_v), zero_v));           \
        const __m128i pg_b_ = _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(sgb_, max_v), zero_v));           \
        const __m128i pb_b_ = _mm512_cvtepi32_epi8(_mm512_max_epi32(_mm512_min_epi32(sbb_, max_v), zero_v));           \
        _mm256_storeu_si256((__m256i*)((dst0) + x), _mm256_inserti128_si256(_mm256_castsi128_si256(pr_a_), pr_b_, 1)); \
        _mm256_storeu_si256((__m256i*)((dst1) + x), _mm256_inserti128_si256(_mm256_castsi128_si256(pg_a_), pg_b_, 1)); \
        _mm256_storeu_si256((__m256i*)((dst2) + x), _mm256_inserti128_si256(_mm256_castsi128_si256(pb_a_), pb_b_, 1)); \
    } while (0)

#define IDWT_RCT_OUT_PAIR_16BIT_AVX512(a0, a1, a2, b0, b1, b2, dst0, dst1, dst2)                                       \
    do {                                                                                                               \
        const __m512i ga_ = _mm512_sub_epi32((a0), _mm512_srai_epi32(_mm512_add_epi32((a1), (a2)), 2));                \
        const __m512i ra_ = _mm512_add_epi32(ga_, (a2));                                                               \
        const __m512i ba_ = _mm512_add_epi32(ga_, (a1));                                                               \
        const __m512i gb_ = _mm512_sub_epi32((b0), _mm512_srai_epi32(_mm512_add_epi32((b1), (b2)), 2));                \
        const __m512i rb_ = _mm512_add_epi32(gb_, (b2));                                                               \
        const __m512i bb_ = _mm512_add_epi32(gb_, (b1));                                                               \
        const __m512i sra_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(ra_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(ra_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(ra_, round_v), (unsigned int)dzeta));                \
        const __m512i sga_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(ga_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(ga_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(ga_, round_v), (unsigned int)dzeta));                \
        const __m512i sba_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(ba_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(ba_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(ba_, round_v), (unsigned int)dzeta));                \
        const __m512i srb_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(rb_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(rb_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(rb_, round_v), (unsigned int)dzeta));                \
        const __m512i sgb_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(gb_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(gb_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(gb_, round_v), (unsigned int)dzeta));                \
        const __m512i sbb_ = dzeta_imm == 0                                                                            \
            ? _mm512_add_epi32(bb_, round_v)                                                                           \
            : (dzeta_imm > 0 ? _mm512_srai_epi32(_mm512_add_epi32(bb_, round_v), (unsigned int)dzeta_imm)              \
                             : _mm512_srai_epi32(_mm512_add_epi32(bb_, round_v), (unsigned int)dzeta));                \
        __m512i pr_ = _mm512_permutexvar_epi64(                                                                        \
            pack_perm, _mm512_packus_epi32(_mm512_min_epi32(sra_, max_v), _mm512_min_epi32(srb_, max_v)));             \
        __m512i pg_ = _mm512_permutexvar_epi64(                                                                        \
            pack_perm, _mm512_packus_epi32(_mm512_min_epi32(sga_, max_v), _mm512_min_epi32(sgb_, max_v)));             \
        __m512i pb_ = _mm512_permutexvar_epi64(                                                                        \
            pack_perm, _mm512_packus_epi32(_mm512_min_epi32(sba_, max_v), _mm512_min_epi32(sbb_, max_v)));             \
        if (has_msb) {                                                                                                 \
            pr_ = _mm512_slli_epi16(pr_, (unsigned int)msb_shift);                                                     \
            pg_ = _mm512_slli_epi16(pg_, (unsigned int)msb_shift);                                                     \
            pb_ = _mm512_slli_epi16(pb_, (unsigned int)msb_shift);                                                     \
        }                                                                                                              \
        _mm512_storeu_si512((void*)((dst0) + x), pr_);                                                                 \
        _mm512_storeu_si512((void*)((dst1) + x), pg_);                                                                 \
        _mm512_storeu_si512((void*)((dst2) + x), pb_);                                                                 \
    } while (0)

static SVT_ALWAYS_INLINE void idwt_hv_rct_out_8bit_loop_avx512(const int32_t* lf_p[3], const int16_t* hf_p[3],
                                                               const int32_t* in_hf0[3], const int32_t* in_hf1[3],
                                                               const int32_t* in_out0[3], int32_t* out2[3], uint8_t* img_odd[3],
                                                               uint8_t* img_even[3], __m512i prev_vec[3], int32_t simd_batch_512,
                                                               uint8_t shift, int32_t dzeta, __m512i round_v, __m512i max_v,
                                                               const int shift_mode, const int dzeta_imm, const int exact_even,
                                                               const int all_dense) {
    assert(simd_batch_512 > 0);
    const int32_t *lf0 = lf_p[0], *lf1 = lf_p[1], *lf2 = lf_p[2];
    const int16_t *hf0 = hf_p[0], *hf1 = hf_p[1], *hf2 = hf_p[2];
    const int32_t *h0_0 = in_hf0[0], *h0_1 = in_hf0[1], *h0_2 = in_hf0[2];
    const int32_t *h1_0 = in_hf1[0], *h1_1 = in_hf1[1], *h1_2 = in_hf1[2];
    const int32_t *p0_0 = in_out0[0], *p0_1 = in_out0[1], *p0_2 = in_out0[2];
    int32_t *o2_0 = out2[0], *o2_1 = out2[1], *o2_2 = out2[2];
    uint8_t *io0 = img_odd[0], *io1 = img_odd[1], *io2 = img_odd[2];
    uint8_t *ie0 = img_even[0], *ie1 = img_even[1], *ie2 = img_even[2];

    __m512i pv0 = prev_vec[0], pv1 = prev_vec[1], pv2 = prev_vec[2];
    const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
    const __m512i dup14_idx = _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 14);
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    const uint8_t shift_m2 = (uint8_t)(shift - 2u);

    __m512i hf1_raw0 = (all_dense || hf0) ? _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf0)) : zero_v;
    __m512i hf1_raw1 = (all_dense || hf1) ? _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf1)) : zero_v;
    __m512i hf1_raw2 = (all_dense || hf2) ? _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf2)) : zero_v;
    const int32_t main_iters = simd_batch_512 - 1;
    uint32_t x = 0;

    for (int32_t i = 0; i < main_iters; i++) {
        __m512i e0a, d0a, e0b, d0b, e1a, d1a, e1b, d1b, e2a, d2a, e2b, d2b;
        IDWT_HV_RCT_COMP_AVX512(
            _mm512_loadu_si512((const void*)(lf0 + 1)), hf0, hf1_raw0, pv0, h0_0, h1_0, p0_0, o2_0, e0a, d0a, e0b, d0b, 0, 0);
        IDWT_HV_RCT_COMP_AVX512(
            _mm512_loadu_si512((const void*)(lf1 + 1)), hf1, hf1_raw1, pv1, h0_1, h1_1, p0_1, o2_1, e1a, d1a, e1b, d1b, 0, 0);
        IDWT_HV_RCT_COMP_AVX512(
            _mm512_loadu_si512((const void*)(lf2 + 1)), hf2, hf1_raw2, pv2, h0_2, h1_2, p0_2, o2_2, e2a, d2a, e2b, d2b, 0, 0);

        IDWT_RCT_OUT_PAIR_8BIT_AVX512(d0a, d1a, d2a, d0b, d1b, d2b, io0, io1, io2);
        IDWT_RCT_OUT_PAIR_8BIT_AVX512(e0a, e1a, e2a, e0b, e1b, e2b, ie0, ie1, ie2);

        x += 32;
        lf0 += 16;
        lf1 += 16;
        lf2 += 16;
    }

    /* Peeled final vector iteration. */
    {
        __m512i e0a, d0a, e0b, d0b, e1a, d1a, e1b, d1b, e2a, d2a, e2b, d2b;
        const __m512i lfv0 = exact_even ? _mm512_maskz_loadu_epi32((__mmask16)0x7FFFu, lf0 + 1)
                                        : _mm512_loadu_si512((const void*)(lf0 + 1));
        IDWT_HV_RCT_COMP_AVX512(lfv0, hf0, hf1_raw0, pv0, h0_0, h1_0, p0_0, o2_0, e0a, d0a, e0b, d0b, 1, exact_even);

        const __m512i lfv1 = exact_even ? _mm512_maskz_loadu_epi32((__mmask16)0x7FFFu, lf1 + 1)
                                        : _mm512_loadu_si512((const void*)(lf1 + 1));
        IDWT_HV_RCT_COMP_AVX512(lfv1, hf1, hf1_raw1, pv1, h0_1, h1_1, p0_1, o2_1, e1a, d1a, e1b, d1b, 1, exact_even);

        const __m512i lfv2 = exact_even ? _mm512_maskz_loadu_epi32((__mmask16)0x7FFFu, lf2 + 1)
                                        : _mm512_loadu_si512((const void*)(lf2 + 1));
        IDWT_HV_RCT_COMP_AVX512(lfv2, hf2, hf1_raw2, pv2, h0_2, h1_2, p0_2, o2_2, e2a, d2a, e2b, d2b, 1, exact_even);

        IDWT_RCT_OUT_PAIR_8BIT_AVX512(d0a, d1a, d2a, d0b, d1b, d2b, io0, io1, io2);
        IDWT_RCT_OUT_PAIR_8BIT_AVX512(e0a, e1a, e2a, e0b, e1b, e2b, ie0, ie1, ie2);

        lf0 += 16;
        lf1 += 16;
        lf2 += 16;
    }

    lf_p[0] = lf0;
    lf_p[1] = lf1;
    lf_p[2] = lf2;
    hf_p[0] = hf0;
    hf_p[1] = hf1;
    hf_p[2] = hf2;
    prev_vec[0] = pv0;
    prev_vec[1] = pv1;
    prev_vec[2] = pv2;
}

static SVT_ALWAYS_INLINE void idwt_hv_rct_out_16bit_loop_avx512(const int32_t* lf_p[3], const int16_t* hf_p[3],
                                                                const int32_t* in_hf0[3], const int32_t* in_hf1[3],
                                                                const int32_t* in_out0[3], int32_t* out2[3], uint16_t* img_odd[3],
                                                                uint16_t* img_even[3], __m512i prev_vec[3],
                                                                int32_t simd_batch_512, uint8_t shift, int32_t dzeta,
                                                                __m512i round_v, __m512i max_v, int32_t msb_shift,
                                                                const int shift_mode, const int dzeta_imm, const int has_msb,
                                                                const int exact_even, const int all_dense) {
    assert(simd_batch_512 > 0);
    const int32_t *lf0 = lf_p[0], *lf1 = lf_p[1], *lf2 = lf_p[2];
    const int16_t *hf0 = hf_p[0], *hf1 = hf_p[1], *hf2 = hf_p[2];
    const int32_t *h0_0 = in_hf0[0], *h0_1 = in_hf0[1], *h0_2 = in_hf0[2];
    const int32_t *h1_0 = in_hf1[0], *h1_1 = in_hf1[1], *h1_2 = in_hf1[2];
    const int32_t *p0_0 = in_out0[0], *p0_1 = in_out0[1], *p0_2 = in_out0[2];
    int32_t *o2_0 = out2[0], *o2_1 = out2[1], *o2_2 = out2[2];
    uint16_t *io0 = img_odd[0], *io1 = img_odd[1], *io2 = img_odd[2];
    uint16_t *ie0 = img_even[0], *ie1 = img_even[1], *ie2 = img_even[2];

    __m512i pv0 = prev_vec[0], pv1 = prev_vec[1], pv2 = prev_vec[2];
    const __m512i interleave_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i interleave_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
    const __m512i pack_perm = _mm512_setr_epi64(0, 2, 4, 6, 1, 3, 5, 7);
    const __m512i dup14_idx = _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 14);
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i zero_v = _mm512_setzero_si512();
    const uint8_t shift_m2 = (uint8_t)(shift - 2u);

    __m512i hf1_raw0 = (all_dense || hf0) ? _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf0)) : zero_v;
    __m512i hf1_raw1 = (all_dense || hf1) ? _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf1)) : zero_v;
    __m512i hf1_raw2 = (all_dense || hf2) ? _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)hf2)) : zero_v;
    const int32_t main_iters = simd_batch_512 - 1;
    uint32_t x = 0;

    for (int32_t i = 0; i < main_iters; i++) {
        __m512i e0a, d0a, e0b, d0b, e1a, d1a, e1b, d1b, e2a, d2a, e2b, d2b;
        IDWT_HV_RCT_COMP_AVX512(
            _mm512_loadu_si512((const void*)(lf0 + 1)), hf0, hf1_raw0, pv0, h0_0, h1_0, p0_0, o2_0, e0a, d0a, e0b, d0b, 0, 0);
        IDWT_HV_RCT_COMP_AVX512(
            _mm512_loadu_si512((const void*)(lf1 + 1)), hf1, hf1_raw1, pv1, h0_1, h1_1, p0_1, o2_1, e1a, d1a, e1b, d1b, 0, 0);
        IDWT_HV_RCT_COMP_AVX512(
            _mm512_loadu_si512((const void*)(lf2 + 1)), hf2, hf1_raw2, pv2, h0_2, h1_2, p0_2, o2_2, e2a, d2a, e2b, d2b, 0, 0);

        IDWT_RCT_OUT_PAIR_16BIT_AVX512(d0a, d1a, d2a, d0b, d1b, d2b, io0, io1, io2);
        IDWT_RCT_OUT_PAIR_16BIT_AVX512(e0a, e1a, e2a, e0b, e1b, e2b, ie0, ie1, ie2);

        x += 32;
        lf0 += 16;
        lf1 += 16;
        lf2 += 16;
    }

    /* Peeled final vector iteration. */
    {
        __m512i e0a, d0a, e0b, d0b, e1a, d1a, e1b, d1b, e2a, d2a, e2b, d2b;
        const __m512i lfv0 = exact_even ? _mm512_maskz_loadu_epi32((__mmask16)0x7FFFu, lf0 + 1)
                                        : _mm512_loadu_si512((const void*)(lf0 + 1));
        IDWT_HV_RCT_COMP_AVX512(lfv0, hf0, hf1_raw0, pv0, h0_0, h1_0, p0_0, o2_0, e0a, d0a, e0b, d0b, 1, exact_even);

        const __m512i lfv1 = exact_even ? _mm512_maskz_loadu_epi32((__mmask16)0x7FFFu, lf1 + 1)
                                        : _mm512_loadu_si512((const void*)(lf1 + 1));
        IDWT_HV_RCT_COMP_AVX512(lfv1, hf1, hf1_raw1, pv1, h0_1, h1_1, p0_1, o2_1, e1a, d1a, e1b, d1b, 1, exact_even);

        const __m512i lfv2 = exact_even ? _mm512_maskz_loadu_epi32((__mmask16)0x7FFFu, lf2 + 1)
                                        : _mm512_loadu_si512((const void*)(lf2 + 1));
        IDWT_HV_RCT_COMP_AVX512(lfv2, hf2, hf1_raw2, pv2, h0_2, h1_2, p0_2, o2_2, e2a, d2a, e2b, d2b, 1, exact_even);

        IDWT_RCT_OUT_PAIR_16BIT_AVX512(d0a, d1a, d2a, d0b, d1b, d2b, io0, io1, io2);
        IDWT_RCT_OUT_PAIR_16BIT_AVX512(e0a, e1a, e2a, e0b, e1b, e2b, ie0, ie1, ie2);

        lf0 += 16;
        lf1 += 16;
        lf2 += 16;
    }

    lf_p[0] = lf0;
    lf_p[1] = lf1;
    lf_p[2] = lf2;
    hf_p[0] = hf0;
    hf_p[1] = hf1;
    hf_p[2] = hf2;
    prev_vec[0] = pv0;
    prev_vec[1] = pv1;
    prev_vec[2] = pv2;
}
#undef IDWT_HV_RCT_COMP_AVX512
#undef IDWT_RCT_OUT_PAIR_8BIT_AVX512
#undef IDWT_RCT_OUT_PAIR_16BIT_AVX512

static IDWT_NOINLINE void idwt_hv_rct_out_8bit_cold_avx512(const int32_t* lf_p[3], const int16_t* hf_p[3],
                                                           const int32_t* in_hf0[3], const int32_t* in_hf1[3],
                                                           const int32_t* in_out0[3], int32_t* out2[3], uint8_t* img_odd[3],
                                                           uint8_t* img_even[3], int32_t prev_even[3], __m512i prev_vec[3],
                                                           uint32_t len, uint8_t shift, int32_t dzeta, int32_t round, int32_t m,
                                                           __m512i round_v, __m512i max_v) {
    if ((len & 31u) == 0 && len >= 32u && shift == 0 && dzeta == 0) {
        const int32_t vec_iters = (int32_t)(len >> 5);
        idwt_hv_rct_out_8bit_loop_avx512(
            lf_p, hf_p, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, prev_vec, vec_iters, 0, 0, round_v, max_v, 0, 0, 1, 0);
        return;
    }

    const int32_t simd_batch_512 = (int32_t)((len - 2u) / 32u);
    if (simd_batch_512 > 0) {
        idwt_hv_rct_out_8bit_loop_avx512(lf_p,
                                         hf_p,
                                         in_hf0,
                                         in_hf1,
                                         in_out0,
                                         out2,
                                         img_odd,
                                         img_even,
                                         prev_vec,
                                         simd_batch_512,
                                         shift,
                                         dzeta,
                                         round_v,
                                         max_v,
                                         -1,
                                         -1,
                                         0,
                                         0);
        for (uint32_t c = 0; c < 3; c++) {
            prev_even[c] = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec[c], 3), 3);
        }
    }

    uint32_t x = (uint32_t)simd_batch_512 * 32u;
    idwt_vert_rct_out_scalar_8bit_avx512(prev_even, x, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    for (; x + 3 < len; x += 2) {
        int32_t odd_val[3], next_even[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            const int32_t h1 = hf_p[c] ? LSHIFT32(hf_p[c][1], shift) : 0;
            next_even[c] = lf_p[c][1] - ((h0 + h1 + 2) >> 2);
            odd_val[c] = h0 + ((prev_even[c] + next_even[c]) >> 1);
            prev_even[c] = next_even[c];
            lf_p[c]++;
            if (hf_p[c]) {
                hf_p[c]++;
            }
        }
        idwt_vert_rct_out_scalar_8bit_avx512(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        idwt_vert_rct_out_scalar_8bit_avx512(next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
    if (len & 1u) {
        int32_t odd_val[3], next_even[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            next_even[c] = lf_p[c][1] - ((h0 + 1) >> 1);
            odd_val[c] = h0 + ((prev_even[c] + next_even[c]) >> 1);
        }
        idwt_vert_rct_out_scalar_8bit_avx512(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        idwt_vert_rct_out_scalar_8bit_avx512(next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
    else {
        int32_t odd_val[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            odd_val[c] = h0 + prev_even[c];
        }
        idwt_vert_rct_out_scalar_8bit_avx512(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
}

void idwt_horiz_lf32_hf16_vert_rct_output_8bit_avx512(const int32_t* in_lf[3], const int16_t* in_hf[3], const int32_t* in_hf0[3],
                                                      const int32_t* in_hf1[3], const int32_t* in_out0[3], int32_t* out2[3],
                                                      uint8_t* img_odd[3], uint8_t* img_even[3], uint32_t len, uint8_t shift,
                                                      uint32_t bw, uint32_t depth) {
    assert(len >= 2);
    const int32_t dzeta = (int32_t)(bw - depth);
    const int32_t round = (int32_t)(((1u << bw) >> 1) + ((1u << dzeta) >> 1));
    const int32_t m = (1 << depth) - 1;
    const __m512i round_v = _mm512_set1_epi32(round);
    const __m512i max_v = _mm512_set1_epi32(m);

    const int32_t* lf_p[3] = {in_lf[0], in_lf[1], in_lf[2]};
    const int16_t* hf_p[3] = {in_hf[0], in_hf[1], in_hf[2]};
    int32_t prev_even[3];
    __m512i prev_vec[3];
    for (uint32_t c = 0; c < 3; c++) {
        assert((in_hf0[c] == NULL) == (in_hf1[c] == NULL));
        prev_even[c] = hf_p[c] ? (lf_p[c][0] - (((LSHIFT32(hf_p[c][0], shift)) + 1) >> 1)) : lf_p[c][0];
        prev_vec[c] = _mm512_set1_epi32(prev_even[c]);
    }

    if ((len & 31u) == 0 && len >= 32u && shift == 8 && dzeta == 12) {
        const int32_t vec_iters = (int32_t)(len >> 5);
        const int all_dense = (hf_p[0] && hf_p[1] && hf_p[2] && in_hf0[0] && in_hf0[1] && in_hf0[2]);
        if (all_dense) {
            idwt_hv_rct_out_8bit_loop_avx512(lf_p,
                                             hf_p,
                                             in_hf0,
                                             in_hf1,
                                             in_out0,
                                             out2,
                                             img_odd,
                                             img_even,
                                             prev_vec,
                                             vec_iters,
                                             8,
                                             12,
                                             round_v,
                                             max_v,
                                             8,
                                             12,
                                             1,
                                             1);
        }
        else {
            idwt_hv_rct_out_8bit_loop_avx512(lf_p,
                                             hf_p,
                                             in_hf0,
                                             in_hf1,
                                             in_out0,
                                             out2,
                                             img_odd,
                                             img_even,
                                             prev_vec,
                                             vec_iters,
                                             8,
                                             12,
                                             round_v,
                                             max_v,
                                             8,
                                             12,
                                             1,
                                             0);
        }
        return;
    }

    idwt_hv_rct_out_8bit_cold_avx512(lf_p,
                                     hf_p,
                                     in_hf0,
                                     in_hf1,
                                     in_out0,
                                     out2,
                                     img_odd,
                                     img_even,
                                     prev_even,
                                     prev_vec,
                                     len,
                                     shift,
                                     dzeta,
                                     round,
                                     m,
                                     round_v,
                                     max_v);
}

static IDWT_NOINLINE void idwt_hv_rct_out_16bit_cold_avx512(const int32_t* lf_p[3], const int16_t* hf_p[3],
                                                            const int32_t* in_hf0[3], const int32_t* in_hf1[3],
                                                            const int32_t* in_out0[3], int32_t* out2[3], uint16_t* img_odd[3],
                                                            uint16_t* img_even[3], int32_t prev_even[3], __m512i prev_vec[3],
                                                            uint32_t len, uint8_t shift, int32_t dzeta, int32_t round, int32_t m,
                                                            int32_t msb_shift, __m512i round_v, __m512i max_v) {
    if ((len & 31u) == 0 && len >= 32u && !msb_shift && shift == 0 && dzeta == 0) {
        const int32_t vec_iters = (int32_t)(len >> 5);
        idwt_hv_rct_out_16bit_loop_avx512(lf_p,
                                          hf_p,
                                          in_hf0,
                                          in_hf1,
                                          in_out0,
                                          out2,
                                          img_odd,
                                          img_even,
                                          prev_vec,
                                          vec_iters,
                                          0,
                                          0,
                                          round_v,
                                          max_v,
                                          0,
                                          0,
                                          0,
                                          0,
                                          1,
                                          0);
        return;
    }

    const int32_t simd_batch_512 = (int32_t)((len - 2u) / 32u);
    if (simd_batch_512 > 0) {
        idwt_hv_rct_out_16bit_loop_avx512(lf_p,
                                          hf_p,
                                          in_hf0,
                                          in_hf1,
                                          in_out0,
                                          out2,
                                          img_odd,
                                          img_even,
                                          prev_vec,
                                          simd_batch_512,
                                          shift,
                                          dzeta,
                                          round_v,
                                          max_v,
                                          msb_shift,
                                          -1,
                                          -1,
                                          msb_shift != 0,
                                          0,
                                          0);
        for (uint32_t c = 0; c < 3; c++) {
            prev_even[c] = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_vec[c], 3), 3);
        }
    }

    uint32_t x = (uint32_t)simd_batch_512 * 32u;
    idwt_vert_rct_out_scalar_16bit_avx512(
        prev_even, x, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    for (; x + 3 < len; x += 2) {
        int32_t odd_val[3], next_even[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            const int32_t h1 = hf_p[c] ? LSHIFT32(hf_p[c][1], shift) : 0;
            next_even[c] = lf_p[c][1] - ((h0 + h1 + 2) >> 2);
            odd_val[c] = h0 + ((prev_even[c] + next_even[c]) >> 1);
            prev_even[c] = next_even[c];
            lf_p[c]++;
            if (hf_p[c]) {
                hf_p[c]++;
            }
        }
        idwt_vert_rct_out_scalar_16bit_avx512(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        idwt_vert_rct_out_scalar_16bit_avx512(
            next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
    if (len & 1u) {
        int32_t odd_val[3], next_even[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            next_even[c] = lf_p[c][1] - ((h0 + 1) >> 1);
            odd_val[c] = h0 + ((prev_even[c] + next_even[c]) >> 1);
        }
        idwt_vert_rct_out_scalar_16bit_avx512(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        idwt_vert_rct_out_scalar_16bit_avx512(
            next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
    else {
        int32_t odd_val[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            odd_val[c] = h0 + prev_even[c];
        }
        idwt_vert_rct_out_scalar_16bit_avx512(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
}

void idwt_horiz_lf32_hf16_vert_rct_output_16bit_avx512(const int32_t* in_lf[3], const int16_t* in_hf[3], const int32_t* in_hf0[3],
                                                       const int32_t* in_hf1[3], const int32_t* in_out0[3], int32_t* out2[3],
                                                       uint16_t* img_odd[3], uint16_t* img_even[3], uint32_t len, uint8_t shift,
                                                       uint32_t bw, uint32_t depth, uint8_t msb_aligned) {
    assert(len >= 2);
    const int32_t dzeta = (int32_t)(bw - depth);
    const int32_t round = (int32_t)(((1u << bw) >> 1) + ((1u << dzeta) >> 1));
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = msb_aligned ? (int32_t)(16u - depth) : 0;
    const __m512i round_v = _mm512_set1_epi32(round);
    const __m512i max_v = _mm512_set1_epi32(m);

    const int32_t* lf_p[3] = {in_lf[0], in_lf[1], in_lf[2]};
    const int16_t* hf_p[3] = {in_hf[0], in_hf[1], in_hf[2]};
    int32_t prev_even[3];
    __m512i prev_vec[3];
    for (uint32_t c = 0; c < 3; c++) {
        assert((in_hf0[c] == NULL) == (in_hf1[c] == NULL));
        prev_even[c] = hf_p[c] ? (lf_p[c][0] - (((LSHIFT32(hf_p[c][0], shift)) + 1) >> 1)) : lf_p[c][0];
        prev_vec[c] = _mm512_set1_epi32(prev_even[c]);
    }

    if ((len & 31u) == 0 && len >= 32u && !msb_shift && shift == 8 && dzeta == 10) {
        const int32_t vec_iters = (int32_t)(len >> 5);
        const int all_dense = (hf_p[0] && hf_p[1] && hf_p[2] && in_hf0[0] && in_hf0[1] && in_hf0[2]);
        if (all_dense) {
            idwt_hv_rct_out_16bit_loop_avx512(lf_p,
                                              hf_p,
                                              in_hf0,
                                              in_hf1,
                                              in_out0,
                                              out2,
                                              img_odd,
                                              img_even,
                                              prev_vec,
                                              vec_iters,
                                              8,
                                              10,
                                              round_v,
                                              max_v,
                                              0,
                                              8,
                                              10,
                                              0,
                                              1,
                                              1);
        }
        else {
            idwt_hv_rct_out_16bit_loop_avx512(lf_p,
                                              hf_p,
                                              in_hf0,
                                              in_hf1,
                                              in_out0,
                                              out2,
                                              img_odd,
                                              img_even,
                                              prev_vec,
                                              vec_iters,
                                              8,
                                              10,
                                              round_v,
                                              max_v,
                                              0,
                                              8,
                                              10,
                                              0,
                                              1,
                                              0);
        }
        return;
    }

    idwt_hv_rct_out_16bit_cold_avx512(lf_p,
                                      hf_p,
                                      in_hf0,
                                      in_hf1,
                                      in_out0,
                                      out2,
                                      img_odd,
                                      img_even,
                                      prev_even,
                                      prev_vec,
                                      len,
                                      shift,
                                      dzeta,
                                      round,
                                      m,
                                      msb_shift,
                                      round_v,
                                      max_v);
}
