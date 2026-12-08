/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "NltDec_AVX2.h"
#include "NltDec.h"
#include "V210.h"

void linear_output_scaling_8bit_avx2(const pi_t* const pi, int32_t* comps[MAX_COMPONENTS_NUM], uint32_t bw, uint32_t depth,
                                     svt_jpeg_xs_image_buffer_t* out) {
    int32_t x;
    const int32_t dzeta = bw - depth;
    const uint32_t round = ((1 << bw) >> 1) + ((1 << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const __m256i round_avx2 = _mm256_set1_epi32(round);
    const __m256i zero_avx2 = _mm256_setzero_si256();
    const __m256i max_avx2 = _mm256_set1_epi32(m);
    for (uint32_t i = 0; i < pi->comps_num; i++) {
        int32_t w = pi->components[i].width;
        uint32_t h = pi->components[i].height;
        uint8_t* out_buf = (uint8_t*)(out->data_yuv[i]);
        const uint32_t out_stride = out->stride[i];
        int32_t* in_buf = comps[i];
        for (uint32_t y = 0; y < h; y++) {
            for (x = 0; x <= w - 16; x += 16) {
                __m256i v1_avx2 = _mm256_loadu_si256((__m256i*)(in_buf + y * w + x));
                v1_avx2 = _mm256_add_epi32(v1_avx2, round_avx2);
                v1_avx2 = _mm256_srai_epi32(v1_avx2, dzeta);
                v1_avx2 = _mm256_max_epi32(_mm256_min_epi32(v1_avx2, max_avx2), zero_avx2);

                __m256i v2_avx2 = _mm256_loadu_si256((__m256i*)(in_buf + y * w + x + 8));
                v2_avx2 = _mm256_add_epi32(v2_avx2, round_avx2);
                v2_avx2 = _mm256_srai_epi32(v2_avx2, dzeta);
                v2_avx2 = _mm256_max_epi32(_mm256_min_epi32(v2_avx2, max_avx2), zero_avx2);

                __m256i packed = _mm256_packus_epi32(v1_avx2, v2_avx2);
                packed = _mm256_permute4x64_epi64(packed, 0xd8);
                packed = _mm256_packus_epi16(packed, packed);
                packed = _mm256_permute4x64_epi64(packed, 0xd8);
                _mm_storeu_si128((__m128i*)(out_buf + y * out_stride + x), _mm256_castsi256_si128(packed));
            }
            for (; x < w; x++) {
                int32_t v = in_buf[y * w + x];
                v += (int32_t)round;
                v >>= dzeta;
                out_buf[y * out_stride + x] = (uint8_t)(v > m ? m : v < 0 ? 0 : v);
            }
        }
    }
}

void linear_output_scaling_16bit_avx2(const pi_t* const pi, int32_t* comps[MAX_COMPONENTS_NUM], uint32_t bw, uint32_t depth,
                                      svt_jpeg_xs_image_buffer_t* out) {
    int32_t x;
    const int32_t dzeta = bw - depth;
    const uint32_t round = ((1 << bw) >> 1) + ((1 << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const __m256i round_avx2 = _mm256_set1_epi32(round);
    const __m256i zero_avx2 = _mm256_setzero_si256();
    const __m256i max_avx2 = _mm256_set1_epi32(m);

    for (uint32_t i = 0; i < pi->comps_num; i++) {
        int32_t w = pi->components[i].width;
        uint32_t h = pi->components[i].height;
        uint16_t* out_buf = (uint16_t*)(out->data_yuv[i]);
        const uint32_t out_stride = out->stride[i];
        int32_t* in_buf = comps[i];
        for (uint32_t y = 0; y < h; y++) {
            for (x = 0; x <= w - 16; x += 16) {
                __m256i v1_avx2 = _mm256_loadu_si256((__m256i*)(in_buf + y * w + x));
                v1_avx2 = _mm256_add_epi32(v1_avx2, round_avx2);
                v1_avx2 = _mm256_srai_epi32(v1_avx2, dzeta);
                v1_avx2 = _mm256_max_epi32(_mm256_min_epi32(v1_avx2, max_avx2), zero_avx2);

                __m256i v2_avx2 = _mm256_loadu_si256((__m256i*)(in_buf + y * w + x + 8));
                v2_avx2 = _mm256_add_epi32(v2_avx2, round_avx2);
                v2_avx2 = _mm256_srai_epi32(v2_avx2, dzeta);
                v2_avx2 = _mm256_max_epi32(_mm256_min_epi32(v2_avx2, max_avx2), zero_avx2);

                __m256i packed = _mm256_packus_epi32(v1_avx2, v2_avx2);
                packed = _mm256_permute4x64_epi64(packed, 0xd8);
                _mm256_storeu_si256((__m256i*)(out_buf + y * out_stride + x), packed);
            }
            for (; x < w; x++) {
                int32_t v = in_buf[y * w + x];
                v += (int32_t)round;
                v >>= dzeta;
                out_buf[y * out_stride + x] = (uint16_t)(v > m ? m : v < 0 ? 0 : v);
            }
        }
    }
}

void inv_sign_avx2(uint16_t* in_out, uint32_t width) {
    const __m256i coeff_mask = _mm256_set1_epi16((uint16_t)(BITSTREAM_MASK_SIGN)-1);

    const uint32_t simd_batch = width / 16;
    const uint32_t remaining = width % 16;

    for (uint32_t i = 0; i < simd_batch; i++) {
        __m256i data = _mm256_loadu_si256((__m256i*)(in_out));

        __m256i data_abs = _mm256_and_si256(data, coeff_mask);
        data = _mm256_sign_epi16(data_abs, data);

        _mm256_storeu_si256((__m256i*)(in_out), data);
        in_out += 16;
    }

    for (uint32_t i = 0; i < remaining; i++) {
        const uint16_t val = in_out[i];
        in_out[i] = (uint16_t)((val & BITSTREAM_MASK_SIGN) ? -((int32_t)(val & ~BITSTREAM_MASK_SIGN)) : (int32_t)val);
    }
}

void linear_output_scaling_8bit_line_avx2(int32_t* in, uint32_t bw, uint32_t depth, uint8_t* out, uint32_t w) {
    int32_t x;
    const int32_t dzeta = bw - depth;
    const uint32_t round = ((1 << bw) >> 1) + ((1 << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const __m256i round_avx2 = _mm256_set1_epi32(round);
    const __m256i zero_avx2 = _mm256_setzero_si256();
    const __m256i max_avx2 = _mm256_set1_epi32(m);

    for (x = 0; x <= (int32_t)w - 16; x += 16) {
        __m256i v1_avx2 = _mm256_loadu_si256((__m256i*)(in + x));
        v1_avx2 = _mm256_add_epi32(v1_avx2, round_avx2);
        v1_avx2 = _mm256_srai_epi32(v1_avx2, dzeta);
        v1_avx2 = _mm256_max_epi32(_mm256_min_epi32(v1_avx2, max_avx2), zero_avx2);

        __m256i v2_avx2 = _mm256_loadu_si256((__m256i*)(in + x + 8));
        v2_avx2 = _mm256_add_epi32(v2_avx2, round_avx2);
        v2_avx2 = _mm256_srai_epi32(v2_avx2, dzeta);
        v2_avx2 = _mm256_max_epi32(_mm256_min_epi32(v2_avx2, max_avx2), zero_avx2);

        __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi32(v1_avx2, v2_avx2), 0xd8);
        _mm_storeu_si128((__m128i*)(out + x),
                         _mm_packus_epi16(_mm256_castsi256_si128(packed), _mm256_extracti128_si256(packed, 1)));
    }
    for (; x < (int32_t)w; x++) {
        int32_t v = in[x];
        v += (int32_t)round;
        v >>= dzeta;
        out[x] = (uint8_t)(v > m ? m : v < 0 ? 0 : v);
    }
}

void linear_output_scaling_16bit_line_avx2(int32_t* in, uint32_t bw, uint32_t depth, uint16_t* out, uint32_t w) {
    int32_t x;
    const int32_t dzeta = bw - depth;
    const uint32_t round = ((1 << bw) >> 1) + ((1 << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const __m256i round_avx2 = _mm256_set1_epi32(round);
    const __m256i zero_avx2 = _mm256_setzero_si256();
    const __m256i max_avx2 = _mm256_set1_epi32(m);

    for (x = 0; x <= (int32_t)w - 16; x += 16) {
        __m256i v1_avx2 = _mm256_loadu_si256((__m256i*)(in + x));
        v1_avx2 = _mm256_add_epi32(v1_avx2, round_avx2);
        v1_avx2 = _mm256_srai_epi32(v1_avx2, dzeta);
        v1_avx2 = _mm256_max_epi32(_mm256_min_epi32(v1_avx2, max_avx2), zero_avx2);

        __m256i v2_avx2 = _mm256_loadu_si256((__m256i*)(in + x + 8));
        v2_avx2 = _mm256_add_epi32(v2_avx2, round_avx2);
        v2_avx2 = _mm256_srai_epi32(v2_avx2, dzeta);
        v2_avx2 = _mm256_max_epi32(_mm256_min_epi32(v2_avx2, max_avx2), zero_avx2);

        __m256i packed = _mm256_packus_epi32(v1_avx2, v2_avx2);
        packed = _mm256_permute4x64_epi64(packed, 0xd8);
        _mm256_storeu_si256((__m256i*)(out + x), packed);
    }
    for (; x < (int32_t)w; x++) {
        int32_t v = in[x];
        v += (int32_t)round;
        v >>= dzeta;
        out[x] = (uint16_t)(v > m ? m : v < 0 ? 0 : v);
    }
}

void linear_output_scaling_16bit_line_msb_avx2(int32_t* in, uint32_t bw, uint32_t depth, uint16_t* out, uint32_t w) {
    int32_t x;
    const int32_t dzeta = bw - depth;
    const uint32_t round = ((1 << bw) >> 1) + ((1 << dzeta) >> 1);
    const int32_t m = (1 << depth) - 1;
    const int32_t msb_shift = 16 - depth;
    const __m256i round_avx2 = _mm256_set1_epi32(round);
    const __m256i zero_avx2 = _mm256_setzero_si256();
    const __m256i max_avx2 = _mm256_set1_epi32(m);

    for (x = 0; x <= (int32_t)w - 16; x += 16) {
        __m256i v1_avx2 = _mm256_loadu_si256((__m256i*)(in + x));
        v1_avx2 = _mm256_add_epi32(v1_avx2, round_avx2);
        v1_avx2 = _mm256_srai_epi32(v1_avx2, dzeta);
        v1_avx2 = _mm256_max_epi32(_mm256_min_epi32(v1_avx2, max_avx2), zero_avx2);

        __m256i v2_avx2 = _mm256_loadu_si256((__m256i*)(in + x + 8));
        v2_avx2 = _mm256_add_epi32(v2_avx2, round_avx2);
        v2_avx2 = _mm256_srai_epi32(v2_avx2, dzeta);
        v2_avx2 = _mm256_max_epi32(_mm256_min_epi32(v2_avx2, max_avx2), zero_avx2);

        __m256i packed = _mm256_packus_epi32(v1_avx2, v2_avx2);
        packed = _mm256_permute4x64_epi64(packed, 0xd8);
        packed = _mm256_slli_epi16(packed, msb_shift);
        _mm256_storeu_si256((__m256i*)(out + x), packed);
    }
    for (; x < (int32_t)w; x++) {
        int32_t v = in[x];
        v += (int32_t)round;
        v >>= dzeta;
        out[x] = (uint16_t)((v > m ? m : v < 0 ? 0 : v) << msb_shift);
    }
}

/* Fused 10-bit linear output scaling + V210 packing in AVX2: 4 groups (24 pixels, 64 bytes) per step. */
void linear_output_scaling_v210_line_avx2(const int32_t* in_y, const int32_t* in_cb, const int32_t* in_cr, uint32_t bw,
                                          void* out_v210, uint32_t w) {
    const int32_t dzeta = (int32_t)bw - 10;
    const uint32_t round = ((1u << bw) >> 1) + ((1u << dzeta) >> 1);
    const __m256i round_v = _mm256_set1_epi32((int32_t)round);
    const __m256i max_v = _mm256_set1_epi32(0x3FF);

    // clang-format off
    const __m256i samples_0_3_to_words_0_2 = _mm256_setr_epi8(
        0, 1, -1, -1, -1, -1, -1, -1, 6, 7, -1, -1, -1, -1, -1, -1, 0, 1, -1, -1, -1, -1, -1, -1, 6, 7, -1, -1, -1, -1, -1, -1);
    const __m256i samples_1_4_to_words_1_3 = _mm256_setr_epi8(
        -1, -1, -1, -1, 2, 3, -1, -1, -1, -1, -1, -1, 8, 9, -1, -1, -1, -1, -1, -1, 2, 3, -1, -1, -1, -1, -1, -1, 8, 9, -1, -1);
    const __m256i samples_2_5_to_words_1_3 = _mm256_setr_epi8(
        -1, -1, -1, -1, 4, 5, -1, -1, -1, -1, -1, -1, 10, 11, -1, -1, -1, -1, -1, -1, 4, 5, -1, -1, -1, -1, -1, -1, 10, 11, -1, -1);
    const __m256i samples_1_4_to_words_0_2 = _mm256_setr_epi8(
        2, 3, -1, -1, -1, -1, -1, -1, 8, 9, -1, -1, -1, -1, -1, -1, 2, 3, -1, -1, -1, -1, -1, -1, 8, 9, -1, -1, -1, -1, -1, -1);
    // clang-format on
    const __m256i group_a_idx = _mm256_setr_epi32(0, 1, 2, 3, 3, 4, 5, 6);
    const __m256i group_b_idx = _mm256_setr_epi32(2, 3, 4, 5, 5, 6, 7, 7);

    uint8_t* out = (uint8_t*)out_v210;
    uint32_t x = 0;
    for (; x + 24 <= w; x += 24) {
        const __m256i y0 = _mm256_min_epi32(
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(in_y + x)), round_v), dzeta), max_v);
        const __m256i y1 = _mm256_min_epi32(
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(in_y + x + 8)), round_v), dzeta), max_v);
        const __m256i y2 = _mm256_min_epi32(
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(in_y + x + 16)), round_v), dzeta), max_v);
        const __m256i y01 = _mm256_permute4x64_epi64(_mm256_packus_epi32(y0, y1), 0xD8);
        const __m256i y12 = _mm256_permute4x64_epi64(_mm256_packus_epi32(y1, y2), 0xD8);
        const __m256i luma_a = _mm256_permutevar8x32_epi32(y01, group_a_idx);
        const __m256i luma_b = _mm256_permutevar8x32_epi32(y12, group_b_idx);

        const __m256i cb0 = _mm256_min_epi32(
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(in_cb + x / 2)), round_v), dzeta), max_v);
        const __m256i cr0 = _mm256_min_epi32(
            _mm256_srai_epi32(_mm256_add_epi32(_mm256_loadu_si256((const __m256i*)(in_cr + x / 2)), round_v), dzeta), max_v);
        __m256i cbcr_hi = _mm256_set_m128i(_mm_loadu_si128((const __m128i*)(in_cr + x / 2 + 8)),
                                           _mm_loadu_si128((const __m128i*)(in_cb + x / 2 + 8)));
        cbcr_hi = _mm256_min_epi32(_mm256_srai_epi32(_mm256_add_epi32(cbcr_hi, round_v), dzeta), max_v);

        const __m256i cb0_cr0 = _mm256_permute4x64_epi64(_mm256_packus_epi32(cb0, cr0), 0xD8);
        const __m128i cb0_16 = _mm256_castsi256_si128(cb0_cr0);
        const __m128i cr0_16 = _mm256_extracti128_si256(cb0_cr0, 1);
        const __m128i cbcr_hi_16 = _mm256_castsi256_si128(_mm256_permute4x64_epi64(_mm256_packus_epi32(cbcr_hi, cbcr_hi), 0xD8));

        const __m128i c_0_3 = _mm_unpacklo_epi16(cb0_16, cr0_16);
        const __m128i c_4_7 = _mm_unpackhi_epi16(cb0_16, cr0_16);
        const __m256i chroma_a = _mm256_permutevar8x32_epi32(_mm256_set_m128i(c_4_7, c_0_3), group_a_idx);

        const __m128i c_8_11 = _mm_unpacklo_epi16(cbcr_hi_16, _mm_srli_si128(cbcr_hi_16, 8));
        const __m256i chroma_b = _mm256_set_m128i(_mm_srli_si128(c_8_11, 4), _mm_alignr_epi8(c_8_11, c_4_7, 8));

        const __m256i f0_a = _mm256_or_si256(_mm256_shuffle_epi8(chroma_a, samples_0_3_to_words_0_2),
                                             _mm256_shuffle_epi8(luma_a, samples_1_4_to_words_1_3));
        const __m256i f1_a = _mm256_or_si256(_mm256_shuffle_epi8(luma_a, samples_0_3_to_words_0_2),
                                             _mm256_shuffle_epi8(chroma_a, samples_2_5_to_words_1_3));
        const __m256i f2_a = _mm256_or_si256(_mm256_shuffle_epi8(chroma_a, samples_1_4_to_words_0_2),
                                             _mm256_shuffle_epi8(luma_a, samples_2_5_to_words_1_3));
        const __m256i words_a = _mm256_or_si256(f0_a,
                                                _mm256_or_si256(_mm256_slli_epi32(f1_a, 10), _mm256_slli_epi32(f2_a, 20)));
        _mm256_storeu_si256((__m256i*)out, words_a);

        const __m256i f0_b = _mm256_or_si256(_mm256_shuffle_epi8(chroma_b, samples_0_3_to_words_0_2),
                                             _mm256_shuffle_epi8(luma_b, samples_1_4_to_words_1_3));
        const __m256i f1_b = _mm256_or_si256(_mm256_shuffle_epi8(luma_b, samples_0_3_to_words_0_2),
                                             _mm256_shuffle_epi8(chroma_b, samples_2_5_to_words_1_3));
        const __m256i f2_b = _mm256_or_si256(_mm256_shuffle_epi8(chroma_b, samples_1_4_to_words_0_2),
                                             _mm256_shuffle_epi8(luma_b, samples_2_5_to_words_1_3));
        const __m256i words_b = _mm256_or_si256(f0_b,
                                                _mm256_or_si256(_mm256_slli_epi32(f1_b, 10), _mm256_slli_epi32(f2_b, 20)));
        _mm256_storeu_si256((__m256i*)(out + 32), words_b);
        out += 64;
    }
    if (x < w) {
        linear_output_scaling_v210_line_c(in_y + x, in_cb + x / 2, in_cr + x / 2, bw, out, w - x);
    }
}
