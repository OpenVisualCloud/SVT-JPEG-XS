/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "Enc_avx512.h"
#include "NltEnc_avx2.h"
#include "SvtLog.h"
#include "GcStageProcess.h"
#include <immintrin.h>
#include "Dwt.h"
#include "Codestream.h"
#include "encoder_dsp_rtcd.h"

static INLINE void loop_small_avx512(uint32_t len, uint32_t* id, const int32_t** tmp_in, int32_t** out_hf, int32_t** out_lf) {
    const __m128i two = _mm_set1_epi32(2);
    const __m256i reg_permutevar_mask = _mm256_setr_epi32(0x00, 0x02, 0x04, 0x06, 0x01, 0x03, 0x05, 0x07);
    __m128i prev_hf = _mm_set1_epi32((*out_hf)[*id - 1]);

    for (; *id < ((len - 1) / 2) - 3; *id += 4) {
        /* hf */
        __m256i reg = _mm256_loadu_si256((__m256i*)*tmp_in);
        reg = _mm256_permutevar8x32_epi32(reg, reg_permutevar_mask);

        __m128i id_2_p0 = _mm256_castsi256_si128(reg);
        __m128i id_2_p1 = _mm256_extracti128_si256(reg, 0x1);
        __m128i id_2_p2 = _mm_srli_si128(id_2_p0, 4);
        id_2_p2 = _mm_insert_epi32(id_2_p2, (*tmp_in)[8], 3);

        //out_hf[id] = in[id * 2 + 1] - ((in[id * 2] + in[id * 2 + 2]) >> 1);
        __m128i hf = _mm_add_epi32(id_2_p0, id_2_p2);
        hf = _mm_srai_epi32(hf, 1);
        hf = _mm_sub_epi32(id_2_p1, hf);
        _mm_storeu_si128((__m128i*)(*out_hf + *id), hf);

        //out_hf[id - 1]
        const __m128i hf_m1 = _mm_alignr_epi8(hf, prev_hf, 12);
        prev_hf = hf;

        //out_lf[id] = in[id * 2] + ((out_hf[id - 1] + out_hf[id] + 2) >> 2);
        __m128i lf = _mm_add_epi32(hf, hf_m1);
        lf = _mm_add_epi32(lf, two);
        lf = _mm_srai_epi32(lf, 2);
        lf = _mm_add_epi32(id_2_p0, lf);
        _mm_storeu_si128((__m128i*)(*out_lf + *id), lf);

        *tmp_in += 8;
    }
}

void dwt_horizontal_line_small_avx512(int32_t* out_lf, int32_t* out_hf, const int32_t* in, uint32_t len) {
    if (len < 10) {
        dwt_horizontal_line_c(out_lf, out_hf, in, len);
        return;
    }

    out_hf[0] = in[1] - ((in[0] + in[2]) >> 1);
    out_lf[0] = in[0] + ((out_hf[0] + 1) >> 1);

    uint32_t id = 1;

    const int32_t* tmp_in = in + 2;

    loop_small_avx512(len, &id, &tmp_in, &out_hf, &out_lf);

    //leftover
    for (; id < ((len - 1) / 2); id++) {
        out_hf[id] = tmp_in[1] - ((tmp_in[0] + tmp_in[2]) >> 1);
        out_lf[id] = tmp_in[0] + ((out_hf[id - 1] + out_hf[id] + 2) >> 2);
        tmp_in += 2;
    }

    if (!(len & 1)) {
        out_hf[len / 2 - 1] = tmp_in[1] - tmp_in[0];
        out_lf[len / 2 - 1] = tmp_in[0] + ((out_hf[len / 2 - 2] + out_hf[len / 2 - 1] + 2) >> 2);
    }
    else { //if (len & 1){
        out_lf[len / 2] = tmp_in[0] + ((out_hf[len / 2 - 1] + 1) >> 1);
    }
}

void dwt_horizontal_line_avx512(int32_t* out_lf, int32_t* out_hf, const int32_t* in, uint32_t len) {
    if (len < 32 || len == 33) {
        dwt_horizontal_line_small_avx512(out_lf, out_hf, in, len);
        return;
    }

    const __m512i two = _mm512_set1_epi32(2);
    const __m512i reg0_permutex2var_mask = _mm512_setr_epi32(
        0x00, 0x02, 0x04, 0x06, 0x08, 0x0a, 0x0c, 0x0e, 0x10, 0x12, 0x14, 0x16, 0x18, 0x1a, 0x1c, 0x1e);
    const __m512i reg1_permutex2var_mask = _mm512_setr_epi32(
        0x01, 0x03, 0x05, 0x07, 0x09, 0x0b, 0x0d, 0x0f, 0x11, 0x13, 0x15, 0x17, 0x19, 0x1b, 0x1d, 0x1f);
    /* Lane 0 duplicates hf[0] so (hf[0] + hf[0] + 2) >> 2 == (hf[0] + 1) >> 1 matches
     * the left-boundary formula exactly, allowing stores to start at out_hf[0] and out_lf[0]
     * (naturally aligned to the output buffer base) and avoiding store-to-load forwarding
     * misses in subsequent DWT levels and image_shift_avx512. */
    const __m512i first_hf_m1_idx = _mm512_setr_epi32(0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14);
    /* Lane 15 duplicates even[15] so (even[15] + even[15]) >> 1 == even[15] matches the even
     * right-boundary formula hf[len/2-1] = in[len-1] - in[len-2] with zero SSE/scalar tail
     * (valid for JPEG-XS DWT coefficients where |x| < 2^30). */
    const __m512i last_p2_idx = _mm512_setr_epi32(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 15);

    const int exact_32 = ((len & 31u) == 0);
    const uint32_t n_pairs = (len - 1) / 2;
    const uint32_t vec_iters = exact_32 ? (len >> 5) : (n_pairs / 16);

    __m512i reg_l = _mm512_loadu_si512(in);
    __m512i reg_h = _mm512_loadu_si512(in + 16);
    __m512i reg_l_next = (vec_iters > 1) ? _mm512_loadu_si512(in + 32)
                                         : (exact_32 ? _mm512_setzero_si512() : _mm512_set1_epi32(in[32]));

    __m512i id_2_p0 = _mm512_permutex2var_epi32(reg_l, reg0_permutex2var_mask, reg_h);
    __m512i id_2_p1 = _mm512_permutex2var_epi32(reg_l, reg1_permutex2var_mask, reg_h);
    __m512i id_2_p2 = (vec_iters == 1 && exact_32) ? _mm512_permutexvar_epi32(last_p2_idx, id_2_p0)
                                                   : _mm512_alignr_epi32(reg_l_next, id_2_p0, 1);

    __m512i hf = _mm512_sub_epi32(id_2_p1, _mm512_srai_epi32(_mm512_add_epi32(id_2_p0, id_2_p2), 1));
    _mm512_storeu_si512((__m512i*)out_hf, hf);

    __m512i hf_m1 = _mm512_permutexvar_epi32(first_hf_m1_idx, hf);
    __m512i lf = _mm512_add_epi32(id_2_p0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, hf_m1), two), 2));
    _mm512_storeu_si512((__m512i*)out_lf, lf);

    if (vec_iters == 1 && exact_32) {
        return;
    }

    __m512i prev_hf = hf;
    reg_l = reg_l_next;
    uint32_t id = 16;
    const int32_t* tmp_in = in + 32;

    if (vec_iters > 1) {
        const uint32_t mid_end = (vec_iters - 1) * 16;
        for (; id < mid_end; id += 16) {
            reg_h = _mm512_loadu_si512(tmp_in + 16);
            reg_l_next = _mm512_loadu_si512(tmp_in + 32);

            id_2_p0 = _mm512_permutex2var_epi32(reg_l, reg0_permutex2var_mask, reg_h);
            id_2_p1 = _mm512_permutex2var_epi32(reg_l, reg1_permutex2var_mask, reg_h);
            id_2_p2 = _mm512_alignr_epi32(reg_l_next, id_2_p0, 1);

            hf = _mm512_sub_epi32(id_2_p1, _mm512_srai_epi32(_mm512_add_epi32(id_2_p0, id_2_p2), 1));
            _mm512_storeu_si512((__m512i*)(out_hf + id), hf);

            hf_m1 = _mm512_alignr_epi32(hf, prev_hf, 15);
            prev_hf = hf;

            lf = _mm512_add_epi32(id_2_p0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, hf_m1), two), 2));
            _mm512_storeu_si512((__m512i*)(out_lf + id), lf);

            reg_l = reg_l_next;
            tmp_in += 32;
        }
        /* Final vector iteration: exact_32 mirrors even[15] directly; otherwise only tmp_in[32] is read. */
        reg_h = _mm512_loadu_si512(tmp_in + 16);
        id_2_p0 = _mm512_permutex2var_epi32(reg_l, reg0_permutex2var_mask, reg_h);
        id_2_p1 = _mm512_permutex2var_epi32(reg_l, reg1_permutex2var_mask, reg_h);
        id_2_p2 = exact_32 ? _mm512_permutexvar_epi32(last_p2_idx, id_2_p0)
                           : _mm512_alignr_epi32(_mm512_set1_epi32(tmp_in[32]), id_2_p0, 1);

        hf = _mm512_sub_epi32(id_2_p1, _mm512_srai_epi32(_mm512_add_epi32(id_2_p0, id_2_p2), 1));
        _mm512_storeu_si512((__m512i*)(out_hf + id), hf);

        hf_m1 = _mm512_alignr_epi32(hf, prev_hf, 15);
        lf = _mm512_add_epi32(id_2_p0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, hf_m1), two), 2));
        _mm512_storeu_si512((__m512i*)(out_lf + id), lf);

        if (exact_32) {
            return;
        }
        id += 16;
        tmp_in += 32;
    }

    loop_small_avx512(len, &id, &tmp_in, &out_hf, &out_lf);

    //leftover
    for (; id < n_pairs; id++) {
        out_hf[id] = tmp_in[1] - ((tmp_in[0] + tmp_in[2]) >> 1);
        out_lf[id] = tmp_in[0] + ((out_hf[id - 1] + out_hf[id] + 2) >> 2);
        tmp_in += 2;
    }

    if (!(len & 1)) {
        out_hf[len / 2 - 1] = tmp_in[1] - tmp_in[0];
        out_lf[len / 2 - 1] = tmp_in[0] + ((out_hf[len / 2 - 2] + out_hf[len / 2 - 1] + 2) >> 2);
    }
    else { //if (len & 1){
        out_lf[len / 2] = tmp_in[0] + ((out_hf[len / 2 - 1] + 1) >> 1);
    }
}

static SVT_ALWAYS_INLINE uint16_t dwt_shift_scalar_u16(int32_t val, int32_t shift, int32_t offset) {
    if (val >= 0) {
        return (uint16_t)((val + offset) >> shift);
    }
    int32_t mag = (-val + offset) >> shift;
    return mag ? (uint16_t)(mag | BITSTREAM_MASK_SIGN) : 0u;
}

static SVT_ALWAYS_INLINE __m256i dwt_shift_epi32_to_u16_avx512(__m512i data, __m512i offset_v, __m512i sign_bit15,
                                                               __m512i neg_thresh_v, int32_t shift, const int shift_mode) {
    /* Negative x produces a non-zero shifted magnitude iff (-x + offset) >= (1 << shift),
     * i.e. x <= MIN(-1, offset - (1 << shift)). Testing this directly on data runs in parallel
     * with abs/add/shift and removes both vpmovd2m and the dependent post-shift zero compare. */
    const __mmask16 mask = _mm512_cmple_epi32_mask(data, neg_thresh_v);
    __m512i mag = _mm512_abs_epi32(data);
    if (shift_mode == 0) {
        mag = _mm512_srli_epi32(_mm512_add_epi32(mag, offset_v), 8);
    }
    else if (shift_mode != 1) {
        mag = _mm512_srli_epi32(_mm512_add_epi32(mag, offset_v), shift);
    }
    mag = _mm512_mask_or_epi32(mag, mask, mag, sign_bit15);
    return _mm512_cvtepi32_epi16(mag);
}

static SVT_ALWAYS_INLINE void dwt_h_out16_impl_avx512(int32_t* out_lf_32, uint16_t* out_lf_16, uint16_t* out_hf_16,
                                                      const int32_t* in, uint32_t len, int32_t shift, int32_t offset,
                                                      const int both_16, const int shift_mode) {
    if (len < 4) {
        if (both_16) {
            dwt_horizontal_line_out16_both_c(out_lf_16, out_hf_16, in, len, shift, offset);
        }
        else {
            dwt_horizontal_line_out16_hf_c(out_lf_32, out_hf_16, in, len, shift, offset);
        }
        return;
    }

    const __m512i two = _mm512_set1_epi32(2);
    const __m512i offset_v = _mm512_set1_epi32(offset);
    const __m512i sign_bit15 = _mm512_set1_epi32(BITSTREAM_MASK_SIGN);
    const int32_t raw_thresh = offset - (1 << shift);
    const int32_t neg_thresh = (shift_mode == 1) ? -1 : ((raw_thresh < -1) ? raw_thresh : -1);
    const __m512i zero = _mm512_set1_epi32(neg_thresh);
    const __m512i reg0_permutex2var_mask = _mm512_setr_epi32(
        0x00, 0x02, 0x04, 0x06, 0x08, 0x0a, 0x0c, 0x0e, 0x10, 0x12, 0x14, 0x16, 0x18, 0x1a, 0x1c, 0x1e);
    const __m512i reg1_permutex2var_mask = _mm512_setr_epi32(
        0x01, 0x03, 0x05, 0x07, 0x09, 0x0b, 0x0d, 0x0f, 0x11, 0x13, 0x15, 0x17, 0x19, 0x1b, 0x1d, 0x1f);
    const __m512i first_hf_m1_idx = _mm512_setr_epi32(0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14);
    const __m512i last_p2_idx = _mm512_setr_epi32(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 15);

    if (len < 32) {
        const uint32_t hf_cnt = len >> 1;
        const uint32_t lf_cnt = (len + 1u) >> 1;
        const __mmask16 m_lo = (len >= 16u) ? (__mmask16)0xFFFFu : (__mmask16)((1u << len) - 1u);
        const __mmask16 m_hi = (len > 16u) ? (__mmask16)((1u << (len - 16u)) - 1u) : (__mmask16)0;
        const __m512i reg_l = _mm512_maskz_loadu_epi32(m_lo, in);
        const __m512i reg_h = _mm512_maskz_loadu_epi32(m_hi, in + 16);
        const __m512i id_2_p0 = _mm512_permutex2var_epi32(reg_l, reg0_permutex2var_mask, reg_h);
        const __m512i id_2_p1 = _mm512_permutex2var_epi32(reg_l, reg1_permutex2var_mask, reg_h);
        __m512i id_2_p2 = _mm512_alignr_epi32(_mm512_setzero_si512(), id_2_p0, 1);
        if (!(len & 1u)) {
            id_2_p2 = _mm512_mask_mov_epi32(id_2_p2, (__mmask16)(1u << (hf_cnt - 1u)), id_2_p0);
        }
        const __m512i hf = _mm512_sub_epi32(id_2_p1, _mm512_srai_epi32(_mm512_add_epi32(id_2_p0, id_2_p2), 1));
        const __mmask16 hf_mask = (__mmask16)((1u << hf_cnt) - 1u);
        _mm256_mask_storeu_epi16(
            out_hf_16, hf_mask, dwt_shift_epi32_to_u16_avx512(hf, offset_v, sign_bit15, zero, shift, shift_mode));

        const __m512i hf_m1 = _mm512_permutexvar_epi32(first_hf_m1_idx, hf);
        const __m512i hf_for_lf = (len & 1u) ? _mm512_mask_mov_epi32(hf, (__mmask16)(1u << hf_cnt), hf_m1) : hf;
        const __m512i lf = _mm512_add_epi32(id_2_p0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_for_lf, hf_m1), two), 2));
        const __mmask16 lf_mask = (lf_cnt == 16u) ? (__mmask16)0xFFFFu : (__mmask16)((1u << lf_cnt) - 1u);
        if (both_16) {
            _mm256_mask_storeu_epi16(
                out_lf_16, lf_mask, dwt_shift_epi32_to_u16_avx512(lf, offset_v, sign_bit15, zero, shift, shift_mode));
        }
        else {
            _mm512_mask_storeu_epi32(out_lf_32, lf_mask, lf);
        }
        return;
    }

    const int exact_32 = ((len & 31u) == 0);
    const uint32_t n_pairs = (len - 1) / 2;
    const uint32_t vec_iters = exact_32 ? (len >> 5) : (n_pairs / 16);

    __m512i reg_l = _mm512_loadu_si512(in);
    __m512i reg_h = _mm512_loadu_si512(in + 16);
    __m512i reg_l_next = (vec_iters > 1) ? _mm512_loadu_si512(in + 32)
                                         : (exact_32 ? _mm512_setzero_si512() : _mm512_set1_epi32(in[32]));

    __m512i id_2_p0 = _mm512_permutex2var_epi32(reg_l, reg0_permutex2var_mask, reg_h);
    __m512i id_2_p1 = _mm512_permutex2var_epi32(reg_l, reg1_permutex2var_mask, reg_h);
    __m512i id_2_p2 = (vec_iters == 1 && exact_32) ? _mm512_permutexvar_epi32(last_p2_idx, id_2_p0)
                                                   : _mm512_alignr_epi32(reg_l_next, id_2_p0, 1);

    __m512i hf = _mm512_sub_epi32(id_2_p1, _mm512_srai_epi32(_mm512_add_epi32(id_2_p0, id_2_p2), 1));
    _mm256_storeu_si256((__m256i*)out_hf_16, dwt_shift_epi32_to_u16_avx512(hf, offset_v, sign_bit15, zero, shift, shift_mode));

    __m512i hf_m1 = _mm512_permutexvar_epi32(first_hf_m1_idx, hf);
    __m512i lf = _mm512_add_epi32(id_2_p0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, hf_m1), two), 2));
    if (both_16) {
        _mm256_storeu_si256((__m256i*)out_lf_16, dwt_shift_epi32_to_u16_avx512(lf, offset_v, sign_bit15, zero, shift, shift_mode));
    }
    else {
        _mm512_storeu_si512((__m512i*)out_lf_32, lf);
    }

    if (vec_iters == 1 && exact_32) {
        return;
    }

    __m512i prev_hf = hf;
    reg_l = reg_l_next;
    uint32_t id = 16;
    const int32_t* tmp_in = in + 32;

    if (vec_iters > 1) {
        const uint32_t mid_end = (vec_iters - 1) * 16;
        for (; id < mid_end; id += 16) {
            reg_h = _mm512_loadu_si512(tmp_in + 16);
            reg_l_next = _mm512_loadu_si512(tmp_in + 32);

            id_2_p0 = _mm512_permutex2var_epi32(reg_l, reg0_permutex2var_mask, reg_h);
            id_2_p1 = _mm512_permutex2var_epi32(reg_l, reg1_permutex2var_mask, reg_h);
            id_2_p2 = _mm512_alignr_epi32(reg_l_next, id_2_p0, 1);

            hf = _mm512_sub_epi32(id_2_p1, _mm512_srai_epi32(_mm512_add_epi32(id_2_p0, id_2_p2), 1));
            _mm256_storeu_si256((__m256i*)(out_hf_16 + id),
                                dwt_shift_epi32_to_u16_avx512(hf, offset_v, sign_bit15, zero, shift, shift_mode));

            hf_m1 = _mm512_alignr_epi32(hf, prev_hf, 15);
            prev_hf = hf;

            lf = _mm512_add_epi32(id_2_p0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, hf_m1), two), 2));
            if (both_16) {
                _mm256_storeu_si256((__m256i*)(out_lf_16 + id),
                                    dwt_shift_epi32_to_u16_avx512(lf, offset_v, sign_bit15, zero, shift, shift_mode));
            }
            else {
                _mm512_storeu_si512((__m512i*)(out_lf_32 + id), lf);
            }

            reg_l = reg_l_next;
            tmp_in += 32;
        }
        reg_h = _mm512_loadu_si512(tmp_in + 16);
        id_2_p0 = _mm512_permutex2var_epi32(reg_l, reg0_permutex2var_mask, reg_h);
        id_2_p1 = _mm512_permutex2var_epi32(reg_l, reg1_permutex2var_mask, reg_h);
        id_2_p2 = exact_32 ? _mm512_permutexvar_epi32(last_p2_idx, id_2_p0)
                           : _mm512_alignr_epi32(_mm512_set1_epi32(tmp_in[32]), id_2_p0, 1);

        hf = _mm512_sub_epi32(id_2_p1, _mm512_srai_epi32(_mm512_add_epi32(id_2_p0, id_2_p2), 1));
        _mm256_storeu_si256((__m256i*)(out_hf_16 + id),
                            dwt_shift_epi32_to_u16_avx512(hf, offset_v, sign_bit15, zero, shift, shift_mode));

        hf_m1 = _mm512_alignr_epi32(hf, prev_hf, 15);
        prev_hf = hf;
        lf = _mm512_add_epi32(id_2_p0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, hf_m1), two), 2));
        if (both_16) {
            _mm256_storeu_si256((__m256i*)(out_lf_16 + id),
                                dwt_shift_epi32_to_u16_avx512(lf, offset_v, sign_bit15, zero, shift, shift_mode));
        }
        else {
            _mm512_storeu_si512((__m512i*)(out_lf_32 + id), lf);
        }

        if (exact_32) {
            return;
        }
        id += 16;
        tmp_in += 32;
    }

    const uint32_t rem_len = len - 2u * id;
    if (rem_len == 1u) {
        const int32_t prev_hf_s = _mm_extract_epi32(_mm512_extracti32x4_epi32(prev_hf, 3), 3);
        const int32_t lf_s = tmp_in[0] + ((prev_hf_s + 1) >> 1);
        if (both_16) {
            out_lf_16[id] = dwt_shift_scalar_u16(lf_s, shift, offset);
        }
        else {
            out_lf_32[id] = lf_s;
        }
        return;
    }

    const uint32_t hf_cnt = rem_len >> 1;
    const uint32_t lf_cnt = (rem_len + 1u) >> 1;
    const __mmask16 m_lo = (rem_len >= 16u) ? (__mmask16)0xFFFFu : (__mmask16)((1u << rem_len) - 1u);
    const __mmask16 m_hi = (rem_len > 16u) ? (__mmask16)((1u << (rem_len - 16u)) - 1u) : (__mmask16)0;
    reg_l = _mm512_maskz_loadu_epi32(m_lo, tmp_in);
    reg_h = _mm512_maskz_loadu_epi32(m_hi, tmp_in + 16);
    id_2_p0 = _mm512_permutex2var_epi32(reg_l, reg0_permutex2var_mask, reg_h);
    id_2_p1 = _mm512_permutex2var_epi32(reg_l, reg1_permutex2var_mask, reg_h);
    id_2_p2 = _mm512_alignr_epi32(_mm512_setzero_si512(), id_2_p0, 1);
    if (!(rem_len & 1u)) {
        id_2_p2 = _mm512_mask_mov_epi32(id_2_p2, (__mmask16)(1u << (hf_cnt - 1u)), id_2_p0);
    }
    hf = _mm512_sub_epi32(id_2_p1, _mm512_srai_epi32(_mm512_add_epi32(id_2_p0, id_2_p2), 1));
    const __mmask16 hf_mask = (__mmask16)((1u << hf_cnt) - 1u);
    _mm256_mask_storeu_epi16(
        out_hf_16 + id, hf_mask, dwt_shift_epi32_to_u16_avx512(hf, offset_v, sign_bit15, zero, shift, shift_mode));

    hf_m1 = _mm512_alignr_epi32(hf, prev_hf, 15);
    const __m512i hf_for_lf = (rem_len & 1u) ? _mm512_mask_mov_epi32(hf, (__mmask16)(1u << hf_cnt), hf_m1) : hf;
    lf = _mm512_add_epi32(id_2_p0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_for_lf, hf_m1), two), 2));
    const __mmask16 lf_mask = (lf_cnt == 16u) ? (__mmask16)0xFFFFu : (__mmask16)((1u << lf_cnt) - 1u);
    if (both_16) {
        _mm256_mask_storeu_epi16(
            out_lf_16 + id, lf_mask, dwt_shift_epi32_to_u16_avx512(lf, offset_v, sign_bit15, zero, shift, shift_mode));
    }
    else {
        _mm512_mask_storeu_epi32(out_lf_32 + id, lf_mask, lf);
    }
}

void dwt_horizontal_line_out16_both_avx512(uint16_t* out_lf_16, uint16_t* out_hf_16, const int32_t* in, uint32_t len,
                                           int32_t shift, int32_t offset) {
    if (shift == 8) {
        dwt_h_out16_impl_avx512(NULL, out_lf_16, out_hf_16, in, len, 8, offset, 1, 0);
    }
    else if (shift == 0 && offset == 0) {
        dwt_h_out16_impl_avx512(NULL, out_lf_16, out_hf_16, in, len, 0, 0, 1, 1);
    }
    else {
        dwt_h_out16_impl_avx512(NULL, out_lf_16, out_hf_16, in, len, shift, offset, 1, 2);
    }
}

void dwt_horizontal_line_out16_hf_avx512(int32_t* out_lf, uint16_t* out_hf_16, const int32_t* in, uint32_t len, int32_t shift,
                                         int32_t offset) {
    if (shift == 8) {
        dwt_h_out16_impl_avx512(out_lf, NULL, out_hf_16, in, len, 8, offset, 0, 0);
    }
    else if (shift == 0 && offset == 0) {
        dwt_h_out16_impl_avx512(out_lf, NULL, out_hf_16, in, len, 0, 0, 0, 1);
    }
    else {
        dwt_h_out16_impl_avx512(out_lf, NULL, out_hf_16, in, len, shift, offset, 0, 2);
    }
}

void image_shift_avx512(uint16_t* out_coeff_16bit, int32_t* in_coeff_32bit, uint32_t width, int32_t shift, int32_t offset) {
    int32_t* in_ptr_line = in_coeff_32bit;
    uint16_t* out_ptr_line = out_coeff_16bit;

    const __m512i offset_avx512 = _mm512_set1_epi32(offset);
    const __m512i sign_bit15 = _mm512_set1_epi32(BITSTREAM_MASK_SIGN);
    const __m512i reg_permutevar_mask = _mm512_setr_epi64(0x00, 0x02, 0x04, 0x06, 0x01, 0x03, 0x05, 0x07);
    const int32_t raw_thresh = offset - (1 << shift);
    const __m512i neg_thresh_v = _mm512_set1_epi32((raw_thresh < -1) ? raw_thresh : -1);

    uint32_t i = 0;
    if (shift == 8) {
        for (; i + 32 <= width; i += 32) {
            __m512i data1 = _mm512_loadu_si512((const void*)(in_ptr_line + i));
            __m512i data2 = _mm512_loadu_si512((const void*)(in_ptr_line + i + 16));
            const __mmask16 mask1 = _mm512_cmple_epi32_mask(data1, neg_thresh_v);
            const __mmask16 mask2 = _mm512_cmple_epi32_mask(data2, neg_thresh_v);

            data1 = _mm512_srli_epi32(_mm512_add_epi32(_mm512_abs_epi32(data1), offset_avx512), 8);
            data2 = _mm512_srli_epi32(_mm512_add_epi32(_mm512_abs_epi32(data2), offset_avx512), 8);

            data1 = _mm512_mask_or_epi32(data1, mask1, data1, sign_bit15);
            data2 = _mm512_mask_or_epi32(data2, mask2, data2, sign_bit15);

            __m512i packed = _mm512_packus_epi32(data1, data2);
            packed = _mm512_permutexvar_epi64(reg_permutevar_mask, packed);
            _mm512_storeu_si512((void*)(out_ptr_line + i), packed);
        }
    }
    else if (shift == 0 && offset == 0) {
        for (; i + 32 <= width; i += 32) {
            __m512i data1 = _mm512_loadu_si512((const void*)(in_ptr_line + i));
            __m512i data2 = _mm512_loadu_si512((const void*)(in_ptr_line + i + 16));
            const __mmask16 sign1 = _mm512_movepi32_mask(data1);
            const __mmask16 sign2 = _mm512_movepi32_mask(data2);

            data1 = _mm512_abs_epi32(data1);
            data2 = _mm512_abs_epi32(data2);

            data1 = _mm512_mask_or_epi32(data1, sign1, data1, sign_bit15);
            data2 = _mm512_mask_or_epi32(data2, sign2, data2, sign_bit15);

            __m512i packed = _mm512_packus_epi32(data1, data2);
            packed = _mm512_permutexvar_epi64(reg_permutevar_mask, packed);
            _mm512_storeu_si512((void*)(out_ptr_line + i), packed);
        }
    }
    else {
        for (; i + 32 <= width; i += 32) {
            __m512i data1 = _mm512_loadu_si512((const void*)(in_ptr_line + i));
            __m512i data2 = _mm512_loadu_si512((const void*)(in_ptr_line + i + 16));
            const __mmask16 mask1 = _mm512_cmple_epi32_mask(data1, neg_thresh_v);
            const __mmask16 mask2 = _mm512_cmple_epi32_mask(data2, neg_thresh_v);

            data1 = _mm512_srli_epi32(_mm512_add_epi32(_mm512_abs_epi32(data1), offset_avx512), shift);
            data2 = _mm512_srli_epi32(_mm512_add_epi32(_mm512_abs_epi32(data2), offset_avx512), shift);

            data1 = _mm512_mask_or_epi32(data1, mask1, data1, sign_bit15);
            data2 = _mm512_mask_or_epi32(data2, mask2, data2, sign_bit15);

            __m512i packed = _mm512_packus_epi32(data1, data2);
            packed = _mm512_permutexvar_epi64(reg_permutevar_mask, packed);
            _mm512_storeu_si512((void*)(out_ptr_line + i), packed);
        }
    }

    for (; i < width; i += 16) {
        const uint32_t rem = width - i;
        const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
        __m512i data = _mm512_maskz_loadu_epi32(m, in_ptr_line + i);
        const __mmask16 mask = _mm512_cmple_epi32_mask(data, neg_thresh_v);
        data = _mm512_srli_epi32(_mm512_add_epi32(_mm512_abs_epi32(data), offset_avx512), shift);
        data = _mm512_mask_or_epi32(data, mask, data, sign_bit15);
        _mm512_mask_cvtepi32_storeu_epi16(out_ptr_line + i, m, data);
    }
}

#define INPUT_PREFETCH_DISTANCE_AVX512 4096

void linear_input_scaling_line_8bit_avx512(const uint8_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset) {
    const __m512i offset_avx512 = _mm512_set1_epi32(offset);
    uint32_t j = 0;

    for (; j + 64 <= w; j += 64) {
        _mm_prefetch((const char*)(src + j) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
        __m512i d0 = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src + j)));
        __m512i d1 = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src + j + 16)));
        __m512i d2 = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src + j + 32)));
        __m512i d3 = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src + j + 48)));

        d0 = _mm512_sub_epi32(_mm512_slli_epi32(d0, shift), offset_avx512);
        d1 = _mm512_sub_epi32(_mm512_slli_epi32(d1, shift), offset_avx512);
        d2 = _mm512_sub_epi32(_mm512_slli_epi32(d2, shift), offset_avx512);
        d3 = _mm512_sub_epi32(_mm512_slli_epi32(d3, shift), offset_avx512);

        _mm512_storeu_si512(dst + j, d0);
        _mm512_storeu_si512(dst + j + 16, d1);
        _mm512_storeu_si512(dst + j + 32, d2);
        _mm512_storeu_si512(dst + j + 48, d3);
    }
    for (; j < w; j += 16) {
        const uint32_t rem = w - j;
        const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
        __m512i data = _mm512_cvtepu8_epi32(_mm_maskz_loadu_epi8(m, src + j));
        data = _mm512_sub_epi32(_mm512_slli_epi32(data, shift), offset_avx512);
        _mm512_mask_storeu_epi32(dst + j, m, data);
    }
}

void linear_input_scaling_line_16bit_avx512(const uint16_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset,
                                            uint8_t bit_depth) {
    const uint16_t input_mask = (1 << bit_depth) - 1;
    const __m512i reg_offset = _mm512_set1_epi32(offset);
    const __m256i input_mask_epi16 = _mm256_set1_epi16(input_mask);
    uint32_t j = 0;

    for (; j + 64 <= w; j += 64) {
        _mm_prefetch((const char*)(src + j) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
        _mm_prefetch((const char*)(src + j + 32) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
        __m512i r0 = _mm512_cvtepi16_epi32(_mm256_and_si256(_mm256_loadu_si256((const __m256i*)(src + j)), input_mask_epi16));
        __m512i r1 = _mm512_cvtepi16_epi32(
            _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(src + j + 16)), input_mask_epi16));
        __m512i r2 = _mm512_cvtepi16_epi32(
            _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(src + j + 32)), input_mask_epi16));
        __m512i r3 = _mm512_cvtepi16_epi32(
            _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(src + j + 48)), input_mask_epi16));

        r0 = _mm512_sub_epi32(_mm512_slli_epi32(r0, shift), reg_offset);
        r1 = _mm512_sub_epi32(_mm512_slli_epi32(r1, shift), reg_offset);
        r2 = _mm512_sub_epi32(_mm512_slli_epi32(r2, shift), reg_offset);
        r3 = _mm512_sub_epi32(_mm512_slli_epi32(r3, shift), reg_offset);

        _mm512_storeu_si512(dst + j, r0);
        _mm512_storeu_si512(dst + j + 16, r1);
        _mm512_storeu_si512(dst + j + 32, r2);
        _mm512_storeu_si512(dst + j + 48, r3);
    }
    for (; j < w; j += 16) {
        const uint32_t rem = w - j;
        const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
        __m512i reg = _mm512_cvtepi16_epi32(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, src + j), input_mask_epi16));
        __m512i result = _mm512_sub_epi32(_mm512_slli_epi32(reg, shift), reg_offset);
        _mm512_mask_storeu_epi32(dst + j, m, result);
    }
}

/* MSB-aligned: no masking needed, values use the full 16-bit range so zero-extend (not sign-extend). */
void linear_input_scaling_line_16bit_msb_avx512(const uint16_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset,
                                                uint8_t bit_depth) {
    (void)bit_depth;
    const __m512i reg_offset = _mm512_set1_epi32(offset);
    uint32_t j = 0;

    for (; j + 64 <= w; j += 64) {
        _mm_prefetch((const char*)(src + j) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
        _mm_prefetch((const char*)(src + j + 32) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
        __m512i r0 = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(src + j)));
        __m512i r1 = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(src + j + 16)));
        __m512i r2 = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(src + j + 32)));
        __m512i r3 = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(src + j + 48)));

        r0 = _mm512_sub_epi32(_mm512_slli_epi32(r0, shift), reg_offset);
        r1 = _mm512_sub_epi32(_mm512_slli_epi32(r1, shift), reg_offset);
        r2 = _mm512_sub_epi32(_mm512_slli_epi32(r2, shift), reg_offset);
        r3 = _mm512_sub_epi32(_mm512_slli_epi32(r3, shift), reg_offset);

        _mm512_storeu_si512(dst + j, r0);
        _mm512_storeu_si512(dst + j + 16, r1);
        _mm512_storeu_si512(dst + j + 32, r2);
        _mm512_storeu_si512(dst + j + 48, r3);
    }
    for (; j < w; j += 16) {
        const uint32_t rem = w - j;
        const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
        __m512i reg = _mm512_cvtepu16_epi32(_mm256_maskz_loadu_epi16(m, src + j));
        __m512i result = _mm512_sub_epi32(_mm512_slli_epi32(reg, shift), reg_offset);
        _mm512_mask_storeu_epi32(dst + j, m, result);
    }
}

/*Optimization Vertical lines loops to AVX*/
void transform_vertical_loop_hf_line_0_avx512(uint32_t width, int32_t* out_hf, const int32_t* line_0, const int32_t* line_1) {
    uint32_t i = 0;
    for (; (i + 15) < width; i += 16) {
        __m512i l0 = _mm512_loadu_si512((__m512i*)(line_0 + i));
        __m512i l1 = _mm512_loadu_si512((__m512i*)(line_1 + i));
        _mm512_storeu_si512((__m512i*)(out_hf + i), _mm512_sub_epi32(l1, l0));
    }
    for (; i < width; i++) {
        out_hf[i] = line_1[i] - line_0[i];
    }
}

void transform_vertical_loop_lf_line_0_avx512(uint32_t width, int32_t* out_lf, const int32_t* in_hf, const int32_t* line_0) {
    const __m512i one = _mm512_set1_epi32(1);
    uint32_t i = 0;
    for (; (i + 15) < width; i += 16) {
        __m512i l0 = _mm512_loadu_si512((__m512i*)(line_0 + i));
        __m512i next = _mm512_loadu_si512((__m512i*)(in_hf + i));

        next = _mm512_add_epi32(next, one);
        next = _mm512_srai_epi32(next, 1);
        next = _mm512_add_epi32(next, l0);
        _mm512_storeu_si512((__m512i*)(out_lf + i), next);
    }
    for (; i < width; i++) {
        out_lf[i] = line_0[i] + ((in_hf[i] + 1) >> 1);
    }
}

void transform_vertical_loop_lf_hf_line_0_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_0,
                                                 const int32_t* line_1, const int32_t* line_2) {
    const __m512i one = _mm512_set1_epi32(1);
    uint32_t i = 0;
    for (; (i + 15) < width; i += 16) {
        __m512i l0 = _mm512_loadu_si512((__m512i*)(line_0 + i));
        __m512i l1 = _mm512_loadu_si512((__m512i*)(line_1 + i));
        __m512i l2 = _mm512_loadu_si512((__m512i*)(line_2 + i));

        __m512i out_tmp = _mm512_add_epi32(l0, l2);
        out_tmp = _mm512_srai_epi32(out_tmp, 1);
        out_tmp = _mm512_sub_epi32(l1, out_tmp);
        _mm512_storeu_si512((__m512i*)(out_hf + i), out_tmp);

        out_tmp = _mm512_add_epi32(out_tmp, one);
        out_tmp = _mm512_srai_epi32(out_tmp, 1);
        out_tmp = _mm512_add_epi32(out_tmp, l0);
        _mm512_storeu_si512((__m512i*)(out_lf + i), out_tmp);
    }
    for (; i < width; i++) {
        out_hf[i] = line_1[i] - ((line_0[i] + line_2[i]) >> 1);
        out_lf[i] = line_0[i] + ((out_hf[i] + 1) >> 1);
    }
}

void transform_vertical_loop_lf_hf_line_x_prev_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_p6,
                                                      const int32_t* line_p5, const int32_t* line_p4, const int32_t* line_p3,
                                                      const int32_t* line_p2) {
    const __m512i two = _mm512_set1_epi32(2);
    uint32_t i = 0;
    for (; (i + 15) < width; i += 16) {
        __m512i lp6 = _mm512_loadu_si512((__m512i*)(line_p6 + i));
        __m512i lp5 = _mm512_loadu_si512((__m512i*)(line_p5 + i));
        __m512i lp4 = _mm512_loadu_si512((__m512i*)(line_p4 + i));
        __m512i lp3 = _mm512_loadu_si512((__m512i*)(line_p3 + i));
        __m512i lp2 = _mm512_loadu_si512((__m512i*)(line_p2 + i));

        __m512i out_hf_vec = _mm512_add_epi32(lp4, lp2);
        out_hf_vec = _mm512_srai_epi32(out_hf_vec, 1);
        out_hf_vec = _mm512_sub_epi32(lp3, out_hf_vec);
        _mm512_storeu_si512((__m512i*)(out_hf + i), out_hf_vec);

        __m512i tmp_hf = _mm512_add_epi32(lp6, lp4);
        tmp_hf = _mm512_srai_epi32(tmp_hf, 1);
        tmp_hf = _mm512_sub_epi32(lp5, tmp_hf);
        tmp_hf = _mm512_add_epi32(tmp_hf, out_hf_vec);
        tmp_hf = _mm512_add_epi32(tmp_hf, two);
        tmp_hf = _mm512_srai_epi32(tmp_hf, 2);
        tmp_hf = _mm512_add_epi32(tmp_hf, lp4);
        _mm512_storeu_si512((__m512i*)(out_lf + i), tmp_hf);
    }
    for (; i < width; i++) {
        out_hf[i] = line_p3[i] - ((line_p4[i] + line_p2[i]) >> 1);
        int32_t out_tmp_line_56_HF_next_local = line_p5[i] - ((line_p6[i] + line_p4[i]) >> 1);
        out_lf[i] = line_p4[i] + ((out_tmp_line_56_HF_next_local + out_hf[i] + 2) >> 2);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* in_hf_prev,
                                                    const int32_t* line_0, const int32_t* line_1, const int32_t* line_2) {
    const __m512i two = _mm512_set1_epi32(2);
    uint32_t i = 0;
    for (; (i + 15) < width; i += 16) {
        __m512i l0 = _mm512_loadu_si512((__m512i*)(line_0 + i));
        __m512i l1 = _mm512_loadu_si512((__m512i*)(line_1 + i));
        __m512i l2 = _mm512_loadu_si512((__m512i*)(line_2 + i));
        __m512i prev = _mm512_loadu_si512((__m512i*)(in_hf_prev + i));

        __m512i out_tmp = _mm512_add_epi32(l0, l2);
        out_tmp = _mm512_srai_epi32(out_tmp, 1);
        out_tmp = _mm512_sub_epi32(l1, out_tmp);
        _mm512_storeu_si512((__m512i*)(out_hf + i), out_tmp);

        out_tmp = _mm512_add_epi32(out_tmp, prev);
        out_tmp = _mm512_add_epi32(out_tmp, two);
        out_tmp = _mm512_srai_epi32(out_tmp, 2);
        out_tmp = _mm512_add_epi32(out_tmp, l0);
        _mm512_storeu_si512((__m512i*)(out_lf + i), out_tmp);
    }
    for (; i < width; i++) {
        out_hf[i] = line_1[i] - ((line_0[i] + line_2[i]) >> 1);
        out_lf[i] = line_0[i] + ((in_hf_prev[i] + out_hf[i] + 2) >> 2);
    }
}

/* Fused vertical 5/3 lifting step + linear input scaling for 8-bit/16-bit/16-bit-MSB planar lines.
 * Since l_k = (u_k << shift) - offset, the DC offset cancels identically in hf = l1 - ((l0 + l2) >> 1).
 * For shift >= 1 and JPEG XS Bw <= 20, ((u0 + u2) << shift) >> 1 == (u0 + u2) << (shift - 1) without
 * 32-bit overflow; shift == 0 falls back to C so shift_m1 = shift - 1 is always valid. */
void transform_vertical_loop_lf_hf_hf_line_x_input_8bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                               const int32_t* in_hf_prev, const uint8_t* line_0,
                                                               const uint8_t* line_1, const uint8_t* line_2, uint8_t shift,
                                                               int32_t offset) {
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i offset_v = _mm512_set1_epi32(offset);
    uint32_t i = 0;

    if (shift == 12) {
        for (; i + 32 <= width; i += 32) {
            _mm_prefetch((const char*)(line_1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            _mm_prefetch((const char*)(line_2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            const __m512i u0_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_0 + i)));
            const __m512i u1_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_1 + i)));
            const __m512i u2_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_2 + i)));
            const __m512i prev_a = _mm512_loadu_si512((const void*)(in_hf_prev + i));

            const __m512i hf_a = _mm512_sub_epi32(_mm512_slli_epi32(u1_a, 12),
                                                  _mm512_slli_epi32(_mm512_add_epi32(u0_a, u2_a), 11));
            const __m512i l0_a = _mm512_sub_epi32(_mm512_slli_epi32(u0_a, 12), offset_v);
            const __m512i lf_a = _mm512_add_epi32(l0_a,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_a, prev_a), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_a);
            _mm512_storeu_si512((void*)(out_lf + i), lf_a);

            const __m512i u0_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_0 + i + 16)));
            const __m512i u1_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_1 + i + 16)));
            const __m512i u2_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_2 + i + 16)));
            const __m512i prev_b = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));

            const __m512i hf_b = _mm512_sub_epi32(_mm512_slli_epi32(u1_b, 12),
                                                  _mm512_slli_epi32(_mm512_add_epi32(u0_b, u2_b), 11));
            const __m512i l0_b = _mm512_sub_epi32(_mm512_slli_epi32(u0_b, 12), offset_v);
            const __m512i lf_b = _mm512_add_epi32(l0_b,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_b, prev_b), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_b);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_b);
        }
    }
    else if (shift == 0) {
        for (; i + 32 <= width; i += 32) {
            _mm_prefetch((const char*)(line_1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            _mm_prefetch((const char*)(line_2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            const __m512i u0_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_0 + i)));
            const __m512i u1_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_1 + i)));
            const __m512i u2_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_2 + i)));
            const __m512i prev_a = _mm512_loadu_si512((const void*)(in_hf_prev + i));

            const __m512i hf_a = _mm512_sub_epi32(u1_a, _mm512_srai_epi32(_mm512_add_epi32(u0_a, u2_a), 1));
            const __m512i l0_a = _mm512_sub_epi32(u0_a, offset_v);
            const __m512i lf_a = _mm512_add_epi32(l0_a,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_a, prev_a), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_a);
            _mm512_storeu_si512((void*)(out_lf + i), lf_a);

            const __m512i u0_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_0 + i + 16)));
            const __m512i u1_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_1 + i + 16)));
            const __m512i u2_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_2 + i + 16)));
            const __m512i prev_b = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));

            const __m512i hf_b = _mm512_sub_epi32(u1_b, _mm512_srai_epi32(_mm512_add_epi32(u0_b, u2_b), 1));
            const __m512i l0_b = _mm512_sub_epi32(u0_b, offset_v);
            const __m512i lf_b = _mm512_add_epi32(l0_b,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_b, prev_b), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_b);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_b);
        }
        if (i < width) {
            transform_vertical_loop_lf_hf_hf_line_x_input_8bit_c(
                width - i, out_lf + i, out_hf + i, in_hf_prev + i, line_0 + i, line_1 + i, line_2 + i, 0, offset);
        }
        return;
    }
    else {
        const uint8_t shift_m1 = shift - 1;
        for (; i + 32 <= width; i += 32) {
            _mm_prefetch((const char*)(line_1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            _mm_prefetch((const char*)(line_2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            const __m512i u0_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_0 + i)));
            const __m512i u1_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_1 + i)));
            const __m512i u2_a = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_2 + i)));
            const __m512i prev_a = _mm512_loadu_si512((const void*)(in_hf_prev + i));

            const __m512i hf_a = _mm512_sub_epi32(_mm512_slli_epi32(u1_a, shift),
                                                  _mm512_slli_epi32(_mm512_add_epi32(u0_a, u2_a), shift_m1));
            const __m512i l0_a = _mm512_sub_epi32(_mm512_slli_epi32(u0_a, shift), offset_v);
            const __m512i lf_a = _mm512_add_epi32(l0_a,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_a, prev_a), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_a);
            _mm512_storeu_si512((void*)(out_lf + i), lf_a);

            const __m512i u0_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_0 + i + 16)));
            const __m512i u1_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_1 + i + 16)));
            const __m512i u2_b = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(line_2 + i + 16)));
            const __m512i prev_b = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));

            const __m512i hf_b = _mm512_sub_epi32(_mm512_slli_epi32(u1_b, shift),
                                                  _mm512_slli_epi32(_mm512_add_epi32(u0_b, u2_b), shift_m1));
            const __m512i l0_b = _mm512_sub_epi32(_mm512_slli_epi32(u0_b, shift), offset_v);
            const __m512i lf_b = _mm512_add_epi32(l0_b,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_b, prev_b), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_b);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_b);
        }
    }
    const uint8_t shift_m1 = shift - 1;
    for (; i < width; i += 16) {
        const uint32_t rem = width - i;
        const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
        const __m512i u0 = _mm512_cvtepu8_epi32(_mm_maskz_loadu_epi8(m, line_0 + i));
        const __m512i u1 = _mm512_cvtepu8_epi32(_mm_maskz_loadu_epi8(m, line_1 + i));
        const __m512i u2 = _mm512_cvtepu8_epi32(_mm_maskz_loadu_epi8(m, line_2 + i));
        const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);

        const __m512i hf = _mm512_sub_epi32(_mm512_slli_epi32(u1, shift),
                                            _mm512_slli_epi32(_mm512_add_epi32(u0, u2), shift_m1));
        const __m512i l0 = _mm512_sub_epi32(_mm512_slli_epi32(u0, shift), offset_v);
        const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
        _mm512_mask_storeu_epi32(out_hf + i, m, hf);
        _mm512_mask_storeu_epi32(out_lf + i, m, lf);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                const int32_t* in_hf_prev, const uint16_t* line_0,
                                                                const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                                int32_t offset, uint8_t bit_depth) {
    const uint16_t input_mask = (uint16_t)((1u << bit_depth) - 1u);
    const __m256i mask_v = _mm256_set1_epi16((short)input_mask);
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i offset_v = _mm512_set1_epi32(offset);
    uint32_t i = 0;

    if (shift == 10) {
        for (; i + 32 <= width; i += 32) {
            _mm_prefetch((const char*)(line_1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            _mm_prefetch((const char*)(line_2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            const __m512i u0_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_0 + i)), mask_v));
            const __m512i u1_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_1 + i)), mask_v));
            const __m512i u2_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_2 + i)), mask_v));
            const __m512i prev_a = _mm512_loadu_si512((const void*)(in_hf_prev + i));

            const __m512i hf_a = _mm512_sub_epi32(_mm512_slli_epi32(u1_a, 10),
                                                  _mm512_slli_epi32(_mm512_add_epi32(u0_a, u2_a), 9));
            const __m512i l0_a = _mm512_sub_epi32(_mm512_slli_epi32(u0_a, 10), offset_v);
            const __m512i lf_a = _mm512_add_epi32(l0_a,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_a, prev_a), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_a);
            _mm512_storeu_si512((void*)(out_lf + i), lf_a);

            const __m512i u0_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_0 + i + 16)), mask_v));
            const __m512i u1_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_1 + i + 16)), mask_v));
            const __m512i u2_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_2 + i + 16)), mask_v));
            const __m512i prev_b = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));

            const __m512i hf_b = _mm512_sub_epi32(_mm512_slli_epi32(u1_b, 10),
                                                  _mm512_slli_epi32(_mm512_add_epi32(u0_b, u2_b), 9));
            const __m512i l0_b = _mm512_sub_epi32(_mm512_slli_epi32(u0_b, 10), offset_v);
            const __m512i lf_b = _mm512_add_epi32(l0_b,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_b, prev_b), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_b);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_b);
        }
    }
    else if (shift == 0) {
        for (; i + 32 <= width; i += 32) {
            _mm_prefetch((const char*)(line_1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            _mm_prefetch((const char*)(line_2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            const __m512i u0_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_0 + i)), mask_v));
            const __m512i u1_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_1 + i)), mask_v));
            const __m512i u2_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_2 + i)), mask_v));
            const __m512i prev_a = _mm512_loadu_si512((const void*)(in_hf_prev + i));

            const __m512i hf_a = _mm512_sub_epi32(u1_a, _mm512_srai_epi32(_mm512_add_epi32(u0_a, u2_a), 1));
            const __m512i l0_a = _mm512_sub_epi32(u0_a, offset_v);
            const __m512i lf_a = _mm512_add_epi32(l0_a,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_a, prev_a), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_a);
            _mm512_storeu_si512((void*)(out_lf + i), lf_a);

            const __m512i u0_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_0 + i + 16)), mask_v));
            const __m512i u1_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_1 + i + 16)), mask_v));
            const __m512i u2_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_2 + i + 16)), mask_v));
            const __m512i prev_b = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));

            const __m512i hf_b = _mm512_sub_epi32(u1_b, _mm512_srai_epi32(_mm512_add_epi32(u0_b, u2_b), 1));
            const __m512i l0_b = _mm512_sub_epi32(u0_b, offset_v);
            const __m512i lf_b = _mm512_add_epi32(l0_b,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_b, prev_b), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_b);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_b);
        }
        if (i < width) {
            transform_vertical_loop_lf_hf_hf_line_x_input_16bit_c(
                width - i, out_lf + i, out_hf + i, in_hf_prev + i, line_0 + i, line_1 + i, line_2 + i, 0, offset, bit_depth);
        }
        return;
    }
    else {
        const uint8_t shift_m1 = shift - 1;
        for (; i + 32 <= width; i += 32) {
            _mm_prefetch((const char*)(line_1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            _mm_prefetch((const char*)(line_2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
            const __m512i u0_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_0 + i)), mask_v));
            const __m512i u1_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_1 + i)), mask_v));
            const __m512i u2_a = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_2 + i)), mask_v));
            const __m512i prev_a = _mm512_loadu_si512((const void*)(in_hf_prev + i));

            const __m512i hf_a = _mm512_sub_epi32(_mm512_slli_epi32(u1_a, shift),
                                                  _mm512_slli_epi32(_mm512_add_epi32(u0_a, u2_a), shift_m1));
            const __m512i l0_a = _mm512_sub_epi32(_mm512_slli_epi32(u0_a, shift), offset_v);
            const __m512i lf_a = _mm512_add_epi32(l0_a,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_a, prev_a), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_a);
            _mm512_storeu_si512((void*)(out_lf + i), lf_a);

            const __m512i u0_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_0 + i + 16)), mask_v));
            const __m512i u1_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_1 + i + 16)), mask_v));
            const __m512i u2_b = _mm512_cvtepu16_epi32(
                _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(line_2 + i + 16)), mask_v));
            const __m512i prev_b = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));

            const __m512i hf_b = _mm512_sub_epi32(_mm512_slli_epi32(u1_b, shift),
                                                  _mm512_slli_epi32(_mm512_add_epi32(u0_b, u2_b), shift_m1));
            const __m512i l0_b = _mm512_sub_epi32(_mm512_slli_epi32(u0_b, shift), offset_v);
            const __m512i lf_b = _mm512_add_epi32(l0_b,
                                                  _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_b, prev_b), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_b);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_b);
        }
    }
    const uint8_t shift_m1 = shift - 1;
    for (; i < width; i += 16) {
        const uint32_t rem = width - i;
        const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
        const __m512i u0 = _mm512_cvtepu16_epi32(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, line_0 + i), mask_v));
        const __m512i u1 = _mm512_cvtepu16_epi32(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, line_1 + i), mask_v));
        const __m512i u2 = _mm512_cvtepu16_epi32(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, line_2 + i), mask_v));
        const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);

        const __m512i hf = _mm512_sub_epi32(_mm512_slli_epi32(u1, shift),
                                            _mm512_slli_epi32(_mm512_add_epi32(u0, u2), shift_m1));
        const __m512i l0 = _mm512_sub_epi32(_mm512_slli_epi32(u0, shift), offset_v);
        const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
        _mm512_mask_storeu_epi32(out_hf + i, m, hf);
        _mm512_mask_storeu_epi32(out_lf + i, m, lf);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                    const int32_t* in_hf_prev, const uint16_t* line_0,
                                                                    const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                                    int32_t offset) {
    if (shift == 0) {
        transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_c(
            width, out_lf, out_hf, in_hf_prev, line_0, line_1, line_2, shift, offset);
        return;
    }
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i offset_v = _mm512_set1_epi32(offset);
    const uint8_t shift_m1 = shift - 1;
    uint32_t i = 0;

    for (; i + 32 <= width; i += 32) {
        _mm_prefetch((const char*)(line_1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
        _mm_prefetch((const char*)(line_2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
        const __m512i u0_a = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(line_0 + i)));
        const __m512i u1_a = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(line_1 + i)));
        const __m512i u2_a = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(line_2 + i)));
        const __m512i prev_a = _mm512_loadu_si512((const void*)(in_hf_prev + i));

        const __m512i hf_a = _mm512_sub_epi32(_mm512_slli_epi32(u1_a, shift),
                                              _mm512_slli_epi32(_mm512_add_epi32(u0_a, u2_a), shift_m1));
        const __m512i l0_a = _mm512_sub_epi32(_mm512_slli_epi32(u0_a, shift), offset_v);
        const __m512i lf_a = _mm512_add_epi32(l0_a, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_a, prev_a), two), 2));
        _mm512_storeu_si512((void*)(out_hf + i), hf_a);
        _mm512_storeu_si512((void*)(out_lf + i), lf_a);

        const __m512i u0_b = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(line_0 + i + 16)));
        const __m512i u1_b = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(line_1 + i + 16)));
        const __m512i u2_b = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)(line_2 + i + 16)));
        const __m512i prev_b = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));

        const __m512i hf_b = _mm512_sub_epi32(_mm512_slli_epi32(u1_b, shift),
                                              _mm512_slli_epi32(_mm512_add_epi32(u0_b, u2_b), shift_m1));
        const __m512i l0_b = _mm512_sub_epi32(_mm512_slli_epi32(u0_b, shift), offset_v);
        const __m512i lf_b = _mm512_add_epi32(l0_b, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_b, prev_b), two), 2));
        _mm512_storeu_si512((void*)(out_hf + i + 16), hf_b);
        _mm512_storeu_si512((void*)(out_lf + i + 16), lf_b);
    }
    for (; i < width; i += 16) {
        const uint32_t rem = width - i;
        const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
        const __m512i u0 = _mm512_cvtepu16_epi32(_mm256_maskz_loadu_epi16(m, line_0 + i));
        const __m512i u1 = _mm512_cvtepu16_epi32(_mm256_maskz_loadu_epi16(m, line_1 + i));
        const __m512i u2 = _mm512_cvtepu16_epi32(_mm256_maskz_loadu_epi16(m, line_2 + i));
        const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);

        const __m512i hf = _mm512_sub_epi32(_mm512_slli_epi32(u1, shift),
                                            _mm512_slli_epi32(_mm512_add_epi32(u0, u2), shift_m1));
        const __m512i l0 = _mm512_sub_epi32(_mm512_slli_epi32(u0, shift), offset_v);
        const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
        _mm512_mask_storeu_epi32(out_hf + i, m, hf);
        _mm512_mask_storeu_epi32(out_lf + i, m, lf);
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                               const int32_t* in_hf_prev, const uint8_t* r0, const uint8_t* g0,
                                                               const uint8_t* b0, const uint8_t* r1, const uint8_t* g1,
                                                               const uint8_t* b1, const uint8_t* r2, const uint8_t* g2,
                                                               const uint8_t* b2, uint8_t shift, int32_t offset) {
    if (shift == 1 || shift == 2) {
        transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_c(
            width, out_lf, out_hf, in_hf_prev, r0, g0, b0, r1, g1, b1, r2, g2, b2, shift, offset);
        return;
    }
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i offset_v = _mm512_set1_epi32(offset);
    uint32_t i = 0;

    if (shift >= 3) {
        const uint8_t shift_m2 = shift - 2;
        const uint8_t shift_m3 = shift - 3;
        if (shift == 12) {
            for (; i + 32 <= width; i += 32) {
                if ((i & 63u) == 0) {
                    _mm_prefetch((const char*)(r1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(g1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(b1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(r2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(g2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(b2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                }
                const __m512i gr0 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g0 + i)));
                const __m512i y0 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r0 + i))),
                                     _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b0 + i)))),
                    _mm512_add_epi16(gr0, gr0));
                const __m512i gr1 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g1 + i)));
                const __m512i y1 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r1 + i))),
                                     _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b1 + i)))),
                    _mm512_add_epi16(gr1, gr1));
                const __m512i gr2 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g2 + i)));
                const __m512i y2 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r2 + i))),
                                     _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b2 + i)))),
                    _mm512_add_epi16(gr2, gr2));

                const __m512i hf16 = _mm512_sub_epi16(_mm512_add_epi16(y1, y1), _mm512_add_epi16(y0, y2));

                const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
                const __m512i hf_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16)), 9);
                const __m512i l0_lo = _mm512_sub_epi32(_mm512_slli_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(y0)), 10),
                                                       offset_v);
                const __m512i lf_lo = _mm512_add_epi32(
                    l0_lo, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
                _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

                const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
                const __m512i hf_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1)), 9);
                const __m512i l0_hi = _mm512_sub_epi32(
                    _mm512_slli_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(y0, 1)), 10), offset_v);
                const __m512i lf_hi = _mm512_add_epi32(
                    l0_hi, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
                _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
            }
        }
        else {
            for (; i + 32 <= width; i += 32) {
                if ((i & 63u) == 0) {
                    _mm_prefetch((const char*)(r1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(g1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(b1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(r2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(g2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                    _mm_prefetch((const char*)(b2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                }
                const __m512i gr0 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g0 + i)));
                const __m512i y0 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r0 + i))),
                                     _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b0 + i)))),
                    _mm512_add_epi16(gr0, gr0));
                const __m512i gr1 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g1 + i)));
                const __m512i y1 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r1 + i))),
                                     _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b1 + i)))),
                    _mm512_add_epi16(gr1, gr1));
                const __m512i gr2 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g2 + i)));
                const __m512i y2 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r2 + i))),
                                     _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b2 + i)))),
                    _mm512_add_epi16(gr2, gr2));

                const __m512i hf16 = _mm512_sub_epi16(_mm512_add_epi16(y1, y1), _mm512_add_epi16(y0, y2));

                const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
                const __m512i hf_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16)), shift_m3);
                const __m512i l0_lo = _mm512_sub_epi32(
                    _mm512_slli_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(y0)), shift_m2), offset_v);
                const __m512i lf_lo = _mm512_add_epi32(
                    l0_lo, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
                _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

                const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
                const __m512i hf_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1)), shift_m3);
                const __m512i l0_hi = _mm512_sub_epi32(
                    _mm512_slli_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(y0, 1)), shift_m2), offset_v);
                const __m512i lf_hi = _mm512_add_epi32(
                    l0_hi, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
                _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
            }
        }
        for (; i < width; i += 16) {
            const uint32_t rem = width - i;
            const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
            const __m256i gr0 = _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g0 + i));
            const __m256i y0 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, r0 + i)),
                                                                 _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, b0 + i))),
                                                _mm256_add_epi16(gr0, gr0));
            const __m256i gr1 = _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g1 + i));
            const __m256i y1 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, r1 + i)),
                                                                 _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, b1 + i))),
                                                _mm256_add_epi16(gr1, gr1));
            const __m256i gr2 = _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g2 + i));
            const __m256i y2 = _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, r2 + i)),
                                                                 _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, b2 + i))),
                                                _mm256_add_epi16(gr2, gr2));
            const __m256i hf16 = _mm256_sub_epi16(_mm256_add_epi16(y1, y1), _mm256_add_epi16(y0, y2));
            const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);
            const __m512i hf = _mm512_slli_epi32(_mm512_cvtepi16_epi32(hf16), shift_m3);
            const __m512i l0 = _mm512_sub_epi32(_mm512_slli_epi32(_mm512_cvtepu16_epi32(y0), shift_m2), offset_v);
            const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
            _mm512_mask_storeu_epi32(out_hf + i, m, hf);
            _mm512_mask_storeu_epi32(out_lf + i, m, lf);
        }
    }
    else {
        for (; i + 32 <= width; i += 32) {
            const __m512i gr0 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g0 + i)));
            const __m512i q0 = _mm512_srli_epi16(
                _mm512_add_epi16(_mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r0 + i))),
                                                  _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b0 + i)))),
                                 _mm512_add_epi16(gr0, gr0)),
                2);
            const __m512i gr1 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g1 + i)));
            const __m512i q1 = _mm512_srli_epi16(
                _mm512_add_epi16(_mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r1 + i))),
                                                  _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b1 + i)))),
                                 _mm512_add_epi16(gr1, gr1)),
                2);
            const __m512i gr2 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g2 + i)));
            const __m512i q2 = _mm512_srli_epi16(
                _mm512_add_epi16(_mm512_add_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(r2 + i))),
                                                  _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(b2 + i)))),
                                 _mm512_add_epi16(gr2, gr2)),
                2);

            const __m512i hf16 = _mm512_sub_epi16(q1, _mm512_srli_epi16(_mm512_add_epi16(q0, q2), 1));

            const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
            const __m512i hf_lo = _mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16));
            const __m512i l0_lo = _mm512_sub_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(q0)), offset_v);
            const __m512i lf_lo = _mm512_add_epi32(l0_lo,
                                                   _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
            _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

            const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
            const __m512i hf_hi = _mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1));
            const __m512i l0_hi = _mm512_sub_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(q0, 1)), offset_v);
            const __m512i lf_hi = _mm512_add_epi32(l0_hi,
                                                   _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
        }
        for (; i < width; i += 16) {
            const uint32_t rem = width - i;
            const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
            const __m256i gr0 = _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g0 + i));
            const __m256i q0 = _mm256_srli_epi16(
                _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, r0 + i)),
                                                  _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, b0 + i))),
                                 _mm256_add_epi16(gr0, gr0)),
                2);
            const __m256i gr1 = _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g1 + i));
            const __m256i q1 = _mm256_srli_epi16(
                _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, r1 + i)),
                                                  _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, b1 + i))),
                                 _mm256_add_epi16(gr1, gr1)),
                2);
            const __m256i gr2 = _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g2 + i));
            const __m256i q2 = _mm256_srli_epi16(
                _mm256_add_epi16(_mm256_add_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, r2 + i)),
                                                  _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, b2 + i))),
                                 _mm256_add_epi16(gr2, gr2)),
                2);
            const __m256i hf16 = _mm256_sub_epi16(q1, _mm256_srli_epi16(_mm256_add_epi16(q0, q2), 1));
            const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);
            const __m512i hf = _mm512_cvtepi16_epi32(hf16);
            const __m512i l0 = _mm512_sub_epi32(_mm512_cvtepu16_epi32(q0), offset_v);
            const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
            _mm512_mask_storeu_epi32(out_hf + i, m, hf);
            _mm512_mask_storeu_epi32(out_lf + i, m, lf);
        }
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                  const int32_t* in_hf_prev, const uint8_t* a0, const uint8_t* g0,
                                                                  const uint8_t* a1, const uint8_t* g1, const uint8_t* a2,
                                                                  const uint8_t* g2, uint8_t shift) {
    const __m512i two = _mm512_set1_epi32(2);
    uint32_t i = 0;

    if (shift >= 1) {
        const uint8_t shift_m1 = shift - 1;
        if (shift == 12) {
            for (; i + 32 <= width; i += 32) {
                const __m512i d0 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a0 + i))),
                                                    _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g0 + i))));
                const __m512i d1 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a1 + i))),
                                                    _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g1 + i))));
                const __m512i d2 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a2 + i))),
                                                    _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g2 + i))));
                const __m512i hf16 = _mm512_sub_epi16(_mm512_add_epi16(d1, d1), _mm512_add_epi16(d0, d2));

                const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
                const __m512i hf_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16)), 11);
                const __m512i l0_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(d0)), 12);
                const __m512i lf_lo = _mm512_add_epi32(
                    l0_lo, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
                _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

                const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
                const __m512i hf_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1)), 11);
                const __m512i l0_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(d0, 1)), 12);
                const __m512i lf_hi = _mm512_add_epi32(
                    l0_hi, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
                _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
            }
        }
        else {
            for (; i + 32 <= width; i += 32) {
                const __m512i d0 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a0 + i))),
                                                    _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g0 + i))));
                const __m512i d1 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a1 + i))),
                                                    _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g1 + i))));
                const __m512i d2 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a2 + i))),
                                                    _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g2 + i))));
                const __m512i hf16 = _mm512_sub_epi16(_mm512_add_epi16(d1, d1), _mm512_add_epi16(d0, d2));

                const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
                const __m512i hf_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16)), shift_m1);
                const __m512i l0_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(d0)), shift);
                const __m512i lf_lo = _mm512_add_epi32(
                    l0_lo, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
                _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

                const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
                const __m512i hf_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1)), shift_m1);
                const __m512i l0_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(d0, 1)), shift);
                const __m512i lf_hi = _mm512_add_epi32(
                    l0_hi, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
                _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
            }
        }
        for (; i < width; i += 16) {
            const uint32_t rem = width - i;
            const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
            const __m256i d0 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, a0 + i)),
                                                _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g0 + i)));
            const __m256i d1 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, a1 + i)),
                                                _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g1 + i)));
            const __m256i d2 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, a2 + i)),
                                                _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g2 + i)));
            const __m256i hf16 = _mm256_sub_epi16(_mm256_add_epi16(d1, d1), _mm256_add_epi16(d0, d2));
            const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);
            const __m512i hf = _mm512_slli_epi32(_mm512_cvtepi16_epi32(hf16), shift_m1);
            const __m512i l0 = _mm512_slli_epi32(_mm512_cvtepi16_epi32(d0), shift);
            const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
            _mm512_mask_storeu_epi32(out_hf + i, m, hf);
            _mm512_mask_storeu_epi32(out_lf + i, m, lf);
        }
    }
    else {
        for (; i + 32 <= width; i += 32) {
            const __m512i d0 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a0 + i))),
                                                _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g0 + i))));
            const __m512i d1 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a1 + i))),
                                                _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g1 + i))));
            const __m512i d2 = _mm512_sub_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(a2 + i))),
                                                _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(g2 + i))));
            const __m512i hf16 = _mm512_sub_epi16(d1, _mm512_srai_epi16(_mm512_add_epi16(d0, d2), 1));

            const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
            const __m512i hf_lo = _mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16));
            const __m512i l0_lo = _mm512_cvtepi16_epi32(_mm512_castsi512_si256(d0));
            const __m512i lf_lo = _mm512_add_epi32(l0_lo,
                                                   _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
            _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

            const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
            const __m512i hf_hi = _mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1));
            const __m512i l0_hi = _mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(d0, 1));
            const __m512i lf_hi = _mm512_add_epi32(l0_hi,
                                                   _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
        }
        for (; i < width; i += 16) {
            const uint32_t rem = width - i;
            const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
            const __m256i d0 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, a0 + i)),
                                                _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g0 + i)));
            const __m256i d1 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, a1 + i)),
                                                _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g1 + i)));
            const __m256i d2 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, a2 + i)),
                                                _mm256_cvtepu8_epi16(_mm_maskz_loadu_epi8(m, g2 + i)));
            const __m256i hf16 = _mm256_sub_epi16(d1, _mm256_srai_epi16(_mm256_add_epi16(d0, d2), 1));
            const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);
            const __m512i hf = _mm512_cvtepi16_epi32(hf16);
            const __m512i l0 = _mm512_cvtepi16_epi32(d0);
            const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
            _mm512_mask_storeu_epi32(out_hf + i, m, hf);
            _mm512_mask_storeu_epi32(out_lf + i, m, lf);
        }
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                const int32_t* in_hf_prev, const uint16_t* r0, const uint16_t* g0,
                                                                const uint16_t* b0, const uint16_t* r1, const uint16_t* g1,
                                                                const uint16_t* b1, const uint16_t* r2, const uint16_t* g2,
                                                                const uint16_t* b2, uint8_t shift, int32_t offset,
                                                                uint8_t bit_depth) {
    if (bit_depth > 12 || shift == 1 || shift == 2) {
        transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_c(
            width, out_lf, out_hf, in_hf_prev, r0, g0, b0, r1, g1, b1, r2, g2, b2, shift, offset, bit_depth);
        return;
    }
    const __m512i mask_v = _mm512_set1_epi16((short)((1u << bit_depth) - 1u));
    const __m256i mask_v256 = _mm512_castsi512_si256(mask_v);
    const __m512i two = _mm512_set1_epi32(2);
    const __m512i offset_v = _mm512_set1_epi32(offset);
    uint32_t i = 0;

    if (shift >= 3) {
        const uint8_t shift_m2 = shift - 2;
        const uint8_t shift_m3 = shift - 3;
        if (shift == 10) {
            for (; i + 32 <= width; i += 32) {
                _mm_prefetch((const char*)(r1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                _mm_prefetch((const char*)(g1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                _mm_prefetch((const char*)(b1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                _mm_prefetch((const char*)(r2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                _mm_prefetch((const char*)(g2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                _mm_prefetch((const char*)(b2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);

                const __m512i gr0 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g0 + i)), mask_v);
                const __m512i y0 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r0 + i)), mask_v),
                                     _mm512_and_si512(_mm512_loadu_si512((const void*)(b0 + i)), mask_v)),
                    _mm512_add_epi16(gr0, gr0));
                const __m512i gr1 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g1 + i)), mask_v);
                const __m512i y1 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r1 + i)), mask_v),
                                     _mm512_and_si512(_mm512_loadu_si512((const void*)(b1 + i)), mask_v)),
                    _mm512_add_epi16(gr1, gr1));
                const __m512i gr2 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g2 + i)), mask_v);
                const __m512i y2 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r2 + i)), mask_v),
                                     _mm512_and_si512(_mm512_loadu_si512((const void*)(b2 + i)), mask_v)),
                    _mm512_add_epi16(gr2, gr2));

                const __m512i hf16 = _mm512_sub_epi16(_mm512_add_epi16(y1, y1), _mm512_add_epi16(y0, y2));

                const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
                const __m512i hf_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16)), 7);
                const __m512i l0_lo = _mm512_sub_epi32(_mm512_slli_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(y0)), 8),
                                                       offset_v);
                const __m512i lf_lo = _mm512_add_epi32(
                    l0_lo, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
                _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

                const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
                const __m512i hf_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1)), 7);
                const __m512i l0_hi = _mm512_sub_epi32(
                    _mm512_slli_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(y0, 1)), 8), offset_v);
                const __m512i lf_hi = _mm512_add_epi32(
                    l0_hi, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
                _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
            }
        }
        else {
            for (; i + 32 <= width; i += 32) {
                const __m512i gr0 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g0 + i)), mask_v);
                const __m512i y0 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r0 + i)), mask_v),
                                     _mm512_and_si512(_mm512_loadu_si512((const void*)(b0 + i)), mask_v)),
                    _mm512_add_epi16(gr0, gr0));
                const __m512i gr1 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g1 + i)), mask_v);
                const __m512i y1 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r1 + i)), mask_v),
                                     _mm512_and_si512(_mm512_loadu_si512((const void*)(b1 + i)), mask_v)),
                    _mm512_add_epi16(gr1, gr1));
                const __m512i gr2 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g2 + i)), mask_v);
                const __m512i y2 = _mm512_add_epi16(
                    _mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r2 + i)), mask_v),
                                     _mm512_and_si512(_mm512_loadu_si512((const void*)(b2 + i)), mask_v)),
                    _mm512_add_epi16(gr2, gr2));

                const __m512i hf16 = _mm512_sub_epi16(_mm512_add_epi16(y1, y1), _mm512_add_epi16(y0, y2));

                const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
                const __m512i hf_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16)), shift_m3);
                const __m512i l0_lo = _mm512_sub_epi32(
                    _mm512_slli_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(y0)), shift_m2), offset_v);
                const __m512i lf_lo = _mm512_add_epi32(
                    l0_lo, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
                _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

                const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
                const __m512i hf_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1)), shift_m3);
                const __m512i l0_hi = _mm512_sub_epi32(
                    _mm512_slli_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(y0, 1)), shift_m2), offset_v);
                const __m512i lf_hi = _mm512_add_epi32(
                    l0_hi, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
                _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
            }
        }
        for (; i < width; i += 16) {
            const uint32_t rem = width - i;
            const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
            const __m256i gr0 = _mm256_and_si256(_mm256_maskz_loadu_epi16(m, g0 + i), mask_v256);
            const __m256i y0 = _mm256_add_epi16(_mm256_add_epi16(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, r0 + i), mask_v256),
                                                                 _mm256_and_si256(_mm256_maskz_loadu_epi16(m, b0 + i), mask_v256)),
                                                _mm256_add_epi16(gr0, gr0));
            const __m256i gr1 = _mm256_and_si256(_mm256_maskz_loadu_epi16(m, g1 + i), mask_v256);
            const __m256i y1 = _mm256_add_epi16(_mm256_add_epi16(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, r1 + i), mask_v256),
                                                                 _mm256_and_si256(_mm256_maskz_loadu_epi16(m, b1 + i), mask_v256)),
                                                _mm256_add_epi16(gr1, gr1));
            const __m256i gr2 = _mm256_and_si256(_mm256_maskz_loadu_epi16(m, g2 + i), mask_v256);
            const __m256i y2 = _mm256_add_epi16(_mm256_add_epi16(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, r2 + i), mask_v256),
                                                                 _mm256_and_si256(_mm256_maskz_loadu_epi16(m, b2 + i), mask_v256)),
                                                _mm256_add_epi16(gr2, gr2));
            const __m256i hf16 = _mm256_sub_epi16(_mm256_add_epi16(y1, y1), _mm256_add_epi16(y0, y2));
            const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);
            const __m512i hf = _mm512_slli_epi32(_mm512_cvtepi16_epi32(hf16), shift_m3);
            const __m512i l0 = _mm512_sub_epi32(_mm512_slli_epi32(_mm512_cvtepu16_epi32(y0), shift_m2), offset_v);
            const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
            _mm512_mask_storeu_epi32(out_hf + i, m, hf);
            _mm512_mask_storeu_epi32(out_lf + i, m, lf);
        }
    }
    else {
        for (; i + 32 <= width; i += 32) {
            const __m512i gr0 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g0 + i)), mask_v);
            const __m512i q0 = _mm512_srli_epi16(
                _mm512_add_epi16(_mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r0 + i)), mask_v),
                                                  _mm512_and_si512(_mm512_loadu_si512((const void*)(b0 + i)), mask_v)),
                                 _mm512_add_epi16(gr0, gr0)),
                2);
            const __m512i gr1 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g1 + i)), mask_v);
            const __m512i q1 = _mm512_srli_epi16(
                _mm512_add_epi16(_mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r1 + i)), mask_v),
                                                  _mm512_and_si512(_mm512_loadu_si512((const void*)(b1 + i)), mask_v)),
                                 _mm512_add_epi16(gr1, gr1)),
                2);
            const __m512i gr2 = _mm512_and_si512(_mm512_loadu_si512((const void*)(g2 + i)), mask_v);
            const __m512i q2 = _mm512_srli_epi16(
                _mm512_add_epi16(_mm512_add_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(r2 + i)), mask_v),
                                                  _mm512_and_si512(_mm512_loadu_si512((const void*)(b2 + i)), mask_v)),
                                 _mm512_add_epi16(gr2, gr2)),
                2);

            const __m512i hf16 = _mm512_sub_epi16(q1, _mm512_srli_epi16(_mm512_add_epi16(q0, q2), 1));

            const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
            const __m512i hf_lo = _mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16));
            const __m512i l0_lo = _mm512_sub_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(q0)), offset_v);
            const __m512i lf_lo = _mm512_add_epi32(l0_lo,
                                                   _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
            _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

            const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
            const __m512i hf_hi = _mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1));
            const __m512i l0_hi = _mm512_sub_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(q0, 1)), offset_v);
            const __m512i lf_hi = _mm512_add_epi32(l0_hi,
                                                   _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
        }
        if (i < width) {
            transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_c(width - i,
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
                                                                  0,
                                                                  offset,
                                                                  bit_depth);
        }
    }
}

void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                   const int32_t* in_hf_prev, const uint16_t* a0,
                                                                   const uint16_t* g0, const uint16_t* a1, const uint16_t* g1,
                                                                   const uint16_t* a2, const uint16_t* g2, uint8_t shift,
                                                                   uint8_t bit_depth) {
    if (bit_depth > 12) {
        transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_c(
            width, out_lf, out_hf, in_hf_prev, a0, g0, a1, g1, a2, g2, shift, bit_depth);
        return;
    }
    const __m512i mask_v = _mm512_set1_epi16((short)((1u << bit_depth) - 1u));
    const __m256i mask_v256 = _mm512_castsi512_si256(mask_v);
    const __m512i two = _mm512_set1_epi32(2);
    uint32_t i = 0;

    if (shift >= 1) {
        const uint8_t shift_m1 = shift - 1;
        if (shift == 10) {
            for (; i + 32 <= width; i += 32) {
                _mm_prefetch((const char*)(a1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                _mm_prefetch((const char*)(g1 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                _mm_prefetch((const char*)(a2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);
                _mm_prefetch((const char*)(g2 + i) + INPUT_PREFETCH_DISTANCE_AVX512, _MM_HINT_T0);

                const __m512i d0 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a0 + i)), mask_v),
                                                    _mm512_and_si512(_mm512_loadu_si512((const void*)(g0 + i)), mask_v));
                const __m512i d1 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a1 + i)), mask_v),
                                                    _mm512_and_si512(_mm512_loadu_si512((const void*)(g1 + i)), mask_v));
                const __m512i d2 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a2 + i)), mask_v),
                                                    _mm512_and_si512(_mm512_loadu_si512((const void*)(g2 + i)), mask_v));
                const __m512i hf16 = _mm512_sub_epi16(_mm512_add_epi16(d1, d1), _mm512_add_epi16(d0, d2));

                const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
                const __m512i hf_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16)), 9);
                const __m512i l0_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(d0)), 10);
                const __m512i lf_lo = _mm512_add_epi32(
                    l0_lo, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
                _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

                const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
                const __m512i hf_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1)), 9);
                const __m512i l0_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(d0, 1)), 10);
                const __m512i lf_hi = _mm512_add_epi32(
                    l0_hi, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
                _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
            }
        }
        else {
            for (; i + 32 <= width; i += 32) {
                const __m512i d0 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a0 + i)), mask_v),
                                                    _mm512_and_si512(_mm512_loadu_si512((const void*)(g0 + i)), mask_v));
                const __m512i d1 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a1 + i)), mask_v),
                                                    _mm512_and_si512(_mm512_loadu_si512((const void*)(g1 + i)), mask_v));
                const __m512i d2 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a2 + i)), mask_v),
                                                    _mm512_and_si512(_mm512_loadu_si512((const void*)(g2 + i)), mask_v));
                const __m512i hf16 = _mm512_sub_epi16(_mm512_add_epi16(d1, d1), _mm512_add_epi16(d0, d2));

                const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
                const __m512i hf_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16)), shift_m1);
                const __m512i l0_lo = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_castsi512_si256(d0)), shift);
                const __m512i lf_lo = _mm512_add_epi32(
                    l0_lo, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
                _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

                const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
                const __m512i hf_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1)), shift_m1);
                const __m512i l0_hi = _mm512_slli_epi32(_mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(d0, 1)), shift);
                const __m512i lf_hi = _mm512_add_epi32(
                    l0_hi, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
                _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
                _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
            }
        }
        for (; i < width; i += 16) {
            const uint32_t rem = width - i;
            const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
            const __m256i d0 = _mm256_sub_epi16(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, a0 + i), mask_v256),
                                                _mm256_and_si256(_mm256_maskz_loadu_epi16(m, g0 + i), mask_v256));
            const __m256i d1 = _mm256_sub_epi16(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, a1 + i), mask_v256),
                                                _mm256_and_si256(_mm256_maskz_loadu_epi16(m, g1 + i), mask_v256));
            const __m256i d2 = _mm256_sub_epi16(_mm256_and_si256(_mm256_maskz_loadu_epi16(m, a2 + i), mask_v256),
                                                _mm256_and_si256(_mm256_maskz_loadu_epi16(m, g2 + i), mask_v256));
            const __m256i hf16 = _mm256_sub_epi16(_mm256_add_epi16(d1, d1), _mm256_add_epi16(d0, d2));
            const __m512i prev = _mm512_maskz_loadu_epi32(m, in_hf_prev + i);
            const __m512i hf = _mm512_slli_epi32(_mm512_cvtepi16_epi32(hf16), shift_m1);
            const __m512i l0 = _mm512_slli_epi32(_mm512_cvtepi16_epi32(d0), shift);
            const __m512i lf = _mm512_add_epi32(l0, _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf, prev), two), 2));
            _mm512_mask_storeu_epi32(out_hf + i, m, hf);
            _mm512_mask_storeu_epi32(out_lf + i, m, lf);
        }
    }
    else {
        for (; i + 32 <= width; i += 32) {
            const __m512i d0 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a0 + i)), mask_v),
                                                _mm512_and_si512(_mm512_loadu_si512((const void*)(g0 + i)), mask_v));
            const __m512i d1 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a1 + i)), mask_v),
                                                _mm512_and_si512(_mm512_loadu_si512((const void*)(g1 + i)), mask_v));
            const __m512i d2 = _mm512_sub_epi16(_mm512_and_si512(_mm512_loadu_si512((const void*)(a2 + i)), mask_v),
                                                _mm512_and_si512(_mm512_loadu_si512((const void*)(g2 + i)), mask_v));
            const __m512i hf16 = _mm512_sub_epi16(d1, _mm512_srai_epi16(_mm512_add_epi16(d0, d2), 1));

            const __m512i prev_lo = _mm512_loadu_si512((const void*)(in_hf_prev + i));
            const __m512i hf_lo = _mm512_cvtepi16_epi32(_mm512_castsi512_si256(hf16));
            const __m512i l0_lo = _mm512_cvtepi16_epi32(_mm512_castsi512_si256(d0));
            const __m512i lf_lo = _mm512_add_epi32(l0_lo,
                                                   _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_lo, prev_lo), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i), hf_lo);
            _mm512_storeu_si512((void*)(out_lf + i), lf_lo);

            const __m512i prev_hi = _mm512_loadu_si512((const void*)(in_hf_prev + i + 16));
            const __m512i hf_hi = _mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(hf16, 1));
            const __m512i l0_hi = _mm512_cvtepi16_epi32(_mm512_extracti64x4_epi64(d0, 1));
            const __m512i lf_hi = _mm512_add_epi32(l0_hi,
                                                   _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(hf_hi, prev_hi), two), 2));
            _mm512_storeu_si512((void*)(out_hf + i + 16), hf_hi);
            _mm512_storeu_si512((void*)(out_lf + i + 16), lf_hi);
        }
        if (i < width) {
            transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_c(
                width - i, out_lf + i, out_hf + i, in_hf_prev + i, a0 + i, g0 + i, a1 + i, g1 + i, a2 + i, g2 + i, 0, bit_depth);
        }
    }
}

void transform_vertical_loop_lf_hf_hf_line_last_even_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                            const int32_t* in_hf_prev, const int32_t* line_0,
                                                            const int32_t* line_1) {
    const __m512i two = _mm512_set1_epi32(2);
    uint32_t i = 0;
    for (; (i + 15) < width; i += 16) {
        __m512i l0 = _mm512_loadu_si512((__m512i*)(line_0 + i));
        __m512i l1 = _mm512_loadu_si512((__m512i*)(line_1 + i));
        __m512i prev = _mm512_loadu_si512((__m512i*)(in_hf_prev + i));
        __m512i out_tmp = _mm512_sub_epi32(l1, l0);
        _mm512_storeu_si512((__m512i*)(out_hf + i), out_tmp);

        out_tmp = _mm512_add_epi32(out_tmp, prev);
        out_tmp = _mm512_add_epi32(out_tmp, two);
        out_tmp = _mm512_srai_epi32(out_tmp, 2);
        out_tmp = _mm512_add_epi32(out_tmp, l0);
        _mm512_storeu_si512((__m512i*)(out_lf + i), out_tmp);
    }
    for (; i < width; i++) {
        out_hf[i] = line_1[i] - line_0[i];
        out_lf[i] = line_0[i] + ((in_hf_prev[i] + out_hf[i] + 2) >> 2);
    }
}

void transform_V1_Hx_precinct_recalc_HF_prev_avx512(uint32_t width, int32_t* out_tmp_line_HF_next, const int32_t* line_0,
                                                    const int32_t* line_1, const int32_t* line_2) {
    uint32_t i = 0;
    for (; (i + 15) < width; i += 16) {
        __m512i l0 = _mm512_loadu_si512((__m512i*)(line_0 + i));
        __m512i l1 = _mm512_loadu_si512((__m512i*)(line_1 + i));
        __m512i l2 = _mm512_loadu_si512((__m512i*)(line_2 + i));

        __m512i out_tmp = _mm512_add_epi32(l0, l2);
        out_tmp = _mm512_srai_epi32(out_tmp, 1);
        out_tmp = _mm512_sub_epi32(l1, out_tmp);
        _mm512_storeu_si512((__m512i*)(out_tmp_line_HF_next + i), out_tmp);
    }
    for (; i < width; i++) {
        out_tmp_line_HF_next[i] = line_1[i] - ((line_0[i] + line_2[i]) >> 1);
    }
}

void convert_packed_to_planar_rgb_8bit_avx512(const void* in_rgb, void* out_comp1, void* out_comp2, void* out_comp3,
                                              uint32_t line_width) {
    const uint8_t* in = (const uint8_t*)in_rgb;
    uint8_t* out_c1 = (uint8_t*)out_comp1;
    uint8_t* out_c2 = (uint8_t*)out_comp2;
    uint8_t* out_c3 = (uint8_t*)out_comp3;

    const uint8_t mask[] = {0, 3, 6, 9, 1, 4, 7, 10, 2, 5, 8, 11, 12, 13, 14, 15};
    __m128i shuffle_mask_sse = _mm_loadu_si128((__m128i*)mask);
    __m512i shuffle_mask = _mm512_broadcast_i64x2(shuffle_mask_sse);

    uint32_t pix = 0;
    for (; (pix + 64) < line_width; pix += 64) {
#if 0
        // 0, 1, 2, 3
        __m512i a = _mm512_loadu_si512(in);
        // 4, 5, 6, 7
        __m512i b = _mm512_loadu_si512(in + 64);
        // 8, 9, 10, 11
        __m512i c = _mm512_loadu_si512(in + 128);

        // 0, 3, 6, XX
        __m512i rgb1 = _mm512_shuffle_i64x2(a, b, (0 << 0) + (3 << 2) + (2 << 4) + (0 << 6));
        // 0, 3, 6, 9
        rgb1 = _mm512_inserti64x2(rgb1, _mm512_extracti64x2_epi64(c, 0x1), 0x3);
        // XX, 5, 8, 11
        __m512i rgb3 = _mm512_shuffle_i64x2(b, c, (0 << 0) + (1 << 2) + (0 << 4) + (3 << 6));
        // 2, 5, 8, 11
        rgb3 = _mm512_inserti64x2(rgb3, _mm512_extracti64x2_epi64(a, 0x2), 0x0);

        // 1, 4
        __m256i rgb2_t1 = _mm256_shuffle_i64x2(_mm512_castsi512_si256(a), _mm512_castsi512_si256(b), (1 << 0) + (0 << 1));
        // 7, 10
        __m256i rgb2_t2 = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm512_extracti64x2_epi64(b, 0x3)), _mm512_extracti64x2_epi64(c, 0x2), 0x1);
        // 1, 4, 7, 10
        __m512i rgb2 = _mm512_inserti64x4(_mm512_castsi256_si512(rgb2_t1), rgb2_t2, 0x1);
        in += 192;
#else
        __m128i a = _mm_loadu_si128((__m128i*)(in));
        __m128i b = _mm_loadu_si128((__m128i*)(in + 48));
        __m256i ab = _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 0x1);
        __m128i c = _mm_loadu_si128((__m128i*)(in + 96));
        __m128i d = _mm_loadu_si128((__m128i*)(in + 144));
        __m256i cd = _mm256_inserti128_si256(_mm256_castsi128_si256(c), d, 0x1);
        __m512i rgb1 = _mm512_inserti64x4(_mm512_castsi256_si512(ab), cd, 0x1);

        in += 16;
        a = _mm_loadu_si128((__m128i*)(in));
        b = _mm_loadu_si128((__m128i*)(in + 48));
        ab = _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 0x1);
        c = _mm_loadu_si128((__m128i*)(in + 96));
        d = _mm_loadu_si128((__m128i*)(in + 144));
        cd = _mm256_inserti128_si256(_mm256_castsi128_si256(c), d, 0x1);
        __m512i rgb2 = _mm512_inserti64x4(_mm512_castsi256_si512(ab), cd, 0x1);

        in += 16;
        a = _mm_loadu_si128((__m128i*)(in));
        b = _mm_loadu_si128((__m128i*)(in + 48));
        ab = _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 0x1);
        c = _mm_loadu_si128((__m128i*)(in + 96));
        d = _mm_loadu_si128((__m128i*)(in + 144));
        cd = _mm256_inserti128_si256(_mm256_castsi128_si256(c), d, 0x1);
        __m512i rgb3 = _mm512_inserti64x4(_mm512_castsi256_si512(ab), cd, 0x1);
        in += 160;
#endif

        __m512i pack_lo = _mm512_shuffle_epi8(rgb1, shuffle_mask);
        rgb1 = _mm512_alignr_epi8(rgb2, rgb1, 12);
        __m512i pack_hi = _mm512_shuffle_epi8(rgb1, shuffle_mask);
        rgb2 = _mm512_alignr_epi8(rgb3, rgb2, 8);
        __m512i pack_lo2 = _mm512_shuffle_epi8(rgb2, shuffle_mask);
        rgb3 = _mm512_bsrli_epi128(rgb3, 4);
        __m512i pack_hi2 = _mm512_shuffle_epi8(rgb3, shuffle_mask);

        __m512i tmp1 = _mm512_unpacklo_epi32(pack_lo, pack_hi);
        __m512i tmp2 = _mm512_unpacklo_epi32(pack_lo2, pack_hi2);

        _mm512_storeu_si512((__m512i*)out_c1, _mm512_unpacklo_epi64(tmp1, tmp2));
        _mm512_storeu_si512((__m512i*)out_c2, _mm512_unpackhi_epi64(tmp1, tmp2));

        tmp1 = _mm512_unpackhi_epi32(pack_lo, pack_hi);
        tmp2 = _mm512_unpackhi_epi32(pack_lo2, pack_hi2);
        _mm512_storeu_si512((__m512i*)out_c3, _mm512_unpacklo_epi64(tmp1, tmp2));

        out_c1 += 64;
        out_c2 += 64;
        out_c3 += 64;
    }

    for (; (pix + 4) < line_width; pix += 4) {
        __m128i input = _mm_loadu_si128((__m128i*)in);
        input = _mm_shuffle_epi8(input, shuffle_mask_sse);

        (void)(*(int*)(out_c1) = _mm_cvtsi128_si32(input));
        input = _mm_srli_si128(input, 4);
        (void)(*(int*)(out_c2) = _mm_cvtsi128_si32(input));
        input = _mm_srli_si128(input, 4);
        (void)(*(int*)(out_c3) = _mm_cvtsi128_si32(input));

        out_c1 += 4;
        out_c2 += 4;
        out_c3 += 4;
        in += 12;
    }

    for (; pix < line_width; pix++) {
        out_c1[0] = in[0];
        out_c2[0] = in[1];
        out_c3[0] = in[2];
        out_c1++;
        out_c2++;
        out_c3++;
        in += 3;
    }
}

void convert_packed_to_planar_rgb_16bit_avx512(const void* in_rgb, void* out_comp1, void* out_comp2, void* out_comp3,
                                               uint32_t line_width) {
    const uint16_t* in = (const uint16_t*)in_rgb;
    uint16_t* out_c1 = (uint16_t*)out_comp1;
    uint16_t* out_c2 = (uint16_t*)out_comp2;
    uint16_t* out_c3 = (uint16_t*)out_comp3;

    const uint8_t mask[] = {0, 1, 6, 7, 2, 3, 8, 9, 4, 5, 10, 11, 12, 13, 14, 15};
    __m128i shuffle_mask_sse = _mm_loadu_si128((__m128i*)mask);
    __m512i shuffle_mask = _mm512_broadcast_i64x2(shuffle_mask_sse);

    uint32_t pix = 0;
    for (; (pix + 32) < line_width; pix += 32) {
#if 0
        // 0, 1, 2, 3
        __m512i a = _mm512_loadu_si512(in);
        // 4, 5, 6, 7
        __m512i b = _mm512_loadu_si512(in + 32);
        // 8, 9, 10, 11
        __m512i c = _mm512_loadu_si512(in + 64);

        // 0, 3, 6, XX
        __m512i rgb1 = _mm512_shuffle_i64x2(a, b, (0 << 0) + (3 << 2) + (2 << 4) + (0 << 6));
        // 0, 3, 6, 9
        rgb1 = _mm512_inserti64x2(rgb1, _mm512_extracti64x2_epi64(c, 0x1), 0x3);
        // XX, 5, 8, 11
        __m512i rgb3 = _mm512_shuffle_i64x2(b, c, (0 << 0) + (1 << 2) + (0 << 4) + (3 << 6));
        // 2, 5, 8, 11
        rgb3 = _mm512_inserti64x2(rgb3, _mm512_extracti64x2_epi64(a, 0x2), 0x0);

        // 1, 4
        __m256i rgb2_t1 = _mm256_shuffle_i64x2(_mm512_castsi512_si256(a), _mm512_castsi512_si256(b), (1 << 0) + (0 << 1));
        // 7, 10
        __m256i rgb2_t2 = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm512_extracti64x2_epi64(b, 0x3)), _mm512_extracti64x2_epi64(c,0x2), 0x1);
        // 1, 4, 7, 10
        __m512i rgb2 = _mm512_inserti64x4(_mm512_castsi256_si512(rgb2_t1), rgb2_t2, 0x1);
        in += 96;
#else
        __m128i a = _mm_loadu_si128((__m128i*)(in));
        __m128i b = _mm_loadu_si128((__m128i*)(in + 24));
        __m256i ab = _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 0x1);
        __m128i c = _mm_loadu_si128((__m128i*)(in + 48));
        __m128i d = _mm_loadu_si128((__m128i*)(in + 72));
        __m256i cd = _mm256_inserti128_si256(_mm256_castsi128_si256(c), d, 0x1);
        __m512i rgb1 = _mm512_inserti64x4(_mm512_castsi256_si512(ab), cd, 0x1);

        in += 8;
        a = _mm_loadu_si128((__m128i*)(in));
        b = _mm_loadu_si128((__m128i*)(in + 24));
        ab = _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 0x1);
        c = _mm_loadu_si128((__m128i*)(in + 48));
        d = _mm_loadu_si128((__m128i*)(in + 72));
        cd = _mm256_inserti128_si256(_mm256_castsi128_si256(c), d, 0x1);
        __m512i rgb2 = _mm512_inserti64x4(_mm512_castsi256_si512(ab), cd, 0x1);

        in += 8;
        a = _mm_loadu_si128((__m128i*)(in));
        b = _mm_loadu_si128((__m128i*)(in + 24));
        ab = _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 0x1);
        c = _mm_loadu_si128((__m128i*)(in + 48));
        d = _mm_loadu_si128((__m128i*)(in + 72));
        cd = _mm256_inserti128_si256(_mm256_castsi128_si256(c), d, 0x1);
        __m512i rgb3 = _mm512_inserti64x4(_mm512_castsi256_si512(ab), cd, 0x1);
        in += 80;
#endif

        __m512i pack_lo = _mm512_shuffle_epi8(rgb1, shuffle_mask);
        rgb1 = _mm512_alignr_epi8(rgb2, rgb1, 12);
        __m512i pack_hi = _mm512_shuffle_epi8(rgb1, shuffle_mask);
        rgb2 = _mm512_alignr_epi8(rgb3, rgb2, 8);
        __m512i pack_lo2 = _mm512_shuffle_epi8(rgb2, shuffle_mask);
        rgb3 = _mm512_bsrli_epi128(rgb3, 4);
        __m512i pack_hi2 = _mm512_shuffle_epi8(rgb3, shuffle_mask);

        __m512i tmp1 = _mm512_unpacklo_epi32(pack_lo, pack_hi);
        __m512i tmp2 = _mm512_unpacklo_epi32(pack_lo2, pack_hi2);

        _mm512_storeu_si512((__m512i*)out_c1, _mm512_unpacklo_epi64(tmp1, tmp2));
        _mm512_storeu_si512((__m512i*)out_c2, _mm512_unpackhi_epi64(tmp1, tmp2));

        tmp1 = _mm512_unpackhi_epi32(pack_lo, pack_hi);
        tmp2 = _mm512_unpackhi_epi32(pack_lo2, pack_hi2);
        _mm512_storeu_si512((__m512i*)out_c3, _mm512_unpacklo_epi64(tmp1, tmp2));

        out_c1 += 32;
        out_c2 += 32;
        out_c3 += 32;
    }

    for (; (pix + 2) < line_width; pix += 2) {
        __m128i input = _mm_loadu_si128((__m128i*)in);
        input = _mm_shuffle_epi8(input, shuffle_mask_sse);

        (void)(*(int*)(out_c1) = _mm_cvtsi128_si32(input));
        input = _mm_srli_si128(input, 4);
        (void)(*(int*)(out_c2) = _mm_cvtsi128_si32(input));
        input = _mm_srli_si128(input, 4);
        (void)(*(int*)(out_c3) = _mm_cvtsi128_si32(input));

        out_c1 += 2;
        out_c2 += 2;
        out_c3 += 2;
        in += 6;
    }

    for (; pix < line_width; pix++) {
        out_c1[0] = in[0];
        out_c2[0] = in[1];
        out_c3[0] = in[2];
        out_c1++;
        out_c2++;
        out_c3++;
        in += 3;
    }
}

void gc_precinct_stage_scalar_avx512(uint8_t* gcli_data_ptr, uint16_t* coeff_data_ptr_16bit, uint32_t group_size,
                                     uint32_t width) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);

    const __m512i dup32 = _mm512_set1_epi32(32);
    const __m512i mask_15bit = _mm512_set1_epi32(0x7FFF);
    const __m512i even_dwords = _mm512_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30);

    uint32_t i = 0;
    /* Process 256 coeffs -> 64 GCLIs per 64-byte store to match gc_histogram_16_avx512's
     * 64-byte loads and eliminate 16B->64B store-to-load forwarding stalls. */
    for (; i + 256 <= width; i += 256) {
        __m128i g[4];
        for (uint32_t k = 0; k < 4; k++) {
            __m512i v0 = _mm512_loadu_si512((const void*)(coeff_data_ptr_16bit + i + k * 64));
            __m512i v1 = _mm512_loadu_si512((const void*)(coeff_data_ptr_16bit + i + k * 64 + 32));
            v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 32));
            v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 16));
            v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 32));
            v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 16));
            __m512i merged = _mm512_and_si512(_mm512_permutex2var_epi32(v0, even_dwords, v1), mask_15bit);
            g[k] = _mm512_cvtepi32_epi8(_mm512_sub_epi32(dup32, _mm512_lzcnt_epi32(merged)));
        }
        const __m256i lo256 = _mm256_inserti128_si256(_mm256_castsi128_si256(g[0]), g[1], 1);
        const __m256i hi256 = _mm256_inserti128_si256(_mm256_castsi128_si256(g[2]), g[3], 1);
        const __m512i g64 = _mm512_inserti64x4(_mm512_castsi256_si512(lo256), hi256, 1);
        _mm512_storeu_si512((void*)(gcli_data_ptr + (i >> 2)), g64);
    }
    for (; i + 64 <= width; i += 64) {
        __m512i v0 = _mm512_loadu_si512((const void*)(coeff_data_ptr_16bit + i));
        __m512i v1 = _mm512_loadu_si512((const void*)(coeff_data_ptr_16bit + i + 32));

        v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 32));
        v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 16));
        v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 32));
        v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 16));

        __m512i merged = _mm512_and_si512(_mm512_permutex2var_epi32(v0, even_dwords, v1), mask_15bit);
        __m512i gclis = _mm512_sub_epi32(dup32, _mm512_lzcnt_epi32(merged));
        _mm_storeu_si128((__m128i*)(gcli_data_ptr + (i >> 2)), _mm512_cvtepi32_epi8(gclis));
    }

    const uint32_t leftover = width - i;
    if (leftover) {
        const __mmask32 m0 = (leftover >= 32) ? ~(__mmask32)0 : (((__mmask32)1 << leftover) - 1);
        const __mmask32 m1 = (leftover > 32) ? (((__mmask32)1 << (leftover - 32)) - 1) : 0;
        __m512i v0 = _mm512_maskz_loadu_epi16(m0, coeff_data_ptr_16bit + i);
        __m512i v1 = _mm512_maskz_loadu_epi16(m1, coeff_data_ptr_16bit + i + 32);

        v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 32));
        v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 16));
        v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 32));
        v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 16));

        __m512i merged = _mm512_and_si512(_mm512_permutex2var_epi32(v0, even_dwords, v1), mask_15bit);
        __m512i gclis = _mm512_sub_epi32(dup32, _mm512_lzcnt_epi32(merged));
        const uint32_t out_groups = (leftover + GROUP_SIZE - 1) >> 2;
        const __mmask16 out_mask = (out_groups >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << out_groups) - 1);
        _mm_mask_storeu_epi8(gcli_data_ptr + (i >> 2), out_mask, _mm512_cvtepi32_epi8(gclis));
    }
}

void gc_precinct_sigflags_max_avx512(uint8_t* significance_data_max_ptr, uint8_t* gcli_data_ptr, uint32_t group_sign_size,
                                     uint32_t gcli_width) {
    UNUSED(group_sign_size);
    assert(group_sign_size == SIGNIFICANCE_GROUP_SIZE);

    uint32_t i = 0;
    for (; i + 64 <= gcli_width; i += 64) {
        __m512i v = _mm512_loadu_si512((const void*)(gcli_data_ptr + i));
        v = _mm512_max_epu8(v, _mm512_srli_epi64(v, 32));
        v = _mm512_max_epu8(v, _mm512_srli_epi64(v, 16));
        v = _mm512_max_epu8(v, _mm512_srli_epi64(v, 8));
        _mm_storel_epi64((__m128i*)(significance_data_max_ptr + (i >> 3)), _mm512_cvtepi64_epi8(v));
    }

    const uint32_t rem = gcli_width - i;
    if (rem) {
        const __mmask64 m = ((__mmask64)1 << rem) - 1;
        __m512i v = _mm512_maskz_loadu_epi8(m, gcli_data_ptr + i);
        v = _mm512_max_epu8(v, _mm512_srli_epi64(v, 32));
        v = _mm512_max_epu8(v, _mm512_srli_epi64(v, 16));
        v = _mm512_max_epu8(v, _mm512_srli_epi64(v, 8));
        const uint32_t out_n = (rem + SIGNIFICANCE_GROUP_SIZE - 1) >> 3;
        _mm_mask_storeu_epi8(significance_data_max_ptr + (i >> 3), (__mmask16)((1u << out_n) - 1), _mm512_cvtepi64_epi8(v));
    }
}

void gc_precinct_stage_scalar_sigflags_avx512(uint8_t* gcli_data_ptr, uint8_t* significance_data_max_ptr,
                                              uint16_t* coeff_data_ptr_16bit, uint32_t width) {
    const __m512i dup32 = _mm512_set1_epi32(32);
    const __m512i mask_15bit = _mm512_set1_epi32(0x7FFF);
    const __m512i even_dwords = _mm512_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30);

    uint32_t i = 0;
    for (; i + 256 <= width; i += 256) {
        __m128i g[4];
        for (uint32_t k = 0; k < 4; k++) {
            __m512i v0 = _mm512_loadu_si512((const void*)(coeff_data_ptr_16bit + i + k * 64));
            __m512i v1 = _mm512_loadu_si512((const void*)(coeff_data_ptr_16bit + i + k * 64 + 32));
            v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 32));
            v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 16));
            v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 32));
            v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 16));
            __m512i merged = _mm512_and_si512(_mm512_permutex2var_epi32(v0, even_dwords, v1), mask_15bit);
            g[k] = _mm512_cvtepi32_epi8(_mm512_sub_epi32(dup32, _mm512_lzcnt_epi32(merged)));
        }
        const __m256i lo256 = _mm256_inserti128_si256(_mm256_castsi128_si256(g[0]), g[1], 1);
        const __m256i hi256 = _mm256_inserti128_si256(_mm256_castsi128_si256(g[2]), g[3], 1);
        __m512i g64 = _mm512_inserti64x4(_mm512_castsi256_si512(lo256), hi256, 1);
        _mm512_storeu_si512((void*)(gcli_data_ptr + (i >> 2)), g64);

        g64 = _mm512_max_epu8(g64, _mm512_srli_epi64(g64, 32));
        g64 = _mm512_max_epu8(g64, _mm512_srli_epi64(g64, 16));
        g64 = _mm512_max_epu8(g64, _mm512_srli_epi64(g64, 8));
        _mm_storel_epi64((__m128i*)(significance_data_max_ptr + (i >> 5)), _mm512_cvtepi64_epi8(g64));
    }
    for (; i + 64 <= width; i += 64) {
        __m512i v0 = _mm512_loadu_si512((const void*)(coeff_data_ptr_16bit + i));
        __m512i v1 = _mm512_loadu_si512((const void*)(coeff_data_ptr_16bit + i + 32));
        v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 32));
        v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 16));
        v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 32));
        v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 16));
        __m512i merged = _mm512_and_si512(_mm512_permutex2var_epi32(v0, even_dwords, v1), mask_15bit);
        __m128i g16 = _mm512_cvtepi32_epi8(_mm512_sub_epi32(dup32, _mm512_lzcnt_epi32(merged)));
        _mm_storeu_si128((__m128i*)(gcli_data_ptr + (i >> 2)), g16);

        g16 = _mm_max_epu8(g16, _mm_srli_epi64(g16, 32));
        g16 = _mm_max_epu8(g16, _mm_srli_epi64(g16, 16));
        g16 = _mm_max_epu8(g16, _mm_srli_epi64(g16, 8));
        significance_data_max_ptr[i >> 5] = (uint8_t)_mm_extract_epi8(g16, 0);
        significance_data_max_ptr[(i >> 5) + 1] = (uint8_t)_mm_extract_epi8(g16, 8);
    }

    const uint32_t leftover = width - i;
    if (leftover) {
        const __mmask32 m0 = (leftover >= 32) ? ~(__mmask32)0 : (((__mmask32)1 << leftover) - 1);
        const __mmask32 m1 = (leftover > 32) ? (((__mmask32)1 << (leftover - 32)) - 1) : 0;
        __m512i v0 = _mm512_maskz_loadu_epi16(m0, coeff_data_ptr_16bit + i);
        __m512i v1 = _mm512_maskz_loadu_epi16(m1, coeff_data_ptr_16bit + i + 32);
        v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 32));
        v0 = _mm512_or_si512(v0, _mm512_srli_epi64(v0, 16));
        v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 32));
        v1 = _mm512_or_si512(v1, _mm512_srli_epi64(v1, 16));
        __m512i merged = _mm512_and_si512(_mm512_permutex2var_epi32(v0, even_dwords, v1), mask_15bit);
        __m128i g16 = _mm512_cvtepi32_epi8(_mm512_sub_epi32(dup32, _mm512_lzcnt_epi32(merged)));
        const uint32_t out_groups = (leftover + GROUP_SIZE - 1) >> 2;
        const __mmask16 out_mask = (out_groups >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << out_groups) - 1);
        _mm_mask_storeu_epi8(gcli_data_ptr + (i >> 2), out_mask, g16);

        g16 = _mm_max_epu8(g16, _mm_srli_epi64(g16, 32));
        g16 = _mm_max_epu8(g16, _mm_srli_epi64(g16, 16));
        g16 = _mm_max_epu8(g16, _mm_srli_epi64(g16, 8));
        significance_data_max_ptr[i >> 5] = (uint8_t)_mm_extract_epi8(g16, 0);
        if (out_groups > 8) {
            significance_data_max_ptr[(i >> 5) + 1] = (uint8_t)_mm_extract_epi8(g16, 8);
        }
    }
}

/* Histogram of sixteen bins over bytes from [0, TRUNCATION_MAX].
 *
 * Built the same way as the AVX2 version (population of a compare mask, no
 * prologue and no epilogue), except that here the compare mask is a ready k
 * register rather than the result of VPMOVMSKB, and sixty-four bytes are
 * handled per pass instead of thirty-two. The tail is read by a masked load
 * into a vector pre-filled with 0x10 (matches no bin and keeps bit 3 clear), so
 * no copying into a buffer is needed at all. */
#define GC_HIST_BIN_AVX512(v, acc, K) \
    (acc) += (uint32_t)_mm_popcnt_u64((uint64_t)_mm512_cmpeq_epi8_mask((v), _mm512_set1_epi8((char)(K))))

#define GC_HIST_LO_AVX512(v)          \
    do {                              \
        GC_HIST_BIN_AVX512(v, t1, 1); \
        GC_HIST_BIN_AVX512(v, t2, 2); \
        GC_HIST_BIN_AVX512(v, t3, 3); \
        GC_HIST_BIN_AVX512(v, t4, 4); \
        GC_HIST_BIN_AVX512(v, t5, 5); \
        GC_HIST_BIN_AVX512(v, t6, 6); \
        GC_HIST_BIN_AVX512(v, t7, 7); \
    } while (0)

#define GC_HIST_HI_AVX512(v)            \
    do {                                \
        GC_HIST_BIN_AVX512(v, t8, 8);   \
        GC_HIST_BIN_AVX512(v, t9, 9);   \
        GC_HIST_BIN_AVX512(v, t10, 10); \
        GC_HIST_BIN_AVX512(v, t11, 11); \
        GC_HIST_BIN_AVX512(v, t12, 12); \
        GC_HIST_BIN_AVX512(v, t13, 13); \
        GC_HIST_BIN_AVX512(v, t14, 14); \
        GC_HIST_BIN_AVX512(v, t15, 15); \
    } while (0)

void gc_histogram_16_avx512(const uint8_t* data, uint32_t width, uint16_t* hist) {
    if (width <= 8) {
        _mm256_storeu_si256((__m256i*)hist, _mm256_setzero_si256());
        for (uint32_t i = 0; i < width; ++i) {
            hist[data[i]]++;
        }
        return;
    }

    uint32_t t1 = 0, t2 = 0, t3 = 0, t4 = 0, t5 = 0, t6 = 0, t7 = 0;
    uint32_t t8 = 0, t9 = 0, t10 = 0, t11 = 0, t12 = 0, t13 = 0, t14 = 0, t15 = 0;
    uint8_t saw_hi = 0;
    const __m512i high_bit3 = _mm512_set1_epi8(0x08);
    uint32_t i = 0;

    for (; i + 64 <= width; i += 64) {
        const __m512i v = _mm512_loadu_si512((const void*)(data + i));
        if (!_mm512_test_epi8_mask(v, v)) {
            continue;
        }
        GC_HIST_LO_AVX512(v);
        if (_mm512_test_epi8_mask(v, high_bit3) != 0) {
            saw_hi = 1;
            GC_HIST_HI_AVX512(v);
        }
    }
    if (i < width) {
        /* Unused lanes stay at 0x10: outside [0, 15] and bit 3 is clear. */
        const __mmask64 m = ((__mmask64)1 << (width - i)) - 1;
        const __m512i v = _mm512_mask_loadu_epi8(_mm512_set1_epi8(0x10), m, data + i);
        if (_mm512_mask_test_epi8_mask(m, v, v) != 0) {
            GC_HIST_LO_AVX512(v);
            if (_mm512_test_epi8_mask(v, high_bit3) != 0) {
                saw_hi = 1;
                GC_HIST_HI_AVX512(v);
            }
        }
    }
    hist[1] = (uint16_t)t1;
    hist[2] = (uint16_t)t2;
    hist[3] = (uint16_t)t3;
    hist[4] = (uint16_t)t4;
    hist[5] = (uint16_t)t5;
    hist[6] = (uint16_t)t6;
    hist[7] = (uint16_t)t7;
    uint32_t nonzero = t1 + t2 + t3 + t4 + t5 + t6 + t7;
    if (saw_hi) {
        hist[8] = (uint16_t)t8;
        hist[9] = (uint16_t)t9;
        hist[10] = (uint16_t)t10;
        hist[11] = (uint16_t)t11;
        hist[12] = (uint16_t)t12;
        hist[13] = (uint16_t)t13;
        hist[14] = (uint16_t)t14;
        hist[15] = (uint16_t)t15;
        nonzero += t8 + t9 + t10 + t11 + t12 + t13 + t14 + t15;
    }
    else {
        _mm_storeu_si128((__m128i*)(hist + 8), _mm_setzero_si128());
    }
    hist[0] = (uint16_t)(width - nonzero);
}

void forward_rct_line_avx512(int32_t* comp0, int32_t* comp1, int32_t* comp2, uint32_t width) {
    uint32_t x = 0;
    for (; x + 16 <= width; x += 16) {
        const __m512i o0 = _mm512_loadu_si512((const void*)(comp0 + x));
        const __m512i o1 = _mm512_loadu_si512((const void*)(comp1 + x));
        const __m512i o2 = _mm512_loadu_si512((const void*)(comp2 + x));
        const __m512i i1 = _mm512_sub_epi32(o2, o1);
        const __m512i i2 = _mm512_sub_epi32(o0, o1);
        const __m512i i0 = _mm512_add_epi32(o1, _mm512_srai_epi32(_mm512_add_epi32(i1, i2), 2));
        _mm512_storeu_si512((void*)(comp0 + x), i0);
        _mm512_storeu_si512((void*)(comp1 + x), i1);
        _mm512_storeu_si512((void*)(comp2 + x), i2);
    }
    if (x < width) {
        const __mmask16 m = (__mmask16)((1u << (width - x)) - 1);
        const __m512i o0 = _mm512_maskz_loadu_epi32(m, comp0 + x);
        const __m512i o1 = _mm512_maskz_loadu_epi32(m, comp1 + x);
        const __m512i o2 = _mm512_maskz_loadu_epi32(m, comp2 + x);
        const __m512i i1 = _mm512_sub_epi32(o2, o1);
        const __m512i i2 = _mm512_sub_epi32(o0, o1);
        const __m512i i0 = _mm512_add_epi32(o1, _mm512_srai_epi32(_mm512_add_epi32(i1, i2), 2));
        _mm512_mask_storeu_epi32(comp0 + x, m, i0);
        _mm512_mask_storeu_epi32(comp1 + x, m, i1);
        _mm512_mask_storeu_epi32(comp2 + x, m, i2);
    }
}

/* Fused 8-bit linear input scaling + forward RCT: offset cancels from i1 = u2 - u1 and
 * i2 = u0 - u1, and u_k << shift fits in signed 32-bit lanes for JPEG XS Bw <= 20. */
void linear_input_scaling_rct_8bit_avx512(const uint8_t* src0, const uint8_t* src1, const uint8_t* src2, int32_t* dst0,
                                          int32_t* dst1, int32_t* dst2, uint32_t width, uint8_t shift, int32_t offset) {
    const __m512i offset_v = _mm512_set1_epi32(offset);
    uint32_t x = 0;
    for (; x + 32 <= width; x += 32) {
        const __m512i u0_a = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src0 + x))), shift);
        const __m512i u1_a = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src1 + x))), shift);
        const __m512i u2_a = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src2 + x))), shift);
        const __m512i i1_a = _mm512_sub_epi32(u2_a, u1_a);
        const __m512i i2_a = _mm512_sub_epi32(u0_a, u1_a);
        const __m512i i0_a = _mm512_add_epi32(_mm512_sub_epi32(u1_a, offset_v), _mm512_srai_epi32(_mm512_add_epi32(i1_a, i2_a), 2));
        _mm512_storeu_si512((void*)(dst0 + x), i0_a);
        _mm512_storeu_si512((void*)(dst1 + x), i1_a);
        _mm512_storeu_si512((void*)(dst2 + x), i2_a);

        const __m512i u0_b = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src0 + x + 16))), shift);
        const __m512i u1_b = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src1 + x + 16))), shift);
        const __m512i u2_b = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*)(src2 + x + 16))), shift);
        const __m512i i1_b = _mm512_sub_epi32(u2_b, u1_b);
        const __m512i i2_b = _mm512_sub_epi32(u0_b, u1_b);
        const __m512i i0_b = _mm512_add_epi32(_mm512_sub_epi32(u1_b, offset_v), _mm512_srai_epi32(_mm512_add_epi32(i1_b, i2_b), 2));
        _mm512_storeu_si512((void*)(dst0 + x + 16), i0_b);
        _mm512_storeu_si512((void*)(dst1 + x + 16), i1_b);
        _mm512_storeu_si512((void*)(dst2 + x + 16), i2_b);
    }
    for (; x < width; x += 16) {
        const uint32_t rem = width - x;
        const __mmask16 m = (rem >= 16) ? (__mmask16)0xFFFF : (__mmask16)((1u << rem) - 1);
        const __m512i u0 = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_maskz_loadu_epi8(m, src0 + x)), shift);
        const __m512i u1 = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_maskz_loadu_epi8(m, src1 + x)), shift);
        const __m512i u2 = _mm512_slli_epi32(_mm512_cvtepu8_epi32(_mm_maskz_loadu_epi8(m, src2 + x)), shift);
        const __m512i i1 = _mm512_sub_epi32(u2, u1);
        const __m512i i2 = _mm512_sub_epi32(u0, u1);
        const __m512i i0 = _mm512_add_epi32(_mm512_sub_epi32(u1, offset_v), _mm512_srai_epi32(_mm512_add_epi32(i1, i2), 2));
        _mm512_mask_storeu_epi32(dst0 + x, m, i0);
        _mm512_mask_storeu_epi32(dst1 + x, m, i1);
        _mm512_mask_storeu_epi32(dst2 + x, m, i2);
    }
}

void gc_lossless_stats_gtli0_avx512(const uint8_t* data, uint32_t width, uint32_t* out_sum, uint16_t* out_zero) {
    const __m512i zero = _mm512_setzero_si512();
    __m512i sum_v = zero;
    uint32_t zcnt = 0;
    uint32_t i = 0;

    for (; i + 64 <= width; i += 64) {
        const __m512i v = _mm512_loadu_si512((const void*)(data + i));
        sum_v = _mm512_add_epi64(sum_v, _mm512_sad_epu8(v, zero));
        zcnt += (uint32_t)_mm_popcnt_u64((uint64_t)_mm512_cmpeq_epi8_mask(v, zero));
    }
    if (i < width) {
        const __mmask64 m = ((__mmask64)1 << (width - i)) - 1;
        const __m512i v = _mm512_maskz_loadu_epi8(m, data + i);
        sum_v = _mm512_add_epi64(sum_v, _mm512_sad_epu8(v, zero));
        zcnt += (uint32_t)_mm_popcnt_u64((uint64_t)_mm512_mask_cmpeq_epi8_mask(m, v, zero));
    }
    *out_sum = (uint32_t)_mm512_reduce_add_epi64(sum_v);
    *out_zero = (uint16_t)zcnt;
}

void rc_lut_derive_avx512(uint16_t* gc_hist, uint32_t* no_sign_tbl, uint32_t* sign_tbl, uint16_t* sig_hist) {
    const __m512i zero = _mm512_setzero_si512();
    const __m512i h = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)gc_hist));

    /* Suffix sum of h[i+1..15]: s[i] = h[i+1] for i<15, s[15] = 0. */
    __m512i sum_back = _mm512_alignr_epi32(zero, h, 1);
    sum_back = _mm512_add_epi32(sum_back, _mm512_alignr_epi32(zero, sum_back, 1));
    sum_back = _mm512_add_epi32(sum_back, _mm512_alignr_epi32(zero, sum_back, 2));
    sum_back = _mm512_add_epi32(sum_back, _mm512_alignr_epi32(zero, sum_back, 4));
    sum_back = _mm512_add_epi32(sum_back, _mm512_alignr_epi32(zero, sum_back, 8));

    /* Second suffix sum: size_sign[i] = sum_{j=i+1..15} (j - i) * h[j]. */
    __m512i size_sign = _mm512_add_epi32(sum_back, _mm512_alignr_epi32(zero, sum_back, 1));
    size_sign = _mm512_add_epi32(size_sign, _mm512_alignr_epi32(zero, size_sign, 2));
    size_sign = _mm512_add_epi32(size_sign, _mm512_alignr_epi32(zero, size_sign, 4));
    size_sign = _mm512_add_epi32(size_sign, _mm512_alignr_epi32(zero, size_sign, 8));

    /* size_no_sign[i] = sum_{j=i+1..15} (j - i + 1) * h[j] = size_sign[i] + sum_back[i]. */
    _mm512_storeu_si512((void*)no_sign_tbl, _mm512_add_epi32(size_sign, sum_back));
    if (sign_tbl) {
        _mm512_storeu_si512((void*)sign_tbl, size_sign);
    }

    /* Prefix sum of gc_hist[0..15]. */
    __m512i p = _mm512_add_epi32(h, _mm512_alignr_epi32(h, zero, 15));
    p = _mm512_add_epi32(p, _mm512_alignr_epi32(p, zero, 14));
    p = _mm512_add_epi32(p, _mm512_alignr_epi32(p, zero, 12));
    p = _mm512_add_epi32(p, _mm512_alignr_epi32(p, zero, 8));
    _mm256_storeu_si256((__m256i*)gc_hist, _mm512_cvtepi32_epi16(p));

    if (sig_hist) {
        __m512i sh = _mm512_cvtepu16_epi32(_mm256_loadu_si256((const __m256i*)sig_hist));
        sh = _mm512_add_epi32(sh, _mm512_alignr_epi32(sh, zero, 15));
        sh = _mm512_add_epi32(sh, _mm512_alignr_epi32(sh, zero, 14));
        sh = _mm512_add_epi32(sh, _mm512_alignr_epi32(sh, zero, 12));
        sh = _mm512_add_epi32(sh, _mm512_alignr_epi32(sh, zero, 8));
        _mm256_storeu_si256((__m256i*)sig_hist, _mm512_cvtepi32_epi16(sh));
    }
}

uint32_t count_nonzero_coeffs_deadzone_avx512(const uint16_t* coeffs, uint32_t width, uint8_t gtli) {
    if (gtli >= TRUNCATION_MAX) {
        return 0;
    }
    const __m512i mag_mask = _mm512_set1_epi16((short)~BITSTREAM_MASK_SIGN);
    const __m512i thresh_m1 = _mm512_set1_epi16((short)((1u << gtli) - 1u));
    uint32_t sum = 0;
    uint32_t i = 0;

    for (; i + 64 <= width; i += 64) {
        const __m512i m0 = _mm512_and_si512(_mm512_loadu_si512((const void*)(coeffs + i)), mag_mask);
        const __m512i m1 = _mm512_and_si512(_mm512_loadu_si512((const void*)(coeffs + i + 32)), mag_mask);
        const uint64_t mask = (uint64_t)(uint32_t)_mm512_cmpgt_epi16_mask(m0, thresh_m1) |
            ((uint64_t)(uint32_t)_mm512_cmpgt_epi16_mask(m1, thresh_m1) << 32);
        sum += (uint32_t)_mm_popcnt_u64(mask);
    }
    for (; i + 32 <= width; i += 32) {
        const __m512i m0 = _mm512_and_si512(_mm512_loadu_si512((const void*)(coeffs + i)), mag_mask);
        sum += (uint32_t)_mm_popcnt_u32((uint32_t)_mm512_cmpgt_epi16_mask(m0, thresh_m1));
    }
    if (i < width) {
        const __mmask32 rem_mask = (__mmask32)((1u << (width - i)) - 1u);
        const __m512i m0 = _mm512_and_si512(_mm512_maskz_loadu_epi16(rem_mask, coeffs + i), mag_mask);
        sum += (uint32_t)_mm_popcnt_u32((uint32_t)_mm512_mask_cmpgt_epi16_mask(rem_mask, m0, thresh_m1));
    }
    return sum;
}
