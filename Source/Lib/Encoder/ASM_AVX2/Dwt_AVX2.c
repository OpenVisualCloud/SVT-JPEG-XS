/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include <immintrin.h>
#include "Codestream.h"
#include "Dwt.h"
#include "Dwt_AVX2.h"

void dwt_horizontal_line_avx2(int32_t* out_lf, int32_t* out_hf, const int32_t* in, uint32_t len) {
    if (len < 16 || len == 17) {
        dwt_horizontal_line_c(out_lf, out_hf, in, len);
        return;
    }

    const int exact_16 = ((len & 15u) == 0);
    const uint32_t count = ((len - 1) / 2);
    const uint32_t vec_iters = exact_16 ? (len >> 4) : (count / 8);
    const __m256i two = _mm256_set1_epi32(2);
    /* Lane 0 duplicates hf[0] so (hf[0] + hf[0] + 2) >> 2 == (hf[0] + 1) >> 1 matches
     * the left-boundary formula exactly, allowing stores to start at out_hf[0] and out_lf[0]
     * (naturally aligned to the output buffer base) and eliminating store-to-load forwarding
     * misses in subsequent DWT levels and image_shift_avx2.
     * Lane 7 of last_p2_idx duplicates in_0[7] so (x + x) >> 1 == x on exact_16 right
     * boundaries (valid for JPEG-XS DWT coefficients where |x| < 2^30). */
    const __m256i first_hf_m1_idx = _mm256_setr_epi32(0, 0, 1, 2, 3, 4, 5, 6);
    const __m256i last_p2_idx = _mm256_setr_epi32(1, 2, 3, 4, 5, 6, 7, 7);

    __m256 in_A = _mm256_loadu_ps((const float*)in);
    __m256 in_B = _mm256_loadu_ps((const float*)(in + 8));
    __m256i in_A_next = (vec_iters > 1) ? _mm256_loadu_si256((const __m256i*)(in + 16))
                                        : (exact_16 ? _mm256_setzero_si256() : _mm256_set1_epi32(in[16]));

    __m256i in_0 = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(in_A, in_B, 0x88)), 0xD8);
    __m256i in_1 = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(in_A, in_B, 0xDD)), 0xD8);
    __m256i in_2 = (vec_iters == 1 && exact_16) ? _mm256_permutevar8x32_epi32(in_0, last_p2_idx)
                                                : _mm256_alignr_epi8(_mm256_permute2x128_si256(in_0, in_A_next, 0x21), in_0, 4);

    __m256i hf_out = _mm256_sub_epi32(in_1, _mm256_srai_epi32(_mm256_add_epi32(in_0, in_2), 1));
    _mm256_storeu_si256((__m256i*)out_hf, hf_out);

    __m256i hf_m1 = _mm256_permutevar8x32_epi32(hf_out, first_hf_m1_idx);
    __m256i lf = _mm256_add_epi32(in_0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_out, hf_m1), two), 2));
    _mm256_storeu_si256((__m256i*)out_lf, lf);

    if (vec_iters == 1 && exact_16) {
        return;
    }

    __m256i prev_hf = hf_out;
    in_A = _mm256_castsi256_ps(in_A_next);
    uint32_t id = 8;

    if (vec_iters > 1) {
        const uint32_t mid_end = (vec_iters - 1) * 8;
        for (; id < mid_end; id += 8) {
            in_B = _mm256_loadu_ps((const float*)(&in[id * 2 + 8]));
            in_A_next = _mm256_loadu_si256((const __m256i*)(&in[id * 2 + 16]));

            in_0 = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(in_A, in_B, 0x88)), 0xD8);
            in_1 = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(in_A, in_B, 0xDD)), 0xD8);
            in_2 = _mm256_alignr_epi8(_mm256_permute2x128_si256(in_0, in_A_next, 0x21), in_0, 4);

            hf_out = _mm256_sub_epi32(in_1, _mm256_srai_epi32(_mm256_add_epi32(in_0, in_2), 1));
            _mm256_storeu_si256((__m256i*)(out_hf + id), hf_out);

            hf_m1 = _mm256_alignr_epi8(hf_out, _mm256_permute2x128_si256(prev_hf, hf_out, 0x21), 12);
            prev_hf = hf_out;

            lf = _mm256_add_epi32(in_0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_out, hf_m1), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + id), lf);

            in_A = _mm256_castsi256_ps(in_A_next);
        }
        /* Final vector iteration: exact_16 mirrors even[7] directly; otherwise only in[id*2+16] is read. */
        in_B = _mm256_loadu_ps((const float*)(&in[id * 2 + 8]));

        in_0 = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(in_A, in_B, 0x88)), 0xD8);
        in_1 = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(in_A, in_B, 0xDD)), 0xD8);
        in_2 = exact_16 ? _mm256_permutevar8x32_epi32(in_0, last_p2_idx)
                        : _mm256_alignr_epi8(_mm256_permute2x128_si256(in_0, _mm256_set1_epi32(in[id * 2 + 16]), 0x21), in_0, 4);

        hf_out = _mm256_sub_epi32(in_1, _mm256_srai_epi32(_mm256_add_epi32(in_0, in_2), 1));
        _mm256_storeu_si256((__m256i*)(out_hf + id), hf_out);

        hf_m1 = _mm256_alignr_epi8(hf_out, _mm256_permute2x128_si256(prev_hf, hf_out, 0x21), 12);
        lf = _mm256_add_epi32(in_0, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_out, hf_m1), two), 2));
        _mm256_storeu_si256((__m256i*)(out_lf + id), lf);

        if (exact_16) {
            return;
        }
        id += 8;
    }

    for (; id < count; id++) {
        out_hf[id] = in[id * 2 + 1] - ((in[id * 2] + in[id * 2 + 2]) >> 1);
        out_lf[id] = in[id * 2] + ((out_hf[id - 1] + out_hf[id] + 2) >> 2);
    }

    if (!(len & 1)) {
        out_hf[len / 2 - 1] = in[len - 1] - in[len - 2];
        out_lf[len / 2 - 1] = in[len - 2] + ((out_hf[len / 2 - 2] + out_hf[len / 2 - 1] + 2) >> 2);
    }
    else { //if (len & 1){
        out_lf[len / 2] = in[len - 1] + ((out_hf[len / 2 - 1] + 1) >> 1);
    }
}

/*Optimization Vertical lines loops to AVX*/
void transform_vertical_loop_hf_line_0_avx2(uint32_t width, int32_t* out_hf, const int32_t* line_0, const int32_t* line_1) {
    uint32_t i = 0;
    for (; (i + 7) < width; i += 8) {
        __m256i l0 = _mm256_loadu_si256((__m256i*)(line_0 + i));
        __m256i l1 = _mm256_loadu_si256((__m256i*)(line_1 + i));
        _mm256_storeu_si256((__m256i*)(out_hf + i), _mm256_sub_epi32(l1, l0));
    }
    for (; i < width; i++) {
        out_hf[i] = line_1[i] - line_0[i];
    }
}

void transform_vertical_loop_lf_line_0_avx2(uint32_t width, int32_t* out_lf, const int32_t* in_hf, const int32_t* line_0) {
    const __m256i one = _mm256_set1_epi32(1);
    uint32_t i = 0;
    for (; (i + 7) < width; i += 8) {
        __m256i l0 = _mm256_loadu_si256((__m256i*)(line_0 + i));
        __m256i next = _mm256_loadu_si256((__m256i*)(in_hf + i));

        next = _mm256_add_epi32(next, one);
        next = _mm256_srai_epi32(next, 1);
        next = _mm256_add_epi32(next, l0);
        _mm256_storeu_si256((__m256i*)(out_lf + i), next);
    }
    for (; i < width; i++) {
        out_lf[i] = line_0[i] + ((in_hf[i] + 1) >> 1);
    }
}

void transform_vertical_loop_lf_hf_line_0_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_0,
                                               const int32_t* line_1, const int32_t* line_2) {
    const __m256i one = _mm256_set1_epi32(1);
    uint32_t i = 0;
    for (; (i + 7) < width; i += 8) {
        __m256i l0 = _mm256_loadu_si256((__m256i*)(line_0 + i));
        __m256i l1 = _mm256_loadu_si256((__m256i*)(line_1 + i));
        __m256i l2 = _mm256_loadu_si256((__m256i*)(line_2 + i));

        __m256i out_tmp = _mm256_add_epi32(l0, l2);
        out_tmp = _mm256_srai_epi32(out_tmp, 1);
        out_tmp = _mm256_sub_epi32(l1, out_tmp);
        _mm256_storeu_si256((__m256i*)(out_hf + i), out_tmp);

        out_tmp = _mm256_add_epi32(out_tmp, one);
        out_tmp = _mm256_srai_epi32(out_tmp, 1);
        out_tmp = _mm256_add_epi32(out_tmp, l0);
        _mm256_storeu_si256((__m256i*)(out_lf + i), out_tmp);
    }
    for (; i < width; i++) {
        out_hf[i] = line_1[i] - ((line_0[i] + line_2[i]) >> 1);
        out_lf[i] = line_0[i] + ((out_hf[i] + 1) >> 1);
    }
}

void transform_vertical_loop_lf_hf_line_x_prev_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_p6,
                                                    const int32_t* line_p5, const int32_t* line_p4, const int32_t* line_p3,
                                                    const int32_t* line_p2) {
    const __m256i two = _mm256_set1_epi32(2);
    uint32_t i = 0;
    for (; (i + 7) < width; i += 8) {
        __m256i lp6 = _mm256_loadu_si256((__m256i*)(line_p6 + i));
        __m256i lp5 = _mm256_loadu_si256((__m256i*)(line_p5 + i));
        __m256i lp4 = _mm256_loadu_si256((__m256i*)(line_p4 + i));
        __m256i lp3 = _mm256_loadu_si256((__m256i*)(line_p3 + i));
        __m256i lp2 = _mm256_loadu_si256((__m256i*)(line_p2 + i));

        __m256i out_hf_vec = _mm256_add_epi32(lp4, lp2);
        out_hf_vec = _mm256_srai_epi32(out_hf_vec, 1);
        out_hf_vec = _mm256_sub_epi32(lp3, out_hf_vec);
        _mm256_storeu_si256((__m256i*)(out_hf + i), out_hf_vec);

        __m256i tmp_hf = _mm256_add_epi32(lp6, lp4);
        tmp_hf = _mm256_srai_epi32(tmp_hf, 1);
        tmp_hf = _mm256_sub_epi32(lp5, tmp_hf);
        tmp_hf = _mm256_add_epi32(tmp_hf, out_hf_vec);
        tmp_hf = _mm256_add_epi32(tmp_hf, two);
        tmp_hf = _mm256_srai_epi32(tmp_hf, 2);
        tmp_hf = _mm256_add_epi32(tmp_hf, lp4);
        _mm256_storeu_si256((__m256i*)(out_lf + i), tmp_hf);
    }
    for (; i < width; i++) {
        out_hf[i] = line_p3[i] - ((line_p4[i] + line_p2[i]) >> 1);
        int32_t out_tmp_line_56_HF_next_local = line_p5[i] - ((line_p6[i] + line_p4[i]) >> 1);
        out_lf[i] = line_p4[i] + ((out_tmp_line_56_HF_next_local + out_hf[i] + 2) >> 2);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* in_hf_prev,
                                                  const int32_t* line_0, const int32_t* line_1, const int32_t* line_2) {
    const __m256i two = _mm256_set1_epi32(2);
    uint32_t i = 0;
    for (; i + 16 <= width; i += 16) {
        const __m256i l0_a = _mm256_loadu_si256((const __m256i*)(line_0 + i));
        const __m256i l1_a = _mm256_loadu_si256((const __m256i*)(line_1 + i));
        const __m256i l2_a = _mm256_loadu_si256((const __m256i*)(line_2 + i));
        const __m256i prev_a = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));

        const __m256i l0_b = _mm256_loadu_si256((const __m256i*)(line_0 + i + 8));
        const __m256i l1_b = _mm256_loadu_si256((const __m256i*)(line_1 + i + 8));
        const __m256i l2_b = _mm256_loadu_si256((const __m256i*)(line_2 + i + 8));
        const __m256i prev_b = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));

        const __m256i hf_a = _mm256_sub_epi32(l1_a, _mm256_srai_epi32(_mm256_add_epi32(l0_a, l2_a), 1));
        const __m256i hf_b = _mm256_sub_epi32(l1_b, _mm256_srai_epi32(_mm256_add_epi32(l0_b, l2_b), 1));
        _mm256_storeu_si256((__m256i*)(out_hf + i), hf_a);
        _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_b);

        const __m256i lf_a = _mm256_add_epi32(l0_a, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_a, prev_a), two), 2));
        const __m256i lf_b = _mm256_add_epi32(l0_b, _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_b, prev_b), two), 2));
        _mm256_storeu_si256((__m256i*)(out_lf + i), lf_a);
        _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_b);
    }
    for (; (i + 7) < width; i += 8) {
        __m256i l0 = _mm256_loadu_si256((__m256i*)(line_0 + i));
        __m256i l1 = _mm256_loadu_si256((__m256i*)(line_1 + i));
        __m256i l2 = _mm256_loadu_si256((__m256i*)(line_2 + i));
        __m256i prev = _mm256_loadu_si256((__m256i*)(in_hf_prev + i));

        __m256i out_tmp = _mm256_add_epi32(l0, l2);
        out_tmp = _mm256_srai_epi32(out_tmp, 1);
        out_tmp = _mm256_sub_epi32(l1, out_tmp);
        _mm256_storeu_si256((__m256i*)(out_hf + i), out_tmp);

        out_tmp = _mm256_add_epi32(out_tmp, prev);
        out_tmp = _mm256_add_epi32(out_tmp, two);
        out_tmp = _mm256_srai_epi32(out_tmp, 2);
        out_tmp = _mm256_add_epi32(out_tmp, l0);
        _mm256_storeu_si256((__m256i*)(out_lf + i), out_tmp);
    }
    for (; i < width; i++) {
        out_hf[i] = line_1[i] - ((line_0[i] + line_2[i]) >> 1);
        out_lf[i] = line_0[i] + ((in_hf_prev[i] + out_hf[i] + 2) >> 2);
    }
}

void transform_vertical_loop_lf_hf_hf_line_last_even_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                          const int32_t* in_hf_prev, const int32_t* line_0,
                                                          const int32_t* line_1) {
    const __m256i two = _mm256_set1_epi32(2);
    uint32_t i = 0;
    for (; (i + 7) < width; i += 8) {
        __m256i l0 = _mm256_loadu_si256((__m256i*)(line_0 + i));
        __m256i l1 = _mm256_loadu_si256((__m256i*)(line_1 + i));
        __m256i prev = _mm256_loadu_si256((__m256i*)(in_hf_prev + i));
        __m256i out_tmp = _mm256_sub_epi32(l1, l0);
        _mm256_storeu_si256((__m256i*)(out_hf + i), out_tmp);

        out_tmp = _mm256_add_epi32(out_tmp, prev);
        out_tmp = _mm256_add_epi32(out_tmp, two);
        out_tmp = _mm256_srai_epi32(out_tmp, 2);
        out_tmp = _mm256_add_epi32(out_tmp, l0);
        _mm256_storeu_si256((__m256i*)(out_lf + i), out_tmp);
    }
    for (; i < width; i++) {
        out_hf[i] = line_1[i] - line_0[i];
        out_lf[i] = line_0[i] + ((in_hf_prev[i] + out_hf[i] + 2) >> 2);
    }
}

void transform_V1_Hx_precinct_recalc_HF_prev_avx2(uint32_t width, int32_t* out_tmp_line_HF_next, const int32_t* line_0,
                                                  const int32_t* line_1, const int32_t* line_2) {
    uint32_t i = 0;
    for (; (i + 7) < width; i += 8) {
        __m256i l0 = _mm256_loadu_si256((__m256i*)(line_0 + i));
        __m256i l1 = _mm256_loadu_si256((__m256i*)(line_1 + i));
        __m256i l2 = _mm256_loadu_si256((__m256i*)(line_2 + i));

        __m256i out_tmp = _mm256_add_epi32(l0, l2);
        out_tmp = _mm256_srai_epi32(out_tmp, 1);
        out_tmp = _mm256_sub_epi32(l1, out_tmp);
        _mm256_storeu_si256((__m256i*)(out_tmp_line_HF_next + i), out_tmp);
    }
    for (; i < width; i++) {
        out_tmp_line_HF_next[i] = line_1[i] - ((line_0[i] + line_2[i]) >> 1);
    }
}

#define DWT_INPUT_PREFETCH_AVX2 4096

/* Fused vertical 5/3 lifting step + linear input scaling for 8-bit/16-bit/16-bit-MSB planar lines.
 * Algebraic invariant: since l_k = (u_k << shift) - offset, the DC offset cancels identically in
 * hf = l1 - ((l0 + l2) >> 1) = (u1 << shift) - (((u0 + u2) << shift) >> 1), and for JPEG XS
 * Bw <= 20 we have (u0 + u2) << shift <= 2 * 2^20 << 2^31 so 32-bit signed arithmetic never overflows. */
void transform_vertical_loop_lf_hf_hf_line_x_input_8bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                             const int32_t* in_hf_prev, const uint8_t* line_0,
                                                             const uint8_t* line_1, const uint8_t* line_2, uint8_t shift,
                                                             int32_t offset) {
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i offset_v = _mm256_set1_epi32(offset);
    uint32_t i = 0;
    if (shift == 12) {
        for (; i + 16 <= width; i += 16) {
            if ((i & 63u) == 0) {
                _mm_prefetch((const char*)(line_0 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            }
            const __m128i r0 = _mm_loadu_si128((const __m128i*)(line_0 + i));
            const __m128i r1 = _mm_loadu_si128((const __m128i*)(line_1 + i));
            const __m128i r2 = _mm_loadu_si128((const __m128i*)(line_2 + i));

            const __m256i u0_a = _mm256_cvtepu8_epi32(r0);
            const __m256i u1_a = _mm256_cvtepu8_epi32(r1);
            const __m256i u2_a = _mm256_cvtepu8_epi32(r2);
            const __m256i prev_a = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_a = _mm256_sub_epi32(_mm256_slli_epi32(u1_a, 12),
                                                  _mm256_slli_epi32(_mm256_add_epi32(u0_a, u2_a), 11));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_a);
            const __m256i lf_a = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_a, 12), offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_a, prev_a), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_a);

            const __m256i u0_b = _mm256_cvtepu8_epi32(_mm_srli_si128(r0, 8));
            const __m256i u1_b = _mm256_cvtepu8_epi32(_mm_srli_si128(r1, 8));
            const __m256i u2_b = _mm256_cvtepu8_epi32(_mm_srli_si128(r2, 8));
            const __m256i prev_b = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_b = _mm256_sub_epi32(_mm256_slli_epi32(u1_b, 12),
                                                  _mm256_slli_epi32(_mm256_add_epi32(u0_b, u2_b), 11));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_b);
            const __m256i lf_b = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_b, 12), offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_b, prev_b), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_b);
        }
    }
    else {
        for (; i + 16 <= width; i += 16) {
            if ((i & 63u) == 0) {
                _mm_prefetch((const char*)(line_0 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            }
            const __m128i r0 = _mm_loadu_si128((const __m128i*)(line_0 + i));
            const __m128i r1 = _mm_loadu_si128((const __m128i*)(line_1 + i));
            const __m128i r2 = _mm_loadu_si128((const __m128i*)(line_2 + i));

            const __m256i u0_a = _mm256_cvtepu8_epi32(r0);
            const __m256i u1_a = _mm256_cvtepu8_epi32(r1);
            const __m256i u2_a = _mm256_cvtepu8_epi32(r2);
            const __m256i prev_a = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_a = _mm256_sub_epi32(_mm256_slli_epi32(u1_a, shift),
                                                  _mm256_srai_epi32(_mm256_slli_epi32(_mm256_add_epi32(u0_a, u2_a), shift), 1));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_a);
            const __m256i lf_a = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_a, shift), offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_a, prev_a), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_a);

            const __m256i u0_b = _mm256_cvtepu8_epi32(_mm_srli_si128(r0, 8));
            const __m256i u1_b = _mm256_cvtepu8_epi32(_mm_srli_si128(r1, 8));
            const __m256i u2_b = _mm256_cvtepu8_epi32(_mm_srli_si128(r2, 8));
            const __m256i prev_b = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_b = _mm256_sub_epi32(_mm256_slli_epi32(u1_b, shift),
                                                  _mm256_srai_epi32(_mm256_slli_epi32(_mm256_add_epi32(u0_b, u2_b), shift), 1));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_b);
            const __m256i lf_b = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_b, shift), offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_b, prev_b), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_b);
        }
    }
    for (; i < width; i++) {
        const int32_t l0 = (int32_t)((uint32_t)line_0[i] << shift) - offset;
        const int32_t l1 = (int32_t)((uint32_t)line_1[i] << shift) - offset;
        const int32_t l2 = (int32_t)((uint32_t)line_2[i] << shift) - offset;
        const int32_t hf = l1 - ((l0 + l2) >> 1);
        out_hf[i] = hf;
        out_lf[i] = l0 + ((in_hf_prev[i] + hf + 2) >> 2);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                              const int32_t* in_hf_prev, const uint16_t* line_0,
                                                              const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                              int32_t offset, uint8_t bit_depth) {
    const uint16_t mask_s = (uint16_t)((1u << bit_depth) - 1u);
    const __m128i mask_v = _mm_set1_epi16((short)mask_s);
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i offset_v = _mm256_set1_epi32(offset);
    uint32_t i = 0;
    if (shift == 10) {
        for (; i + 16 <= width; i += 16) {
            if ((i & 31u) == 0) {
                _mm_prefetch((const char*)(line_0 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            }
            const __m256i u0_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_0 + i)), mask_v));
            const __m256i u1_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_1 + i)), mask_v));
            const __m256i u2_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_2 + i)), mask_v));
            const __m256i prev_a = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_a = _mm256_sub_epi32(_mm256_slli_epi32(u1_a, 10),
                                                  _mm256_slli_epi32(_mm256_add_epi32(u0_a, u2_a), 9));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_a);
            const __m256i lf_a = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_a, 10), offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_a, prev_a), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_a);

            const __m256i u0_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_0 + i + 8)), mask_v));
            const __m256i u1_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_1 + i + 8)), mask_v));
            const __m256i u2_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_2 + i + 8)), mask_v));
            const __m256i prev_b = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_b = _mm256_sub_epi32(_mm256_slli_epi32(u1_b, 10),
                                                  _mm256_slli_epi32(_mm256_add_epi32(u0_b, u2_b), 9));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_b);
            const __m256i lf_b = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_b, 10), offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_b, prev_b), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_b);
        }
    }
    else if (shift == 0) {
        for (; i + 16 <= width; i += 16) {
            if ((i & 31u) == 0) {
                _mm_prefetch((const char*)(line_0 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            }
            const __m256i u0_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_0 + i)), mask_v));
            const __m256i u1_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_1 + i)), mask_v));
            const __m256i u2_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_2 + i)), mask_v));
            const __m256i prev_a = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_a = _mm256_sub_epi32(u1_a, _mm256_srai_epi32(_mm256_add_epi32(u0_a, u2_a), 1));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_a);
            const __m256i lf_a = _mm256_add_epi32(_mm256_sub_epi32(u0_a, offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_a, prev_a), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_a);

            const __m256i u0_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_0 + i + 8)), mask_v));
            const __m256i u1_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_1 + i + 8)), mask_v));
            const __m256i u2_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_2 + i + 8)), mask_v));
            const __m256i prev_b = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_b = _mm256_sub_epi32(u1_b, _mm256_srai_epi32(_mm256_add_epi32(u0_b, u2_b), 1));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_b);
            const __m256i lf_b = _mm256_add_epi32(_mm256_sub_epi32(u0_b, offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_b, prev_b), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_b);
        }
    }
    else {
        for (; i + 16 <= width; i += 16) {
            if ((i & 31u) == 0) {
                _mm_prefetch((const char*)(line_0 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(line_2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            }
            const __m256i u0_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_0 + i)), mask_v));
            const __m256i u1_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_1 + i)), mask_v));
            const __m256i u2_a = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_2 + i)), mask_v));
            const __m256i prev_a = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_a = _mm256_sub_epi32(_mm256_slli_epi32(u1_a, shift),
                                                  _mm256_srai_epi32(_mm256_slli_epi32(_mm256_add_epi32(u0_a, u2_a), shift), 1));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_a);
            const __m256i lf_a = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_a, shift), offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_a, prev_a), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_a);

            const __m256i u0_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_0 + i + 8)), mask_v));
            const __m256i u1_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_1 + i + 8)), mask_v));
            const __m256i u2_b = _mm256_cvtepu16_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)(line_2 + i + 8)), mask_v));
            const __m256i prev_b = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_b = _mm256_sub_epi32(_mm256_slli_epi32(u1_b, shift),
                                                  _mm256_srai_epi32(_mm256_slli_epi32(_mm256_add_epi32(u0_b, u2_b), shift), 1));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_b);
            const __m256i lf_b = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_b, shift), offset_v),
                                                  _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_b, prev_b), two), 2));
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_b);
        }
    }
    for (; i < width; i++) {
        const int32_t l0 = (int32_t)(((uint32_t)(line_0[i] & mask_s)) << shift) - offset;
        const int32_t l1 = (int32_t)(((uint32_t)(line_1[i] & mask_s)) << shift) - offset;
        const int32_t l2 = (int32_t)(((uint32_t)(line_2[i] & mask_s)) << shift) - offset;
        const int32_t hf = l1 - ((l0 + l2) >> 1);
        out_hf[i] = hf;
        out_lf[i] = l0 + ((in_hf_prev[i] + hf + 2) >> 2);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                  const int32_t* in_hf_prev, const uint16_t* line_0,
                                                                  const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                                  int32_t offset) {
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i offset_v = _mm256_set1_epi32(offset);
    uint32_t i = 0;
    for (; i + 16 <= width; i += 16) {
        if ((i & 31u) == 0) {
            _mm_prefetch((const char*)(line_0 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            _mm_prefetch((const char*)(line_1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            _mm_prefetch((const char*)(line_2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
        }
        const __m256i u0_a = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i*)(line_0 + i)));
        const __m256i u1_a = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i*)(line_1 + i)));
        const __m256i u2_a = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i*)(line_2 + i)));
        const __m256i prev_a = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
        const __m256i hf_a = _mm256_sub_epi32(_mm256_slli_epi32(u1_a, shift),
                                              _mm256_srai_epi32(_mm256_slli_epi32(_mm256_add_epi32(u0_a, u2_a), shift), 1));
        _mm256_storeu_si256((__m256i*)(out_hf + i), hf_a);
        const __m256i lf_a = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_a, shift), offset_v),
                                              _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_a, prev_a), two), 2));
        _mm256_storeu_si256((__m256i*)(out_lf + i), lf_a);

        const __m256i u0_b = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i*)(line_0 + i + 8)));
        const __m256i u1_b = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i*)(line_1 + i + 8)));
        const __m256i u2_b = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i*)(line_2 + i + 8)));
        const __m256i prev_b = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
        const __m256i hf_b = _mm256_sub_epi32(_mm256_slli_epi32(u1_b, shift),
                                              _mm256_srai_epi32(_mm256_slli_epi32(_mm256_add_epi32(u0_b, u2_b), shift), 1));
        _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_b);
        const __m256i lf_b = _mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(u0_b, shift), offset_v),
                                              _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_b, prev_b), two), 2));
        _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_b);
    }
    for (; i < width; i++) {
        const int32_t l0 = (int32_t)((uint32_t)line_0[i] << shift) - offset;
        const int32_t l1 = (int32_t)((uint32_t)line_1[i] << shift) - offset;
        const int32_t l2 = (int32_t)((uint32_t)line_2[i] << shift) - offset;
        const int32_t hf = l1 - ((l0 + l2) >> 1);
        out_hf[i] = hf;
        out_lf[i] = l0 + ((in_hf_prev[i] + hf + 2) >> 2);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                             const int32_t* in_hf_prev, const uint8_t* r0, const uint8_t* g0,
                                                             const uint8_t* b0, const uint8_t* r1, const uint8_t* g1,
                                                             const uint8_t* b1, const uint8_t* r2, const uint8_t* g2,
                                                             const uint8_t* b2, uint8_t shift, int32_t offset) {
    if (shift == 1 || shift == 2) {
        transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_c(
            width, out_lf, out_hf, in_hf_prev, r0, g0, b0, r1, g1, b1, r2, g2, b2, shift, offset);
        return;
    }
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i offset_v = _mm256_set1_epi32(offset);
    uint32_t i = 0;

    if (shift == 12) {
        for (; i + 16 <= width; i += 16) {
            if ((i & 63u) == 0) {
                _mm_prefetch((const char*)(r1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(g1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(b1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(r2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(g2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(b2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            }
            const __m256i gr0 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g0 + i)));
            const __m256i y0 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r0 + i))),
                                                                 _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b0 + i)))),
                                                _mm256_add_epi16(gr0, gr0));
            const __m256i gr1 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g1 + i)));
            const __m256i y1 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r1 + i))),
                                                                 _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b1 + i)))),
                                                _mm256_add_epi16(gr1, gr1));
            const __m256i gr2 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g2 + i)));
            const __m256i y2 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r2 + i))),
                                                                 _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b2 + i)))),
                                                _mm256_add_epi16(gr2, gr2));

            const __m256i hf16 = _mm256_sub_epi16(_mm256_add_epi16(y1, y1), _mm256_add_epi16(y0, y2));

            const __m256i prev_lo = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_lo = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_castsi256_si128(hf16)), 9);
            const __m256i l0_lo = _mm256_sub_epi32(_mm256_slli_epi32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(y0)), 10),
                                                   offset_v);
            const __m256i lf_lo = _mm256_add_epi32(l0_lo,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_lo, prev_lo), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_lo);
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_lo);

            const __m256i prev_hi = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_hi = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_extracti128_si256(hf16, 1)), 9);
            const __m256i l0_hi = _mm256_sub_epi32(_mm256_slli_epi32(_mm256_cvtepu16_epi32(_mm256_extracti128_si256(y0, 1)), 10),
                                                   offset_v);
            const __m256i lf_hi = _mm256_add_epi32(l0_hi,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_hi, prev_hi), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_hi);
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_hi);
        }
    }
    else if (shift >= 3) {
        const uint8_t shift_m2 = shift - 2;
        const uint8_t shift_m3 = shift - 3;
        for (; i + 16 <= width; i += 16) {
            if ((i & 63u) == 0) {
                _mm_prefetch((const char*)(r1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(g1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(b1 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(r2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(g2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
                _mm_prefetch((const char*)(b2 + i) + DWT_INPUT_PREFETCH_AVX2, _MM_HINT_T0);
            }
            const __m256i gr0 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g0 + i)));
            const __m256i y0 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r0 + i))),
                                                                 _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b0 + i)))),
                                                _mm256_add_epi16(gr0, gr0));
            const __m256i gr1 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g1 + i)));
            const __m256i y1 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r1 + i))),
                                                                 _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b1 + i)))),
                                                _mm256_add_epi16(gr1, gr1));
            const __m256i gr2 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g2 + i)));
            const __m256i y2 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r2 + i))),
                                                                 _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b2 + i)))),
                                                _mm256_add_epi16(gr2, gr2));

            const __m256i hf16 = _mm256_sub_epi16(_mm256_add_epi16(y1, y1), _mm256_add_epi16(y0, y2));

            const __m256i prev_lo = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_lo = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_castsi256_si128(hf16)), shift_m3);
            const __m256i l0_lo = _mm256_sub_epi32(_mm256_slli_epi32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(y0)), shift_m2),
                                                   offset_v);
            const __m256i lf_lo = _mm256_add_epi32(l0_lo,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_lo, prev_lo), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_lo);
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_lo);

            const __m256i prev_hi = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_hi = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_extracti128_si256(hf16, 1)), shift_m3);
            const __m256i l0_hi = _mm256_sub_epi32(
                _mm256_slli_epi32(_mm256_cvtepu16_epi32(_mm256_extracti128_si256(y0, 1)), shift_m2), offset_v);
            const __m256i lf_hi = _mm256_add_epi32(l0_hi,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_hi, prev_hi), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_hi);
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_hi);
        }
    }
    else {
        for (; i + 16 <= width; i += 16) {
            const __m256i gr0 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g0 + i)));
            const __m256i q0 = _mm256_srli_epi16(
                _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r0 + i))),
                                                  _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b0 + i)))),
                                 _mm256_add_epi16(gr0, gr0)),
                2);
            const __m256i gr1 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g1 + i)));
            const __m256i q1 = _mm256_srli_epi16(
                _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r1 + i))),
                                                  _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b1 + i)))),
                                 _mm256_add_epi16(gr1, gr1)),
                2);
            const __m256i gr2 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g2 + i)));
            const __m256i q2 = _mm256_srli_epi16(
                _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(r2 + i))),
                                                  _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(b2 + i)))),
                                 _mm256_add_epi16(gr2, gr2)),
                2);

            const __m256i hf16 = _mm256_sub_epi16(q1, _mm256_srli_epi16(_mm256_add_epi16(q0, q2), 1));

            const __m256i prev_lo = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_lo = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(hf16));
            const __m256i l0_lo = _mm256_sub_epi32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(q0)), offset_v);
            const __m256i lf_lo = _mm256_add_epi32(l0_lo,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_lo, prev_lo), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_lo);
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_lo);

            const __m256i prev_hi = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_hi = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(hf16, 1));
            const __m256i l0_hi = _mm256_sub_epi32(_mm256_cvtepu16_epi32(_mm256_extracti128_si256(q0, 1)), offset_v);
            const __m256i lf_hi = _mm256_add_epi32(l0_hi,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_hi, prev_hi), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_hi);
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_hi);
        }
    }
    if (i < width) {
        transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_c(width - i,
                                                             out_lf + i,
                                                             out_hf + i,
                                                             in_hf_prev + i,
                                                             r0 + i,
                                                             g0 + i,
                                                             b0 + i,
                                                             r1 + i,
                                                             g1 + i,
                                                             b1 + i,
                                                             r2 + i,
                                                             g2 + i,
                                                             b2 + i,
                                                             shift,
                                                             offset);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                const int32_t* in_hf_prev, const uint8_t* a0, const uint8_t* g0,
                                                                const uint8_t* a1, const uint8_t* g1, const uint8_t* a2,
                                                                const uint8_t* g2, uint8_t shift) {
    const __m256i two = _mm256_set1_epi32(2);
    uint32_t i = 0;

    if (shift == 12) {
        for (; i + 16 <= width; i += 16) {
            const __m256i d0 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a0 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g0 + i))));
            const __m256i d1 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a1 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g1 + i))));
            const __m256i d2 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a2 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g2 + i))));
            const __m256i hf16 = _mm256_sub_epi16(_mm256_add_epi16(d1, d1), _mm256_add_epi16(d0, d2));

            const __m256i prev_lo = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_lo = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_castsi256_si128(hf16)), 11);
            const __m256i l0_lo = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_castsi256_si128(d0)), 12);
            const __m256i lf_lo = _mm256_add_epi32(l0_lo,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_lo, prev_lo), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_lo);
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_lo);

            const __m256i prev_hi = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_hi = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_extracti128_si256(hf16, 1)), 11);
            const __m256i l0_hi = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_extracti128_si256(d0, 1)), 12);
            const __m256i lf_hi = _mm256_add_epi32(l0_hi,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_hi, prev_hi), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_hi);
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_hi);
        }
    }
    else if (shift >= 1) {
        const uint8_t shift_m1 = shift - 1;
        for (; i + 16 <= width; i += 16) {
            const __m256i d0 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a0 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g0 + i))));
            const __m256i d1 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a1 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g1 + i))));
            const __m256i d2 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a2 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g2 + i))));
            const __m256i hf16 = _mm256_sub_epi16(_mm256_add_epi16(d1, d1), _mm256_add_epi16(d0, d2));

            const __m256i prev_lo = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_lo = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_castsi256_si128(hf16)), shift_m1);
            const __m256i l0_lo = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_castsi256_si128(d0)), shift);
            const __m256i lf_lo = _mm256_add_epi32(l0_lo,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_lo, prev_lo), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_lo);
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_lo);

            const __m256i prev_hi = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_hi = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_extracti128_si256(hf16, 1)), shift_m1);
            const __m256i l0_hi = _mm256_slli_epi32(_mm256_cvtepi16_epi32(_mm256_extracti128_si256(d0, 1)), shift);
            const __m256i lf_hi = _mm256_add_epi32(l0_hi,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_hi, prev_hi), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_hi);
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_hi);
        }
    }
    else {
        for (; i + 16 <= width; i += 16) {
            const __m256i d0 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a0 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g0 + i))));
            const __m256i d1 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a1 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g1 + i))));
            const __m256i d2 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a2 + i))),
                                                _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(g2 + i))));
            const __m256i hf16 = _mm256_sub_epi16(d1, _mm256_srai_epi16(_mm256_add_epi16(d0, d2), 1));

            const __m256i prev_lo = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i));
            const __m256i hf_lo = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(hf16));
            const __m256i l0_lo = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(d0));
            const __m256i lf_lo = _mm256_add_epi32(l0_lo,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_lo, prev_lo), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i), hf_lo);
            _mm256_storeu_si256((__m256i*)(out_lf + i), lf_lo);

            const __m256i prev_hi = _mm256_loadu_si256((const __m256i*)(in_hf_prev + i + 8));
            const __m256i hf_hi = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(hf16, 1));
            const __m256i l0_hi = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(d0, 1));
            const __m256i lf_hi = _mm256_add_epi32(l0_hi,
                                                   _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(hf_hi, prev_hi), two), 2));
            _mm256_storeu_si256((__m256i*)(out_hf + i + 8), hf_hi);
            _mm256_storeu_si256((__m256i*)(out_lf + i + 8), lf_hi);
        }
    }
    if (i < width) {
        transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_c(
            width - i, out_lf + i, out_hf + i, in_hf_prev + i, a0 + i, g0 + i, a1 + i, g1 + i, a2 + i, g2 + i, shift);
    }
}
