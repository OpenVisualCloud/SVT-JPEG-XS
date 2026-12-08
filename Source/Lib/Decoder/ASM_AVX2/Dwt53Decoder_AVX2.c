/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "Dwt53Decoder_AVX2.h"
#include <immintrin.h>
#include <string.h>
#include "Definitions.h"
#include "Idwt.h"

/* Interleave 8 even and 8 odd 32-bit samples into 16 contiguous int32_t outputs using two
 * full 32-byte stores (replacing four 16-byte stores). */
static SVT_ALWAYS_INLINE void idwt_horiz_store16_avx2(int32_t *out_ptr, __m256i even_m1, __m256i odd) {
    const __m256i unpack1 = _mm256_unpacklo_epi32(even_m1, odd);
    const __m256i unpack2 = _mm256_unpackhi_epi32(even_m1, odd);
    _mm256_storeu_si256((__m256i *)(out_ptr + 0), _mm256_permute2x128_si256(unpack1, unpack2, 0x20));
    _mm256_storeu_si256((__m256i *)(out_ptr + 8), _mm256_permute2x128_si256(unpack1, unpack2, 0x31));
}

/* Compile-time shift_mode specialization removes 2-uop variable-XMM vpslld from the common
 * Fq=8 (lossy) and Fq=0 (lossless) paths:
 *   shift_mode == 8 : Fq == 8 (immediate << 8 and << 6)
 *   shift_mode == 0 : Fq == 0 (no left shift; keep (+2) >> 2 rounding)
 *   shift_mode == 2 : Fq >= 2 (generic non-8; uses algebraic identity below)
 *   shift_mode == 1 : Fq == 1 (immediate << 1 and (+2) >> 2 rounding)
 * Algebraic identity for s >= 2: both hf1<<s and hf2<<s are multiples of 4, so the +2 rounding
 * term never carries into bit 2 and ((hf1<<s + hf2<<s) + 2) >> 2 == (hf1 + hf2) << (s - 2). */
static SVT_ALWAYS_INLINE void idwt_horiz_lf32_hf16_loop_avx2(const int32_t **lf_p, const int16_t **hf_p, int32_t **out_p,
                                                             __m256i *prev_vec_p, int32_t simd_batch, uint8_t shift,
                                                             const int shift_mode) {
    const int32_t *lf_ptr = *lf_p;
    const int16_t *hf_ptr = *hf_p;
    int32_t *out_ptr = *out_p;
    __m256i prev_vec = *prev_vec_p;
    const __m256i two = _mm256_set1_epi32(2);
    const uint8_t shift_m2 = (uint8_t)(shift - 2);

    for (int32_t i = 0; i < simd_batch; i++) {
        const __m256i lf_avx2 = _mm256_loadu_si256((const __m256i *)(lf_ptr + 1));
        const __m256i hf1_raw = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(hf_ptr)));
        const __m256i hf2_raw = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(hf_ptr + 1)));
        __m256i hf1_avx2;
        __m256i even;
        if (shift_mode == 8) {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 8);
            even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0) {
            hf1_avx2 = hf1_raw;
            even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift_mode == 2) {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, shift);
            even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 1);
            const __m256i hf2_avx2 = _mm256_slli_epi32(hf2_raw, 1);
            even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_avx2, hf2_avx2), two), 2));
        }
        const __m256i shifted = _mm256_permute2x128_si256(prev_vec, even, 0x21);
        const __m256i even_m1 = _mm256_alignr_epi8(even, shifted, 12);
        const __m256i odd = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(even_m1, even), 1), hf1_avx2);
        idwt_horiz_store16_avx2(out_ptr, even_m1, odd);

        prev_vec = even;
        out_ptr += 16;
        lf_ptr += 8;
        hf_ptr += 8;
    }

    *lf_p = lf_ptr;
    *hf_p = hf_ptr;
    *out_p = out_ptr;
    *prev_vec_p = prev_vec;
}

void idwt_horizontal_line_lf32_hf16_avx2(const int32_t *lf_ptr, const int16_t *hf_ptr, int32_t *out_ptr, uint32_t len,
                                         uint8_t shift) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    if (!hf_ptr) {
        int32_t prev_even = lf_ptr[0];
        __m256i prev_vec = _mm256_set1_epi32(prev_even);
        int32_t simd_batch = (int32_t)((len - 2) / 16);
        for (int32_t i = 0; i < simd_batch; i++) {
            const __m256i even = _mm256_loadu_si256((const __m256i *)(lf_ptr + 1));
            const __m256i shifted = _mm256_permute2x128_si256(prev_vec, even, 0x21);
            const __m256i even_m1 = _mm256_alignr_epi8(even, shifted, 12);
            const __m256i odd = _mm256_srai_epi32(_mm256_add_epi32(even_m1, even), 1);
            idwt_horiz_store16_avx2(out_ptr, even_m1, odd);
            prev_vec = even;
            out_ptr += 16;
            lf_ptr += 8;
        }
        prev_even = _mm256_extract_epi32(prev_vec, 7);
        out_ptr[0] = prev_even;
        for (uint32_t i = (uint32_t)simd_batch * 16u + 1u; i + 2 < len; i += 2) {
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
    __m256i prev_vec = _mm256_set1_epi32(prev_even);

    int32_t simd_batch = (len - 2) / 16;

    if (shift == 8) {
        idwt_horiz_lf32_hf16_loop_avx2(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch, 8, 8);
    }
    else if (shift == 0) {
        idwt_horiz_lf32_hf16_loop_avx2(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch, 0, 0);
    }
    else if (shift >= 2) {
        idwt_horiz_lf32_hf16_loop_avx2(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch, shift, 2);
    }
    else {
        idwt_horiz_lf32_hf16_loop_avx2(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch, 1, 1);
    }
    if ((len & 15u) == 0 && len >= 16u) {
        const __m256i mask7 = _mm256_setr_epi32(-1, -1, -1, -1, -1, -1, -1, 0);
        const __m256i dup6_idx = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 6);
        const __m256i two = _mm256_set1_epi32(2);
        const __m256i lf_avx2 = _mm256_maskload_epi32(lf_ptr + 1, mask7);
        const __m128i hf1_s16 = _mm_loadu_si128((const __m128i *)hf_ptr);
        const __m256i hf1_raw = _mm256_cvtepi16_epi32(hf1_s16);
        const __m256i hf2_raw = _mm256_cvtepi16_epi32(_mm_srli_si128(hf1_s16, 2));
        __m256i hf1_avx2;
        __m256i even;
        if (shift == 8) {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 8);
            even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift == 0) {
            hf1_avx2 = hf1_raw;
            even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift >= 2) {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, shift);
            even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), (int)(shift - 2u)));
        }
        else {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 1);
            const __m256i hf2_avx2 = _mm256_slli_epi32(hf2_raw, 1);
            even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_avx2, hf2_avx2), two), 2));
        }
        /* Mirror final even lane so (even + even) >> 1 == even (valid for |even| < 2^30; JPEG-XS caps |even| < 2^26). */
        even = _mm256_permutevar8x32_epi32(even, dup6_idx);
        const __m256i shifted = _mm256_permute2x128_si256(prev_vec, even, 0x21);
        const __m256i even_m1 = _mm256_alignr_epi8(even, shifted, 12);
        const __m256i odd = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(even_m1, even), 1), hf1_avx2);
        idwt_horiz_store16_avx2(out_ptr, even_m1, odd);
        return;
    }
    prev_even = _mm256_extract_epi32(prev_vec, 7);
    out_ptr[0] = prev_even;
    for (uint32_t i = simd_batch * 16 + 1; i < (len - 2); i += 2) {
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

static SVT_ALWAYS_INLINE void idwt_horiz_lf16_hf16_loop_avx2(const int16_t **lf_p, const int16_t **hf_p, int32_t **out_p,
                                                             __m256i *prev_vec_p, int32_t simd_batch, uint8_t shift,
                                                             const int shift_mode) {
    const int16_t *lf_ptr = *lf_p;
    const int16_t *hf_ptr = *hf_p;
    int32_t *out_ptr = *out_p;
    __m256i prev_vec = *prev_vec_p;
    const __m256i two = _mm256_set1_epi32(2);
    const uint8_t shift_m2 = (uint8_t)(shift - 2);

    for (int32_t i = 0; i < simd_batch; i++) {
        const __m256i lf_raw = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(lf_ptr + 1)));
        const __m256i hf1_raw = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(hf_ptr)));
        const __m256i hf2_raw = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(hf_ptr + 1)));
        __m256i hf1_avx2;
        __m256i even;
        if (shift_mode == 8) {
            const __m256i lf_avx2 = _mm256_slli_epi32(lf_raw, 8);
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 8);
            even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0) {
            hf1_avx2 = hf1_raw;
            even = _mm256_sub_epi32(lf_raw, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift_mode == 2) {
            const __m256i lf_avx2 = _mm256_slli_epi32(lf_raw, shift);
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, shift);
            even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            const __m256i lf_avx2 = _mm256_slli_epi32(lf_raw, 1);
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 1);
            const __m256i hf2_avx2 = _mm256_slli_epi32(hf2_raw, 1);
            even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_avx2, hf2_avx2), two), 2));
        }
        const __m256i shifted = _mm256_permute2x128_si256(prev_vec, even, 0x21);
        const __m256i even_m1 = _mm256_alignr_epi8(even, shifted, 12);
        const __m256i odd = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(even_m1, even), 1), hf1_avx2);
        idwt_horiz_store16_avx2(out_ptr, even_m1, odd);

        prev_vec = even;
        out_ptr += 16;
        lf_ptr += 8;
        hf_ptr += 8;
    }

    *lf_p = lf_ptr;
    *hf_p = hf_ptr;
    *out_p = out_ptr;
    *prev_vec_p = prev_vec;
}

void idwt_horizontal_line_lf16_hf16_avx2(const int16_t *lf_ptr, const int16_t *hf_ptr, int32_t *out_ptr, uint32_t len,
                                         uint8_t shift) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    if (!hf_ptr) {
        int32_t prev_even = LSHIFT32(lf_ptr[0], shift);
        __m256i prev_vec = _mm256_set1_epi32(prev_even);
        const int32_t simd_batch = (int32_t)((len - 2u) / 16u);
        if (shift == 8) {
            for (int32_t i = 0; i < simd_batch; i++) {
                const __m256i even = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(lf_ptr + 1))), 8);
                const __m256i shifted = _mm256_permute2x128_si256(prev_vec, even, 0x21);
                const __m256i even_m1 = _mm256_alignr_epi8(even, shifted, 12);
                const __m256i odd = _mm256_srai_epi32(_mm256_add_epi32(even_m1, even), 1);
                idwt_horiz_store16_avx2(out_ptr, even_m1, odd);
                prev_vec = even;
                out_ptr += 16;
                lf_ptr += 8;
            }
        }
        else if (shift == 0) {
            for (int32_t i = 0; i < simd_batch; i++) {
                const __m256i even = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(lf_ptr + 1)));
                const __m256i shifted = _mm256_permute2x128_si256(prev_vec, even, 0x21);
                const __m256i even_m1 = _mm256_alignr_epi8(even, shifted, 12);
                const __m256i odd = _mm256_srai_epi32(_mm256_add_epi32(even_m1, even), 1);
                idwt_horiz_store16_avx2(out_ptr, even_m1, odd);
                prev_vec = even;
                out_ptr += 16;
                lf_ptr += 8;
            }
        }
        else {
            for (int32_t i = 0; i < simd_batch; i++) {
                const __m256i even =
                    _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(lf_ptr + 1))), shift);
                const __m256i shifted = _mm256_permute2x128_si256(prev_vec, even, 0x21);
                const __m256i even_m1 = _mm256_alignr_epi8(even, shifted, 12);
                const __m256i odd = _mm256_srai_epi32(_mm256_add_epi32(even_m1, even), 1);
                idwt_horiz_store16_avx2(out_ptr, even_m1, odd);
                prev_vec = even;
                out_ptr += 16;
                lf_ptr += 8;
            }
        }
        prev_even = _mm256_extract_epi32(prev_vec, 7);
        out_ptr[0] = prev_even;
        for (uint32_t i = (uint32_t)simd_batch * 16u + 1u; i + 2 < len; i += 2) {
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
    __m256i prev_vec = _mm256_set1_epi32(prev_even);

    int32_t simd_batch = (len - 2) / 16;

    if (shift == 8) {
        idwt_horiz_lf16_hf16_loop_avx2(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch, 8, 8);
    }
    else if (shift == 0) {
        idwt_horiz_lf16_hf16_loop_avx2(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch, 0, 0);
    }
    else if (shift >= 2) {
        idwt_horiz_lf16_hf16_loop_avx2(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch, shift, 2);
    }
    else {
        idwt_horiz_lf16_hf16_loop_avx2(&lf_ptr, &hf_ptr, &out_ptr, &prev_vec, simd_batch, 1, 1);
    }
    if ((len & 15u) == 0 && len >= 16u) {
        const __m256i dup6_idx = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 6);
        const __m256i two = _mm256_set1_epi32(2);
        const __m128i lf_s16 = _mm_loadu_si128((const __m128i *)lf_ptr);
        const __m128i hf1_s16 = _mm_loadu_si128((const __m128i *)hf_ptr);
        const __m256i lf_raw = _mm256_cvtepi16_epi32(_mm_srli_si128(lf_s16, 2));
        const __m256i hf1_raw = _mm256_cvtepi16_epi32(hf1_s16);
        const __m256i hf2_raw = _mm256_cvtepi16_epi32(_mm_srli_si128(hf1_s16, 2));
        __m256i hf1_avx2;
        __m256i even;
        if (shift == 8) {
            const __m256i lf_avx2 = _mm256_slli_epi32(lf_raw, 8);
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 8);
            even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift == 0) {
            hf1_avx2 = hf1_raw;
            even = _mm256_sub_epi32(lf_raw, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift >= 2) {
            const __m256i lf_avx2 = _mm256_slli_epi32(lf_raw, shift);
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, shift);
            even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), (int)(shift - 2u)));
        }
        else {
            const __m256i lf_avx2 = _mm256_slli_epi32(lf_raw, 1);
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 1);
            const __m256i hf2_avx2 = _mm256_slli_epi32(hf2_raw, 1);
            even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_avx2, hf2_avx2), two), 2));
        }
        /* Mirror final even lane so (even + even) >> 1 == even (valid for |even| < 2^30; JPEG-XS caps |even| < 2^26). */
        even = _mm256_permutevar8x32_epi32(even, dup6_idx);
        const __m256i shifted = _mm256_permute2x128_si256(prev_vec, even, 0x21);
        const __m256i even_m1 = _mm256_alignr_epi8(even, shifted, 12);
        const __m256i odd = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(even_m1, even), 1), hf1_avx2);
        idwt_horiz_store16_avx2(out_ptr, even_m1, odd);
        return;
    }
    prev_even = _mm256_extract_epi32(prev_vec, 7);
    out_ptr[0] = prev_even;
    for (uint32_t i = simd_batch * 16 + 1; i < (len - 2); i += 2) {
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

void idwt_vertical_line_avx2(const int32_t *in_lf, const int32_t *in_hf0, const int32_t *in_hf1, int32_t *out[4], uint32_t len,
                             int32_t first_precinct, int32_t last_precinct, int32_t height) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    uint32_t i = 0;
    uint32_t simd_batch = len / 8;
    uint32_t simd_leftover = len % 8;
    const __m256i one = _mm256_set1_epi32(1);
    const __m256i two = _mm256_set1_epi32(2);

    //Corner case: height is equal to 2
    if (height == 2) {
        int32_t *out_2 = out[2];
        int32_t *out_3 = out[3];
        for (; i < simd_batch; i++) {
            __m256i lf = _mm256_loadu_si256((__m256i *)in_lf);
            __m256i hf1 = _mm256_loadu_si256((__m256i *)in_hf1);

            //out_2[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            __m256i out2 = _mm256_add_epi32(hf1, one);
            out2 = _mm256_srai_epi32(out2, 1);
            out2 = _mm256_sub_epi32(lf, out2);

            //out_3[0] = in_hf1[0] + (out_2[0]);
            __m256i out3 = _mm256_add_epi32(hf1, out2);

            _mm256_storeu_si256((__m256i *)out_2, out2);
            _mm256_storeu_si256((__m256i *)out_3, out3);
            out_2 += 8;
            out_3 += 8;
            in_lf += 8;
            in_hf1 += 8;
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
        int32_t *out_2 = out[2];
        for (; i < simd_batch; i++) {
            __m256i lf = _mm256_loadu_si256((__m256i *)in_lf);
            __m256i hf1 = _mm256_loadu_si256((__m256i *)in_hf1);

            //out_2[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            __m256i out2 = _mm256_add_epi32(hf1, one);
            out2 = _mm256_srai_epi32(out2, 1);
            out2 = _mm256_sub_epi32(lf, out2);

            _mm256_storeu_si256((__m256i *)out_2, out2);
            out_2 += 8;
            in_lf += 8;
            in_hf1 += 8;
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
        int32_t *out_0 = out[0];
        int32_t *out_1 = out[1];
        int32_t *out_2 = out[2];
        for (; i < simd_batch; i++) {
            __m256i lf = _mm256_loadu_si256((__m256i *)in_lf);
            __m256i hf0 = _mm256_loadu_si256((__m256i *)in_hf0);

            //out_2[0] = in_lf[0] - ((in_hf0[0] + 1) >> 1);
            __m256i out2 = _mm256_add_epi32(hf0, one);
            out2 = _mm256_srai_epi32(out2, 1);
            out2 = _mm256_sub_epi32(lf, out2);

            //out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
            __m256i out0 = _mm256_loadu_si256((__m256i *)out_0);
            __m256i out1 = _mm256_add_epi32(out0, out2);
            out1 = _mm256_srai_epi32(out1, 1);
            out1 = _mm256_add_epi32(out1, hf0);

            _mm256_storeu_si256((__m256i *)out_2, out2);
            _mm256_storeu_si256((__m256i *)out_1, out1);
            out_0 += 8;
            out_1 += 8;
            out_2 += 8;
            in_lf += 8;
            in_hf0 += 8;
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
        int32_t *out_0 = out[0];
        int32_t *out_1 = out[1];
        int32_t *out_2 = out[2];
        int32_t *out_3 = out[3];
        for (; i < simd_batch; i++) {
            __m256i lf = _mm256_loadu_si256((__m256i *)in_lf);
            __m256i hf0 = _mm256_loadu_si256((__m256i *)in_hf0);
            __m256i hf1 = _mm256_loadu_si256((__m256i *)in_hf1);

            //out_2[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
            __m256i out2 = _mm256_add_epi32(hf0, hf1);
            out2 = _mm256_add_epi32(out2, two);
            out2 = _mm256_srai_epi32(out2, 2);
            out2 = _mm256_sub_epi32(lf, out2);

            //out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
            __m256i out0 = _mm256_loadu_si256((__m256i *)out_0);
            __m256i out1 = _mm256_add_epi32(out0, out2);
            out1 = _mm256_srai_epi32(out1, 1);
            out1 = _mm256_add_epi32(out1, hf0);

            //out_3[0] = in_hf1[0] + (out_2[0]);
            __m256i out3 = _mm256_add_epi32(hf1, out2);

            _mm256_storeu_si256((__m256i *)out_2, out2);
            _mm256_storeu_si256((__m256i *)out_1, out1);
            _mm256_storeu_si256((__m256i *)out_3, out3);

            out_0 += 8;
            out_1 += 8;
            out_2 += 8;
            out_3 += 8;
            in_lf += 8;
            in_hf0 += 8;
            in_hf1 += 8;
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
    int32_t *out_0 = out[0];
    int32_t *out_1 = out[1];
    int32_t *out_2 = out[2];
    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    if (!in_hf0 || !in_hf1) {
        for (; i < simd_batch; i++) {
            __m256i lf = _mm256_loadu_si256((const __m256i *)in_lf);
            __m256i out0 = _mm256_loadu_si256((const __m256i *)out_0);
            __m256i out1 = _mm256_srai_epi32(_mm256_add_epi32(out0, lf), 1);
            _mm256_storeu_si256((__m256i *)out_2, lf);
            _mm256_storeu_si256((__m256i *)out_1, out1);
            out_0 += 8;
            out_1 += 8;
            out_2 += 8;
            in_lf += 8;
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
        __m256i lf = _mm256_loadu_si256((__m256i *)in_lf);
        __m256i hf0 = _mm256_loadu_si256((__m256i *)in_hf0);
        __m256i hf1 = _mm256_loadu_si256((__m256i *)in_hf1);

        //out_2[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
        __m256i out2 = _mm256_add_epi32(hf0, hf1);
        out2 = _mm256_add_epi32(out2, two);
        out2 = _mm256_srai_epi32(out2, 2);
        out2 = _mm256_sub_epi32(lf, out2);

        //out_1[0] = in_hf0[0] + ((out_0[0] + out_2[0]) >> 1);
        __m256i out0 = _mm256_loadu_si256((__m256i *)out_0);
        __m256i out1 = _mm256_add_epi32(out0, out2);
        out1 = _mm256_srai_epi32(out1, 1);
        out1 = _mm256_add_epi32(out1, hf0);

        _mm256_storeu_si256((__m256i *)out_2, out2);
        _mm256_storeu_si256((__m256i *)out_1, out1);

        out_0 += 8;
        out_1 += 8;
        out_2 += 8;
        in_lf += 8;
        in_hf0 += 8;
        in_hf1 += 8;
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

void idwt_vertical_line_recalc_avx2(const int32_t *in_lf, const int32_t *in_hf0, const int32_t *in_hf1, int32_t *out[4],
                                    uint32_t len, uint32_t precinct_line_idx) {
    assert((len >= 2) && "[idwt_c()] ERROR: Length is too small!");

    uint32_t i = 0;
    uint32_t simd_batch = len / 8;
    uint32_t simd_leftover = len % 8;
    const __m256i one = _mm256_set1_epi32(1);
    const __m256i two = _mm256_set1_epi32(2);

    int32_t *out_0 = out[0];
    if (precinct_line_idx > 1) {
        for (; i < simd_batch; i++) {
            __m256i lf = _mm256_loadu_si256((__m256i *)in_lf);
            __m256i hf0 = _mm256_loadu_si256((__m256i *)in_hf0);
            __m256i hf1 = _mm256_loadu_si256((__m256i *)in_hf1);

            //out_0[0] = in_lf[0] - ((in_hf0[0] + in_hf1[0] + 2) >> 2);
            __m256i out0 = _mm256_add_epi32(hf0, hf1);
            out0 = _mm256_add_epi32(out0, two);
            out0 = _mm256_srai_epi32(out0, 2);
            out0 = _mm256_sub_epi32(lf, out0);
            _mm256_storeu_si256((__m256i *)out_0, out0);
            out_0 += 8;
            in_lf += 8;
            in_hf0 += 8;
            in_hf1 += 8;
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
            __m256i lf = _mm256_loadu_si256((__m256i *)in_lf);
            __m256i hf1 = _mm256_loadu_si256((__m256i *)in_hf1);

            //out_0[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            __m256i out0 = _mm256_add_epi32(hf1, one);
            out0 = _mm256_srai_epi32(out0, 1);
            out0 = _mm256_sub_epi32(lf, out0);
            _mm256_storeu_si256((__m256i *)out_0, out0);
            out_0 += 8;
            in_lf += 8;
            in_hf1 += 8;
        }

        for (i = 0; i < simd_leftover; i++) {
            out_0[0] = in_lf[0] - ((in_hf1[0] + 1) >> 1);
            out_0++;
            in_lf++;
            in_hf1++;
        }
    }
}

/* Compile-time specialization on dzeta_imm (12 for Bw=20/8-bit, -1 for generic runtime shift)
 * replaces 2-uop vpsrad ymm, xmm with 1-uop immediate vpsrad. When depth8 == 1, signed 32->16
 * saturation (packs_epi32) followed by unsigned 16->8 saturation (packus_epi16) clamps directly
 * to [0, 255] without a separate min(max_v) clamp. */
static SVT_ALWAYS_INLINE uint32_t idwt_vert_out_8bit_loop_avx2(const int32_t *in_lf, const int32_t *in_hf0, const int32_t *in_hf1,
                                                               const int32_t *in_out0, int32_t *out2, uint8_t *img_odd,
                                                               uint8_t *img_even, uint32_t len, int32_t dzeta, __m256i round_v,
                                                               __m256i max_v, const int depth8, const int dzeta_imm,
                                                               const int zero_vhf) {
    const __m256i two = _mm256_set1_epi32(2);
    uint32_t x = 0;
    for (; x + 16 <= len; x += 16) {
        const __m256i lf0 = _mm256_loadu_si256((const __m256i *)(in_lf + x));
        const __m256i out0_0 = _mm256_loadu_si256((const __m256i *)(in_out0 + x));
        __m256i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m256i hf0_0 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x));
            const __m256i hf1_0 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x));
            even0 = _mm256_sub_epi32(lf0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm256_add_epi32(hf0_0, _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x), even0);
        __m256i vo0 = dzeta_imm >= 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta_imm)
                                     : _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta);
        __m256i ve0 = dzeta_imm >= 0 ? _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta_imm)
                                     : _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta);

        const __m256i lf1 = _mm256_loadu_si256((const __m256i *)(in_lf + x + 8));
        const __m256i out0_1 = _mm256_loadu_si256((const __m256i *)(in_out0 + x + 8));
        __m256i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m256i hf0_1 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x + 8));
            const __m256i hf1_1 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x + 8));
            even1 = _mm256_sub_epi32(lf1, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm256_add_epi32(hf0_1, _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x + 8), even1);
        __m256i vo1 = dzeta_imm >= 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta_imm)
                                     : _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta);
        __m256i ve1 = dzeta_imm >= 0 ? _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta_imm)
                                     : _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta);

        __m256i po16, pe16;
        if (depth8) {
            po16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(vo0, vo1), 0xD8);
            pe16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(ve0, ve1), 0xD8);
        }
        else {
            vo0 = _mm256_min_epi32(vo0, max_v);
            ve0 = _mm256_min_epi32(ve0, max_v);
            vo1 = _mm256_min_epi32(vo1, max_v);
            ve1 = _mm256_min_epi32(ve1, max_v);
            po16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(vo0, vo1), 0xD8);
            pe16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(ve0, ve1), 0xD8);
        }
        _mm_storeu_si128((__m128i *)(img_odd + x),
                         _mm_packus_epi16(_mm256_castsi256_si128(po16), _mm256_extracti128_si256(po16, 1)));
        _mm_storeu_si128((__m128i *)(img_even + x),
                         _mm_packus_epi16(_mm256_castsi256_si128(pe16), _mm256_extracti128_si256(pe16, 1)));
    }
    return x;
}

void idwt_vertical_line_output_8bit_avx2(const int32_t *in_lf, const int32_t *in_hf0, const int32_t *in_hf1,
                                         const int32_t *in_out0, int32_t *out2, uint8_t *img_odd, uint8_t *img_even, uint32_t len,
                                         uint32_t bw, uint32_t depth) {
    const int32_t dzeta = (int32_t)(bw - depth);
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const __m256i round_v = _mm256_set1_epi32((int32_t)round);
    const __m256i max_v = _mm256_set1_epi32(m);

    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    const int zero_vhf = (!in_hf0 || !in_hf1);
    uint32_t x;
    if (zero_vhf) {
        if (depth == 8 && dzeta == 12) {
            x = idwt_vert_out_8bit_loop_avx2(in_lf, NULL, NULL, in_out0, out2, img_odd, img_even, len, 12, round_v, max_v, 1, 12, 1);
        }
        else {
            x = idwt_vert_out_8bit_loop_avx2(
                in_lf, NULL, NULL, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, depth == 8, -1, 1);
        }
    }
    else if (depth == 8 && dzeta == 12) {
        x = idwt_vert_out_8bit_loop_avx2(in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 12, round_v, max_v, 1, 12, 0);
    }
    else if (depth == 8) {
        x = idwt_vert_out_8bit_loop_avx2(
            in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, 1, -1, 0);
    }
    else {
        x = idwt_vert_out_8bit_loop_avx2(
            in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, 0, -1, 0);
    }
    for (; x < len; x++) {
        const int32_t h0 = in_hf0 ? in_hf0[x] : 0;
        const int32_t h1 = in_hf1 ? in_hf1[x] : 0;
        const int32_t even = in_lf[x] - ((h0 + h1 + 2) >> 2);
        const int32_t odd = h0 + ((in_out0[x] + even) >> 1);
        out2[x] = even;
        const int32_t vo = (odd + (int32_t)round) >> dzeta;
        const int32_t ve = (even + (int32_t)round) >> dzeta;
        img_odd[x] = (uint8_t)(vo < 0 ? 0 : (vo > m ? m : vo));
        img_even[x] = (uint8_t)(ve < 0 ? 0 : (ve > m ? m : ve));
    }
}

/* Compile-time specialization on dzeta_imm (10 for Bw=20/10-bit, 8 for Bw=20/12-bit, -1 generic)
 * and has_msb (skipping msb_shift when msb_aligned == 0). */
static SVT_ALWAYS_INLINE uint32_t idwt_vert_out_16bit_loop_avx2(const int32_t *in_lf, const int32_t *in_hf0,
                                                                const int32_t *in_hf1, const int32_t *in_out0, int32_t *out2,
                                                                uint16_t *img_odd, uint16_t *img_even, uint32_t len,
                                                                int32_t dzeta, __m256i round_v, __m256i max_v,
                                                                int32_t msb_shift, const int dzeta_imm, const int has_msb,
                                                                const int zero_vhf) {
    const __m256i two = _mm256_set1_epi32(2);
    uint32_t x = 0;
    for (; x + 16 <= len; x += 16) {
        const __m256i lf0 = _mm256_loadu_si256((const __m256i *)(in_lf + x));
        const __m256i out0_0 = _mm256_loadu_si256((const __m256i *)(in_out0 + x));
        __m256i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m256i hf0_0 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x));
            const __m256i hf1_0 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x));
            even0 = _mm256_sub_epi32(lf0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm256_add_epi32(hf0_0, _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x), even0);
        const __m256i vo0 = _mm256_min_epi32(
            dzeta_imm >= 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta_imm)
                           : _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta),
            max_v);
        const __m256i ve0 = _mm256_min_epi32(
            dzeta_imm >= 0 ? _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta_imm)
                           : _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta),
            max_v);

        const __m256i lf1 = _mm256_loadu_si256((const __m256i *)(in_lf + x + 8));
        const __m256i out0_1 = _mm256_loadu_si256((const __m256i *)(in_out0 + x + 8));
        __m256i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m256i hf0_1 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x + 8));
            const __m256i hf1_1 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x + 8));
            even1 = _mm256_sub_epi32(lf1, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm256_add_epi32(hf0_1, _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x + 8), even1);
        const __m256i vo1 = _mm256_min_epi32(
            dzeta_imm >= 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta_imm)
                           : _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta),
            max_v);
        const __m256i ve1 = _mm256_min_epi32(
            dzeta_imm >= 0 ? _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta_imm)
                           : _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta),
            max_v);

        __m256i po = _mm256_permute4x64_epi64(_mm256_packus_epi32(vo0, vo1), 0xD8);
        __m256i pe = _mm256_permute4x64_epi64(_mm256_packus_epi32(ve0, ve1), 0xD8);
        if (has_msb) {
            po = _mm256_slli_epi16(po, msb_shift);
            pe = _mm256_slli_epi16(pe, msb_shift);
        }
        _mm256_storeu_si256((__m256i *)(img_odd + x), po);
        _mm256_storeu_si256((__m256i *)(img_even + x), pe);
    }
    return x;
}

void idwt_vertical_line_output_16bit_avx2(const int32_t *in_lf, const int32_t *in_hf0, const int32_t *in_hf1,
                                          const int32_t *in_out0, int32_t *out2, uint16_t *img_odd, uint16_t *img_even,
                                          uint32_t len, uint32_t bw, uint32_t depth, uint8_t msb_aligned) {
    const int32_t dzeta = (int32_t)(bw - depth);
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = msb_aligned ? (int32_t)(16u - depth) : 0;
    const __m256i round_v = _mm256_set1_epi32((int32_t)round);
    const __m256i max_v = _mm256_set1_epi32(m);

    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    const int zero_vhf = (!in_hf0 || !in_hf1);
    uint32_t x;
    if (zero_vhf) {
        if (!msb_shift && dzeta == 10) {
            x = idwt_vert_out_16bit_loop_avx2(
                in_lf, NULL, NULL, in_out0, out2, img_odd, img_even, len, 10, round_v, max_v, 0, 10, 0, 1);
        }
        else {
            x = idwt_vert_out_16bit_loop_avx2(
                in_lf, NULL, NULL, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, msb_shift, -1, msb_shift != 0, 1);
        }
    }
    else if (!msb_shift) {
        if (dzeta == 10) {
            x = idwt_vert_out_16bit_loop_avx2(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 10, round_v, max_v, 0, 10, 0, 0);
        }
        else if (dzeta == 8) {
            x = idwt_vert_out_16bit_loop_avx2(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, 8, round_v, max_v, 0, 8, 0, 0);
        }
        else {
            x = idwt_vert_out_16bit_loop_avx2(
                in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, 0, -1, 0, 0);
        }
    }
    else {
        x = idwt_vert_out_16bit_loop_avx2(
            in_lf, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, len, dzeta, round_v, max_v, msb_shift, -1, 1, 0);
    }
    for (; x < len; x++) {
        const int32_t h0 = in_hf0 ? in_hf0[x] : 0;
        const int32_t h1 = in_hf1 ? in_hf1[x] : 0;
        const int32_t even = in_lf[x] - ((h0 + h1 + 2) >> 2);
        const int32_t odd = h0 + ((in_out0[x] + even) >> 1);
        out2[x] = even;
        const int32_t vo = (odd + (int32_t)round) >> dzeta;
        const int32_t ve = (even + (int32_t)round) >> dzeta;
        img_odd[x] = (uint16_t)((uint32_t)(vo < 0 ? 0 : (vo > m ? m : vo)) << msb_shift);
        img_even[x] = (uint16_t)((uint32_t)(ve < 0 ? 0 : (ve > m ? m : ve)) << msb_shift);
    }
}

static INLINE __m128i pack_epi32_to_u8_avx2(__m256i v) {
    const __m128i lo = _mm256_castsi256_si128(v);
    const __m128i hi = _mm256_extracti128_si256(v, 1);
    const __m128i p16 = _mm_packus_epi32(lo, hi);
    return _mm_packus_epi16(p16, p16);
}

static INLINE __m128i pack_epi32_to_u16_avx2(__m256i v) {
    const __m128i lo = _mm256_castsi256_si128(v);
    const __m128i hi = _mm256_extracti128_si256(v, 1);
    return _mm_packus_epi32(lo, hi);
}

/* Fused interior V2 vertical 5/3 IDWT + inverse RCT + linear 8-bit output scaling for all three
 * components simultaneously. Writes out2[c] (even lifting rows) for the next precinct's vertical
 * state and stores odd/even RGB output rows directly without an intermediate RCT scratch pass. */
void idwt_vertical_line_rct_output_8bit_avx2(const int32_t* in_lf[3], const int32_t* in_hf0[3], const int32_t* in_hf1[3],
                                             const int32_t* in_out0[3], int32_t* out2[3], uint8_t* img_odd[3],
                                             uint8_t* img_even[3], uint32_t len, uint32_t bw, uint32_t depth) {
    const int32_t dzeta = (int32_t)(bw - depth);
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i round_v = _mm256_set1_epi32((int32_t)round);
    const __m256i zero_v = _mm256_setzero_si256();
    const __m256i max_v = _mm256_set1_epi32(m);

    const int32_t *lf0 = in_lf[0], *lf1 = in_lf[1], *lf2 = in_lf[2];
    const int32_t *h0_0 = in_hf0[0], *h0_1 = in_hf0[1], *h0_2 = in_hf0[2];
    const int32_t *h1_0 = in_hf1[0], *h1_1 = in_hf1[1], *h1_2 = in_hf1[2];
    const int32_t *p0_0 = in_out0[0], *p0_1 = in_out0[1], *p0_2 = in_out0[2];
    int32_t *o2_0 = out2[0], *o2_1 = out2[1], *o2_2 = out2[2];
    uint8_t *io0 = img_odd[0], *io1 = img_odd[1], *io2 = img_odd[2];
    uint8_t *ie0 = img_even[0], *ie1 = img_even[1], *ie2 = img_even[2];

    uint32_t x = 0;
    for (; x + 8 <= len; x += 8) {
        const __m256i h0c0 = _mm256_loadu_si256((const __m256i*)(h0_0 + x));
        const __m256i e0 = _mm256_sub_epi32(
            _mm256_loadu_si256((const __m256i*)(lf0 + x)),
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(h0c0, _mm256_loadu_si256((const __m256i*)(h1_0 + x))), two), 2));
        const __m256i d0 = _mm256_add_epi32(h0c0,
                                            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(p0_0 + x)), e0),
                                                              1));
        _mm256_storeu_si256((__m256i*)(o2_0 + x), e0);

        const __m256i h0c1 = _mm256_loadu_si256((const __m256i*)(h0_1 + x));
        const __m256i e1 = _mm256_sub_epi32(
            _mm256_loadu_si256((const __m256i*)(lf1 + x)),
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(h0c1, _mm256_loadu_si256((const __m256i*)(h1_1 + x))), two), 2));
        const __m256i d1 = _mm256_add_epi32(h0c1,
                                            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(p0_1 + x)), e1),
                                                              1));
        _mm256_storeu_si256((__m256i*)(o2_1 + x), e1);

        const __m256i h0c2 = _mm256_loadu_si256((const __m256i*)(h0_2 + x));
        const __m256i e2 = _mm256_sub_epi32(
            _mm256_loadu_si256((const __m256i*)(lf2 + x)),
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(h0c2, _mm256_loadu_si256((const __m256i*)(h1_2 + x))), two), 2));
        const __m256i d2 = _mm256_add_epi32(h0c2,
                                            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(p0_2 + x)), e2),
                                                              1));
        _mm256_storeu_si256((__m256i*)(o2_2 + x), e2);

        const __m256i og = _mm256_sub_epi32(d0, _mm256_srai_epi32(_mm256_add_epi32(d1, d2), 2));
        const __m256i or_ = _mm256_add_epi32(og, d2);
        const __m256i ob = _mm256_add_epi32(og, d1);
        _mm_storel_epi64((__m128i*)(io0 + x),
                         pack_epi32_to_u8_avx2(_mm256_max_epi32(
                             _mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(or_, round_v), dzeta), max_v), zero_v)));
        _mm_storel_epi64((__m128i*)(io1 + x),
                         pack_epi32_to_u8_avx2(_mm256_max_epi32(
                             _mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(og, round_v), dzeta), max_v), zero_v)));
        _mm_storel_epi64((__m128i*)(io2 + x),
                         pack_epi32_to_u8_avx2(_mm256_max_epi32(
                             _mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(ob, round_v), dzeta), max_v), zero_v)));

        const __m256i eg = _mm256_sub_epi32(e0, _mm256_srai_epi32(_mm256_add_epi32(e1, e2), 2));
        const __m256i er = _mm256_add_epi32(eg, e2);
        const __m256i eb = _mm256_add_epi32(eg, e1);
        _mm_storel_epi64((__m128i*)(ie0 + x),
                         pack_epi32_to_u8_avx2(_mm256_max_epi32(
                             _mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(er, round_v), dzeta), max_v), zero_v)));
        _mm_storel_epi64((__m128i*)(ie1 + x),
                         pack_epi32_to_u8_avx2(_mm256_max_epi32(
                             _mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(eg, round_v), dzeta), max_v), zero_v)));
        _mm_storel_epi64((__m128i*)(ie2 + x),
                         pack_epi32_to_u8_avx2(_mm256_max_epi32(
                             _mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(eb, round_v), dzeta), max_v), zero_v)));
    }
    for (; x < len; x++) {
        const int32_t e0 = lf0[x] - ((h0_0[x] + h1_0[x] + 2) >> 2);
        const int32_t d0 = h0_0[x] + ((p0_0[x] + e0) >> 1);
        o2_0[x] = e0;
        const int32_t e1 = lf1[x] - ((h0_1[x] + h1_1[x] + 2) >> 2);
        const int32_t d1 = h0_1[x] + ((p0_1[x] + e1) >> 1);
        o2_1[x] = e1;
        const int32_t e2 = lf2[x] - ((h0_2[x] + h1_2[x] + 2) >> 2);
        const int32_t d2 = h0_2[x] + ((p0_2[x] + e2) >> 1);
        o2_2[x] = e2;

        const int32_t og = d0 - ((d1 + d2) >> 2);
        const int32_t or_ = og + d2;
        const int32_t ob = og + d1;
        int32_t vo0 = (or_ + (int32_t)round) >> dzeta;
        int32_t vo1 = (og + (int32_t)round) >> dzeta;
        int32_t vo2 = (ob + (int32_t)round) >> dzeta;
        io0[x] = (uint8_t)(vo0 < 0 ? 0 : (vo0 > m ? m : vo0));
        io1[x] = (uint8_t)(vo1 < 0 ? 0 : (vo1 > m ? m : vo1));
        io2[x] = (uint8_t)(vo2 < 0 ? 0 : (vo2 > m ? m : vo2));

        const int32_t eg = e0 - ((e1 + e2) >> 2);
        const int32_t er = eg + e2;
        const int32_t eb = eg + e1;
        int32_t ve0 = (er + (int32_t)round) >> dzeta;
        int32_t ve1 = (eg + (int32_t)round) >> dzeta;
        int32_t ve2 = (eb + (int32_t)round) >> dzeta;
        ie0[x] = (uint8_t)(ve0 < 0 ? 0 : (ve0 > m ? m : ve0));
        ie1[x] = (uint8_t)(ve1 < 0 ? 0 : (ve1 > m ? m : ve1));
        ie2[x] = (uint8_t)(ve2 < 0 ? 0 : (ve2 > m ? m : ve2));
    }
}

/* Fused interior V2 vertical 5/3 IDWT + inverse RCT + linear 16-bit output scaling (with optional
 * MSB alignment) for all three components simultaneously. */
void idwt_vertical_line_rct_output_16bit_avx2(const int32_t* in_lf[3], const int32_t* in_hf0[3], const int32_t* in_hf1[3],
                                              const int32_t* in_out0[3], int32_t* out2[3], uint16_t* img_odd[3],
                                              uint16_t* img_even[3], uint32_t len, uint32_t bw, uint32_t depth,
                                              uint8_t msb_aligned) {
    const int32_t dzeta = (int32_t)(bw - depth);
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = msb_aligned ? (int32_t)(16u - depth) : 0;
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i round_v = _mm256_set1_epi32((int32_t)round);
    const __m256i zero_v = _mm256_setzero_si256();
    const __m256i max_v = _mm256_set1_epi32(m);

    const int32_t *lf0 = in_lf[0], *lf1 = in_lf[1], *lf2 = in_lf[2];
    const int32_t *h0_0 = in_hf0[0], *h0_1 = in_hf0[1], *h0_2 = in_hf0[2];
    const int32_t *h1_0 = in_hf1[0], *h1_1 = in_hf1[1], *h1_2 = in_hf1[2];
    const int32_t *p0_0 = in_out0[0], *p0_1 = in_out0[1], *p0_2 = in_out0[2];
    int32_t *o2_0 = out2[0], *o2_1 = out2[1], *o2_2 = out2[2];
    uint16_t *io0 = img_odd[0], *io1 = img_odd[1], *io2 = img_odd[2];
    uint16_t *ie0 = img_even[0], *ie1 = img_even[1], *ie2 = img_even[2];

    uint32_t x = 0;
    for (; x + 8 <= len; x += 8) {
        const __m256i h0c0 = _mm256_loadu_si256((const __m256i*)(h0_0 + x));
        const __m256i e0 = _mm256_sub_epi32(
            _mm256_loadu_si256((const __m256i*)(lf0 + x)),
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(h0c0, _mm256_loadu_si256((const __m256i*)(h1_0 + x))), two), 2));
        const __m256i d0 = _mm256_add_epi32(h0c0,
                                            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(p0_0 + x)), e0),
                                                              1));
        _mm256_storeu_si256((__m256i*)(o2_0 + x), e0);

        const __m256i h0c1 = _mm256_loadu_si256((const __m256i*)(h0_1 + x));
        const __m256i e1 = _mm256_sub_epi32(
            _mm256_loadu_si256((const __m256i*)(lf1 + x)),
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(h0c1, _mm256_loadu_si256((const __m256i*)(h1_1 + x))), two), 2));
        const __m256i d1 = _mm256_add_epi32(h0c1,
                                            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(p0_1 + x)), e1),
                                                              1));
        _mm256_storeu_si256((__m256i*)(o2_1 + x), e1);

        const __m256i h0c2 = _mm256_loadu_si256((const __m256i*)(h0_2 + x));
        const __m256i e2 = _mm256_sub_epi32(
            _mm256_loadu_si256((const __m256i*)(lf2 + x)),
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(h0c2, _mm256_loadu_si256((const __m256i*)(h1_2 + x))), two), 2));
        const __m256i d2 = _mm256_add_epi32(h0c2,
                                            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(p0_2 + x)), e2),
                                                              1));
        _mm256_storeu_si256((__m256i*)(o2_2 + x), e2);

        const __m256i og = _mm256_sub_epi32(d0, _mm256_srai_epi32(_mm256_add_epi32(d1, d2), 2));
        const __m256i or_ = _mm256_add_epi32(og, d2);
        const __m256i ob = _mm256_add_epi32(og, d1);
        __m128i po0 = pack_epi32_to_u16_avx2(
            _mm256_max_epi32(_mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(or_, round_v), dzeta), max_v), zero_v));
        __m128i po1 = pack_epi32_to_u16_avx2(
            _mm256_max_epi32(_mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(og, round_v), dzeta), max_v), zero_v));
        __m128i po2 = pack_epi32_to_u16_avx2(
            _mm256_max_epi32(_mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(ob, round_v), dzeta), max_v), zero_v));

        const __m256i eg = _mm256_sub_epi32(e0, _mm256_srai_epi32(_mm256_add_epi32(e1, e2), 2));
        const __m256i er = _mm256_add_epi32(eg, e2);
        const __m256i eb = _mm256_add_epi32(eg, e1);
        __m128i pe0 = pack_epi32_to_u16_avx2(
            _mm256_max_epi32(_mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(er, round_v), dzeta), max_v), zero_v));
        __m128i pe1 = pack_epi32_to_u16_avx2(
            _mm256_max_epi32(_mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(eg, round_v), dzeta), max_v), zero_v));
        __m128i pe2 = pack_epi32_to_u16_avx2(
            _mm256_max_epi32(_mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(eb, round_v), dzeta), max_v), zero_v));

        if (msb_shift) {
            po0 = _mm_slli_epi16(po0, msb_shift);
            po1 = _mm_slli_epi16(po1, msb_shift);
            po2 = _mm_slli_epi16(po2, msb_shift);
            pe0 = _mm_slli_epi16(pe0, msb_shift);
            pe1 = _mm_slli_epi16(pe1, msb_shift);
            pe2 = _mm_slli_epi16(pe2, msb_shift);
        }
        _mm_storeu_si128((__m128i*)(io0 + x), po0);
        _mm_storeu_si128((__m128i*)(io1 + x), po1);
        _mm_storeu_si128((__m128i*)(io2 + x), po2);
        _mm_storeu_si128((__m128i*)(ie0 + x), pe0);
        _mm_storeu_si128((__m128i*)(ie1 + x), pe1);
        _mm_storeu_si128((__m128i*)(ie2 + x), pe2);
    }
    for (; x < len; x++) {
        const int32_t e0 = lf0[x] - ((h0_0[x] + h1_0[x] + 2) >> 2);
        const int32_t d0 = h0_0[x] + ((p0_0[x] + e0) >> 1);
        o2_0[x] = e0;
        const int32_t e1 = lf1[x] - ((h0_1[x] + h1_1[x] + 2) >> 2);
        const int32_t d1 = h0_1[x] + ((p0_1[x] + e1) >> 1);
        o2_1[x] = e1;
        const int32_t e2 = lf2[x] - ((h0_2[x] + h1_2[x] + 2) >> 2);
        const int32_t d2 = h0_2[x] + ((p0_2[x] + e2) >> 1);
        o2_2[x] = e2;

        const int32_t og = d0 - ((d1 + d2) >> 2);
        const int32_t or_ = og + d2;
        const int32_t ob = og + d1;
        int32_t vo0 = (or_ + (int32_t)round) >> dzeta;
        int32_t vo1 = (og + (int32_t)round) >> dzeta;
        int32_t vo2 = (ob + (int32_t)round) >> dzeta;
        io0[x] = (uint16_t)((uint32_t)(vo0 < 0 ? 0 : (vo0 > m ? m : vo0)) << msb_shift);
        io1[x] = (uint16_t)((uint32_t)(vo1 < 0 ? 0 : (vo1 > m ? m : vo1)) << msb_shift);
        io2[x] = (uint16_t)((uint32_t)(vo2 < 0 ? 0 : (vo2 > m ? m : vo2)) << msb_shift);

        const int32_t eg = e0 - ((e1 + e2) >> 2);
        const int32_t er = eg + e2;
        const int32_t eb = eg + e1;
        int32_t ve0 = (er + (int32_t)round) >> dzeta;
        int32_t ve1 = (eg + (int32_t)round) >> dzeta;
        int32_t ve2 = (eb + (int32_t)round) >> dzeta;
        ie0[x] = (uint16_t)((uint32_t)(ve0 < 0 ? 0 : (ve0 > m ? m : ve0)) << msb_shift);
        ie1[x] = (uint16_t)((uint32_t)(ve1 < 0 ? 0 : (ve1 > m ? m : ve1)) << msb_shift);
        ie2[x] = (uint16_t)((uint32_t)(ve2 < 0 ? 0 : (ve2 > m ? m : ve2)) << msb_shift);
    }
}

static INLINE void idwt_vert_out_scalar_8bit_avx2(int32_t lf_val, uint32_t x, const int32_t *in_hf0, const int32_t *in_hf1,
                                                  const int32_t *in_out0, int32_t *out2, uint8_t *img_odd, uint8_t *img_even,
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

static INLINE void idwt_vert_out_scalar_16bit_avx2(int32_t lf_val, uint32_t x, const int32_t *in_hf0, const int32_t *in_hf1,
                                                   const int32_t *in_out0, int32_t *out2, uint16_t *img_odd, uint16_t *img_even,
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

static SVT_ALWAYS_INLINE void idwt_hv_out_8bit_loop_avx2(const int32_t **lf_p, const int16_t **hf_p, const int32_t *in_hf0,
                                                         const int32_t *in_hf1, const int32_t *in_out0, int32_t *out2,
                                                         uint8_t *img_odd, uint8_t *img_even, __m256i *prev_vec_p,
                                                         int32_t simd_batch, uint8_t shift, int32_t dzeta, __m256i round_v,
                                                         __m256i max_v, const int depth8, const int shift_mode,
                                                         const int dzeta_imm, const int exact_even, const int zero_hhf,
                                                         const int zero_vhf) {
    assert(simd_batch > 0);
    const int32_t *lf_ptr = *lf_p;
    const int16_t *hf_ptr = *hf_p;
    __m256i prev_vec = *prev_vec_p;
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i mask7 = _mm256_setr_epi32(-1, -1, -1, -1, -1, -1, -1, 0);
    const __m256i dup6_idx = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 6);
    const uint8_t shift_m2 = (uint8_t)(shift - 2);
    __m128i hf1_s16 = zero_hhf ? _mm_setzero_si128() : _mm_loadu_si128((const __m128i *)hf_ptr);
    const int32_t main_iters = simd_batch - 1;
    uint32_t x = 0;

    for (int32_t i = 0; i < main_iters; i++) {
        const __m256i lf_avx2 = _mm256_loadu_si256((const __m256i *)(lf_ptr + 1));
        __m256i h_even, h_odd;
        if (zero_hhf) {
            h_even = lf_avx2;
            const __m256i shifted = _mm256_permute2x128_si256(prev_vec, h_even, 0x21);
            const __m256i even_m1 = _mm256_alignr_epi8(h_even, shifted, 12);
            h_odd = _mm256_srai_epi32(_mm256_add_epi32(even_m1, h_even), 1);
            prev_vec = h_even;
            const __m256i u1 = _mm256_unpacklo_epi32(even_m1, h_odd);
            const __m256i u2 = _mm256_unpackhi_epi32(even_m1, h_odd);
            const __m256i lf0 = _mm256_permute2x128_si256(u1, u2, 0x20);
            const __m256i lf1 = _mm256_permute2x128_si256(u1, u2, 0x31);
            const __m256i out0_0 = _mm256_loadu_si256((const __m256i *)(in_out0 + x));
            __m256i even0, odd0;
            if (zero_vhf) {
                even0 = lf0;
                odd0 = _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1);
            }
            else {
                const __m256i hf0_0 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x));
                const __m256i hf1_0 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x));
                even0 = _mm256_sub_epi32(lf0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_0, hf1_0), two), 2));
                odd0 = _mm256_add_epi32(hf0_0, _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1));
            }
            _mm256_storeu_si256((__m256i *)(out2 + x), even0);
            __m256i vo0 = dzeta_imm == 0 ? _mm256_add_epi32(odd0, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta));
            __m256i ve0 = dzeta_imm == 0 ? _mm256_add_epi32(even0, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta));
            const __m256i out0_1 = _mm256_loadu_si256((const __m256i *)(in_out0 + x + 8));
            __m256i even1, odd1;
            if (zero_vhf) {
                even1 = lf1;
                odd1 = _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1);
            }
            else {
                const __m256i hf0_1 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x + 8));
                const __m256i hf1_1 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x + 8));
                even1 = _mm256_sub_epi32(lf1, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_1, hf1_1), two), 2));
                odd1 = _mm256_add_epi32(hf0_1, _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1));
            }
            _mm256_storeu_si256((__m256i *)(out2 + x + 8), even1);
            __m256i vo1 = dzeta_imm == 0 ? _mm256_add_epi32(odd1, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta));
            __m256i ve1 = dzeta_imm == 0 ? _mm256_add_epi32(even1, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta));
            __m256i po16, pe16;
            if (depth8) {
                po16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(vo0, vo1), 0xD8);
                pe16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(ve0, ve1), 0xD8);
            }
            else {
                vo0 = _mm256_min_epi32(vo0, max_v);
                ve0 = _mm256_min_epi32(ve0, max_v);
                vo1 = _mm256_min_epi32(vo1, max_v);
                ve1 = _mm256_min_epi32(ve1, max_v);
                po16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(vo0, vo1), 0xD8);
                pe16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(ve0, ve1), 0xD8);
            }
            _mm_storeu_si128((__m128i *)(img_odd + x),
                             _mm_packus_epi16(_mm256_castsi256_si128(po16), _mm256_extracti128_si256(po16, 1)));
            _mm_storeu_si128((__m128i *)(img_even + x),
                             _mm_packus_epi16(_mm256_castsi256_si128(pe16), _mm256_extracti128_si256(pe16, 1)));
            x += 16;
            lf_ptr += 8;
            continue;
        }
        const __m128i hf_next_s16 = _mm_loadu_si128((const __m128i *)(hf_ptr + 8));
        const __m256i hf1_raw = _mm256_cvtepi16_epi32(hf1_s16);
        const __m256i hf2_raw = _mm256_cvtepi16_epi32(_mm_alignr_epi8(hf_next_s16, hf1_s16, 2));
        __m256i hf1_avx2;
        if (shift_mode == 8) {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 8);
            h_even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0 || (shift_mode < 0 && shift == 0)) {
            hf1_avx2 = hf1_raw;
            h_even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift >= 2) {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, shift);
            h_even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 1);
            const __m256i hf2_avx2 = _mm256_slli_epi32(hf2_raw, 1);
            h_even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_avx2, hf2_avx2), two), 2));
        }
        const __m256i shifted = _mm256_permute2x128_si256(prev_vec, h_even, 0x21);
        const __m256i even_m1 = _mm256_alignr_epi8(h_even, shifted, 12);
        h_odd = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(even_m1, h_even), 1), hf1_avx2);
        prev_vec = h_even;
        hf1_s16 = hf_next_s16;

        const __m256i u1 = _mm256_unpacklo_epi32(even_m1, h_odd);
        const __m256i u2 = _mm256_unpackhi_epi32(even_m1, h_odd);
        const __m256i lf0 = _mm256_permute2x128_si256(u1, u2, 0x20);
        const __m256i lf1 = _mm256_permute2x128_si256(u1, u2, 0x31);

        const __m256i out0_0 = _mm256_loadu_si256((const __m256i *)(in_out0 + x));
        __m256i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m256i hf0_0 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x));
            const __m256i hf1_0 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x));
            even0 = _mm256_sub_epi32(lf0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm256_add_epi32(hf0_0, _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x), even0);
        __m256i vo0 = dzeta_imm == 0 ? _mm256_add_epi32(odd0, round_v)
                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta_imm)
                                                      : _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta));
        __m256i ve0 = dzeta_imm == 0 ? _mm256_add_epi32(even0, round_v)
                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta_imm)
                                                      : _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta));

        const __m256i out0_1 = _mm256_loadu_si256((const __m256i *)(in_out0 + x + 8));
        __m256i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m256i hf0_1 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x + 8));
            const __m256i hf1_1 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x + 8));
            even1 = _mm256_sub_epi32(lf1, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm256_add_epi32(hf0_1, _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x + 8), even1);
        __m256i vo1 = dzeta_imm == 0 ? _mm256_add_epi32(odd1, round_v)
                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta_imm)
                                                      : _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta));
        __m256i ve1 = dzeta_imm == 0 ? _mm256_add_epi32(even1, round_v)
                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta_imm)
                                                      : _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta));

        __m256i po16, pe16;
        if (depth8) {
            po16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(vo0, vo1), 0xD8);
            pe16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(ve0, ve1), 0xD8);
        }
        else {
            vo0 = _mm256_min_epi32(vo0, max_v);
            ve0 = _mm256_min_epi32(ve0, max_v);
            vo1 = _mm256_min_epi32(vo1, max_v);
            ve1 = _mm256_min_epi32(ve1, max_v);
            po16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(vo0, vo1), 0xD8);
            pe16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(ve0, ve1), 0xD8);
        }
        _mm_storeu_si128((__m128i *)(img_odd + x),
                         _mm_packus_epi16(_mm256_castsi256_si128(po16), _mm256_extracti128_si256(po16, 1)));
        _mm_storeu_si128((__m128i *)(img_even + x),
                         _mm_packus_epi16(_mm256_castsi256_si128(pe16), _mm256_extracti128_si256(pe16, 1)));

        x += 16;
        lf_ptr += 8;
        hf_ptr += 8;
    }

    /* Peeled final vector iteration. */
    {
        const __m256i lf_avx2 = exact_even ? _mm256_maskload_epi32(lf_ptr + 1, mask7)
                                           : _mm256_loadu_si256((const __m256i *)(lf_ptr + 1));
        __m256i hf1_avx2 = _mm256_setzero_si256();
        __m256i h_even;
        if (zero_hhf) {
            h_even = lf_avx2;
        }
        else {
            const __m128i hf_next_s16 = exact_even ? _mm_setzero_si128() : _mm_cvtsi32_si128((int32_t)(uint16_t)hf_ptr[8]);
            const __m256i hf1_raw = _mm256_cvtepi16_epi32(hf1_s16);
            const __m256i hf2_raw = _mm256_cvtepi16_epi32(_mm_alignr_epi8(hf_next_s16, hf1_s16, 2));
            if (shift_mode == 8) {
                hf1_avx2 = _mm256_slli_epi32(hf1_raw, 8);
                h_even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
            }
            else if (shift_mode == 0 || (shift_mode < 0 && shift == 0)) {
                hf1_avx2 = hf1_raw;
                h_even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
            }
            else if (shift >= 2) {
                hf1_avx2 = _mm256_slli_epi32(hf1_raw, shift);
                h_even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), shift_m2));
            }
            else {
                hf1_avx2 = _mm256_slli_epi32(hf1_raw, 1);
                const __m256i hf2_avx2 = _mm256_slli_epi32(hf2_raw, 1);
                h_even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_avx2, hf2_avx2), two), 2));
            }
        }
        if (exact_even) {
            h_even = _mm256_permutevar8x32_epi32(h_even, dup6_idx);
        }
        const __m256i shifted = _mm256_permute2x128_si256(prev_vec, h_even, 0x21);
        const __m256i even_m1 = _mm256_alignr_epi8(h_even, shifted, 12);
        const __m256i h_odd = zero_hhf ? _mm256_srai_epi32(_mm256_add_epi32(even_m1, h_even), 1)
                                       : _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(even_m1, h_even), 1), hf1_avx2);
        prev_vec = h_even;

        const __m256i u1 = _mm256_unpacklo_epi32(even_m1, h_odd);
        const __m256i u2 = _mm256_unpackhi_epi32(even_m1, h_odd);
        const __m256i lf0 = _mm256_permute2x128_si256(u1, u2, 0x20);
        const __m256i lf1 = _mm256_permute2x128_si256(u1, u2, 0x31);

        const __m256i out0_0 = _mm256_loadu_si256((const __m256i *)(in_out0 + x));
        __m256i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m256i hf0_0 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x));
            const __m256i hf1_0 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x));
            even0 = _mm256_sub_epi32(lf0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm256_add_epi32(hf0_0, _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x), even0);
        __m256i vo0 = dzeta_imm == 0 ? _mm256_add_epi32(odd0, round_v)
                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta_imm)
                                                      : _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta));
        __m256i ve0 = dzeta_imm == 0 ? _mm256_add_epi32(even0, round_v)
                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta_imm)
                                                      : _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta));

        const __m256i out0_1 = _mm256_loadu_si256((const __m256i *)(in_out0 + x + 8));
        __m256i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m256i hf0_1 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x + 8));
            const __m256i hf1_1 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x + 8));
            even1 = _mm256_sub_epi32(lf1, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm256_add_epi32(hf0_1, _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x + 8), even1);
        __m256i vo1 = dzeta_imm == 0 ? _mm256_add_epi32(odd1, round_v)
                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta_imm)
                                                      : _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta));
        __m256i ve1 = dzeta_imm == 0 ? _mm256_add_epi32(even1, round_v)
                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta_imm)
                                                      : _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta));

        __m256i po16, pe16;
        if (depth8) {
            po16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(vo0, vo1), 0xD8);
            pe16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(ve0, ve1), 0xD8);
        }
        else {
            vo0 = _mm256_min_epi32(vo0, max_v);
            ve0 = _mm256_min_epi32(ve0, max_v);
            vo1 = _mm256_min_epi32(vo1, max_v);
            ve1 = _mm256_min_epi32(ve1, max_v);
            po16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(vo0, vo1), 0xD8);
            pe16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(ve0, ve1), 0xD8);
        }
        _mm_storeu_si128((__m128i *)(img_odd + x),
                         _mm_packus_epi16(_mm256_castsi256_si128(po16), _mm256_extracti128_si256(po16, 1)));
        _mm_storeu_si128((__m128i *)(img_even + x),
                         _mm_packus_epi16(_mm256_castsi256_si128(pe16), _mm256_extracti128_si256(pe16, 1)));

        lf_ptr += 8;
        if (!zero_hhf) {
            hf_ptr += 8;
        }
    }

    *lf_p = lf_ptr;
    *hf_p = hf_ptr;
    *prev_vec_p = prev_vec;
}

#if defined(__GNUC__) || defined(__clang__)
#define IDWT_AVX2_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define IDWT_AVX2_NOINLINE __declspec(noinline)
#else
#define IDWT_AVX2_NOINLINE
#endif

static IDWT_AVX2_NOINLINE void idwt_hv_out_8bit_cold_avx2(const int32_t *lf_ptr, const int16_t *hf_ptr, const int32_t *in_hf0,
                                                          const int32_t *in_hf1, const int32_t *in_out0, int32_t *out2,
                                                          uint8_t *img_odd, uint8_t *img_even, uint32_t len, uint8_t shift,
                                                          int32_t dzeta, uint32_t depth, int32_t round, int32_t m,
                                                          int32_t prev_even, __m256i prev_vec, __m256i round_v, __m256i max_v) {
    const int zero_hhf = (hf_ptr == NULL);
    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    const int zero_vhf = (!in_hf0 || !in_hf1);
    if ((len & 15u) == 0 && len >= 16 && depth == 8 && shift == 0 && dzeta == 0) {
        const int32_t vec_iters = (int32_t)(len >> 4);
        if (zero_vhf) {
            idwt_hv_out_8bit_loop_avx2(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                       vec_iters, 0, 0, round_v, max_v, 1, 0, 0, 1, zero_hhf, 1);
        }
        else {
            idwt_hv_out_8bit_loop_avx2(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                       vec_iters, 0, 0, round_v, max_v, 1, 0, 0, 1, zero_hhf, 0);
        }
        return;
    }

    const int32_t simd_batch = (int32_t)((len - 2) / 16);
    if (simd_batch > 0) {
        if (zero_vhf) {
            idwt_hv_out_8bit_loop_avx2(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                       simd_batch, shift, dzeta, round_v, max_v, depth == 8, -1, -1, 0, zero_hhf, 1);
        }
        else {
            idwt_hv_out_8bit_loop_avx2(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                       simd_batch, shift, dzeta, round_v, max_v, depth == 8, -1, -1, 0, zero_hhf, 0);
        }
        prev_even = _mm256_extract_epi32(prev_vec, 7);
    }

    uint32_t x = (uint32_t)simd_batch * 16u;
    idwt_vert_out_scalar_8bit_avx2(prev_even, x, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    for (; x + 3 < len; x += 2) {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t h1 = hf_ptr ? LSHIFT32(hf_ptr[1], shift) : 0;
        const int32_t next_even = lf_ptr[1] - ((h0 + h1 + 2) >> 2);
        const int32_t odd_val = h0 + ((prev_even + next_even) >> 1);
        idwt_vert_out_scalar_8bit_avx2(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        idwt_vert_out_scalar_8bit_avx2(next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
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
        idwt_vert_out_scalar_8bit_avx2(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        idwt_vert_out_scalar_8bit_avx2(next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
    else {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t odd_val = h0 + prev_even;
        idwt_vert_out_scalar_8bit_avx2(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
}

void idwt_horiz_lf32_hf16_vert_output_8bit_avx2(const int32_t *lf_ptr, const int16_t *hf_ptr, const int32_t *in_hf0,
                                                const int32_t *in_hf1, const int32_t *in_out0, int32_t *out2, uint8_t *img_odd,
                                                uint8_t *img_even, uint32_t len, uint8_t shift, uint32_t bw, uint32_t depth) {
    assert(len >= 2);
    const int32_t dzeta = (int32_t)(bw - depth);
    const int32_t round = (int32_t)(((1u << bw) >> 1) + ((1u << dzeta) >> 1));
    const int32_t m = (1 << depth) - 1;
    const __m256i round_v = _mm256_set1_epi32(round);
    const __m256i max_v = _mm256_set1_epi32(m);

    int32_t prev_even = hf_ptr ? (lf_ptr[0] - (((LSHIFT32(hf_ptr[0], shift)) + 1) >> 1)) : lf_ptr[0];
    __m256i prev_vec = _mm256_set1_epi32(prev_even);

    if ((len & 15u) == 0 && len >= 16 && depth == 8 && shift == 8 && dzeta == 12) {
        const int32_t vec_iters = (int32_t)(len >> 4);
        assert((in_hf0 == NULL) == (in_hf1 == NULL));
        /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
        if (!in_hf0 || !in_hf1) {
            if (!hf_ptr) {
                idwt_hv_out_8bit_loop_avx2(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                           vec_iters, 8, 12, round_v, max_v, 1, 8, 12, 1, 1, 1);
            }
            else {
                idwt_hv_out_8bit_loop_avx2(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                           vec_iters, 8, 12, round_v, max_v, 1, 8, 12, 1, 0, 1);
            }
            return;
        }
        if (!hf_ptr) {
            idwt_hv_out_8bit_loop_avx2(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                       vec_iters, 8, 12, round_v, max_v, 1, 8, 12, 1, 1, 0);
            return;
        }
        idwt_hv_out_8bit_loop_avx2(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                   vec_iters, 8, 12, round_v, max_v, 1, 8, 12, 1, 0, 0);
        return;
    }

    idwt_hv_out_8bit_cold_avx2(lf_ptr,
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
                               depth,
                               round,
                               m,
                               prev_even,
                               prev_vec,
                               round_v,
                               max_v);
}

static SVT_ALWAYS_INLINE void idwt_hv_out_16bit_loop_avx2(const int32_t **lf_p, const int16_t **hf_p, const int32_t *in_hf0,
                                                          const int32_t *in_hf1, const int32_t *in_out0, int32_t *out2,
                                                          uint16_t *img_odd, uint16_t *img_even, __m256i *prev_vec_p,
                                                          int32_t simd_batch, uint8_t shift, int32_t dzeta, __m256i round_v,
                                                          __m256i max_v, int32_t msb_shift, const int shift_mode,
                                                          const int dzeta_imm, const int has_msb, const int exact_even,
                                                          const int zero_hhf, const int zero_vhf) {
    assert(simd_batch > 0);
    const int32_t *lf_ptr = *lf_p;
    const int16_t *hf_ptr = *hf_p;
    __m256i prev_vec = *prev_vec_p;
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i mask7 = _mm256_setr_epi32(-1, -1, -1, -1, -1, -1, -1, 0);
    const __m256i dup6_idx = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 6);
    const uint8_t shift_m2 = (uint8_t)(shift - 2);
    __m128i hf1_s16 = zero_hhf ? _mm_setzero_si128() : _mm_loadu_si128((const __m128i *)hf_ptr);
    const int32_t main_iters = simd_batch - 1;
    uint32_t x = 0;

    for (int32_t i = 0; i < main_iters; i++) {
        const __m256i lf_avx2 = _mm256_loadu_si256((const __m256i *)(lf_ptr + 1));
        __m256i h_even, h_odd;
        if (zero_hhf) {
            h_even = lf_avx2;
            const __m256i shifted = _mm256_permute2x128_si256(prev_vec, h_even, 0x21);
            const __m256i even_m1 = _mm256_alignr_epi8(h_even, shifted, 12);
            h_odd = _mm256_srai_epi32(_mm256_add_epi32(even_m1, h_even), 1);
            prev_vec = h_even;
            const __m256i u1 = _mm256_unpacklo_epi32(even_m1, h_odd);
            const __m256i u2 = _mm256_unpackhi_epi32(even_m1, h_odd);
            const __m256i lf0 = _mm256_permute2x128_si256(u1, u2, 0x20);
            const __m256i lf1 = _mm256_permute2x128_si256(u1, u2, 0x31);
            const __m256i out0_0 = _mm256_loadu_si256((const __m256i *)(in_out0 + x));
            __m256i even0, odd0;
            if (zero_vhf) {
                even0 = lf0;
                odd0 = _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1);
            }
            else {
                const __m256i hf0_0 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x));
                const __m256i hf1_0 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x));
                even0 = _mm256_sub_epi32(lf0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_0, hf1_0), two), 2));
                odd0 = _mm256_add_epi32(hf0_0, _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1));
            }
            _mm256_storeu_si256((__m256i *)(out2 + x), even0);
            const __m256i vo0 = _mm256_min_epi32(dzeta_imm == 0
                                                     ? _mm256_add_epi32(odd0, round_v)
                                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta_imm)
                                                                      : _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta)),
                                                 max_v);
            const __m256i ve0 = _mm256_min_epi32(dzeta_imm == 0
                                                     ? _mm256_add_epi32(even0, round_v)
                                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta_imm)
                                                                      : _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta)),
                                                 max_v);
            const __m256i out0_1 = _mm256_loadu_si256((const __m256i *)(in_out0 + x + 8));
            __m256i even1, odd1;
            if (zero_vhf) {
                even1 = lf1;
                odd1 = _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1);
            }
            else {
                const __m256i hf0_1 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x + 8));
                const __m256i hf1_1 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x + 8));
                even1 = _mm256_sub_epi32(lf1, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_1, hf1_1), two), 2));
                odd1 = _mm256_add_epi32(hf0_1, _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1));
            }
            _mm256_storeu_si256((__m256i *)(out2 + x + 8), even1);
            const __m256i vo1 = _mm256_min_epi32(dzeta_imm == 0
                                                     ? _mm256_add_epi32(odd1, round_v)
                                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta_imm)
                                                                      : _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta)),
                                                 max_v);
            const __m256i ve1 = _mm256_min_epi32(dzeta_imm == 0
                                                     ? _mm256_add_epi32(even1, round_v)
                                                     : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta_imm)
                                                                      : _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta)),
                                                 max_v);
            __m256i po = _mm256_permute4x64_epi64(_mm256_packus_epi32(vo0, vo1), 0xD8);
            __m256i pe = _mm256_permute4x64_epi64(_mm256_packus_epi32(ve0, ve1), 0xD8);
            if (has_msb) {
                po = _mm256_slli_epi16(po, msb_shift);
                pe = _mm256_slli_epi16(pe, msb_shift);
            }
            _mm256_storeu_si256((__m256i *)(img_odd + x), po);
            _mm256_storeu_si256((__m256i *)(img_even + x), pe);
            x += 16;
            lf_ptr += 8;
            continue;
        }
        const __m128i hf_next_s16 = _mm_loadu_si128((const __m128i *)(hf_ptr + 8));
        const __m256i hf1_raw = _mm256_cvtepi16_epi32(hf1_s16);
        const __m256i hf2_raw = _mm256_cvtepi16_epi32(_mm_alignr_epi8(hf_next_s16, hf1_s16, 2));
        __m256i hf1_avx2;
        if (shift_mode == 8) {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 8);
            h_even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
        }
        else if (shift_mode == 0 || (shift_mode < 0 && shift == 0)) {
            hf1_avx2 = hf1_raw;
            h_even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
        }
        else if (shift >= 2) {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, shift);
            h_even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), shift_m2));
        }
        else {
            hf1_avx2 = _mm256_slli_epi32(hf1_raw, 1);
            const __m256i hf2_avx2 = _mm256_slli_epi32(hf2_raw, 1);
            h_even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_avx2, hf2_avx2), two), 2));
        }
        const __m256i shifted = _mm256_permute2x128_si256(prev_vec, h_even, 0x21);
        const __m256i even_m1 = _mm256_alignr_epi8(h_even, shifted, 12);
        h_odd = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(even_m1, h_even), 1), hf1_avx2);
        prev_vec = h_even;
        hf1_s16 = hf_next_s16;

        const __m256i u1 = _mm256_unpacklo_epi32(even_m1, h_odd);
        const __m256i u2 = _mm256_unpackhi_epi32(even_m1, h_odd);
        const __m256i lf0 = _mm256_permute2x128_si256(u1, u2, 0x20);
        const __m256i lf1 = _mm256_permute2x128_si256(u1, u2, 0x31);

        const __m256i out0_0 = _mm256_loadu_si256((const __m256i *)(in_out0 + x));
        __m256i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m256i hf0_0 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x));
            const __m256i hf1_0 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x));
            even0 = _mm256_sub_epi32(lf0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm256_add_epi32(hf0_0, _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x), even0);
        const __m256i vo0 = _mm256_min_epi32(dzeta_imm == 0
                                                 ? _mm256_add_epi32(odd0, round_v)
                                                 : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta_imm)
                                                                  : _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta)),
                                             max_v);
        const __m256i ve0 = _mm256_min_epi32(dzeta_imm == 0
                                                 ? _mm256_add_epi32(even0, round_v)
                                                 : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta_imm)
                                                                  : _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta)),
                                             max_v);

        const __m256i out0_1 = _mm256_loadu_si256((const __m256i *)(in_out0 + x + 8));
        __m256i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m256i hf0_1 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x + 8));
            const __m256i hf1_1 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x + 8));
            even1 = _mm256_sub_epi32(lf1, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm256_add_epi32(hf0_1, _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x + 8), even1);
        const __m256i vo1 = _mm256_min_epi32(dzeta_imm == 0
                                                 ? _mm256_add_epi32(odd1, round_v)
                                                 : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta_imm)
                                                                  : _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta)),
                                             max_v);
        const __m256i ve1 = _mm256_min_epi32(dzeta_imm == 0
                                                 ? _mm256_add_epi32(even1, round_v)
                                                 : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta_imm)
                                                                  : _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta)),
                                             max_v);

        __m256i po = _mm256_permute4x64_epi64(_mm256_packus_epi32(vo0, vo1), 0xD8);
        __m256i pe = _mm256_permute4x64_epi64(_mm256_packus_epi32(ve0, ve1), 0xD8);
        if (has_msb) {
            po = _mm256_slli_epi16(po, msb_shift);
            pe = _mm256_slli_epi16(pe, msb_shift);
        }
        _mm256_storeu_si256((__m256i *)(img_odd + x), po);
        _mm256_storeu_si256((__m256i *)(img_even + x), pe);

        x += 16;
        lf_ptr += 8;
        hf_ptr += 8;
    }

    /* Peeled final vector iteration. */
    {
        const __m256i lf_avx2 = exact_even ? _mm256_maskload_epi32(lf_ptr + 1, mask7)
                                           : _mm256_loadu_si256((const __m256i *)(lf_ptr + 1));
        __m256i hf1_avx2 = _mm256_setzero_si256();
        __m256i h_even;
        if (zero_hhf) {
            h_even = lf_avx2;
        }
        else {
            const __m128i hf_next_s16 = exact_even ? _mm_setzero_si128() : _mm_cvtsi32_si128((int32_t)(uint16_t)hf_ptr[8]);
            const __m256i hf1_raw = _mm256_cvtepi16_epi32(hf1_s16);
            const __m256i hf2_raw = _mm256_cvtepi16_epi32(_mm_alignr_epi8(hf_next_s16, hf1_s16, 2));
            if (shift_mode == 8) {
                hf1_avx2 = _mm256_slli_epi32(hf1_raw, 8);
                h_even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
            }
            else if (shift_mode == 0 || (shift_mode < 0 && shift == 0)) {
                hf1_avx2 = hf1_raw;
                h_even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
            }
            else if (shift >= 2) {
                hf1_avx2 = _mm256_slli_epi32(hf1_raw, shift);
                h_even = _mm256_sub_epi32(lf_avx2, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), shift_m2));
            }
            else {
                hf1_avx2 = _mm256_slli_epi32(hf1_raw, 1);
                const __m256i hf2_avx2 = _mm256_slli_epi32(hf2_raw, 1);
                h_even = _mm256_sub_epi32(lf_avx2, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_avx2, hf2_avx2), two), 2));
            }
        }
        if (exact_even) {
            h_even = _mm256_permutevar8x32_epi32(h_even, dup6_idx);
        }
        const __m256i shifted = _mm256_permute2x128_si256(prev_vec, h_even, 0x21);
        const __m256i even_m1 = _mm256_alignr_epi8(h_even, shifted, 12);
        const __m256i h_odd = zero_hhf ? _mm256_srai_epi32(_mm256_add_epi32(even_m1, h_even), 1)
                                       : _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(even_m1, h_even), 1), hf1_avx2);
        prev_vec = h_even;

        const __m256i u1 = _mm256_unpacklo_epi32(even_m1, h_odd);
        const __m256i u2 = _mm256_unpackhi_epi32(even_m1, h_odd);
        const __m256i lf0 = _mm256_permute2x128_si256(u1, u2, 0x20);
        const __m256i lf1 = _mm256_permute2x128_si256(u1, u2, 0x31);

        const __m256i out0_0 = _mm256_loadu_si256((const __m256i *)(in_out0 + x));
        __m256i even0, odd0;
        if (zero_vhf) {
            even0 = lf0;
            odd0 = _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1);
        }
        else {
            const __m256i hf0_0 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x));
            const __m256i hf1_0 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x));
            even0 = _mm256_sub_epi32(lf0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_0, hf1_0), two), 2));
            odd0 = _mm256_add_epi32(hf0_0, _mm256_srai_epi32(_mm256_add_epi32(out0_0, even0), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x), even0);
        const __m256i vo0 = _mm256_min_epi32(dzeta_imm == 0
                                                 ? _mm256_add_epi32(odd0, round_v)
                                                 : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta_imm)
                                                                  : _mm256_srai_epi32(_mm256_add_epi32(odd0, round_v), dzeta)),
                                             max_v);
        const __m256i ve0 = _mm256_min_epi32(dzeta_imm == 0
                                                 ? _mm256_add_epi32(even0, round_v)
                                                 : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta_imm)
                                                                  : _mm256_srai_epi32(_mm256_add_epi32(even0, round_v), dzeta)),
                                             max_v);

        const __m256i out0_1 = _mm256_loadu_si256((const __m256i *)(in_out0 + x + 8));
        __m256i even1, odd1;
        if (zero_vhf) {
            even1 = lf1;
            odd1 = _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1);
        }
        else {
            const __m256i hf0_1 = _mm256_loadu_si256((const __m256i *)(in_hf0 + x + 8));
            const __m256i hf1_1 = _mm256_loadu_si256((const __m256i *)(in_hf1 + x + 8));
            even1 = _mm256_sub_epi32(lf1, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf0_1, hf1_1), two), 2));
            odd1 = _mm256_add_epi32(hf0_1, _mm256_srai_epi32(_mm256_add_epi32(out0_1, even1), 1));
        }
        _mm256_storeu_si256((__m256i *)(out2 + x + 8), even1);
        const __m256i vo1 = _mm256_min_epi32(dzeta_imm == 0
                                                 ? _mm256_add_epi32(odd1, round_v)
                                                 : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta_imm)
                                                                  : _mm256_srai_epi32(_mm256_add_epi32(odd1, round_v), dzeta)),
                                             max_v);
        const __m256i ve1 = _mm256_min_epi32(dzeta_imm == 0
                                                 ? _mm256_add_epi32(even1, round_v)
                                                 : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta_imm)
                                                                  : _mm256_srai_epi32(_mm256_add_epi32(even1, round_v), dzeta)),
                                             max_v);

        __m256i po = _mm256_permute4x64_epi64(_mm256_packus_epi32(vo0, vo1), 0xD8);
        __m256i pe = _mm256_permute4x64_epi64(_mm256_packus_epi32(ve0, ve1), 0xD8);
        if (has_msb) {
            po = _mm256_slli_epi16(po, msb_shift);
            pe = _mm256_slli_epi16(pe, msb_shift);
        }
        _mm256_storeu_si256((__m256i *)(img_odd + x), po);
        _mm256_storeu_si256((__m256i *)(img_even + x), pe);

        lf_ptr += 8;
        if (!zero_hhf) {
            hf_ptr += 8;
        }
    }

    *lf_p = lf_ptr;
    *hf_p = hf_ptr;
    *prev_vec_p = prev_vec;
}

static IDWT_AVX2_NOINLINE void idwt_hv_out_16bit_lossless_avx2(const int32_t *lf_ptr, const int16_t *hf_ptr,
                                                               const int32_t *in_hf0, const int32_t *in_hf1,
                                                               const int32_t *in_out0, int32_t *out2, uint16_t *img_odd,
                                                               uint16_t *img_even, __m256i prev_vec, int32_t vec_iters,
                                                               __m256i round_v, __m256i max_v) {
    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    if (!in_hf0 || !in_hf1) {
        idwt_hv_out_16bit_loop_avx2(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                    vec_iters, 0, 0, round_v, max_v, 0, 0, 0, 0, 1, hf_ptr == NULL, 1);
    }
    else {
        idwt_hv_out_16bit_loop_avx2(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                    vec_iters, 0, 0, round_v, max_v, 0, 0, 0, 0, 1, hf_ptr == NULL, 0);
    }
}

static IDWT_AVX2_NOINLINE void idwt_hv_out_16bit_cold_avx2(const int32_t *lf_ptr, const int16_t *hf_ptr, const int32_t *in_hf0,
                                                           const int32_t *in_hf1, const int32_t *in_out0, int32_t *out2,
                                                           uint16_t *img_odd, uint16_t *img_even, uint32_t len, uint8_t shift,
                                                           int32_t dzeta, int32_t round, int32_t m, int32_t msb_shift,
                                                           int32_t prev_even, __m256i prev_vec, __m256i round_v, __m256i max_v) {
    const int zero_hhf = (hf_ptr == NULL);
    assert((in_hf0 == NULL) == (in_hf1 == NULL));
    /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
    const int zero_vhf = (!in_hf0 || !in_hf1);
    const int32_t simd_batch = (int32_t)((len - 2) / 16);
    if (simd_batch > 0) {
        if (zero_vhf) {
            idwt_hv_out_16bit_loop_avx2(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                        simd_batch, shift, dzeta, round_v, max_v, msb_shift, -1, -1, msb_shift != 0, 0,
                                        zero_hhf, 1);
        }
        else {
            idwt_hv_out_16bit_loop_avx2(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                        simd_batch, shift, dzeta, round_v, max_v, msb_shift, -1, -1, msb_shift != 0, 0,
                                        zero_hhf, 0);
        }
        prev_even = _mm256_extract_epi32(prev_vec, 7);
    }

    uint32_t x = (uint32_t)simd_batch * 16u;
    idwt_vert_out_scalar_16bit_avx2(prev_even, x, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    for (; x + 3 < len; x += 2) {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t h1 = hf_ptr ? LSHIFT32(hf_ptr[1], shift) : 0;
        const int32_t next_even = lf_ptr[1] - ((h0 + h1 + 2) >> 2);
        const int32_t odd_val = h0 + ((prev_even + next_even) >> 1);
        idwt_vert_out_scalar_16bit_avx2(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        idwt_vert_out_scalar_16bit_avx2(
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
        idwt_vert_out_scalar_16bit_avx2(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        idwt_vert_out_scalar_16bit_avx2(
            next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
    else {
        const int32_t h0 = hf_ptr ? LSHIFT32(hf_ptr[0], shift) : 0;
        const int32_t odd_val = h0 + prev_even;
        idwt_vert_out_scalar_16bit_avx2(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
}

void idwt_horiz_lf32_hf16_vert_output_16bit_avx2(const int32_t *lf_ptr, const int16_t *hf_ptr, const int32_t *in_hf0,
                                                 const int32_t *in_hf1, const int32_t *in_out0, int32_t *out2, uint16_t *img_odd,
                                                 uint16_t *img_even, uint32_t len, uint8_t shift, uint32_t bw, uint32_t depth,
                                                 uint8_t msb_aligned) {
    assert(len >= 2);
    const int32_t dzeta = (int32_t)(bw - depth);
    const int32_t round = (int32_t)(((1u << bw) >> 1) + ((1u << dzeta) >> 1));
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = msb_aligned ? (int32_t)(16u - depth) : 0;
    const __m256i round_v = _mm256_set1_epi32(round);
    const __m256i max_v = _mm256_set1_epi32(m);

    int32_t prev_even = hf_ptr ? (lf_ptr[0] - (((LSHIFT32(hf_ptr[0], shift)) + 1) >> 1)) : lf_ptr[0];
    __m256i prev_vec = _mm256_set1_epi32(prev_even);

    if ((len & 15u) == 0 && len >= 16 && !msb_shift) {
        const int32_t vec_iters = (int32_t)(len >> 4);
        if (shift == 8 && dzeta == 10) {
            assert((in_hf0 == NULL) == (in_hf1 == NULL));
            /* Callers pass in_hf0 and in_hf1 NULL together; || proves both non-NULL in else for static analysis. */
            if (!in_hf0 || !in_hf1) {
                if (!hf_ptr) {
                    idwt_hv_out_16bit_loop_avx2(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                                vec_iters, 8, 10, round_v, max_v, 0, 8, 10, 0, 1, 1, 1);
                }
                else {
                    idwt_hv_out_16bit_loop_avx2(&lf_ptr, &hf_ptr, NULL, NULL, in_out0, out2, img_odd, img_even, &prev_vec,
                                                vec_iters, 8, 10, round_v, max_v, 0, 8, 10, 0, 1, 0, 1);
                }
                return;
            }
            if (!hf_ptr) {
                idwt_hv_out_16bit_loop_avx2(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                            vec_iters, 8, 10, round_v, max_v, 0, 8, 10, 0, 1, 1, 0);
                return;
            }
            idwt_hv_out_16bit_loop_avx2(&lf_ptr, &hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, &prev_vec,
                                        vec_iters, 8, 10, round_v, max_v, 0, 8, 10, 0, 1, 0, 0);
            return;
        }
        if (shift == 0 && dzeta == 0) {
            idwt_hv_out_16bit_lossless_avx2(
                lf_ptr, hf_ptr, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, prev_vec, vec_iters, round_v, max_v);
            return;
        }
    }

    idwt_hv_out_16bit_cold_avx2(lf_ptr,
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

static INLINE void idwt_vert_rct_out_scalar_8bit_avx2(const int32_t lf_val[3], uint32_t x, const int32_t *in_hf0[3],
                                                      const int32_t *in_hf1[3], const int32_t *in_out0[3], int32_t *out2[3],
                                                      uint8_t *img_odd[3], uint8_t *img_even[3], int32_t round, int32_t dzeta,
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

static INLINE void idwt_vert_rct_out_scalar_16bit_avx2(const int32_t lf_val[3], uint32_t x, const int32_t *in_hf0[3],
                                                       const int32_t *in_hf1[3], const int32_t *in_out0[3], int32_t *out2[3],
                                                       uint16_t *img_odd[3], uint16_t *img_even[3], int32_t round, int32_t dzeta,
                                                       int32_t m, int32_t msb_shift) {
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

static SVT_ALWAYS_INLINE void idwt_horiz_step16_avx2(const int32_t *lf_ptr, const int16_t *hf_ptr, __m256i *prev_vec_p,
                                                     int32_t *dst16, uint8_t shift, const int shift_mode, const int exact_end,
                                                     const int all_dense) {
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i mask7 = _mm256_setr_epi32(-1, -1, -1, -1, -1, -1, -1, 0);
    const __m256i dup6_idx = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 6);
    const __m256i lf_v = exact_end ? _mm256_maskload_epi32(lf_ptr + 1, mask7) : _mm256_loadu_si256((const __m256i *)(lf_ptr + 1));
    if (!all_dense && !hf_ptr) {
        __m256i he = lf_v;
        if (exact_end) {
            he = _mm256_permutevar8x32_epi32(he, dup6_idx);
        }
        const __m256i shifted = _mm256_permute2x128_si256(*prev_vec_p, he, 0x21);
        const __m256i em1 = _mm256_alignr_epi8(he, shifted, 12);
        const __m256i ho = _mm256_srai_epi32(_mm256_add_epi32(em1, he), 1);
        *prev_vec_p = he;
        idwt_horiz_store16_avx2(dst16, em1, ho);
        return;
    }
    const __m128i hf1_s16 = _mm_loadu_si128((const __m128i *)hf_ptr);
    const __m128i hf2_s16 = exact_end ? _mm_srli_si128(hf1_s16, 2)
                                      : _mm_alignr_epi8(_mm_cvtsi32_si128((int32_t)(uint16_t)hf_ptr[8]), hf1_s16, 2);
    const __m256i hf1_raw = _mm256_cvtepi16_epi32(hf1_s16);
    const __m256i hf2_raw = _mm256_cvtepi16_epi32(hf2_s16);
    __m256i hf1_s, he;
    if (shift_mode == 8) {
        hf1_s = _mm256_slli_epi32(hf1_raw, 8);
        he = _mm256_sub_epi32(lf_v, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), 6));
    }
    else if (shift_mode == 0 || shift == 0) {
        hf1_s = hf1_raw;
        he = _mm256_sub_epi32(lf_v, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), two), 2));
    }
    else if (shift >= 2) {
        hf1_s = _mm256_slli_epi32(hf1_raw, shift);
        he = _mm256_sub_epi32(lf_v, _mm256_slli_epi32(_mm256_add_epi32(hf1_raw, hf2_raw), (int)(shift - 2u)));
    }
    else {
        hf1_s = _mm256_slli_epi32(hf1_raw, 1);
        const __m256i hf2_s = _mm256_slli_epi32(hf2_raw, 1);
        he = _mm256_sub_epi32(lf_v, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf1_s, hf2_s), two), 2));
    }
    if (exact_end) {
        he = _mm256_permutevar8x32_epi32(he, dup6_idx);
    }
    const __m256i shifted = _mm256_permute2x128_si256(*prev_vec_p, he, 0x21);
    const __m256i em1 = _mm256_alignr_epi8(he, shifted, 12);
    const __m256i ho = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(em1, he), 1), hf1_s);
    *prev_vec_p = he;
    idwt_horiz_store16_avx2(dst16, em1, ho);
}

#define IDWT_VERT_COMP_AVX2(lf_src, h0p, h1p, p0p, o2p, e_out, d_out)                                                       \
    do {                                                                                                                    \
        const __m256i lf_v_ = _mm256_load_si256((const __m256i *)(lf_src));                                                 \
        const __m256i p0_v_ = _mm256_loadu_si256((const __m256i *)((p0p) + xo));                                            \
        if (all_dense || (h0p) != NULL) {                                                                                   \
            const __m256i h0_v_ = _mm256_loadu_si256((const __m256i *)((h0p) + xo));                                        \
            (e_out) = _mm256_sub_epi32(                                                                                     \
                lf_v_,                                                                                                      \
                _mm256_srai_epi32(                                                                                          \
                    _mm256_add_epi32(_mm256_add_epi32(h0_v_, _mm256_loadu_si256((const __m256i *)((h1p) + xo))), two), 2)); \
            (d_out) = _mm256_add_epi32(h0_v_, _mm256_srai_epi32(_mm256_add_epi32(p0_v_, (e_out)), 1));                      \
        }                                                                                                                   \
        else {                                                                                                              \
            (e_out) = lf_v_;                                                                                                \
            (d_out) = _mm256_srai_epi32(_mm256_add_epi32(p0_v_, (e_out)), 1);                                               \
        }                                                                                                                   \
        _mm256_storeu_si256((__m256i *)((o2p) + xo), (e_out));                                                              \
    } while (0)

static SVT_ALWAYS_INLINE void idwt_hv_rct_out_8bit_loop_avx2(const int32_t *lf_p[3], const int16_t *hf_p[3],
                                                             const int32_t *in_hf0[3], const int32_t *in_hf1[3],
                                                             const int32_t *in_out0[3], int32_t *out2[3], uint8_t *img_odd[3],
                                                             uint8_t *img_even[3], __m256i prev_vec[3], int32_t simd_batch,
                                                             uint8_t shift, int32_t dzeta, __m256i round_v, __m256i max_v,
                                                             const int depth8, const int shift_mode, const int dzeta_imm,
                                                             const int exact_even, const int all_dense) {
    assert(simd_batch > 0);
    const __m256i two = _mm256_set1_epi32(2);
    DECLARE_ALIGNED(32, int32_t, lf_tmp[3][16]);
    uint32_t x = 0;

    for (int32_t i = 0; i < simd_batch; i++) {
        const int is_last_exact = exact_even && (i == simd_batch - 1);
        for (uint32_t c = 0; c < 3; c++) {
            if (is_last_exact) {
                idwt_horiz_step16_avx2(lf_p[c], hf_p[c], &prev_vec[c], lf_tmp[c], shift, shift_mode, 1, all_dense);
            }
            else {
                idwt_horiz_step16_avx2(lf_p[c], hf_p[c], &prev_vec[c], lf_tmp[c], shift, shift_mode, 0, all_dense);
            }
            lf_p[c] += 8;
            if (all_dense || hf_p[c]) {
                hf_p[c] += 8;
            }
        }
        for (uint32_t k = 0; k < 16; k += 8) {
            const uint32_t xo = x + k;
            __m256i e0, d0, e1, d1, e2, d2;
            IDWT_VERT_COMP_AVX2(lf_tmp[0] + k, in_hf0[0], in_hf1[0], in_out0[0], out2[0], e0, d0);
            IDWT_VERT_COMP_AVX2(lf_tmp[1] + k, in_hf0[1], in_hf1[1], in_out0[1], out2[1], e1, d1);
            IDWT_VERT_COMP_AVX2(lf_tmp[2] + k, in_hf0[2], in_hf1[2], in_out0[2], out2[2], e2, d2);

            const __m256i og = _mm256_sub_epi32(d0, _mm256_srai_epi32(_mm256_add_epi32(d1, d2), 2));
            const __m256i or_ = _mm256_add_epi32(og, d2);
            const __m256i ob = _mm256_add_epi32(og, d1);
            __m256i vor = dzeta_imm == 0 ? _mm256_add_epi32(or_, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(or_, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(or_, round_v), dzeta));
            __m256i vog = dzeta_imm == 0 ? _mm256_add_epi32(og, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(og, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(og, round_v), dzeta));
            __m256i vob = dzeta_imm == 0 ? _mm256_add_epi32(ob, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(ob, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(ob, round_v), dzeta));

            const __m256i eg = _mm256_sub_epi32(e0, _mm256_srai_epi32(_mm256_add_epi32(e1, e2), 2));
            const __m256i er = _mm256_add_epi32(eg, e2);
            const __m256i eb = _mm256_add_epi32(eg, e1);
            __m256i ver = dzeta_imm == 0 ? _mm256_add_epi32(er, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(er, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(er, round_v), dzeta));
            __m256i veg = dzeta_imm == 0 ? _mm256_add_epi32(eg, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(eg, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(eg, round_v), dzeta));
            __m256i veb = dzeta_imm == 0 ? _mm256_add_epi32(eb, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(eb, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(eb, round_v), dzeta));

            if (!depth8) {
                vor = _mm256_min_epi32(vor, max_v);
                vog = _mm256_min_epi32(vog, max_v);
                vob = _mm256_min_epi32(vob, max_v);
                ver = _mm256_min_epi32(ver, max_v);
                veg = _mm256_min_epi32(veg, max_v);
                veb = _mm256_min_epi32(veb, max_v);
            }
            const __m256i pr = _mm256_permute4x64_epi64(depth8 ? _mm256_packs_epi32(vor, ver) : _mm256_packus_epi32(vor, ver),
                                                        0xD8);
            const __m256i pg = _mm256_permute4x64_epi64(depth8 ? _mm256_packs_epi32(vog, veg) : _mm256_packus_epi32(vog, veg),
                                                        0xD8);
            const __m256i pb = _mm256_permute4x64_epi64(depth8 ? _mm256_packs_epi32(vob, veb) : _mm256_packus_epi32(vob, veb),
                                                        0xD8);
            const __m128i br = _mm_packus_epi16(_mm256_castsi256_si128(pr), _mm256_extracti128_si256(pr, 1));
            const __m128i bg = _mm_packus_epi16(_mm256_castsi256_si128(pg), _mm256_extracti128_si256(pg, 1));
            const __m128i bb = _mm_packus_epi16(_mm256_castsi256_si128(pb), _mm256_extracti128_si256(pb, 1));
            _mm_storel_epi64((__m128i *)(img_odd[0] + xo), br);
            _mm_storeh_pi((__m64 *)(img_even[0] + xo), _mm_castsi128_ps(br));
            _mm_storel_epi64((__m128i *)(img_odd[1] + xo), bg);
            _mm_storeh_pi((__m64 *)(img_even[1] + xo), _mm_castsi128_ps(bg));
            _mm_storel_epi64((__m128i *)(img_odd[2] + xo), bb);
            _mm_storeh_pi((__m64 *)(img_even[2] + xo), _mm_castsi128_ps(bb));
        }
        x += 16;
    }
}

static SVT_ALWAYS_INLINE void idwt_hv_rct_out_16bit_loop_avx2(const int32_t *lf_p[3], const int16_t *hf_p[3],
                                                              const int32_t *in_hf0[3], const int32_t *in_hf1[3],
                                                              const int32_t *in_out0[3], int32_t *out2[3], uint16_t *img_odd[3],
                                                              uint16_t *img_even[3], __m256i prev_vec[3], int32_t simd_batch,
                                                              uint8_t shift, int32_t dzeta, __m256i round_v, __m256i max_v,
                                                              int32_t msb_shift, const int shift_mode, const int dzeta_imm,
                                                              const int has_msb, const int exact_even, const int all_dense) {
    assert(simd_batch > 0);
    const __m256i two = _mm256_set1_epi32(2);
    DECLARE_ALIGNED(32, int32_t, lf_tmp[3][16]);
    uint32_t x = 0;

    for (int32_t i = 0; i < simd_batch; i++) {
        const int is_last_exact = exact_even && (i == simd_batch - 1);
        for (uint32_t c = 0; c < 3; c++) {
            if (is_last_exact) {
                idwt_horiz_step16_avx2(lf_p[c], hf_p[c], &prev_vec[c], lf_tmp[c], shift, shift_mode, 1, all_dense);
            }
            else {
                idwt_horiz_step16_avx2(lf_p[c], hf_p[c], &prev_vec[c], lf_tmp[c], shift, shift_mode, 0, all_dense);
            }
            lf_p[c] += 8;
            if (all_dense || hf_p[c]) {
                hf_p[c] += 8;
            }
        }
        for (uint32_t k = 0; k < 16; k += 8) {
            const uint32_t xo = x + k;
            __m256i e0, d0, e1, d1, e2, d2;
            IDWT_VERT_COMP_AVX2(lf_tmp[0] + k, in_hf0[0], in_hf1[0], in_out0[0], out2[0], e0, d0);
            IDWT_VERT_COMP_AVX2(lf_tmp[1] + k, in_hf0[1], in_hf1[1], in_out0[1], out2[1], e1, d1);
            IDWT_VERT_COMP_AVX2(lf_tmp[2] + k, in_hf0[2], in_hf1[2], in_out0[2], out2[2], e2, d2);

            const __m256i og = _mm256_sub_epi32(d0, _mm256_srai_epi32(_mm256_add_epi32(d1, d2), 2));
            const __m256i or_ = _mm256_add_epi32(og, d2);
            const __m256i ob = _mm256_add_epi32(og, d1);
            __m256i vor = dzeta_imm == 0 ? _mm256_add_epi32(or_, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(or_, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(or_, round_v), dzeta));
            __m256i vog = dzeta_imm == 0 ? _mm256_add_epi32(og, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(og, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(og, round_v), dzeta));
            __m256i vob = dzeta_imm == 0 ? _mm256_add_epi32(ob, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(ob, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(ob, round_v), dzeta));

            const __m256i eg = _mm256_sub_epi32(e0, _mm256_srai_epi32(_mm256_add_epi32(e1, e2), 2));
            const __m256i er = _mm256_add_epi32(eg, e2);
            const __m256i eb = _mm256_add_epi32(eg, e1);
            __m256i ver = dzeta_imm == 0 ? _mm256_add_epi32(er, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(er, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(er, round_v), dzeta));
            __m256i veg = dzeta_imm == 0 ? _mm256_add_epi32(eg, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(eg, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(eg, round_v), dzeta));
            __m256i veb = dzeta_imm == 0 ? _mm256_add_epi32(eb, round_v)
                                         : (dzeta_imm > 0 ? _mm256_srai_epi32(_mm256_add_epi32(eb, round_v), dzeta_imm)
                                                          : _mm256_srai_epi32(_mm256_add_epi32(eb, round_v), dzeta));

            __m256i pr = _mm256_permute4x64_epi64(
                _mm256_packus_epi32(_mm256_min_epi32(vor, max_v), _mm256_min_epi32(ver, max_v)), 0xD8);
            __m256i pg = _mm256_permute4x64_epi64(
                _mm256_packus_epi32(_mm256_min_epi32(vog, max_v), _mm256_min_epi32(veg, max_v)), 0xD8);
            __m256i pb = _mm256_permute4x64_epi64(
                _mm256_packus_epi32(_mm256_min_epi32(vob, max_v), _mm256_min_epi32(veb, max_v)), 0xD8);
            if (has_msb) {
                pr = _mm256_slli_epi16(pr, msb_shift);
                pg = _mm256_slli_epi16(pg, msb_shift);
                pb = _mm256_slli_epi16(pb, msb_shift);
            }
            _mm_storeu_si128((__m128i *)(img_odd[0] + xo), _mm256_castsi256_si128(pr));
            _mm_storeu_si128((__m128i *)(img_even[0] + xo), _mm256_extracti128_si256(pr, 1));
            _mm_storeu_si128((__m128i *)(img_odd[1] + xo), _mm256_castsi256_si128(pg));
            _mm_storeu_si128((__m128i *)(img_even[1] + xo), _mm256_extracti128_si256(pg, 1));
            _mm_storeu_si128((__m128i *)(img_odd[2] + xo), _mm256_castsi256_si128(pb));
            _mm_storeu_si128((__m128i *)(img_even[2] + xo), _mm256_extracti128_si256(pb, 1));
        }
        x += 16;
    }
}
#undef IDWT_VERT_COMP_AVX2

static IDWT_AVX2_NOINLINE void idwt_hv_rct_out_8bit_cold_avx2(const int32_t *lf_p[3], const int16_t *hf_p[3],
                                                              const int32_t *in_hf0[3], const int32_t *in_hf1[3],
                                                              const int32_t *in_out0[3], int32_t *out2[3], uint8_t *img_odd[3],
                                                              uint8_t *img_even[3], int32_t prev_even[3], __m256i prev_vec[3],
                                                              uint32_t len, uint8_t shift, int32_t dzeta, uint32_t depth,
                                                              int32_t round, int32_t m, __m256i round_v, __m256i max_v) {
    if ((len & 15u) == 0 && len >= 16u && depth == 8 && shift == 0 && dzeta == 0) {
        const int32_t vec_iters = (int32_t)(len >> 4);
        idwt_hv_rct_out_8bit_loop_avx2(lf_p,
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
                                       1,
                                       0,
                                       0,
                                       1,
                                       0);
        return;
    }

    const int32_t simd_batch = (int32_t)((len - 2u) / 16u);
    if (simd_batch > 0) {
        idwt_hv_rct_out_8bit_loop_avx2(lf_p,
                                       hf_p,
                                       in_hf0,
                                       in_hf1,
                                       in_out0,
                                       out2,
                                       img_odd,
                                       img_even,
                                       prev_vec,
                                       simd_batch,
                                       shift,
                                       dzeta,
                                       round_v,
                                       max_v,
                                       depth == 8,
                                       -1,
                                       -1,
                                       0,
                                       0);
        for (uint32_t c = 0; c < 3; c++) {
            prev_even[c] = _mm256_extract_epi32(prev_vec[c], 7);
        }
    }

    uint32_t x = (uint32_t)simd_batch * 16u;
    idwt_vert_rct_out_scalar_8bit_avx2(prev_even, x, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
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
        idwt_vert_rct_out_scalar_8bit_avx2(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        idwt_vert_rct_out_scalar_8bit_avx2(next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
    if (len & 1u) {
        int32_t odd_val[3], next_even[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            next_even[c] = lf_p[c][1] - ((h0 + 1) >> 1);
            odd_val[c] = h0 + ((prev_even[c] + next_even[c]) >> 1);
        }
        idwt_vert_rct_out_scalar_8bit_avx2(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
        idwt_vert_rct_out_scalar_8bit_avx2(next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
    else {
        int32_t odd_val[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            odd_val[c] = h0 + prev_even[c];
        }
        idwt_vert_rct_out_scalar_8bit_avx2(odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m);
    }
}

void idwt_horiz_lf32_hf16_vert_rct_output_8bit_avx2(const int32_t *in_lf[3], const int16_t *in_hf[3], const int32_t *in_hf0[3],
                                                    const int32_t *in_hf1[3], const int32_t *in_out0[3], int32_t *out2[3],
                                                    uint8_t *img_odd[3], uint8_t *img_even[3], uint32_t len, uint8_t shift,
                                                    uint32_t bw, uint32_t depth) {
    assert(len >= 2);
    const int32_t dzeta = (int32_t)(bw - depth);
    const int32_t round = (int32_t)(((1u << bw) >> 1) + ((1u << dzeta) >> 1));
    const int32_t m = (1 << depth) - 1;
    const __m256i round_v = _mm256_set1_epi32(round);
    const __m256i max_v = _mm256_set1_epi32(m);

    const int32_t *lf_p[3] = {in_lf[0], in_lf[1], in_lf[2]};
    const int16_t *hf_p[3] = {in_hf[0], in_hf[1], in_hf[2]};
    int32_t prev_even[3];
    __m256i prev_vec[3];
    for (uint32_t c = 0; c < 3; c++) {
        assert((in_hf0[c] == NULL) == (in_hf1[c] == NULL));
        prev_even[c] = hf_p[c] ? (lf_p[c][0] - (((LSHIFT32(hf_p[c][0], shift)) + 1) >> 1)) : lf_p[c][0];
        prev_vec[c] = _mm256_set1_epi32(prev_even[c]);
    }

    if ((len & 15u) == 0 && len >= 16u && depth == 8 && shift == 8 && dzeta == 12) {
        const int32_t vec_iters = (int32_t)(len >> 4);
        const int all_dense = (hf_p[0] && hf_p[1] && hf_p[2] && in_hf0[0] && in_hf0[1] && in_hf0[2]);
        if (all_dense) {
            idwt_hv_rct_out_8bit_loop_avx2(lf_p,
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
                                           1,
                                           8,
                                           12,
                                           1,
                                           1);
        }
        else {
            idwt_hv_rct_out_8bit_loop_avx2(lf_p,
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
                                           1,
                                           8,
                                           12,
                                           1,
                                           0);
        }
        return;
    }

    idwt_hv_rct_out_8bit_cold_avx2(lf_p,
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
                                   depth,
                                   round,
                                   m,
                                   round_v,
                                   max_v);
}

static IDWT_AVX2_NOINLINE void idwt_hv_rct_out_16bit_cold_avx2(const int32_t *lf_p[3], const int16_t *hf_p[3],
                                                               const int32_t *in_hf0[3], const int32_t *in_hf1[3],
                                                               const int32_t *in_out0[3], int32_t *out2[3], uint16_t *img_odd[3],
                                                               uint16_t *img_even[3], int32_t prev_even[3], __m256i prev_vec[3],
                                                               uint32_t len, uint8_t shift, int32_t dzeta, int32_t round,
                                                               int32_t m, int32_t msb_shift, __m256i round_v, __m256i max_v) {
    if ((len & 15u) == 0 && len >= 16u && !msb_shift && shift == 0 && dzeta == 0) {
        const int32_t vec_iters = (int32_t)(len >> 4);
        idwt_hv_rct_out_16bit_loop_avx2(lf_p,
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

    const int32_t simd_batch = (int32_t)((len - 2u) / 16u);
    if (simd_batch > 0) {
        idwt_hv_rct_out_16bit_loop_avx2(lf_p,
                                        hf_p,
                                        in_hf0,
                                        in_hf1,
                                        in_out0,
                                        out2,
                                        img_odd,
                                        img_even,
                                        prev_vec,
                                        simd_batch,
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
            prev_even[c] = _mm256_extract_epi32(prev_vec[c], 7);
        }
    }

    uint32_t x = (uint32_t)simd_batch * 16u;
    idwt_vert_rct_out_scalar_16bit_avx2(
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
        idwt_vert_rct_out_scalar_16bit_avx2(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        idwt_vert_rct_out_scalar_16bit_avx2(
            next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
    if (len & 1u) {
        int32_t odd_val[3], next_even[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            next_even[c] = lf_p[c][1] - ((h0 + 1) >> 1);
            odd_val[c] = h0 + ((prev_even[c] + next_even[c]) >> 1);
        }
        idwt_vert_rct_out_scalar_16bit_avx2(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
        idwt_vert_rct_out_scalar_16bit_avx2(
            next_even, x + 2, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
    else {
        int32_t odd_val[3];
        for (uint32_t c = 0; c < 3; c++) {
            const int32_t h0 = hf_p[c] ? LSHIFT32(hf_p[c][0], shift) : 0;
            odd_val[c] = h0 + prev_even[c];
        }
        idwt_vert_rct_out_scalar_16bit_avx2(
            odd_val, x + 1, in_hf0, in_hf1, in_out0, out2, img_odd, img_even, round, dzeta, m, msb_shift);
    }
}

void idwt_horiz_lf32_hf16_vert_rct_output_16bit_avx2(const int32_t *in_lf[3], const int16_t *in_hf[3], const int32_t *in_hf0[3],
                                                     const int32_t *in_hf1[3], const int32_t *in_out0[3], int32_t *out2[3],
                                                     uint16_t *img_odd[3], uint16_t *img_even[3], uint32_t len, uint8_t shift,
                                                     uint32_t bw, uint32_t depth, uint8_t msb_aligned) {
    assert(len >= 2);
    const int32_t dzeta = (int32_t)(bw - depth);
    const int32_t round = (int32_t)(((1u << bw) >> 1) + ((1u << dzeta) >> 1));
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = msb_aligned ? (int32_t)(16u - depth) : 0;
    const __m256i round_v = _mm256_set1_epi32(round);
    const __m256i max_v = _mm256_set1_epi32(m);

    const int32_t *lf_p[3] = {in_lf[0], in_lf[1], in_lf[2]};
    const int16_t *hf_p[3] = {in_hf[0], in_hf[1], in_hf[2]};
    int32_t prev_even[3];
    __m256i prev_vec[3];
    for (uint32_t c = 0; c < 3; c++) {
        assert((in_hf0[c] == NULL) == (in_hf1[c] == NULL));
        prev_even[c] = hf_p[c] ? (lf_p[c][0] - (((LSHIFT32(hf_p[c][0], shift)) + 1) >> 1)) : lf_p[c][0];
        prev_vec[c] = _mm256_set1_epi32(prev_even[c]);
    }

    if ((len & 15u) == 0 && len >= 16u && !msb_shift && shift == 8 && dzeta == 10) {
        const int32_t vec_iters = (int32_t)(len >> 4);
        const int all_dense = (hf_p[0] && hf_p[1] && hf_p[2] && in_hf0[0] && in_hf0[1] && in_hf0[2]);
        if (all_dense) {
            idwt_hv_rct_out_16bit_loop_avx2(lf_p,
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
            idwt_hv_rct_out_16bit_loop_avx2(lf_p,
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

    idwt_hv_rct_out_16bit_cold_avx2(lf_p,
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
