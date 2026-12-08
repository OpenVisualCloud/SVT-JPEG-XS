/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "Pack_avx512.h"
#include "PackPrecinct.h"
#include "EncDec.h"
#include "pack_group_helper.h"
#include "pack_group_helper_avx512.h"
#include "RateControl_avx2.h"
#include "rate_control_helper_avx2.h"
#include <immintrin.h>
#include <string.h>
#include "SvtUtility.h"

void pack_data_single_group_avx512(bitstream_writer_t *bitstream, uint16_t *buf, uint8_t gcli, uint8_t gtli) {
    /* A group is only 64 bits of data and there is nothing to widen the register
     * with, so this is the same 128-bit implementation as on AVX2 (see
     * pack_group_helper.h). */
    pack_data_single_group_sse(bitstream, buf, gcli, gtli);
}

void pack_data_groups_avx512(bitstream_writer_t *bitstream, uint16_t *buf_16bit, uint8_t *gclis, uint32_t groups, uint8_t gtli,
                             uint8_t sign_flag) {
    if (fbw_fits(bitstream, PACK_GROUP_MAX_BYTES(groups))) {
        if (sign_flag == 0) {
            pack_groups_masked_pdep_fast(bitstream, buf_16bit, gclis, groups, gtli, 1);
        }
        else {
            pack_groups_masked_pdep_fast(bitstream, buf_16bit, gclis, groups, gtli, 0);
        }
        return;
    }
    pack_data_groups_pdep_guarded(bitstream, buf_16bit, gclis, groups, gtli, sign_flag);
}

void pack_data_groups_deadzone_avx512(bitstream_writer_t *bitstream, uint16_t *buf_16bit, uint8_t *gclis, uint32_t groups,
                                      uint8_t gtli) {
    if (fbw_fits(bitstream, PACK_GROUP_MAX_BYTES(groups))) {
        pack_groups_masked_pdep_fast_impl(bitstream, buf_16bit, gclis, groups, gtli, 1, 1);
        return;
    }
    pack_data_groups_pdep_deadzone_guarded(bitstream, buf_16bit, gclis, groups, gtli);
}

/* Group packing with GFNI, eight groups per vector.
 *
 * The word pack_group_planes_pdep() builds with four PDEPs per group - nibble j made of
 * bit j of the four coefficients, the first coefficient on top - is a bit transpose, and
 * GF2P8AFFINEQB transposes the 8x8 bit matrix of every qword when the qword is passed as
 * the matrix and the identity bytes as the data: byte k of the result collects bit k of
 * all eight bytes, the last byte in bit 0.
 *
 * The bytes of a group are first ordered low halves of the four coefficients, then their
 * high halves. Byte k of the transpose then holds plane k in its high nibble and plane
 * k + 8 in its low one, in the nibble order of the stream. The word needs planes 2m and
 * 2m + 1 in byte m, low nibble first, so two byte shuffles place even and odd plane bytes
 * and masked dword shifts by 4 merge the nibbles via vpternlogq.
 *
 * Truncation, the sign nibble and the length are vector operations over the eight
 * groups too; only the writer remains per group, and only for the non-empty ones. */
TARGET_GFNI_BMI2 static INLINE uint64_t pack_reduce_or_epi64_256(__m256i v) {
    const __m128i lo = _mm256_castsi256_si128(v);
    const __m128i hi = _mm256_extracti128_si256(v, 1);
    const __m128i r = _mm_or_si128(lo, hi);
    return (uint64_t)_mm_cvtsi128_si64(r) | (uint64_t)_mm_extract_epi64(r, 1);
}

TARGET_GFNI_BMI2 static SVT_ALWAYS_INLINE void pack_8groups_gfni_core(
    fast_bit_writer_t *const w, __m512i coeffs, __m128i raw_g, uint32_t todo_mask, const int emit_signs,
    const int has_gtli, const int deadzone_quant, __m512i byte_order, __m512i unit, __m512i even_planes, __m512i odd_planes,
    __m512i low_nibbles, __m512i all_ones, __m512i four, __m512i fifty_six, __m128i gtli_vec, __m128i gtli_shift,
    __m512i dz_mask) {
    DECLARE_ALIGNED(64, uint64_t, words[8]);
    DECLARE_ALIGNED(64, uint64_t, lens[8]);

    const __m128i planes8 = has_gtli ? _mm_subs_epu8(raw_g, gtli_vec) : raw_g;
    if (deadzone_quant && has_gtli && emit_signs) {
        /* Deadzone quantization fusion: zero any lane whose quantized magnitude
         * ((coeff & 0x7FFF) >> gtli) == 0, clearing bit 15 (sign) without an extra pass. */
        const __mmask32 nz = _mm512_test_epi16_mask(coeffs, dz_mask);
        coeffs = _mm512_maskz_mov_epi16(nz, coeffs);
    }

    const __m512i t = _mm512_gf2p8affine_epi64_epi8(unit, _mm512_shuffle_epi8(coeffs, byte_order), 0);
    const __m512i t_e = _mm512_shuffle_epi8(t, even_planes);
    const __m512i t_o = _mm512_shuffle_epi8(t, odd_planes);
    const __m512i even = _mm512_mask_srli_epi32(t_e, (__mmask16)0x5555u, t_e, 4);
    const __m512i odd = _mm512_mask_slli_epi32(t_o, (__mmask16)0xAAAAu, t_o, 4);
    const __m512i all = _mm512_ternarylogic_epi64(even, odd, low_nibbles, 0xE4);

    __m512i len = _mm512_slli_epi64(_mm512_cvtepu8_epi64(planes8), 2);
    const __m512i shifted_all = has_gtli ? _mm512_srl_epi64(all, gtli_shift) : all;
    const __m512i hi_mask = _mm512_sllv_epi64(all_ones, len);
    __m512i word;
    if (emit_signs) {
        const __mmask8 am = (__mmask8)todo_mask;
        const __m512i signs = _mm512_sllv_epi64(_mm512_srli_epi64(all, 60), len);
        /* (shifted_all & ~hi_mask) | signs, zeroing inactive lanes. */
        word = _mm512_maskz_ternarylogic_epi64(am, shifted_all, hi_mask, signs, 0xBA);
        len = _mm512_maskz_add_epi64(am, len, four);
    }
    else {
        word = _mm512_andnot_si512(hi_mask, shifted_all);
    }

    if (has_gtli) {
        const __m512i s1 = _mm512_add_epi64(len, _mm512_maskz_alignr_epi64(0x77, len, len, 1));
        const __m512i inc_half = _mm512_add_epi64(s1, _mm512_maskz_alignr_epi64(0x33, s1, s1, 2));

        const uint32_t lo_bits = (uint32_t)_mm_cvtsi128_si32(_mm512_castsi512_si128(inc_half));
        const uint32_t hi_bits = (uint32_t)_mm_cvtsi128_si32(_mm512_extracti32x4_epi32(inc_half, 2));

        if (lo_bits + hi_bits <= 56) {
            const __m512i exc_half = _mm512_maskz_alignr_epi64(0x77, inc_half, inc_half, 1);
            const __m512i exc_all = _mm512_mask_add_epi64(
                exc_half, 0x0F, exc_half, _mm512_set1_epi64((long long)hi_bits));
            const __m512i shifted = _mm512_sllv_epi64(word, exc_all);
            fbw_put(w, (uint64_t)_mm512_reduce_or_epi64(shifted), lo_bits + hi_bits);
            return;
        }
        if (lo_bits <= 56 && hi_bits <= 56) {
            const __m512i exc_half = _mm512_maskz_alignr_epi64(0x77, inc_half, inc_half, 1);
            const __m512i shifted = _mm512_sllv_epi64(word, exc_half);
            if (lo_bits) {
                fbw_put(w, pack_reduce_or_epi64_256(_mm512_castsi512_si256(shifted)), lo_bits);
            }
            if (hi_bits) {
                fbw_put(w, pack_reduce_or_epi64_256(_mm512_extracti64x4_epi64(shifted, 1)), hi_bits);
            }
            return;
        }
        if (_mm512_mask_cmpgt_epu64_mask(0x55, s1, fifty_six) == 0) {
            const __m512i len_swap = _mm512_shuffle_epi32(len, _MM_PERM_BADC);
            const __m512i word_swap = _mm512_shuffle_epi32(word, _MM_PERM_BADC);
            const __m512i pair_word = _mm512_or_si512(_mm512_sllv_epi64(word, len_swap), word_swap);
            _mm512_store_si512((__m512i *)words, pair_word);
            _mm512_store_si512((__m512i *)lens, s1);
            fbw_put(w, words[0], (uint32_t)lens[0]);
            fbw_put(w, words[2], (uint32_t)lens[2]);
            fbw_put(w, words[4], (uint32_t)lens[4]);
            fbw_put(w, words[6], (uint32_t)lens[6]);
            return;
        }
    }
    else {
        const __m512i len_swap = _mm512_shuffle_epi32(len, _MM_PERM_BADC);
        const __m512i pair_len = _mm512_add_epi64(len, len_swap);
        if (_mm512_cmpgt_epu64_mask(pair_len, fifty_six) == 0) {
            const __m512i word_swap = _mm512_shuffle_epi32(word, _MM_PERM_BADC);
            const __m512i pair_word = _mm512_or_si512(_mm512_sllv_epi64(word, len_swap), word_swap);
            _mm512_store_si512((__m512i *)words, pair_word);
            _mm512_store_si512((__m512i *)lens, pair_len);
            fbw_put(w, words[0], (uint32_t)lens[0]);
            fbw_put(w, words[2], (uint32_t)lens[2]);
            fbw_put(w, words[4], (uint32_t)lens[4]);
            fbw_put(w, words[6], (uint32_t)lens[6]);
            return;
        }
    }

    _mm512_store_si512((__m512i *)words, word);
    _mm512_store_si512((__m512i *)lens, len);

    if (todo_mask == 0xFFu && _mm512_cmpgt_epu64_mask(len, fifty_six) == 0) {
        fbw_put(w, words[0], (uint32_t)lens[0]);
        fbw_put(w, words[1], (uint32_t)lens[1]);
        fbw_put(w, words[2], (uint32_t)lens[2]);
        fbw_put(w, words[3], (uint32_t)lens[3]);
        fbw_put(w, words[4], (uint32_t)lens[4]);
        fbw_put(w, words[5], (uint32_t)lens[5]);
        fbw_put(w, words[6], (uint32_t)lens[6]);
        fbw_put(w, words[7], (uint32_t)lens[7]);
        return;
    }

    uint32_t todo = todo_mask;
    while (todo) {
        const uint32_t j0 = svt_first_set_bit(todo);
        todo &= todo - 1;
        fbw_put_group(w, words[j0], (uint32_t)lens[j0]);
    }
}

TARGET_GFNI_BMI2 static SVT_ALWAYS_INLINE void pack_groups_gfni(bitstream_writer_t *bitstream, const uint16_t *buf_16bit,
                                                                const uint8_t *gclis, uint32_t groups, uint8_t gtli,
                                                                const int emit_signs, const int has_gtli,
                                                                const int deadzone_quant) {
    const __m512i byte_order = _mm512_broadcast_i32x4(_mm_setr_epi8(0, 2, 4, 6, 1, 3, 5, 7, 8, 10, 12, 14, 9, 11, 13, 15));
    const __m512i unit = _mm512_set1_epi64((long long)0x8040201008040201ULL);
    const __m512i even_planes = _mm512_broadcast_i32x4(_mm_setr_epi8(0, 2, 4, 6, 0, 2, 4, 6, 8, 10, 12, 14, 8, 10, 12, 14));
    const __m512i odd_planes = _mm512_broadcast_i32x4(_mm_setr_epi8(1, 3, 5, 7, 1, 3, 5, 7, 9, 11, 13, 15, 9, 11, 13, 15));
    const __m512i low_nibbles = _mm512_set1_epi8(0x0F);
    const __m512i all_ones = _mm512_set1_epi64(-1);
    const __m512i four = _mm512_set1_epi64(4);
    const __m512i fifty_six = _mm512_set1_epi64(56);
    const __m512i gtli_vec512 = _mm512_set1_epi8((char)gtli);
    const __m128i gtli_vec = _mm512_castsi512_si128(gtli_vec512);
    const __m128i gtli_shift = _mm_cvtsi32_si128(4 * gtli);
    const uint16_t dz_mask_val = (gtli < 15) ? (uint16_t)(0x7FFFu & ~((1u << gtli) - 1u)) : 0u;
    const __m512i dz_mask = _mm512_set1_epi16((short)dz_mask_val);

    fast_bit_writer_t local;
    fbw_init(&local, bitstream);
    fast_bit_writer_t *const w = &local;

    uint32_t block = 0;
    for (; block + 64u <= groups; block += 64u) {
        const __m512i g64 = _mm512_loadu_si512((const void *)(gclis + block));
        uint64_t m = (uint64_t)_mm512_cmpgt_epu8_mask(g64, gtli_vec512);
        if (m == ~0ULL) {
            for (uint32_t sub = 0; sub < 64u; sub += 8u) {
                const uint32_t base = block + sub;
                const __m128i raw_g = _mm_loadl_epi64((const __m128i *)(gclis + base));
                const __m512i coeffs = _mm512_loadu_si512((const void *)(buf_16bit + (size_t)base * GROUP_SIZE));
                pack_8groups_gfni_core(w,
                                       coeffs,
                                       raw_g,
                                       0xFFu,
                                       emit_signs,
                                       has_gtli,
                                       deadzone_quant,
                                       byte_order,
                                       unit,
                                       even_planes,
                                       odd_planes,
                                       low_nibbles,
                                       all_ones,
                                       four,
                                       fifty_six,
                                       gtli_vec,
                                       gtli_shift,
                                       dz_mask);
            }
            continue;
        }
        while (m) {
            const uint32_t sub = (uint32_t)(svt_first_set_bit(m) & ~7u);
            const uint32_t todo_mask = (uint32_t)((m >> sub) & 0xFFu);
            m &= ~(0xFFULL << sub);
            const uint32_t base = block + sub;
            const __m128i raw_g = _mm_loadl_epi64((const __m128i *)(gclis + base));
            const __m512i coeffs = _mm512_loadu_si512((const void *)(buf_16bit + (size_t)base * GROUP_SIZE));
            pack_8groups_gfni_core(w,
                                   coeffs,
                                   raw_g,
                                   todo_mask,
                                   emit_signs,
                                   has_gtli,
                                   deadzone_quant,
                                   byte_order,
                                   unit,
                                   even_planes,
                                   odd_planes,
                                   low_nibbles,
                                   all_ones,
                                   four,
                                   fifty_six,
                                   gtli_vec,
                                   gtli_shift,
                                   dz_mask);
        }
    }

    if (block < groups) {
        const uint32_t b_cnt = groups - block;
        const __mmask64 b_valid = ((__mmask64)1 << b_cnt) - 1;
        const __m512i g64 = _mm512_maskz_loadu_epi8(b_valid, gclis + block);
        uint64_t m = (uint64_t)_mm512_mask_cmpgt_epu8_mask(b_valid, g64, gtli_vec512);
        while (m) {
            const uint32_t sub = (uint32_t)(svt_first_set_bit(m) & ~7u);
            const uint32_t todo_mask = (uint32_t)((m >> sub) & 0xFFu);
            m &= ~(0xFFULL << sub);
            const uint32_t base = block + sub;
            __m128i raw_g;
            __m512i coeffs;
            if (base + 8u <= groups) {
                raw_g = _mm_loadl_epi64((const __m128i *)(gclis + base));
                coeffs = _mm512_loadu_si512((const void *)(buf_16bit + (size_t)base * GROUP_SIZE));
            }
            else {
                const uint32_t n = groups - base;
                const __mmask16 gmask = (__mmask16)((1u << n) - 1);
                const __mmask32 cmask = (__mmask32)(((uint64_t)1 << (4 * n)) - 1);
                raw_g = _mm_maskz_loadu_epi8(gmask, gclis + base);
                coeffs = _mm512_maskz_loadu_epi16(cmask, buf_16bit + (size_t)base * GROUP_SIZE);
            }
            pack_8groups_gfni_core(w,
                                   coeffs,
                                   raw_g,
                                   todo_mask,
                                   emit_signs,
                                   has_gtli,
                                   deadzone_quant,
                                   byte_order,
                                   unit,
                                   even_planes,
                                   odd_planes,
                                   low_nibbles,
                                   all_ones,
                                   four,
                                   fifty_six,
                                   gtli_vec,
                                   gtli_shift,
                                   dz_mask);
        }
    }
    fbw_finish(w, bitstream);
}

#if defined(__GNUC__) || defined(__clang__)
#define PACK_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define PACK_NOINLINE __declspec(noinline)
#else
#define PACK_NOINLINE
#endif

TARGET_GFNI_BMI2 static PACK_NOINLINE void pack_groups_gfni_s1_g1(bitstream_writer_t *bitstream, const uint16_t *buf_16bit,
                                                                  const uint8_t *gclis, uint32_t groups, uint8_t gtli) {
    pack_groups_gfni(bitstream, buf_16bit, gclis, groups, gtli, 1, 1, 0);
}

TARGET_GFNI_BMI2 static PACK_NOINLINE void pack_groups_gfni_s1_g0(bitstream_writer_t *bitstream, const uint16_t *buf_16bit,
                                                                  const uint8_t *gclis, uint32_t groups) {
    pack_groups_gfni(bitstream, buf_16bit, gclis, groups, 0, 1, 0, 0);
}

TARGET_GFNI_BMI2 static PACK_NOINLINE void pack_groups_gfni_s0_g1(bitstream_writer_t *bitstream, const uint16_t *buf_16bit,
                                                                  const uint8_t *gclis, uint32_t groups, uint8_t gtli) {
    pack_groups_gfni(bitstream, buf_16bit, gclis, groups, gtli, 0, 1, 0);
}

TARGET_GFNI_BMI2 static PACK_NOINLINE void pack_groups_gfni_s0_g0(bitstream_writer_t *bitstream, const uint16_t *buf_16bit,
                                                                  const uint8_t *gclis, uint32_t groups) {
    pack_groups_gfni(bitstream, buf_16bit, gclis, groups, 0, 0, 0, 0);
}

TARGET_GFNI_BMI2 static PACK_NOINLINE void pack_data_groups_avx512_gfni_slow(bitstream_writer_t *bitstream, uint16_t *buf_16bit,
                                                                             uint8_t *gclis, uint32_t groups, uint8_t gtli,
                                                                             uint8_t sign_flag) {
    uint32_t done = 0;
    while (done < groups) {
        const size_t avail = bitstream->offset < bitstream->size ? (size_t)(bitstream->size - bitstream->offset) : 0;
        if (avail < FBW_SLACK_BYTES + PACK_GROUP_MAX_BYTES(8)) {
            break;
        }
        const uint32_t max_safe = (uint32_t)((avail - FBW_SLACK_BYTES) / 8);
        const uint32_t chunk = MIN(groups - done, max_safe);
        if (sign_flag == 0) {
            if (gtli) {
                pack_groups_gfni_s1_g1(bitstream, buf_16bit + (size_t)done * GROUP_SIZE, gclis + done, chunk, gtli);
            }
            else {
                pack_groups_gfni_s1_g0(bitstream, buf_16bit + (size_t)done * GROUP_SIZE, gclis + done, chunk);
            }
        }
        else {
            if (gtli) {
                pack_groups_gfni_s0_g1(bitstream, buf_16bit + (size_t)done * GROUP_SIZE, gclis + done, chunk, gtli);
            }
            else {
                pack_groups_gfni_s0_g0(bitstream, buf_16bit + (size_t)done * GROUP_SIZE, gclis + done, chunk);
            }
        }
        done += chunk;
    }
    if (done < groups) {
        pack_data_groups_pdep_guarded(
            bitstream, buf_16bit + (size_t)done * GROUP_SIZE, gclis + done, groups - done, gtli, sign_flag);
    }
}

TARGET_GFNI_BMI2 static PACK_NOINLINE void pack_data_groups_deadzone_avx512_gfni_slow(bitstream_writer_t *bitstream,
                                                                                      uint16_t *buf_16bit, uint8_t *gclis,
                                                                                      uint32_t groups, uint8_t gtli) {
    uint32_t done = 0;
    while (done < groups) {
        const size_t avail = bitstream->offset < bitstream->size ? (size_t)(bitstream->size - bitstream->offset) : 0;
        if (avail < FBW_SLACK_BYTES + PACK_GROUP_MAX_BYTES(8)) {
            break;
        }
        const uint32_t max_safe = (uint32_t)((avail - FBW_SLACK_BYTES) / 8);
        const uint32_t chunk = MIN(groups - done, max_safe);
        pack_groups_gfni(bitstream, buf_16bit + (size_t)done * GROUP_SIZE, gclis + done, chunk, gtli, 1, 1, 1);
        done += chunk;
    }
    if (done < groups) {
        pack_data_groups_pdep_deadzone_guarded(
            bitstream, buf_16bit + (size_t)done * GROUP_SIZE, gclis + done, groups - done, gtli);
    }
}

static INLINE size_t pack_data_exact_bytes_avx512(const uint8_t *gclis, uint32_t groups, uint8_t gtli, const int emit_signs) {
    const __m512i gtli_vec = _mm512_set1_epi8((char)gtli);
    const __m512i zero = _mm512_setzero_si512();
    __m512i sum = zero;
    uint64_t sign_nibs = 0;
    uint32_t i = 0;

    for (; i + 64 <= groups; i += 64) {
        const __m512i bits = _mm512_subs_epu8(_mm512_loadu_si512((const void *)(gclis + i)), gtli_vec);
        sum = _mm512_add_epi64(sum, _mm512_sad_epu8(bits, zero));
        if (emit_signs) {
            sign_nibs += (uint64_t)_mm_popcnt_u64(_mm512_test_epi8_mask(bits, bits));
        }
    }
    if (i < groups) {
        const __mmask64 m = ((__mmask64)1 << (groups - i)) - 1;
        const __m512i bits = _mm512_subs_epu8(_mm512_maskz_loadu_epi8(m, gclis + i), gtli_vec);
        sum = _mm512_add_epi64(sum, _mm512_sad_epu8(bits, zero));
        if (emit_signs) {
            sign_nibs += (uint64_t)_mm_popcnt_u64(_mm512_test_epi8_mask(bits, bits));
        }
    }
    const uint64_t total_nibs = (uint64_t)_mm512_reduce_add_epi64(sum) + sign_nibs;
    return (size_t)((total_nibs + 1u) >> 1);
}

TARGET_GFNI_BMI2 void pack_data_groups_avx512_gfni(bitstream_writer_t *bitstream, uint16_t *buf_16bit, uint8_t *gclis,
                                                   uint32_t groups, uint8_t gtli, uint8_t sign_flag) {
    const uint32_t max_nibs_per_grp = (gtli < TRUNCATION_MAX ? (uint32_t)(TRUNCATION_MAX - gtli) : 0u) +
        (sign_flag == 0 ? 1u : 0u);
    const size_t max_bytes = ((size_t)groups * max_nibs_per_grp + 1u) >> 1;
    if (!fbw_fits(bitstream, max_bytes)) {
        const size_t exact_bytes = pack_data_exact_bytes_avx512(gclis, groups, gtli, sign_flag == 0);
        if (!fbw_fits(bitstream, exact_bytes)) {
            pack_data_groups_avx512_gfni_slow(bitstream, buf_16bit, gclis, groups, gtli, sign_flag);
            return;
        }
    }
    if (sign_flag == 0) {
        if (gtli) {
            pack_groups_gfni_s1_g1(bitstream, buf_16bit, gclis, groups, gtli);
        }
        else {
            pack_groups_gfni_s1_g0(bitstream, buf_16bit, gclis, groups);
        }
    }
    else {
        if (gtli) {
            pack_groups_gfni_s0_g1(bitstream, buf_16bit, gclis, groups, gtli);
        }
        else {
            pack_groups_gfni_s0_g0(bitstream, buf_16bit, gclis, groups);
        }
    }
}

TARGET_GFNI_BMI2 void pack_data_groups_deadzone_avx512_gfni(bitstream_writer_t *bitstream, uint16_t *buf_16bit, uint8_t *gclis,
                                                            uint32_t groups, uint8_t gtli) {
    if (!gtli) {
        pack_data_groups_avx512_gfni(bitstream, buf_16bit, gclis, groups, 0, 0);
        return;
    }
    const uint32_t max_nibs_per_grp = (gtli < TRUNCATION_MAX ? (uint32_t)(TRUNCATION_MAX - gtli) : 0u) + 1u;
    const size_t max_bytes = ((size_t)groups * max_nibs_per_grp + 1u) >> 1;
    if (!fbw_fits(bitstream, max_bytes)) {
        const size_t exact_bytes = pack_data_exact_bytes_avx512(gclis, groups, gtli, 1);
        if (!fbw_fits(bitstream, exact_bytes)) {
            pack_data_groups_deadzone_avx512_gfni_slow(bitstream, buf_16bit, gclis, groups, gtli);
            return;
        }
    }
    pack_groups_gfni(bitstream, buf_16bit, gclis, groups, gtli, 1, 1, 1);
}

static INLINE __m512i vlc_encode_get_bits_avx512(__m512i x, __m512i r, __m512i t) {
    //    assert(x < 32);
    //    int32_t max = r - t;
    //    if (max < 0) {
    //        max = 0;
    //    }
    __m512i max_avx512 = _mm512_subs_epu16(r, t);
    //    int n = 0;
    //    if (x > max) {
    const __mmask32 cmp = _mm512_cmpgt_epi16_mask(x, max_avx512);
    //        n = x + max;
    __m512i n1 = _mm512_add_epi16(x, max_avx512);
    //    }
    //    else {
    //        x = x * 2;
    x = _mm512_slli_epi16(x, 1);
    //        if (x < 0) {
    const __mmask32 cmp2 = _mm512_cmpgt_epi16_mask(_mm512_setzero_si512(), x);
    //            n = -x - 1;
    __m512i n2 = _mm512_sub_epi16(_mm512_abs_epi16(x), _mm512_set1_epi16(1));
    //        }
    //        else {
    //            n = x;
    //        }
    __m512i n3 = _mm512_mask_blend_epi16(cmp2, x, n2);
    //    }
    __m512i n = _mm512_mask_blend_epi16(cmp, n3, n1);
    return n;
}

uint32_t rate_control_calc_vpred_cost_nosigf_avx512(uint32_t gcli_width, uint8_t *gcli_data_top_ptr, uint8_t *gcli_data_ptr,
                                                    uint8_t *vpred_bits_pack, uint8_t gtli, uint8_t gtli_max) {
    uint32_t pack_size_gcli_no_sigf = 0;
    uint32_t leftover = gcli_width % 32;

    if (gcli_width / 32) {
        __m512i sum_avx512 = _mm512_setzero_si512();
        const __m512i gtli_max_avx512 = _mm512_set1_epi16(gtli_max);
        const __m512i gtli_avx512 = _mm512_set1_epi16(gtli);
        for (uint32_t i = 0; i < gcli_width / 32; ++i) {
            //uint8_t m_top = MAX(gcli_data_top_ptr[i], gtli_max);
            __m512i m_top = _mm512_max_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((__m256i *)gcli_data_top_ptr)),
                                             gtli_max_avx512);

            //uint8_t gcli = MAX(gcli_data_ptr[i], gtli);
            __m512i gcli = _mm512_max_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((__m256i *)gcli_data_ptr)), gtli_avx512);

            //int8_t delta_m = gcli - m_top; //Can be negative!!!
            __m512i delta_m = _mm512_sub_epi16(gcli, m_top);

            //uint8_t bits = vlc_encode_get_bits(delta_m, m_top, gtli);
            __m512i bits = vlc_encode_get_bits_avx512(delta_m, m_top, gtli_avx512);

            //vpred_bits_pack[i] = bits;
            _mm_storeu_si128((__m128i *)vpred_bits_pack,
                             _mm_packs_epi16(_mm512_castsi512_si128(bits), _mm512_extracti64x2_epi64(bits, 0x1)));
            _mm_storeu_si128((__m128i *)(vpred_bits_pack + 16),
                             _mm_packs_epi16(_mm512_extracti64x2_epi64(bits, 0x2), _mm512_extracti64x2_epi64(bits, 0x3)));

            //pack_size_gcli_no_sigf += bits;
            sum_avx512 = _mm512_add_epi16(sum_avx512, bits);

            gcli_data_top_ptr += 32;
            gcli_data_ptr += 32;
            vpred_bits_pack += 32;
        }
        __m256i sum_avx2 = _mm256_add_epi16(_mm512_castsi512_si256(sum_avx512), _mm512_extracti64x4_epi64(sum_avx512, 0x1));
        __m128i sum_sse = _mm_hadd_epi16(_mm256_castsi256_si128(sum_avx2), _mm256_extracti128_si256(sum_avx2, 0x1)); // 0..7 16bit
        sum_sse = _mm_hadd_epi16(sum_sse, sum_sse);                 // 0..3, 0..3 16bit
        sum_sse = _mm_unpacklo_epi16(sum_sse, _mm_setzero_si128()); //0..3 32bit
        sum_sse = _mm_hadd_epi32(sum_sse, sum_sse);                 // 0..1, 0..1 32bit
        pack_size_gcli_no_sigf += _mm_cvtsi128_si32(sum_sse);
        pack_size_gcli_no_sigf += _mm_extract_epi32(sum_sse, 1);
    }

    if (leftover) {
        pack_size_gcli_no_sigf += rate_control_calc_vpred_cost_nosigf_avx2(
            leftover, gcli_data_top_ptr, gcli_data_ptr, vpred_bits_pack, gtli, gtli_max);
    }
    return pack_size_gcli_no_sigf;
}

void rate_control_calc_vpred_cost_sigf_nosigf_avx512(uint32_t significance_width, uint32_t gcli_width, uint8_t hdr_Rm,
                                                     uint32_t significance_group_size, uint8_t *gcli_data_top_ptr,
                                                     uint8_t *gcli_data_ptr, uint8_t *vpred_bits_pack,
                                                     uint8_t *vpred_significance, uint8_t gtli, uint8_t gtli_max,
                                                     uint32_t *pack_size_gcli_sigf_reduction, uint32_t *pack_size_gcli_no_sigf) {
    UNUSED(significance_width);
    UNUSED(significance_group_size);
    assert(significance_group_size == SIGNIFICANCE_GROUP_SIZE);

    *pack_size_gcli_sigf_reduction = 0;
    *pack_size_gcli_no_sigf = 0;

    __m128i bits_sum_sigf_sse = _mm_setzero_si128();
    __m128i bits_sum_nosigf_sse = _mm_setzero_si128();

    uint32_t leftover = gcli_width % 32;
    uint32_t non_zero_significance = 0;

    if (gcli_width / 32) {
        __m512i bits_sum_nosigf_avx512 = _mm512_setzero_si512();
        __m512i bits_sum_sigf_avx512 = _mm512_setzero_si512();
        const __m512i gtli_max_avx512 = _mm512_set1_epi16(gtli_max);
        const __m512i gtli_avx512 = _mm512_set1_epi16(gtli);
        for (uint32_t i = 0; i < gcli_width / 32; ++i) {
            const __m512i gcli_avx512 = _mm512_cvtepu8_epi16(_mm256_loadu_si256((__m256i *)gcli_data_ptr));
            const __m512i gcli_max_avx512 = _mm512_max_epi16(gcli_avx512, gtli_avx512);
            const __m512i m_top_avx512 = _mm512_max_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((__m256i *)gcli_data_top_ptr)),
                                                          gtli_max_avx512);
            const __m512i delta_m_avx512 = _mm512_sub_epi16(gcli_max_avx512, m_top_avx512);

            const uint32_t significance_mask_avx512 = hdr_Rm ? _mm512_cmplt_epu16_mask(gtli_avx512, gcli_avx512)
                                                              : _mm512_cmpneq_epu16_mask(m_top_avx512, gcli_max_avx512);
            memcpy(vpred_significance, &significance_mask_avx512, sizeof(significance_mask_avx512));

            vpred_significance[0] = !vpred_significance[0];
            vpred_significance[1] = !vpred_significance[1];
            vpred_significance[2] = !vpred_significance[2];
            vpred_significance[3] = !vpred_significance[3];

            const __m512i bits = vlc_encode_get_bits_avx512(delta_m_avx512, m_top_avx512, gtli_avx512);
            _mm_storeu_si128((__m128i *)vpred_bits_pack,
                             _mm_packs_epi16(_mm512_castsi512_si128(bits), _mm512_extracti64x2_epi64(bits, 0x1)));
            _mm_storeu_si128((__m128i *)(vpred_bits_pack + 16),
                             _mm_packs_epi16(_mm512_extracti64x2_epi64(bits, 0x2), _mm512_extracti64x2_epi64(bits, 0x3)));
            bits_sum_nosigf_avx512 = _mm512_add_epi16(bits_sum_nosigf_avx512, bits);

            non_zero_significance += vpred_significance[0] + vpred_significance[1] + vpred_significance[2] +
                vpred_significance[3];

            uint32_t significance_bytes_avx512;
            memcpy(&significance_bytes_avx512, vpred_significance, sizeof(significance_bytes_avx512));
            __mmask32 mask = significance_bytes_avx512 * 255;

            bits_sum_sigf_avx512 = _mm512_mask_add_epi16(bits_sum_sigf_avx512, mask, bits_sum_sigf_avx512, bits);

            gcli_data_top_ptr += 32;
            gcli_data_ptr += 32;
            vpred_bits_pack += 32;
            vpred_significance += 4;
        }
        bits_sum_sigf_sse = _mm_add_epi16(
            _mm_add_epi16(_mm512_castsi512_si128(bits_sum_sigf_avx512), _mm512_extracti64x2_epi64(bits_sum_sigf_avx512, 0x1)),
            _mm_add_epi16(_mm512_extracti64x2_epi64(bits_sum_sigf_avx512, 0x2),
                          _mm512_extracti64x2_epi64(bits_sum_sigf_avx512, 0x3)));

        bits_sum_nosigf_sse = _mm_add_epi16(
            _mm_add_epi16(_mm512_castsi512_si128(bits_sum_nosigf_avx512), _mm512_extracti64x2_epi64(bits_sum_nosigf_avx512, 0x1)),
            _mm_add_epi16(_mm512_extracti64x2_epi64(bits_sum_nosigf_avx512, 0x2),
                          _mm512_extracti64x2_epi64(bits_sum_nosigf_avx512, 0x3)));
    }

    if (leftover) {
        if (leftover / 16) {
            const __m256i gtli_avx2 = _mm256_set1_epi16(gtli);
            const __m256i gtli_max_avx2 = _mm256_set1_epi16(gtli_max);
            const __m256i gcli_avx2 = _mm256_cvtepu8_epi16(_mm_loadu_si128((__m128i *)gcli_data_ptr));
            const __m256i gcli_max_avx2 = _mm256_max_epu16(gcli_avx2, gtli_avx2);
            const __m256i m_top_avx2 = _mm256_max_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((__m128i *)gcli_data_top_ptr)),
                                                        gtli_max_avx2);
            const __m256i delta_m_avx2 = _mm256_sub_epi16(gcli_max_avx2, m_top_avx2);

            const uint16_t significance_mask_avx2 = hdr_Rm ? _mm256_cmplt_epu16_mask(gtli_avx2, gcli_avx2)
                                                            : _mm256_cmpneq_epu16_mask(m_top_avx2, gcli_max_avx2);
            memcpy(vpred_significance, &significance_mask_avx2, sizeof(significance_mask_avx2));

            vpred_significance[0] = !vpred_significance[0];
            vpred_significance[1] = !vpred_significance[1];

            const __m256i bits = vlc_encode_get_bits_avx2(delta_m_avx2, m_top_avx2, gtli_avx2);
            _mm_storeu_si128((__m128i *)vpred_bits_pack,
                             _mm_packs_epi16(_mm256_castsi256_si128(bits), _mm256_extracti128_si256(bits, 0x1)));
            bits_sum_nosigf_sse = _mm_add_epi16(bits_sum_nosigf_sse, _mm256_castsi256_si128(bits));
            bits_sum_nosigf_sse = _mm_add_epi16(bits_sum_nosigf_sse, _mm256_extracti128_si256(bits, 0x1));

            non_zero_significance += vpred_significance[0] + vpred_significance[1];

            bits_sum_sigf_sse = _mm_mask_add_epi16(
                bits_sum_sigf_sse, vpred_significance[0] * 255, bits_sum_sigf_sse, _mm256_castsi256_si128(bits));
            bits_sum_sigf_sse = _mm_mask_add_epi16(
                bits_sum_sigf_sse, vpred_significance[1] * 255, bits_sum_sigf_sse, _mm256_extracti128_si256(bits, 0x1));

            gcli_data_top_ptr += 16;
            gcli_data_ptr += 16;
            vpred_bits_pack += 16;
            vpred_significance += 2;
            leftover -= 16;
        }

        const __m128i gtli_sse = _mm_set1_epi16(gtli);
        const __m128i gtli_max_sse = _mm_set1_epi16(gtli_max);

        if (leftover / 8) {
            const __m128i gcli_sse = _mm_cvtepu8_epi16(_mm_loadl_epi64((__m128i *)gcli_data_ptr));
            const __m128i gcli_max_sse = _mm_max_epi16(gcli_sse, gtli_sse);
            const __m128i m_top_sse = _mm_max_epi16(_mm_cvtepu8_epi16(_mm_loadl_epi64((__m128i *)gcli_data_top_ptr)),
                                                    gtli_max_sse);
            const __m128i delta_m = _mm_sub_epi16(gcli_max_sse, m_top_sse);

            vpred_significance[0] = !(hdr_Rm ? _mm_cmplt_epu16_mask(gtli_sse, gcli_sse)
                                             : _mm_cmpneq_epu16_mask(m_top_sse, gcli_max_sse));

            __m128i bits = vlc_encode_get_bits_sse(delta_m, m_top_sse, gtli_sse);
            _mm_storel_epi64((__m128i *)vpred_bits_pack, _mm_packs_epi16(bits, bits));
            bits_sum_nosigf_sse = _mm_add_epi16(bits_sum_nosigf_sse, bits);

            non_zero_significance += vpred_significance[0];
            bits_sum_sigf_sse = _mm_mask_add_epi16(bits_sum_sigf_sse, vpred_significance[0] * 255, bits_sum_sigf_sse, bits);

            gcli_data_top_ptr += 8;
            gcli_data_ptr += 8;
            vpred_bits_pack += 8;
            vpred_significance++;
            leftover -= 8;
        }
        if (leftover) {
            DECLARE_ALIGNED(16, uint8_t, gcli_top_tmp[8]);
            DECLARE_ALIGNED(16, uint8_t, gcli_tmp[8]);

            for (uint32_t i = 0; i < leftover; ++i) {
                gcli_top_tmp[i] = gcli_data_top_ptr[i];
                gcli_tmp[i] = gcli_data_ptr[i];
            }

            const __m128i gcli_sse = _mm_cvtepu8_epi16(_mm_loadl_epi64((__m128i *)gcli_tmp));
            const __m128i gcli_max_sse = _mm_max_epi16(gcli_sse, gtli_sse);
            const __m128i m_top_sse = _mm_max_epi16(_mm_cvtepu8_epi16(_mm_loadl_epi64((__m128i *)gcli_top_tmp)), gtli_max_sse);
            const __m128i delta_m = _mm_sub_epi16(gcli_max_sse, m_top_sse);

            const uint8_t shift = 8 - leftover;
            if (!hdr_Rm) {
                vpred_significance[0] = !(uint8_t)(_mm_cmpneq_epu16_mask(m_top_sse, gcli_max_sse) << shift);
            }
            else {
                vpred_significance[0] = !(uint8_t)(_mm_cmplt_epu16_mask(gtli_sse, gcli_sse) << shift);
            }

            __m128i bits = vlc_encode_get_bits_sse(delta_m, m_top_sse, gtli_sse);
            uint16_t sum = 0;
            for (uint32_t i = 0; i < leftover; ++i) {
                vpred_bits_pack[i] = (uint8_t)_mm_cvtsi128_si32(bits);
                sum += vpred_bits_pack[i];
                bits = _mm_srli_si128(bits, 2);
            }
            *pack_size_gcli_no_sigf += sum;

            if (vpred_significance[0]) {
                *pack_size_gcli_sigf_reduction += sum + leftover;
            }
        }
    }

    *pack_size_gcli_sigf_reduction += non_zero_significance * SIGNIFICANCE_GROUP_SIZE;
    bits_sum_sigf_sse = _mm_hadd_epi16(bits_sum_sigf_sse, bits_sum_sigf_sse);       // 0..3, 0..3 16bit
    bits_sum_sigf_sse = _mm_unpacklo_epi16(bits_sum_sigf_sse, _mm_setzero_si128()); //0..3 32bit
    bits_sum_sigf_sse = _mm_hadd_epi32(bits_sum_sigf_sse, bits_sum_sigf_sse);       // 0..1, 0..1 32bit
    *pack_size_gcli_sigf_reduction += _mm_cvtsi128_si32(bits_sum_sigf_sse);
    *pack_size_gcli_sigf_reduction += _mm_extract_epi32(bits_sum_sigf_sse, 1);

    bits_sum_nosigf_sse = _mm_hadd_epi16(bits_sum_nosigf_sse, bits_sum_nosigf_sse);     // 0..3, 0..3 16bit
    bits_sum_nosigf_sse = _mm_unpacklo_epi16(bits_sum_nosigf_sse, _mm_setzero_si128()); //0..3 32bit
    bits_sum_nosigf_sse = _mm_hadd_epi32(bits_sum_nosigf_sse, bits_sum_nosigf_sse);     // 0..1, 0..1 32bit
    *pack_size_gcli_no_sigf += _mm_cvtsi128_si32(bits_sum_nosigf_sse);
    *pack_size_gcli_no_sigf += _mm_extract_epi32(bits_sum_nosigf_sse, 1);
}

/* See pack_raw_gclis_bytes_avx2(). VPMOVWB narrows the 16-bit lanes in order, so no permute is
 * needed, and the bytes left after the last full vector are loaded and stored under a mask. */
void pack_raw_gclis_bytes_avx512(const uint8_t *gclis, uint8_t *mem, uint32_t bytes) {
    const __m512i weights = _mm512_set1_epi16(0x0110);
    uint32_t i = 0;
    for (; i + 32 <= bytes; i += 32) {
        const __m512i v = _mm512_maddubs_epi16(_mm512_loadu_si512((const __m512i *)(gclis + 2 * i)), weights);
        _mm256_storeu_si256((__m256i *)(mem + i), _mm512_cvtepi16_epi8(v));
    }
    if (i < bytes) {
        const uint32_t rest = bytes - i;
        const __m512i v = _mm512_maddubs_epi16(_mm512_maskz_loadu_epi8((__mmask64)((1ULL << (2 * rest)) - 1), gclis + 2 * i),
                                               weights);
        _mm256_mask_storeu_epi8(mem + i, (__mmask32)((1ULL << rest) - 1), _mm512_cvtepi16_epi8(v));
    }
}

void pack_significance_avx512(bitstream_writer_t *bitstream, uint8_t gtli, uint8_t *significance_data_max_ptr, uint32_t width) {
    if (!fbw_fits(bitstream, ((size_t)width + 7u) >> 3)) {
        pack_significance_c(bitstream, gtli, significance_data_max_ptr, width);
        return;
    }
    fast_bit_writer_t fw;
    fbw_init(&fw, bitstream);
    const __m256i gtli_vec = _mm256_set1_epi8((char)gtli);
    const __m128i nib_rev = _mm_setr_epi8(0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15);
    const __m128i lo_mask = _mm_set1_epi8(0x0F);
    uint32_t i = 0;
    while (i < width) {
        const uint32_t n = MIN(width - i, 32u);
        const __mmask32 valid = (n == 32) ? ~(__mmask32)0 : (((__mmask32)1 << n) - 1);
        const __m256i v = _mm256_maskz_loadu_epi8(valid, significance_data_max_ptr + i);
        const uint32_t m = (uint32_t)_mm256_mask_cmple_epu8_mask(valid, v, gtli_vec);
        const __m128i xm = _mm_cvtsi32_si128((int)m);
        const __m128i rev_bytes = _mm_or_si128(_mm_slli_epi16(_mm_shuffle_epi8(nib_rev, _mm_and_si128(xm, lo_mask)), 4),
                                               _mm_shuffle_epi8(nib_rev, _mm_and_si128(_mm_srli_epi16(xm, 4), lo_mask)));
        const uint32_t rev32 = (uint32_t)(SVT_BSWAP64((uint64_t)(uint32_t)_mm_cvtsi128_si32(rev_bytes)) >> 32);
        fbw_put(&fw, (uint64_t)(rev32 >> (32 - n)), n);
        i += n;
    }
    fbw_finish(&fw, bitstream);
}

static PACK_NOINLINE void vlc_put_unary_group8_slow_avx512(fast_bit_writer_t *fw, const uint8_t *bp, int8_t gtli) {
    for (uint32_t i = 0; i < 8; ++i) {
        const int32_t d = (int32_t)bp[i] - gtli;
        vlc_put_unary_fast(fw, (uint8_t)(d & ~(d >> 31)));
    }
}

static INLINE void vlc_put_unary_group8_avx512(fast_bit_writer_t *fw, const uint8_t *bp, __m128i gtli_vec, __m128i one8,
                                               __m512i one64, int8_t gtli) {
    const __m128i v = _mm_subs_epu8(_mm_loadl_epi64((const __m128i *)bp), gtli_vec);
    __m128i p = _mm_add_epi8(v, one8);
    p = _mm_add_epi8(p, _mm_slli_si128(p, 1));
    p = _mm_add_epi8(p, _mm_slli_si128(p, 2));
    p = _mm_add_epi8(p, _mm_slli_si128(p, 4));
    const uint32_t total = (uint32_t)_mm_extract_epi8(p, 7);
    if (total == 8) {
        fbw_put(fw, 0, 8);
    }
    else if (total <= 56) {
        const __m128i shifts = _mm_sub_epi8(_mm_set1_epi8((char)total), p);
        const __m512i zbits = _mm512_sllv_epi64(one64, _mm512_cvtepu8_epi64(shifts));
        const uint64_t zeros = (uint64_t)_mm512_reduce_or_epi64(zbits);
        const uint64_t acc = (((uint64_t)1 << total) - 1) ^ zeros;
        fbw_put(fw, acc, total);
    }
    else {
        vlc_put_unary_group8_slow_avx512(fw, bp, gtli);
    }
}

static PACK_NOINLINE void vlc_put_unary_group16_split_avx512(fast_bit_writer_t *fw, const uint8_t *bp, __m128i gtli_vec,
                                                             __m128i one8, __m512i one64, int8_t gtli) {
    vlc_put_unary_group8_avx512(fw, bp, gtli_vec, one8, one64, gtli);
    vlc_put_unary_group8_avx512(fw, bp + 8, gtli_vec, one8, one64, gtli);
}

/* Pack 16 unary GCLI codes into a single <=56-bit fbw_put call when total bits fit.
 * Uses unsigned saturating prefix sums (_mm_adds_epu8) so large sums saturate at 255 instead
 * of wrapping modulo 256 into <=56. Callers gate this on gtli > 0 because lossless (gtli == 0)
 * bands rarely fit 16 unary codes in 56 bits and go directly to group8. */
static INLINE void vlc_put_unary_group16_avx512(fast_bit_writer_t *fw, const uint8_t *bp, __m128i gtli_vec, __m128i one8,
                                                __m512i one64, int8_t gtli) {
    const __m128i v = _mm_subs_epu8(_mm_loadu_si128((const __m128i *)bp), gtli_vec);
    __m128i p = _mm_adds_epu8(v, one8);
    p = _mm_adds_epu8(p, _mm_slli_si128(p, 1));
    p = _mm_adds_epu8(p, _mm_slli_si128(p, 2));
    p = _mm_adds_epu8(p, _mm_slli_si128(p, 4));
    p = _mm_adds_epu8(p, _mm_slli_si128(p, 8));
    const uint32_t total = (uint32_t)(uint8_t)_mm_extract_epi8(p, 15);
    if (total == 16) {
        fbw_put(fw, 0, 16);
    }
    else if (total <= 56) {
        const __m128i shifts = _mm_sub_epi8(_mm_set1_epi8((char)total), p);
        const __m512i z_lo = _mm512_sllv_epi64(one64, _mm512_cvtepu8_epi64(shifts));
        const __m512i z_hi = _mm512_sllv_epi64(one64, _mm512_cvtepu8_epi64(_mm_srli_si128(shifts, 8)));
        const uint64_t zeros = (uint64_t)_mm512_reduce_or_epi64(_mm512_or_si512(z_lo, z_hi));
        const uint64_t acc = (((uint64_t)1 << total) - 1) ^ zeros;
        fbw_put(fw, acc, total);
    }
    else {
        vlc_put_unary_group16_split_avx512(fw, bp, gtli_vec, one8, one64, gtli);
    }
}

static INLINE size_t pack_bitplane_count_exact_bytes_nosig_avx512(const uint8_t *bitplane, uint32_t width, uint8_t gtli) {
    const __m512i gtli_vec = _mm512_set1_epi8((char)gtli);
    const __m512i zero = _mm512_setzero_si512();
    __m512i sum = zero;
    uint32_t i = 0;

    for (; i + 64 <= width; i += 64) {
        const __m512i v = _mm512_subs_epu8(_mm512_loadu_si512((const void *)(bitplane + i)), gtli_vec);
        sum = _mm512_add_epi64(sum, _mm512_sad_epu8(v, zero));
    }
    if (i < width) {
        const __mmask64 m = ((__mmask64)1 << (width - i)) - 1;
        const __m512i v = _mm512_subs_epu8(_mm512_maskz_loadu_epi8(m, bitplane + i), gtli_vec);
        sum = _mm512_add_epi64(sum, _mm512_sad_epu8(v, zero));
    }
    const uint64_t total_bits = (uint64_t)_mm512_reduce_add_epi64(sum) + (uint64_t)width;
    return (size_t)((total_bits + 7u) >> 3);
}

void pack_bitplane_count_significance_avx512(bitstream_writer_t *bitstream, uint8_t *bitplane, uint32_t width, int8_t gtli,
                                             uint8_t *significance_data_max_ptr, int32_t group_size) {
    if (gtli < 0) {
        pack_bitplane_count_significance_c(bitstream, bitplane, width, gtli, significance_data_max_ptr, group_size);
        return;
    }
    const uint32_t max_bits_per_elem = (gtli <= TRUNCATION_MAX) ? (uint32_t)(TRUNCATION_MAX + 1 - gtli)
                                                                : (uint32_t)(TRUNCATION_MAX + 1);
    const size_t max_bytes = ((size_t)width * max_bits_per_elem + 7u) >> 3;
    if (!fbw_fits(bitstream, max_bytes)) {
        if (!fbw_fits(bitstream, pack_bitplane_count_exact_bytes_nosig_avx512(bitplane, width, (uint8_t)gtli))) {
            pack_bitplane_count_significance_c(bitstream, bitplane, width, gtli, significance_data_max_ptr, group_size);
            return;
        }
    }
    const uint32_t groups = width / SIGNIFICANCE_GROUP_SIZE;
    const uint32_t leftover = width % SIGNIFICANCE_GROUP_SIZE;
    fast_bit_writer_t fw;
    fbw_init(&fw, bitstream);
    const __m512i gtli512 = _mm512_set1_epi8((char)gtli);
    const __m128i gtli128 = _mm512_castsi512_si128(gtli512);
    const __m128i one8 = _mm_set1_epi8(1);
    const __m512i one64 = _mm512_set1_epi64(1);

    for (uint32_t base = 0; base < groups; base += 64) {
        const uint32_t n = MIN(groups - base, 64u);
        const __mmask64 valid = (n == 64) ? ~(__mmask64)0 : (((__mmask64)1 << n) - 1);
        const __m512i sig = _mm512_maskz_loadu_epi8(valid, significance_data_max_ptr + base);
        uint64_t active = (uint64_t)_mm512_mask_cmpgt_epu8_mask(valid, sig, gtli512);
        if (gtli > 0) {
            if (active == ~0ULL) {
                for (uint32_t j = 0; j < 64u; j += 2u) {
                    vlc_put_unary_group16_avx512(
                        &fw, bitplane + (size_t)(base + j) * SIGNIFICANCE_GROUP_SIZE, gtli128, one8, one64, gtli);
                }
                continue;
            }
            while (active) {
                const uint32_t j = svt_first_set_bit(active);
                if (j < 63u && (active & ((uint64_t)2 << j))) {
                    active ^= ((uint64_t)3 << j);
                    vlc_put_unary_group16_avx512(
                        &fw, bitplane + (size_t)(base + j) * SIGNIFICANCE_GROUP_SIZE, gtli128, one8, one64, gtli);
                }
                else {
                    active &= active - 1;
                    vlc_put_unary_group8_avx512(
                        &fw, bitplane + (size_t)(base + j) * SIGNIFICANCE_GROUP_SIZE, gtli128, one8, one64, gtli);
                }
            }
        }
        else {
            while (active) {
                const uint32_t j = svt_first_set_bit(active);
                active &= active - 1;
                vlc_put_unary_group8_avx512(
                    &fw, bitplane + (size_t)(base + j) * SIGNIFICANCE_GROUP_SIZE, gtli128, one8, one64, gtli);
            }
        }
    }
    if (leftover && significance_data_max_ptr[groups] > gtli) {
        const uint8_t *tail_bp = bitplane + (size_t)groups * SIGNIFICANCE_GROUP_SIZE;
        for (uint32_t i = 0; i < leftover; i++) {
            const int32_t d = (int32_t)tail_bp[i] - gtli;
            vlc_put_unary_fast(&fw, (uint8_t)(d & ~(d >> 31)));
        }
    }
    fbw_finish(&fw, bitstream);
}

void pack_bitplane_count_no_significance_avx512(bitstream_writer_t *bitstream, uint8_t *bitplane, uint32_t width, int8_t gtli) {
    if (gtli < 0) {
        pack_bitplane_count_no_significance_c(bitstream, bitplane, width, gtli);
        return;
    }
    const uint32_t max_bits_per_elem = (gtli <= TRUNCATION_MAX) ? (uint32_t)(TRUNCATION_MAX + 1 - gtli)
                                                                : (uint32_t)(TRUNCATION_MAX + 1);
    const size_t max_bytes = ((size_t)width * max_bits_per_elem + 7u) >> 3;
    if (!fbw_fits(bitstream, max_bytes)) {
        if (!fbw_fits(bitstream, pack_bitplane_count_exact_bytes_nosig_avx512(bitplane, width, (uint8_t)gtli))) {
            pack_bitplane_count_no_significance_c(bitstream, bitplane, width, gtli);
            return;
        }
    }
    fast_bit_writer_t fw;
    fbw_init(&fw, bitstream);
    const __m256i gtli256 = _mm256_set1_epi8((char)gtli);
    const __m128i gtli128 = _mm256_castsi256_si128(gtli256);
    const __m128i one8 = _mm_set1_epi8(1);
    const __m512i one64 = _mm512_set1_epi64(1);
    uint32_t i = 0;
    if (gtli > 0) {
        while (i + 16 <= width) {
            if (i + 32 <= width && _mm256_cmpgt_epu8_mask(_mm256_loadu_si256((const __m256i *)(bitplane + i)), gtli256) == 0) {
                fbw_put(&fw, 0, 32);
                i += 32;
                continue;
            }
            vlc_put_unary_group16_avx512(&fw, bitplane + i, gtli128, one8, one64, gtli);
            i += 16;
        }
    }
    for (; i + 8 <= width; i += 8) {
        vlc_put_unary_group8_avx512(&fw, bitplane + i, gtli128, one8, one64, gtli);
    }
    for (; i < width; i++) {
        const int32_t d = (int32_t)bitplane[i] - gtli;
        vlc_put_unary_fast(&fw, (uint8_t)(d & ~(d >> 31)));
    }
    fbw_finish(&fw, bitstream);
}

/* Pack sign sub-packet (Fs=1) on AVX-512BW + BMI2 + POPCNT.
 * Reverses each 32-coefficient (8-group) block with VPERMW so lane (31 - j) holds buf[j];
 * PEXT(sign_mask, nz_mask) then extracts all active non-zero sign bits in MSB-first stream
 * order into one <=32-bit fbw_put call. */
uint32_t pack_sign_avx512(bitstream_writer_t *bitstream, uint16_t *buf_16bit, int32_t width, uint8_t *gclis, int32_t group_size,
                          uint8_t gtli) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    if (width <= 0) {
        return 0;
    }
    const size_t max_bytes = ((size_t)(uint32_t)width + 7u) >> 3;
    if (!fbw_fits(bitstream, max_bytes)) {
        return pack_sign_c(bitstream, buf_16bit, width, gclis, group_size, gtli);
    }

    static const uint16_t nib_rev16[16] = {
        0x0000u,
        0xF000u,
        0x0F00u,
        0xFF00u,
        0x00F0u,
        0xF0F0u,
        0x0FF0u,
        0xFFF0u,
        0x000Fu,
        0xF00Fu,
        0x0F0Fu,
        0xFF0Fu,
        0x00FFu,
        0xF0FFu,
        0x0FFFu,
        0xFFFFu,
    };
    const __m512i reverse = _mm512_set_epi16(
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31);
    const __m512i gtli512 = _mm512_set1_epi8((char)gtli);
    const __m512i zero = _mm512_setzero_si512();

    const uint32_t groups = (uint32_t)width >> 2;
    const uint32_t leftover = (uint32_t)width & 3u;
    fast_bit_writer_t fw;
    fbw_init(&fw, bitstream);
    uint32_t bits = 0;

    for (uint32_t base = 0; base < groups; base += 64) {
        const uint32_t b_cnt = MIN(groups - base, 64u);
        const __mmask64 b_valid = (b_cnt == 64) ? ~(__mmask64)0 : (((__mmask64)1 << b_cnt) - 1);
        const __m512i g64 = _mm512_maskz_loadu_epi8(b_valid, gclis + base);
        uint64_t active64 = (uint64_t)_mm512_mask_cmpgt_epu8_mask(b_valid, g64, gtli512);
        if (!active64) {
            continue;
        }
        for (uint32_t sub = 0; sub < b_cnt && active64; sub += 8, active64 >>= 8) {
            const uint32_t m8 = (uint32_t)(active64 & 0xFFu);
            if (!m8) {
                continue;
            }
            const uint32_t rem_g = MIN(b_cnt - sub, 8u);
            const uint16_t *const src = buf_16bit + (size_t)(base + sub) * GROUP_SIZE;
            __m512i raw;
            if (rem_g == 8) {
                raw = _mm512_loadu_si512((const void *)src);
            }
            else {
                const __mmask32 load_mask = (__mmask32)(((uint64_t)1 << (rem_g << 2)) - 1u);
                raw = _mm512_maskz_loadu_epi16(load_mask, src);
            }
            const __m512i v = _mm512_permutexvar_epi16(reverse, raw);
            const uint32_t active32 = ((uint32_t)nib_rev16[m8 & 0xFu] << 16) | (uint32_t)nib_rev16[m8 >> 4];
            const uint32_t nz = (uint32_t)_mm512_mask_cmpneq_epi16_mask((__mmask32)active32, v, zero);
            if (nz) {
                const uint32_t signs = (uint32_t)_mm512_movepi16_mask(v);
                const uint32_t packed = _pext_u32(signs, nz);
                const uint32_t k = (uint32_t)_mm_popcnt_u32(nz);
                fbw_put(&fw, packed, k);
                bits += k;
            }
        }
    }

    if (leftover && gclis[groups] > gtli) {
        const uint16_t *const tail = buf_16bit + (size_t)groups * GROUP_SIZE;
        for (uint32_t i = 0; i < leftover; i++) {
            assert(tail[i] != BITSTREAM_MASK_SIGN);
            if (tail[i]) {
                fbw_put(&fw, (uint64_t)(tail[i] >> BITSTREAM_BIT_POSITION_SIGN), 1);
                bits++;
            }
        }
    }
    fbw_finish(&fw, bitstream);
    return bits;
}
