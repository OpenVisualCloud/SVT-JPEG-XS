/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include <string.h>
#include <immintrin.h>
#include "UnPack_avx512.h"
#include "unpack_common.h"
#include "unpack_common_avx512.h"
#include "Definitions.h"
#include "EncDec.h" /* TRUNCATION_MAX: the single load holds fifteen planes at most */
#include "SvtUtility.h"

/* Parsing a group is the inverse of packing it: every nibble of a bit plane
 * carries one bit of all four coefficients, most significant plane first.
 *
 * The former parser handled one plane per pass: the nibble was broadcast across
 * the vector lanes (VPBROADCASTD out of a general purpose register), spread
 * over the bits by a mask and merged into an accumulator with a shift. That
 * gave a long dependent chain per group, and the broadcast out of a general
 * purpose register is an expensive operation in itself.
 *
 * Here the nibbles are first collected in an ordinary 64-bit word: there are at
 * most fifteen planes, that is sixty bits, so everything fits. Splitting them
 * into four coefficients is then one instruction per coefficient - PEXT gathers
 * the bits selected by a mask into the low positions.
 *
 * PEXT is used here without hesitation: it is microcoded and slow only on Zen 1
 * and Zen 2, and this function is only reached when AVX-512 is present, that is
 * on Skylake-X and newer or Zen 4 and newer, where PEXT is a single uop. */

/* Shared walk for unpack_n_groups_avx512/unpack_n_groups_nosign_avx512: same
 * merge as unpack_n_groups_impl in UnPack_avx2.c, for the same reason - see
 * that file's comment. */
static INLINE void unpack_n_groups_avx512_impl(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf,
                                               uint32_t n_groups, uint32_t safe_bytes, const int has_sign) {
    uint8_t* const base = r->mem;
    uint32_t nib = r->bits_used ? 1u : 0u;
    uint32_t group = 0;

    /* The vast majority of groups are empty: about eighty-seven per cent on
     * 1080p at 4 bits per pixel. Each of them used to cost a GCLI load, a
     * compare, a poorly predicted branch and a store of eight zeroes. Now the
     * output is zeroed in one pass and the walk follows the bits of a non-empty
     * mask, so an empty group costs nothing and the per-group branch is gone. */
    memset(buf, 0, (size_t)n_groups * GROUP_SIZE * sizeof(uint16_t));

    /* Fast path. A group's address comes from adding up lengths rather than
     * from reading the previous group, so the dependency between groups is a
     * chain of single-cycle additions while the loads and the parsing itself
     * proceed in parallel. */
    const __m512i gtli_vec = _mm512_set1_epi8((char)gtli);
    const __m512i max14_plus_gtli = _mm512_set1_epi8((char)(14u + gtli));
    while (group < n_groups) {
        const uint32_t chunk = MIN(n_groups - group, 64u);
        const __mmask64 valid = (chunk >= 64) ? ~(__mmask64)0 : (((__mmask64)1 << chunk) - 1);
        const __m512i g_vec = _mm512_maskz_loadu_epi8(valid, gclis + group);
        __mmask64 todo = _mm512_mask_cmpgt_epu8_mask(valid, g_vec, gtli_vec);
        if (!todo) {
            group += chunk;
            continue;
        }
        /* Fast chunk path: when every group in this 64-group chunk has size <= 14
         * (gcli <= gtli + 14) and the worst-case nibble span of the active groups
         * fits inside safe_bytes, the inner loop needs no per-group bounds check,
         * no size > 15 check, and no (nib&1 && size==15) branch. */
        const uint32_t active_cnt = (uint32_t)_mm_popcnt_u64(todo);
        if (_mm512_mask_cmpgt_epu8_mask(valid, g_vec, max14_plus_gtli) == 0 &&
            ((nib + active_cnt * (14u + (uint32_t)has_sign)) >> 1) < safe_bytes) {
            uint16_t* const dst = buf + (size_t)group * GROUP_SIZE;
            const uint8_t* const g_ptr = gclis + group;
            if (gtli == 0 && todo == valid) {
                /* Lossless / all-active dense chunk: sequential walk, zero shift. */
                for (uint32_t k = 0; k < chunk; k++) {
                    const uint32_t size = g_ptr[k];
                    uint64_t out;
                    if (has_sign) {
                        uint64_t raw;
                        memcpy(&raw, base + (nib >> 1), sizeof(raw));
                        const uint64_t aligned = SVT_BSWAP64(raw) << ((nib & 1) * 4);
                        const uint64_t signs = unpack_sign_spread[aligned >> 60];
                        const uint64_t planes = (aligned << 4) >> (64 - 4 * size);
                        out = unpack_planes_to_lanes(planes, 0) | signs;
                    }
                    else {
                        out = unpack_planes_to_lanes(unpack_load_nibbles(base, nib, size), 0);
                    }
                    memcpy(dst + (size_t)k * GROUP_SIZE, &out, sizeof(out));
                    nib += size + (uint32_t)has_sign;
                }
            }
            else {
                /* General sparse/lossy chunk: no per-group bounds/size==15 checks. */
                while (todo) {
                    const uint32_t k = svt_first_set_bit(todo);
                    todo &= todo - 1;
                    const uint32_t size = (uint32_t)g_ptr[k] - gtli;
                    uint64_t out;
                    if (has_sign) {
                        uint64_t raw;
                        memcpy(&raw, base + (nib >> 1), sizeof(raw));
                        const uint64_t aligned = SVT_BSWAP64(raw) << ((nib & 1) * 4);
                        const uint64_t signs = unpack_sign_spread[aligned >> 60];
                        const uint64_t planes = (aligned << 4) >> (64 - 4 * size);
                        out = unpack_planes_to_lanes(planes, gtli) | signs;
                    }
                    else {
                        out = unpack_planes_to_lanes(unpack_load_nibbles(base, nib, size), gtli);
                    }
                    memcpy(dst + (size_t)k * GROUP_SIZE, &out, sizeof(out));
                    nib += size + (uint32_t)has_sign;
                }
            }
            group += chunk;
            continue;
        }
        while (todo) {
            const uint32_t k = svt_first_set_bit(todo);
            const uint32_t size = (uint32_t)gclis[group + k] - gtli;
            /* A corrupt stream can carry a GCLI above the truncation maximum:
             * the unary code yields up to thirty-one. Such a group holds more
             * bit planes than the single load can take - fifteen - and the
             * shift that would extract it would be undefined, so the group is
             * left to the sequential reader below. */
            if (size > TRUNCATION_MAX || ((nib + (uint32_t)has_sign) >> 1) >= safe_bytes) {
                group += k;
                goto tail;
            }
            uint64_t out;
            if (has_sign) {
                uint64_t raw;
                memcpy(&raw, base + (nib >> 1), sizeof(raw));
                const uint64_t aligned = SVT_BSWAP64(raw) << ((nib & 1) * 4);
                const uint64_t signs = unpack_sign_spread[aligned >> 60];
                const uint64_t planes = ((nib & 1) && size == TRUNCATION_MAX) ? unpack_load_nibbles(base, nib + 1, TRUNCATION_MAX)
                                                                              : ((aligned << 4) >> (64 - 4 * size));
                out = unpack_planes_to_lanes(planes, gtli) | signs;
            }
            else {
                out = unpack_planes_to_lanes(unpack_load_nibbles(base, nib, size), gtli);
            }
            memcpy(buf + (size_t)(group + k) * GROUP_SIZE, &out, sizeof(out));
            nib += size + (uint32_t)has_sign;
            todo &= todo - 1;
        }
        group += chunk;
    }

tail:
    r->mem = base + (nib >> 1);
    r->bits_used = (uint8_t)((nib & 1) * 4);
    buf += (size_t)group * GROUP_SIZE;

    /* End of the line is read sequentially, without reading past the data.
     * Zeroes need not be written: the buffer is already cleared. */
    for (; group < n_groups; group++) {
        const int32_t size = (int32_t)gclis[group] - (int32_t)gtli;
        if (size > 0) {
            uint64_t signs = 0;
            if (has_sign) {
                signs = unpack_sign_spread[read_4_bits_align4_fast(r)];
            }
            /* A corrupt stream can carry a GCLI far above the truncation maximum: the
             * unary code yields up to thirty-one, and vertical prediction can wrap it
             * to anything up to two hundred and fifty-five. The fast path above
             * already declines to touch such a group at all; this sequential reader
             * has to decline the same way, or it reads size nibbles - unbounded by
             * anything - straight past the end of whatever buffer backs it. */
            const int32_t read_planes = (size > TRUNCATION_MAX) ? TRUNCATION_MAX : size;
            uint64_t acc = 0;
            for (int32_t i = 0; i < read_planes; i++) {
                acc = (acc << 4) | read_4_bits_align4_fast(r);
            }
            const uint64_t out = unpack_planes_to_lanes(acc, gtli) | signs;
            memcpy(buf, &out, sizeof(out));
        }
        buf += GROUP_SIZE;
    }
}

void unpack_n_groups_avx512(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                            uint32_t safe_bytes) {
    unpack_n_groups_avx512_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 1);
}

void unpack_n_groups_nosign_avx512(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                                   uint32_t safe_bytes) {
    unpack_n_groups_avx512_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 0);
}

static INLINE uint64_t unpack_budget_nibbles_avx512(const uint8_t* gclis, uint32_t total_groups, uint8_t gtli,
                                                    const int has_sign) {
    const __m512i gtli_vec = _mm512_set1_epi8((char)gtli);
    const __m512i zero = _mm512_setzero_si512();
    __m512i sum = zero;
    uint64_t sign_nibs = 0;
    uint32_t i = 0;

    for (; i + 64 <= total_groups; i += 64) {
        const __m512i bits = _mm512_subs_epu8(_mm512_loadu_si512((const void*)(gclis + i)), gtli_vec);
        sum = _mm512_add_epi64(sum, _mm512_sad_epu8(bits, zero));
        if (has_sign) {
            sign_nibs += (uint64_t)_mm_popcnt_u64(_mm512_test_epi8_mask(bits, bits));
        }
    }
    if (i < total_groups) {
        const __mmask64 m = ((__mmask64)1 << (total_groups - i)) - 1;
        const __m512i bits = _mm512_subs_epu8(_mm512_maskz_loadu_epi8(m, gclis + i), gtli_vec);
        sum = _mm512_add_epi64(sum, _mm512_sad_epu8(bits, zero));
        if (has_sign) {
            sign_nibs += (uint64_t)_mm_popcnt_u64(_mm512_test_epi8_mask(bits, bits));
        }
    }
    return (uint64_t)_mm512_reduce_add_epi64(sum) + sign_nibs;
}

SvtJxsErrorType_t unpack_data_avx512(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                     uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                     int32_t* precinct_bits_left) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    assert((bitstream->bits_used != 0) || (bitstream->bits_used != 4));
    const uint32_t group_num = w / GROUP_SIZE;
    const uint32_t leftover = w % GROUP_SIZE;
    const uint32_t total_groups = group_num + (leftover != 0);
    const uint32_t safe_bytes = unpack_safe_byte_count(bitstream->size > bitstream->offset ? bitstream->size - bitstream->offset
                                                                                           : 0);
    const uint64_t nib_sum = (sign_flag == 0) ? unpack_budget_nibbles_avx512(gclis, total_groups, gtli, 1)
                                              : unpack_budget_nibbles_avx512(gclis, total_groups, gtli, 0);
    if (*precinct_bits_left < 0 || nib_sum * 4 > (uint64_t)*precinct_bits_left) {
        return SvtJxsErrorDecoderInvalidBitstream;
    }
    *precinct_bits_left -= (int32_t)(nib_sum * 4);
    if (nib_sum == 0) {
        memset(buf, 0, (size_t)w * sizeof(uint16_t));
        if (sign_flag != 0 && leftover) {
            *leftover_signs_num = 0;
        }
        return SvtJxsErrorNone;
    }

    reader_short_t reader;
    reader.mem = (uint8_t*)(bitstream->mem) + bitstream->offset;
    reader.bits_used = bitstream->bits_used;
    if (sign_flag == 0) {
        unpack_n_groups_avx512(gclis, gtli, &reader, buf, group_num, safe_bytes);
        if (leftover) {
            uint16_t buf_tmp[GROUP_SIZE];
            unpack_n_groups_avx512(gclis + group_num, gtli, &reader, buf_tmp, 1, 0);
            memcpy(buf + (size_t)group_num * GROUP_SIZE, buf_tmp, sizeof(uint16_t) * leftover);
        }
    }
    else {
        unpack_n_groups_nosign_avx512(gclis, gtli, &reader, buf, group_num, safe_bytes);
        if (leftover) {
            uint16_t buf_tmp[GROUP_SIZE];
            unpack_n_groups_nosign_avx512(gclis + group_num, gtli, &reader, buf_tmp, 1, 0);
            *leftover_signs_num = 0;
            for (uint32_t leftover_id = leftover; leftover_id < GROUP_SIZE; leftover_id++) {
                *leftover_signs_num += !!buf_tmp[leftover_id];
            }
            memcpy(buf + (size_t)group_num * GROUP_SIZE, buf_tmp, sizeof(uint16_t) * leftover);
        }
    }
    bitstream->offset = (uint32_t)(reader.mem - bitstream->mem);
    bitstream->bits_used = reader.bits_used;
    return SvtJxsErrorNone;
}

/* Eight-group inverse bit-transpose using AVX-512 GFNI (exact inverse of pack_groups_gfni).
 * Each qword of `all` holds 16 nibbles (nibble p in bits 4p..4p+3 = {c0[p], c1[p], c2[p], c3[p]},
 * with nibble 15 carrying the 4 sign bits when has_sign is set). Reordering into rows
 * M[k] = {plane(7-k), plane(15-k)} lets a single GF2P8AFFINEQB produce all four uint16_t
 * coefficients in little-endian lane order directly, with signs in bit 15 and gtli shift applied. */
TARGET_GFNI_BMI2 static SVT_ALWAYS_INLINE __m512i unpack_gfni_transpose8(__m512i all, __m512i shuf_hi, __m512i shuf_lo,
                                                                         __m512i low_nibs, __m512i odd_bytes,
                                                                         __m512i unpack_unit) {
    const __m512i h = _mm512_shuffle_epi8(all, shuf_hi);
    const __m512i l = _mm512_shuffle_epi8(all, shuf_lo);
    const __m512i p_even = _mm512_ternarylogic_epi32(_mm512_srli_epi16(l, 4), h, low_nibs, 0xE4);
    const __m512i p_odd = _mm512_ternarylogic_epi32(l, _mm512_slli_epi16(h, 4), low_nibs, 0xE4);
    const __m512i mat = _mm512_ternarylogic_epi32(p_even, p_odd, odd_bytes, 0xD8);
    return _mm512_gf2p8affine_epi64_epi8(unpack_unit, mat, 0);
}

static SVT_ALWAYS_INLINE uint64_t dequant_deadzone_inv_sign_u64(uint64_t out, __m128i sign_mask_neg_128, __m128i gtli_move_128,
                                                                __m128i zero_128) {
    const __m128i v = _mm_cvtsi64_si128((long long)out);
    const __m128i mag = _mm_and_si128(v, sign_mask_neg_128);
    const __mmask8 nz = _mm_test_epi16_mask(mag, mag);
    /* Use bitwise OR (matching Dequant.c deadzone |= gtli_move) rather than ADD so even corrupt
     * streams with gcli > 15 whose lane shift overflows into bit (gtli - 1) stay bit-exact. */
    const __m128i mag_dq = _mm_mask_mov_epi16(mag, nz, _mm_or_si128(mag, gtli_move_128));
    const __mmask8 neg = _mm_movepi16_mask(v);
    return (uint64_t)_mm_cvtsi128_si64(_mm_mask_sub_epi16(mag_dq, neg, zero_128, mag_dq));
}

static SVT_ALWAYS_INLINE void unpack_zero_groups_avx512(uint16_t* dst, uint32_t n_groups, __m512i zero) {
    uint32_t k = 0;
    for (; k + 8u <= n_groups; k += 8u) {
        _mm512_storeu_si512((void*)(dst + (size_t)k * GROUP_SIZE), zero);
    }
    if (k < n_groups) {
        _mm512_mask_storeu_epi64(dst + (size_t)k * GROUP_SIZE, (__mmask8)((1u << (n_groups - k)) - 1u), zero);
    }
}

/* gtli_mode: 0 = compile-time gtli == 0, 1 = compile-time gtli > 0, 2 = runtime gtli. */
TARGET_GFNI_VBMI_BMI2_POPCNT static SVT_ALWAYS_INLINE void unpack_n_groups_avx512_gfni_impl(
    uint8_t* gclis, uint8_t gtli_arg, reader_short_t* r, uint16_t* buf, uint32_t n_groups, uint32_t safe_bytes,
    const int has_sign, const int fuse_dq, const int gtli_mode) {
    const uint8_t gtli = (gtli_mode == 0) ? 0u : gtli_arg;
    const int gtli_nonzero = (gtli_mode == 0) ? 0 : ((gtli_mode == 1) ? 1 : (gtli != 0));
    uint8_t* const base = r->mem;
    uint32_t nib = r->bits_used ? 1u : 0u;
    uint32_t group = 0;
    /* safe_bytes == max(0, bytes_left - 7). A 64-byte load at base + byte_pos stays strictly within
     * bytes_left iff byte_pos + 64 <= safe_bytes + 7, i.e. byte_pos < safe_bytes - 56. */
    const uint32_t vbmi_safe_limit = (safe_bytes >= 57u) ? (safe_bytes - 56u) : 0u;

    const __m512i gtli_vec = _mm512_set1_epi8((char)gtli);
    const __m128i gtli_vec128 = _mm512_castsi512_si128(gtli_vec);
    const __m128i gtli4_shift = _mm_cvtsi32_si128(4 * gtli);
    /* Dual invariant for the fast path: size = gcli - gtli <= 14 (single 64-bit load even on odd
     * nibble alignment) and gcli <= TRUNCATION_MAX (shifting planes left by 4*gtli never reaches
     * sign nibble 15). Both hold iff gcli <= (gtli == 0 ? 14 : 15). */
    const __m512i max_fast_gcli = _mm512_set1_epi8((char)(gtli_nonzero ? TRUNCATION_MAX : 14u));
    const __m512i zero = _mm512_setzero_si512();
    const __m128i zero_128 = _mm_setzero_si128();
    const __m128i one8_128 = _mm_set1_epi8(1);
    const __m128i mask_3f_128 = _mm_set1_epi8(0x3F);
    const __m512i sixty_four = _mm512_set1_epi64(64);
    const __m512i top_nib_mask = _mm512_set1_epi64((long long)0xF000000000000000ULL);
    const __m512i bswap64_mask = _mm512_broadcast_i32x4(_mm_setr_epi8(7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8));
    const __m512i dup_lane_idx = _mm512_set_epi64(0x0707070707070707LL,
                                                  0x0606060606060606LL,
                                                  0x0505050505050505LL,
                                                  0x0404040404040404LL,
                                                  0x0303030303030303LL,
                                                  0x0202020202020202LL,
                                                  0x0101010101010101LL,
                                                  0x0000000000000000LL);
    const __m512i bswap_add = _mm512_broadcast_i32x4(_mm_setr_epi8(7, 6, 5, 4, 3, 2, 1, 0, 7, 6, 5, 4, 3, 2, 1, 0));
    const __m512i shuf_hi = _mm512_broadcast_i32x4(_mm_setr_epi8(3, 3, 2, 2, 1, 1, 0, 0, 11, 11, 10, 10, 9, 9, 8, 8));
    const __m512i shuf_lo = _mm512_broadcast_i32x4(_mm_setr_epi8(7, 7, 6, 6, 5, 5, 4, 4, 15, 15, 14, 14, 13, 13, 12, 12));
    const __m512i low_nibs = _mm512_set1_epi8(0x0F);
    const __m512i odd_bytes = _mm512_set1_epi16((short)0xFF00);
    const __m512i unpack_unit = _mm512_set1_epi64((long long)0x0110022004400880ULL);
    const __m512i sign_mask_neg = _mm512_set1_epi16((short)(~BITSTREAM_MASK_SIGN));
    const __m512i gtli_move_vec = _mm512_set1_epi16((short)((gtli_nonzero && gtli > 0 && gtli <= TRUNCATION_MAX) ? (1u << (gtli - 1)) : 0u));
    const __m128i sign_mask_neg_128 = _mm512_castsi512_si128(sign_mask_neg);
    const __m128i gtli_move_128 = _mm512_castsi512_si128(gtli_move_vec);

    while (group < n_groups) {
        const uint32_t chunk = MIN(n_groups - group, 64u);
        const __mmask64 valid = (chunk >= 64) ? ~(__mmask64)0 : (((__mmask64)1 << chunk) - 1);
        const __m512i g_vec = _mm512_maskz_loadu_epi8(valid, gclis + group);
        __mmask64 todo = _mm512_mask_cmpgt_epu8_mask(valid, g_vec, gtli_vec);
        uint16_t* const dst = buf + (size_t)group * GROUP_SIZE;
        if (!todo) {
            unpack_zero_groups_avx512(dst, chunk, zero);
            group += chunk;
            continue;
        }
        const uint32_t active_cnt = (uint32_t)_mm_popcnt_u64(todo);
        if (_mm512_mask_cmpgt_epu8_mask(valid, g_vec, max_fast_gcli) == 0 &&
            ((nib + active_cnt * (14u + (uint32_t)has_sign)) >> 1) < safe_bytes) {
            const uint8_t* const g_ptr = gclis + group;

            /* Very sparse 64-group chunk (<6 active): zero chunk inline + scalar BMI2 PEXT. */
            if (active_cnt < 6) {
                unpack_zero_groups_avx512(dst, chunk, zero);
                while (todo) {
                    const uint32_t k = svt_first_set_bit(todo);
                    todo &= todo - 1;
                    const uint32_t size = (uint32_t)g_ptr[k] - gtli;
                    uint64_t out;
                    if (has_sign) {
                        uint64_t raw;
                        memcpy(&raw, base + (nib >> 1), sizeof(raw));
                        const uint64_t aligned = SVT_BSWAP64(raw) << ((nib & 1) * 4);
                        const uint64_t signs = unpack_sign_spread[aligned >> 60];
                        const uint64_t planes = (aligned << 4) >> (64 - 4 * size);
                        out = unpack_planes_to_lanes(planes, gtli) | signs;
                        if (fuse_dq) {
                            out = dequant_deadzone_inv_sign_u64(out, sign_mask_neg_128, gtli_move_128, zero_128);
                        }
                    }
                    else {
                        out = unpack_planes_to_lanes(unpack_load_nibbles(base, nib, size), gtli);
                    }
                    memcpy(dst + (size_t)k * GROUP_SIZE, &out, sizeof(out));
                    nib += size + (uint32_t)has_sign;
                }
                group += chunk;
                continue;
            }

            for (uint32_t sub = 0; sub < chunk; sub += 8, todo >>= 8) {
                if (!todo) {
                    unpack_zero_groups_avx512(dst + (size_t)sub * GROUP_SIZE, chunk - sub, zero);
                    break;
                }
                const uint32_t rem = MIN(chunk - sub, 8u);
                const uint8_t m8 = (uint8_t)(todo & 0xFFu);
                if (!m8) {
                    if (rem == 8u) {
                        _mm512_storeu_si512((void*)(dst + (size_t)sub * GROUP_SIZE), zero);
                    }
                    else {
                        _mm512_mask_storeu_epi64(dst + (size_t)sub * GROUP_SIZE, (__mmask8)((1u << rem) - 1u), zero);
                    }
                    continue;
                }
                /* Run 8-group VPERMB/gather + GFNI transpose when at least 2 of 8 groups are active
                 * (writes all rem groups with 0s in inactive lanes, so no prior zeroing needed);
                 * single active group zeros inline and uses scalar BMI2 PEXT. */
                if (_mm_popcnt_u32(m8) >= 2) {
                    const __m128i raw_g = (rem == 8u) ? _mm_loadl_epi64((const __m128i*)(g_ptr + sub))
                                                      : _mm_maskz_loadu_epi8((__mmask16)((1u << rem) - 1u), g_ptr + sub);
                    const __m128i planes8 = gtli_nonzero ? _mm_subs_epu8(raw_g, gtli_vec128) : raw_g;
                    /* 8-byte Hillis-Steele prefix sum in 128-bit XMM (each step <= 15, sum <= 120 < 128). */
                    const __m128i steps8 = has_sign ? _mm_mask_add_epi8(zero_128, (__mmask16)m8, planes8, one8_128) : planes8;
                    __m128i inc8 = _mm_add_epi8(steps8, _mm_slli_si128(steps8, 1));
                    inc8 = _mm_add_epi8(inc8, _mm_slli_si128(inc8, 2));
                    inc8 = _mm_add_epi8(inc8, _mm_slli_si128(inc8, 4));
                    const uint32_t total_nibs = (uint32_t)_mm_extract_epi8(inc8, 7);
                    const __m128i rel_nib8 = _mm_slli_si128(inc8, 1);

                    const uint32_t nib_odd = nib & 1u;
                    const __m128i rel_a8 = _mm_add_epi8(rel_nib8, _mm_set1_epi8((char)nib_odd));
                    const __m128i byte_offs8 = _mm_and_si128(_mm_srli_epi16(rel_a8, 1), mask_3f_128);
                    const __m512i nib_shift = _mm512_cvtepu8_epi64(_mm_slli_epi16(_mm_and_si128(rel_a8, one8_128), 2));
                    const __m512i sizes = _mm512_cvtepu8_epi64(planes8);

                    const uint32_t byte_pos = nib >> 1;
                    __m512i aligned;
                    if (byte_pos < vbmi_safe_limit && total_nibs + nib_odd <= 113u) {
                        /* All 8 groups lie within one 64-byte window: single load + VPERMB replaces
                         * both VPGATHERDQ and the 64-bit byte-swap shuffle. */
                        const __m512i vbuf = _mm512_loadu_si512((const void*)(base + byte_pos));
                        const __m512i perm_idx = _mm512_add_epi8(
                            _mm512_permutexvar_epi8(dup_lane_idx, _mm512_castsi128_si512(byte_offs8)), bswap_add);
                        const __m512i swapped = _mm512_permutexvar_epi8(perm_idx, vbuf);
                        aligned = _mm512_maskz_sllv_epi64((__mmask8)m8, swapped, nib_shift);
                    }
                    else {
                        const __m256i byte_offs32 = _mm256_cvtepu8_epi32(byte_offs8);
                        const __m512i raw = _mm512_mask_i32gather_epi64(zero, (__mmask8)m8, byte_offs32, base + byte_pos, 1);
                        aligned = _mm512_sllv_epi64(_mm512_shuffle_epi8(raw, bswap64_mask), nib_shift);
                    }
                    const __m512i rshift = _mm512_sub_epi64(sixty_four, _mm512_slli_epi64(sizes, 2));

                    __m512i all;
                    if (has_sign) {
                        __m512i planes = _mm512_srlv_epi64(_mm512_slli_epi64(aligned, 4), rshift);
                        if (gtli_nonzero) {
                            planes = _mm512_sll_epi64(planes, gtli4_shift);
                        }
                        all = _mm512_ternarylogic_epi64(planes, aligned, top_nib_mask, 0xF8);
                    }
                    else {
                        __m512i planes = _mm512_srlv_epi64(aligned, rshift);
                        if (gtli_nonzero) {
                            planes = _mm512_sll_epi64(planes, gtli4_shift);
                        }
                        all = planes;
                    }
                    __m512i out = unpack_gfni_transpose8(all, shuf_hi, shuf_lo, low_nibs, odd_bytes, unpack_unit);
                    if (fuse_dq) {
                        const __mmask32 neg = _mm512_movepi16_mask(out);
                        __m512i mag = _mm512_and_si512(out, sign_mask_neg);
                        if (gtli_nonzero) {
                            /* Fast path guarantees gcli <= 15 so bits 0..gtli-1 of mag are 0:
                             * mag + (1 << (gtli - 1)) is bit-exact with mag | (1 << (gtli - 1)). */
                            const __mmask32 nz = _mm512_test_epi16_mask(mag, mag);
                            mag = _mm512_mask_add_epi16(mag, nz, mag, gtli_move_vec);
                        }
                        out = _mm512_mask_sub_epi16(mag, neg, zero, mag);
                    }
                    if (rem == 8u) {
                        _mm512_storeu_si512((void*)(dst + (size_t)sub * GROUP_SIZE), out);
                    }
                    else {
                        _mm512_mask_storeu_epi64(dst + (size_t)sub * GROUP_SIZE, (__mmask8)((1u << rem) - 1u), out);
                    }
                    nib += total_nibs;
                }
                else {
                    if (rem == 8u) {
                        _mm512_storeu_si512((void*)(dst + (size_t)sub * GROUP_SIZE), zero);
                    }
                    else {
                        _mm512_mask_storeu_epi64(dst + (size_t)sub * GROUP_SIZE, (__mmask8)((1u << rem) - 1u), zero);
                    }
                    const uint32_t k = sub + svt_first_set_bit(m8);
                    const uint32_t size = (uint32_t)g_ptr[k] - gtli;
                    uint64_t out;
                    if (has_sign) {
                        uint64_t raw;
                        memcpy(&raw, base + (nib >> 1), sizeof(raw));
                        const uint64_t aligned = SVT_BSWAP64(raw) << ((nib & 1) * 4);
                        const uint64_t signs = unpack_sign_spread[aligned >> 60];
                        const uint64_t planes = (aligned << 4) >> (64 - 4 * size);
                        out = unpack_planes_to_lanes(planes, gtli) | signs;
                        if (fuse_dq) {
                            out = dequant_deadzone_inv_sign_u64(out, sign_mask_neg_128, gtli_move_128, zero_128);
                        }
                    }
                    else {
                        out = unpack_planes_to_lanes(unpack_load_nibbles(base, nib, size), gtli);
                    }
                    memcpy(dst + (size_t)k * GROUP_SIZE, &out, sizeof(out));
                    nib += size + (uint32_t)has_sign;
                }
            }
            group += chunk;
            continue;
        }
        unpack_zero_groups_avx512(dst, chunk, zero);
        while (todo) {
            const uint32_t k = svt_first_set_bit(todo);
            const uint32_t size = (uint32_t)gclis[group + k] - gtli;
            if (size > TRUNCATION_MAX || ((nib + (uint32_t)has_sign) >> 1) >= safe_bytes) {
                group += k;
                goto tail;
            }
            uint64_t out;
            if (has_sign) {
                uint64_t raw;
                memcpy(&raw, base + (nib >> 1), sizeof(raw));
                const uint64_t aligned = SVT_BSWAP64(raw) << ((nib & 1) * 4);
                const uint64_t signs = unpack_sign_spread[aligned >> 60];
                const uint64_t planes = ((nib & 1) && size == TRUNCATION_MAX) ? unpack_load_nibbles(base, nib + 1, TRUNCATION_MAX)
                                                                              : ((aligned << 4) >> (64 - 4 * size));
                out = unpack_planes_to_lanes(planes, gtli) | signs;
                if (fuse_dq) {
                    out = dequant_deadzone_inv_sign_u64(out, sign_mask_neg_128, gtli_move_128, zero_128);
                }
            }
            else {
                out = unpack_planes_to_lanes(unpack_load_nibbles(base, nib, size), gtli);
            }
            memcpy(buf + (size_t)(group + k) * GROUP_SIZE, &out, sizeof(out));
            nib += size + (uint32_t)has_sign;
            todo &= todo - 1;
        }
        group += chunk;
    }

tail:
    r->mem = base + (nib >> 1);
    r->bits_used = (uint8_t)((nib & 1) * 4);
    buf += (size_t)group * GROUP_SIZE;

    for (; group < n_groups; group++) {
        const int32_t size = (int32_t)gclis[group] - (int32_t)gtli;
        if (size > 0) {
            uint64_t signs = 0;
            if (has_sign) {
                signs = unpack_sign_spread[read_4_bits_align4_fast(r)];
            }
            const int32_t read_planes = (size > TRUNCATION_MAX) ? TRUNCATION_MAX : size;
            uint64_t acc = 0;
            for (int32_t i = 0; i < read_planes; i++) {
                acc = (acc << 4) | read_4_bits_align4_fast(r);
            }
            uint64_t out = unpack_planes_to_lanes(acc, gtli) | signs;
            if (fuse_dq) {
                out = dequant_deadzone_inv_sign_u64(out, sign_mask_neg_128, gtli_move_128, zero_128);
            }
            memcpy(buf, &out, sizeof(out));
        }
        else {
            const uint64_t z = 0;
            memcpy(buf, &z, sizeof(z));
        }
        buf += GROUP_SIZE;
    }
}

TARGET_GFNI_VBMI_BMI2_POPCNT static void unpack_n_groups_avx512_gfni(uint8_t* gclis, uint8_t gtli, reader_short_t* r,
                                                                     uint16_t* buf, uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_avx512_gfni_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 1, 0, 2);
}

TARGET_GFNI_VBMI_BMI2_POPCNT static void unpack_n_groups_nosign_avx512_gfni(uint8_t* gclis, uint8_t gtli, reader_short_t* r,
                                                                            uint16_t* buf, uint32_t n_groups,
                                                                            uint32_t safe_bytes) {
    unpack_n_groups_avx512_gfni_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 0, 0, 2);
}

TARGET_GFNI_VBMI_BMI2_POPCNT static void unpack_n_groups_dq_gtli_avx512_gfni(uint8_t* gclis, uint8_t gtli, reader_short_t* r,
                                                                             uint16_t* buf, uint32_t n_groups,
                                                                             uint32_t safe_bytes) {
    unpack_n_groups_avx512_gfni_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 1, 1, 1);
}

TARGET_GFNI_VBMI_BMI2_POPCNT static void unpack_n_groups_dq_gtli0_avx512_gfni(uint8_t* gclis, reader_short_t* r, uint16_t* buf,
                                                                              uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_avx512_gfni_impl(gclis, 0, r, buf, n_groups, safe_bytes, 1, 1, 0);
}

SvtJxsErrorType_t unpack_data_dequant_inv_sign_avx512_gfni(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                           uint8_t* gclis, uint32_t group_size, uint8_t gtli,
                                                           int32_t* precinct_bits_left) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    assert((bitstream->bits_used == 0) || (bitstream->bits_used == 4));
    const uint32_t group_num = w / GROUP_SIZE;
    const uint32_t leftover = w % GROUP_SIZE;
    const uint32_t total_groups = group_num + (leftover != 0);
    const uint32_t safe_bytes = unpack_safe_byte_count(bitstream->size > bitstream->offset ? bitstream->size - bitstream->offset
                                                                                           : 0);
    const uint64_t nib_sum = unpack_budget_nibbles_avx512(gclis, total_groups, gtli, 1);
    if (*precinct_bits_left < 0 || nib_sum * 4 > (uint64_t)*precinct_bits_left) {
        return SvtJxsErrorDecoderInvalidBitstream;
    }
    *precinct_bits_left -= (int32_t)(nib_sum * 4);
    if (nib_sum == 0) {
        memset(buf, 0, (size_t)w * sizeof(uint16_t));
        return SvtJxsErrorNone;
    }

    reader_short_t reader;
    reader.mem = (uint8_t*)(bitstream->mem) + bitstream->offset;
    reader.bits_used = bitstream->bits_used;
    if (gtli) {
        unpack_n_groups_dq_gtli_avx512_gfni(gclis, gtli, &reader, buf, group_num, safe_bytes);
        if (leftover) {
            uint16_t buf_tmp[GROUP_SIZE];
            unpack_n_groups_dq_gtli_avx512_gfni(gclis + group_num, gtli, &reader, buf_tmp, 1, 0);
            memcpy(buf + (size_t)group_num * GROUP_SIZE, buf_tmp, sizeof(uint16_t) * leftover);
        }
    }
    else {
        unpack_n_groups_dq_gtli0_avx512_gfni(gclis, &reader, buf, group_num, safe_bytes);
        if (leftover) {
            uint16_t buf_tmp[GROUP_SIZE];
            unpack_n_groups_dq_gtli0_avx512_gfni(gclis + group_num, &reader, buf_tmp, 1, 0);
            memcpy(buf + (size_t)group_num * GROUP_SIZE, buf_tmp, sizeof(uint16_t) * leftover);
        }
    }
    bitstream->offset = (uint32_t)(reader.mem - bitstream->mem);
    bitstream->bits_used = reader.bits_used;
    return SvtJxsErrorNone;
}

SvtJxsErrorType_t unpack_data_avx512_gfni(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                          uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                          int32_t* precinct_bits_left) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    assert((bitstream->bits_used == 0) || (bitstream->bits_used == 4));
    const uint32_t group_num = w / GROUP_SIZE;
    const uint32_t leftover = w % GROUP_SIZE;
    const uint32_t total_groups = group_num + (leftover != 0);
    const uint32_t safe_bytes = unpack_safe_byte_count(bitstream->size > bitstream->offset ? bitstream->size - bitstream->offset
                                                                                           : 0);
    const uint64_t nib_sum = (sign_flag == 0) ? unpack_budget_nibbles_avx512(gclis, total_groups, gtli, 1)
                                              : unpack_budget_nibbles_avx512(gclis, total_groups, gtli, 0);
    if (*precinct_bits_left < 0 || nib_sum * 4 > (uint64_t)*precinct_bits_left) {
        return SvtJxsErrorDecoderInvalidBitstream;
    }
    *precinct_bits_left -= (int32_t)(nib_sum * 4);
    if (nib_sum == 0) {
        memset(buf, 0, (size_t)w * sizeof(uint16_t));
        if (sign_flag != 0 && leftover) {
            *leftover_signs_num = 0;
        }
        return SvtJxsErrorNone;
    }

    reader_short_t reader;
    reader.mem = (uint8_t*)(bitstream->mem) + bitstream->offset;
    reader.bits_used = bitstream->bits_used;
    if (sign_flag == 0) {
        unpack_n_groups_avx512_gfni(gclis, gtli, &reader, buf, group_num, safe_bytes);
        if (leftover) {
            uint16_t buf_tmp[GROUP_SIZE];
            unpack_n_groups_avx512(gclis + group_num, gtli, &reader, buf_tmp, 1, 0);
            memcpy(buf + (size_t)group_num * GROUP_SIZE, buf_tmp, sizeof(uint16_t) * leftover);
        }
    }
    else {
        unpack_n_groups_nosign_avx512_gfni(gclis, gtli, &reader, buf, group_num, safe_bytes);
        if (leftover) {
            uint16_t buf_tmp[GROUP_SIZE];
            unpack_n_groups_nosign_avx512(gclis + group_num, gtli, &reader, buf_tmp, 1, 0);
            *leftover_signs_num = 0;
            for (uint32_t leftover_id = leftover; leftover_id < GROUP_SIZE; leftover_id++) {
                *leftover_signs_num += !!buf_tmp[leftover_id];
            }
            memcpy(buf + (size_t)group_num * GROUP_SIZE, buf_tmp, sizeof(uint16_t) * leftover);
        }
    }
    bitstream->offset = (uint32_t)(reader.mem - bitstream->mem);
    bitstream->bits_used = reader.bits_used;
    return SvtJxsErrorNone;
}

/* The same run of GCLI unary codes as unpack_gclis_unary_run_avx2, a 64-bit window at a time.
 *
 * In the inverted window every set bit ends one code. VPCOMPRESSB with the window as the mask packs
 * the lane numbers of the set bits, from the lowest bit up; the lane numbers are stored as distances
 * from the top of the window, so the packed bytes are where the codes end, last code first. One byte
 * permute puts them in stream order, a second one shifts them by a lane, and the difference of the
 * two is the length of every code, which is its value plus one.
 *
 * The cost of a window does not depend on how many codes it holds, so all of them are taken, up to
 * sixty-four, and a masked store writes exactly as many as are decoded: the run can go on to the end
 * of the line. What is left is only the last bytes before byte_limit. A window without any code end,
 * or a code longer than thirty-two bits, is a corrupt stream, as for the scalar reader. */
TARGET_AVX512_VBMI2 uint32_t unpack_gclis_unary_run_avx512_vbmi2(const uint8_t* mem, uint32_t* bit_pos, uint32_t byte_limit,
                                                                 uint8_t* out, uint32_t count, int8_t gtli, int32_t* error) {
    // clang-format off
    /* lane i: 63 - i, the distance of bit i from the top of the window */
    const __m512i from_top = _mm512_set_epi8(0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                                             16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
                                             32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
                                             48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63);
    /* lane i: i */
    const __m512i lane = _mm512_set_epi8(63, 62, 61, 60, 59, 58, 57, 56, 55, 54, 53, 52, 51, 50, 49, 48,
                                         47, 46, 45, 44, 43, 42, 41, 40, 39, 38, 37, 36, 35, 34, 33, 32,
                                         31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16,
                                         15, 14, 13, 12, 11, 10, 9,  8,  7,  6,  5,  4,  3,  2,  1,  0);
    // clang-format on
    const __m512i minus_one = _mm512_set1_epi8(-1);
    const __m512i max_length = _mm512_set1_epi8(32);
    const __m512i value_offset = _mm512_set1_epi8((char)(gtli - 1));
    uint32_t pos = *bit_pos;
    uint32_t done = 0;
    int32_t err = 0;
    while (done < count && (pos >> 3) + 8 <= byte_limit) {
        uint64_t word;
        memcpy(&word, mem + (pos >> 3), sizeof(word));
        const uint64_t w = ~SVT_BSWAP64(word) << (pos & 7);
        const uint32_t n = (uint32_t)_mm_popcnt_u64(w);
        if (!n) {
            err = 1;
            break;
        }
        const uint32_t m = MIN(n, count - done);
        /* the end of code k, as a distance from the top: lane n - 1 - k of the packed bytes */
        const __m512i packed = _mm512_maskz_compress_epi8(w, from_top);
        const __m512i end = _mm512_permutexvar_epi8(_mm512_sub_epi8(_mm512_set1_epi8((char)(n - 1)), lane), packed);
        /* the end of code k - 1 (lane n - k of packed), and -1 before the first code; runs in parallel with end */
        const __m512i end_prev = _mm512_mask_permutexvar_epi8(
            minus_one, ~(__mmask64)1, _mm512_sub_epi8(_mm512_set1_epi8((char)n), lane), packed);
        const __m512i length = _mm512_sub_epi8(end, end_prev);
        const __mmask64 keep = _bzhi_u64(~0ULL, m);
        /* a code longer than thirty-two bits is a corrupt stream, as for the scalar reader */
        err |= _mm512_mask_cmpgt_epi8_mask(keep, length, max_length) != 0;
        _mm512_mask_storeu_epi8(out + done, keep, _mm512_add_epi8(length, value_offset));
        pos += 64 - svt_first_set_bit(m == n ? w : _pdep_u64((uint64_t)1 << (n - m), w));
        done += m;
    }
    *bit_pos = pos;
    *error = err;
    return done;
}

/* See unpack_raw_gclis_bytes_avx2(). The bytes left after the last full vector are loaded and
 * stored under a mask, so nothing outside the line is touched. */
void unpack_raw_gclis_bytes_avx512(const uint8_t* mem, uint8_t* gclis, uint32_t bytes) {
    const __m512i low_nibble = _mm512_set1_epi16(0x0F);
    uint32_t i = 0;
    for (; i + 32 <= bytes; i += 32) {
        const __m512i v = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i*)(mem + i)));
        const __m512i out = _mm512_or_si512(_mm512_srli_epi16(v, 4), _mm512_slli_epi16(_mm512_and_si512(v, low_nibble), 8));
        _mm512_storeu_si512((__m512i*)(gclis + 2 * i), out);
    }
    if (i < bytes) {
        const uint32_t rest = bytes - i;
        const __m512i v = _mm512_cvtepu8_epi16(_mm256_maskz_loadu_epi8((__mmask32)((1ULL << rest) - 1), mem + i));
        const __m512i out = _mm512_or_si512(_mm512_srli_epi16(v, 4), _mm512_slli_epi16(_mm512_and_si512(v, low_nibble), 8));
        _mm512_mask_storeu_epi8(gclis + 2 * i, (__mmask64)((1ULL << (2 * rest)) - 1), out);
    }
}

/* Branchless backward scatter of 8-byte significance groups using AVX-512 VPEXPANDQ.
 * Each significance group is 8 bytes (SIGNIFICANCE_GROUP_SIZE), one quadword at any byte offset:
 * the GCLIs of a line can start at any byte, so they are addressed as bytes. Walking down
 * 8 groups at a time preserves src_q <= g, so expandloadu reads before storeu writes. */
void unpack_gclis_sig_scatter_avx512(uint8_t* gclis, const uint8_t* significances, uint32_t group_num, uint32_t src_bytes,
                                     uint8_t gtli) {
    const __m512i gtli_vec = _mm512_set1_epi8((char)gtli);
    const __m128i zero128 = _mm_setzero_si128();
    uint32_t src_q = src_bytes >> 3;
    uint32_t g = group_num;

    while (g >= 8) {
        g -= 8;
        if (src_q == g + 8) {
            return;
        }
        const __m128i sig8 = _mm_loadl_epi64((const __m128i*)(significances + g));
        const __mmask8 sig_mask = (__mmask8)(_mm_cmpeq_epi8_mask(sig8, zero128) & 0xFF);
        const uint32_t k = (uint32_t)_mm_popcnt_u32(sig_mask);
        src_q -= k;
        const __m512i expanded = _mm512_mask_expandloadu_epi64(
            gtli_vec, sig_mask, gclis + (size_t)src_q * SIGNIFICANCE_GROUP_SIZE);
        _mm512_storeu_si512((__m512i*)(gclis + (size_t)g * SIGNIFICANCE_GROUP_SIZE), expanded);
    }
    if (g > 0 && src_q != g) {
        const __mmask8 valid = (__mmask8)((1u << g) - 1);
        const __m128i sig_rem = _mm_maskz_loadu_epi8((__mmask16)valid, significances);
        const __mmask8 sig_mask = (__mmask8)(_mm_mask_cmpeq_epi8_mask((__mmask16)valid, sig_rem, zero128) & valid);
        const uint32_t k = (uint32_t)_mm_popcnt_u32(sig_mask);
        src_q -= k;
        const __m512i expanded = _mm512_mask_expandloadu_epi64(
            gtli_vec, sig_mask, gclis + (size_t)src_q * SIGNIFICANCE_GROUP_SIZE);
        _mm512_mask_storeu_epi64(gclis, valid, expanded);
    }
}

static INLINE uint32_t unpack_bitrev32(uint32_t x) {
    x = ((x & 0x55555555u) << 1) | ((x >> 1) & 0x55555555u);
    x = ((x & 0x33333333u) << 2) | ((x >> 2) & 0x33333333u);
    x = ((x & 0x0F0F0F0Fu) << 4) | ((x >> 4) & 0x0F0F0F0Fu);
    return (x << 24) | ((x & 0x0000FF00u) << 8) | ((x >> 8) & 0x0000FF00u) | (x >> 24);
}

/* The signs of the coefficients buf[0] to buf[31] that valid selects (all thirty-two, or the first ones of
 * the last step of a line), from the stream at *offset and *bits_used. Reversing the k read sign bits in
 * GPR lets PDEP deposit them directly onto the natural-order non-zero mask without any VPERMW lane shuffles.
 * When fuse_dq != 0, applies deadzone dequantization (when has_gtli != 0) and sign-magnitude to two's
 * complement conversion in the same pass.
 *
 * Returns 1 if the signs need more bits than *bits_left; the stream is not read and *bits_left is not
 * changed then. */
TARGET_BMI2_POPCNT static SVT_ALWAYS_INLINE int32_t unpack_sign_32_avx512_impl(
    const uint8_t* mem, uint32_t size, uint32_t* offset, uint32_t* bits_used, uint16_t* buf, __mmask32 valid,
    int32_t* bits_left, __m512i gtli_move_vec, const int fuse_dq, const int has_gtli) {
    const __m512i zero = _mm512_setzero_si512();
    const __m512i v = _mm512_maskz_loadu_epi16(valid, buf);
    const __mmask32 nz = _mm512_cmpneq_epi16_mask(v, zero);
    if (nz == 0) {
        return 0;
    }

    const uint32_t k = (uint32_t)_mm_popcnt_u32((uint32_t)nz);
    if (*bits_left < (int32_t)k) {
        return 1;
    }
    *bits_left -= (int32_t)k;
    const uint32_t raw_bits = unpack_read_sign_bits(mem, size, offset, bits_used, k);
    /* Bit j (0..31) of signs is the stream sign bit for buf[j]. k is in [1..32], so (32 - k) < 32. */
    const __mmask32 signs = (__mmask32)_pdep_u32(unpack_bitrev32(raw_bits) >> (32u - k), (uint32_t)nz);

    __m512i out;
    if (fuse_dq) {
        const __m512i sign_mask_neg = _mm512_set1_epi16((short)(~BITSTREAM_MASK_SIGN));
        __m512i mag = _mm512_and_si512(v, sign_mask_neg);
        if (has_gtli) {
            const __mmask32 nz_mag = _mm512_test_epi16_mask(mag, mag);
            mag = _mm512_mask_mov_epi16(mag, nz_mag, _mm512_or_si512(mag, gtli_move_vec));
        }
        const __mmask32 neg = signs | _mm512_movepi16_mask(v);
        out = _mm512_mask_sub_epi16(mag, neg, zero, mag);
    }
    else {
        out = _mm512_mask_mov_epi16(v, signs, _mm512_or_si512(v, _mm512_set1_epi16((int16_t)BITSTREAM_MASK_SIGN)));
    }
    _mm512_mask_storeu_epi16(buf, valid, out);
    return 0;
}

TARGET_BMI2_POPCNT static SVT_ALWAYS_INLINE SvtJxsErrorType_t unpack_sign_avx512_impl(
    bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint32_t group_size, uint8_t gtli, uint8_t leftover_signs_num,
    int32_t* precinct_bits_left, const int fuse_dq, const int has_gtli) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    uint32_t offset = bitstream->offset;
    uint32_t bits_used = bitstream->bits_used;
    int32_t bits_left = *precinct_bits_left;
    int32_t short_of_bits = 0;
    const __m512i gtli_move_vec =
        (fuse_dq && has_gtli) ? _mm512_set1_epi16((short)((gtli > 0 && gtli <= TRUNCATION_MAX) ? (1u << (gtli - 1)) : 0u))
                              : _mm512_setzero_si512();

    uint32_t i = 0;
    for (; i + 32 <= w && !short_of_bits; i += 32) {
        short_of_bits = unpack_sign_32_avx512_impl(bitstream->mem,
                                                   bitstream->size,
                                                   &offset,
                                                   &bits_used,
                                                   buf + i,
                                                   (__mmask32)0xFFFFFFFFu,
                                                   &bits_left,
                                                   gtli_move_vec,
                                                   fuse_dq,
                                                   has_gtli);
    }
    if (i < w && !short_of_bits) {
        short_of_bits = unpack_sign_32_avx512_impl(bitstream->mem,
                                                   bitstream->size,
                                                   &offset,
                                                   &bits_used,
                                                   buf + i,
                                                   (__mmask32)((1u << (w - i)) - 1u),
                                                   &bits_left,
                                                   gtli_move_vec,
                                                   fuse_dq,
                                                   has_gtli);
    }
    bitstream->offset = offset;
    bitstream->bits_used = bits_used;
    *precinct_bits_left = bits_left;
    if (short_of_bits) {
        return SvtJxsErrorDecoderInvalidBitstream;
    }

    if (leftover_signs_num && (w % GROUP_SIZE)) {
        *precinct_bits_left -= leftover_signs_num;
        if (*precinct_bits_left < 0) {
            return SvtJxsErrorDecoderInvalidBitstream;
        }
        bitstream_reader_skip_bits(bitstream, leftover_signs_num);
    }
    return SvtJxsErrorNone;
}

/* Same result as unpack_sign_avx2_bmi2, and the same error on a corrupt stream. The last step of a line that
 * does not end on a multiple of thirty-two takes a masked load and store, instead of a copy. */
TARGET_BMI2_POPCNT SvtJxsErrorType_t unpack_sign_avx512(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                        uint32_t group_size, uint8_t leftover_signs_num,
                                                        int32_t* precinct_bits_left) {
    return unpack_sign_avx512_impl(bitstream, buf, w, group_size, 0, leftover_signs_num, precinct_bits_left, 0, 0);
}

TARGET_BMI2_POPCNT SvtJxsErrorType_t unpack_sign_dequant_inv_sign_avx512(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                                         uint32_t group_size, uint8_t gtli,
                                                                         uint8_t leftover_signs_num,
                                                                         int32_t* precinct_bits_left) {
    if (gtli) {
        return unpack_sign_avx512_impl(bitstream, buf, w, group_size, gtli, leftover_signs_num, precinct_bits_left, 1, 1);
    }
    return unpack_sign_avx512_impl(bitstream, buf, w, group_size, 0, leftover_signs_num, precinct_bits_left, 1, 0);
}
