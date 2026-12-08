/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "UnPack_avx2.h"
#include "unpack_common.h"
#include "SvtUtility.h"
#include "EncDec.h" /* TRUNCATION_MAX: the single load holds fifteen planes at most */

/* Shared walk for unpack_n_groups/unpack_n_groups_nosign: the two differ only in
 * whether a sign nibble is read alongside the planes. has_sign is a parameter
 * rather than two separate bodies, but both call sites below pass a compile-time
 * constant (0 or 1), so the compiler specializes this into the same two variants
 * that used to be written out by hand, with no runtime branch inside either loop -
 * the same reasoning pack_groups_masked's emit_signs parameter already relies on, on
 * the encoder side (see pack_group_helper.h). */
static INLINE void unpack_n_groups_impl(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                                        uint32_t safe_bytes, const int has_sign) {
    uint8_t* const base = r->mem;
    uint32_t nib = r->bits_used ? 1u : 0u;
    uint32_t group = 0;

    /* The vast majority of groups are empty: about eighty-seven per cent on
     * 1080p at 4 bits per pixel. Each of them used to cost a GCLI load, a
     * compare, a poorly predicted branch and a store of eight zeroes. Now the
     * output is zeroed in one pass and the walk follows the bits of a non-empty
     * mask, so an empty group costs nothing and the per-group branch is gone.
     *
     * The mask comes from a saturating subtract: subs_epu8 yields zero exactly
     * where GCLI does not exceed the truncation level. Testing that result for
     * equality with zero and inverting the mask is therefore an exact unsigned
     * comparison, which a signed compare against zero would not be: a corrupt
     * stream can put any byte value into GCLI, and AVX-512 tests it unsigned. */
    memset(buf, 0, (size_t)n_groups * GROUP_SIZE * sizeof(uint16_t));

    /* Fast path: a group's position in the stream comes from adding up lengths
     * rather than from finishing the previous group, so the group loads are
     * independent of each other. */
    const __m256i gtli_vec = _mm256_set1_epi8((char)gtli);
    const __m256i zero = _mm256_setzero_si256();
    while (group < n_groups) {
        const uint32_t chunk = MIN(n_groups - group, 32u);
        __m256i gcli_vec;
        if (chunk >= 32) {
            gcli_vec = _mm256_loadu_si256((const __m256i*)(gclis + group));
        }
        else {
            uint8_t padded[32] = {0};
            memcpy(padded, gclis + group, chunk);
            gcli_vec = _mm256_loadu_si256((const __m256i*)padded);
        }
        uint64_t todo = (uint32_t)~_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_subs_epu8(gcli_vec, gtli_vec), zero));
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
            uint64_t out = unpack_planes_to_lanes_sse(unpack_load_nibbles(base, nib + (uint32_t)has_sign, size), gtli);
            if (has_sign) {
                out |= unpack_sign_spread[unpack_one_nibble(base, nib)];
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

    /* End of the line is read sequentially so the load never runs past the data.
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
            const uint64_t out = unpack_planes_to_lanes_sse(acc, gtli) | signs;
            memcpy(buf, &out, sizeof(out));
        }
        buf += GROUP_SIZE;
    }
}

void unpack_n_groups(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 1);
}

void unpack_n_groups_nosign(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                            uint32_t safe_bytes) {
    unpack_n_groups_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 0);
}

/* Same as unpack_n_groups_impl, but the plane spread is PEXT (unpack_planes_to_lanes_pext)
 * instead of the nibble-split-and-movemask sequence - see that function's comment.
 * Needs BMI2 and POPCNT; callers must gate on CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT. */
#define UNPACK_BMI2_INLINE static SVT_ALWAYS_INLINE

TARGET_BMI2 UNPACK_BMI2_INLINE uint64_t unpack_one_fast_bmi2(const uint8_t* base, uint32_t nib, uint32_t size, uint8_t gtli,
                                                             const int has_sign) {
    if (has_sign) {
        uint64_t raw;
        memcpy(&raw, base + (nib >> 1), sizeof(raw));
        const uint64_t aligned = SVT_BSWAP64(raw) << ((nib & 1u) * 4u);
        const uint64_t signs = unpack_sign_spread[aligned >> 60];
        const uint64_t planes = (aligned << 4) >> (64u - 4u * size);
        return unpack_planes_to_lanes_pext(planes, gtli) | signs;
    }
    return unpack_planes_to_lanes_pext(unpack_load_nibbles(base, nib, size), gtli);
}

TARGET_BMI2_POPCNT UNPACK_BMI2_INLINE void unpack_n_groups_bmi2_impl(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf,
                                                                     uint32_t n_groups, uint32_t safe_bytes, const int has_sign) {
    uint8_t* const base = r->mem;
    uint32_t nib = r->bits_used ? 1u : 0u;
    uint32_t group = 0;

    memset(buf, 0, (size_t)n_groups * GROUP_SIZE * sizeof(uint16_t));

    const __m256i gtli_vec = _mm256_set1_epi8((char)gtli);
    const __m256i max14_plus_gtli = _mm256_set1_epi8((char)(14u + gtli));
    const __m256i zero = _mm256_setzero_si256();

    /* Process 32-group chunks; for the final partial chunk when n_groups >= 32, use an
     * overlapping 32-byte load shifted right so we avoid stack-copy STLF stalls. */
    while (group < n_groups) {
        const uint32_t rem = n_groups - group;
        if (rem < 32 && n_groups < 32) {
            /* Small band (< 32 groups): direct scalar scan avoids padded[32] STLF stall. */
            for (uint32_t k = 0; k < rem; k++) {
                const uint32_t g = gclis[group + k];
                if (g <= gtli) {
                    continue;
                }
                const uint32_t size = g - gtli;
                if (size > TRUNCATION_MAX || ((nib + (uint32_t)has_sign) >> 1) >= safe_bytes) {
                    group += k;
                    goto tail;
                }
                uint64_t out;
                if (size <= 14 && ((nib + size + (uint32_t)has_sign) >> 1) < safe_bytes) {
                    out = unpack_one_fast_bmi2(base, nib, size, gtli, has_sign);
                }
                else {
                    out = unpack_planes_to_lanes_pext(unpack_load_nibbles(base, nib + (uint32_t)has_sign, size), gtli);
                    if (has_sign) {
                        out |= unpack_sign_spread[unpack_one_nibble(base, nib)];
                    }
                }
                memcpy(buf + (size_t)(group + k) * GROUP_SIZE, &out, sizeof(out));
                nib += size + (uint32_t)has_sign;
            }
            group = n_groups;
            break;
        }

        /* When n_groups >= 32, a trailing partial chunk (rem < 32) can safely load 32 bytes ending
         * at gclis + n_groups (starting at group - shift_off >= 0) and right-shift the resulting
         * 32-bit mask by shift_off so lane 0 aligns with gclis[group]. This avoids copying into a
         * stack padded[32] buffer and the resulting store-to-load forwarding stall. */
        const uint32_t chunk = (rem >= 32) ? 32u : rem;
        const uint32_t shift_off = 32u - chunk;
        const __m256i gcli_vec = _mm256_loadu_si256((const __m256i*)(gclis + group - shift_off));
        uint32_t todo = (~(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_subs_epu8(gcli_vec, gtli_vec), zero))) >>
                        shift_off;
        if (!todo) {
            group += chunk;
            continue;
        }
        /* Fast chunk path: when every group in this chunk has size <= 14 (gcli <= gtli + 14)
         * and the worst-case nibble span fits inside safe_bytes, the inner loop needs no
         * per-group bounds check, no size > 15 check, and no (nib&1 && size==15) branch. */
        const uint32_t active_cnt = (uint32_t)_mm_popcnt_u32(todo);
        const __m256i over14 = _mm256_subs_epu8(gcli_vec, max14_plus_gtli);
        const uint32_t over14_mask = (~(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(over14, zero))) >> shift_off;
        if (over14_mask == 0 && ((nib + active_cnt * (14u + (uint32_t)has_sign)) >> 1) < safe_bytes) {
            uint16_t* const dst = buf + (size_t)group * GROUP_SIZE;
            const uint8_t* const g_ptr = gclis + group;
            const uint32_t valid = (chunk >= 32) ? ~0u : ((1u << chunk) - 1u);
            if (gtli == 0 && todo == valid) {
                for (uint32_t k = 0; k < chunk; k++) {
                    const uint32_t size = g_ptr[k];
                    const uint64_t out = unpack_one_fast_bmi2(base, nib, size, 0, has_sign);
                    memcpy(dst + (size_t)k * GROUP_SIZE, &out, sizeof(out));
                    nib += size + (uint32_t)has_sign;
                }
            }
            else {
                while (todo) {
                    const uint32_t k = svt_first_set_bit(todo);
                    todo &= todo - 1;
                    const uint32_t size = (uint32_t)g_ptr[k] - gtli;
                    const uint64_t out = unpack_one_fast_bmi2(base, nib, size, gtli, has_sign);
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
            if (size > TRUNCATION_MAX || ((nib + (uint32_t)has_sign) >> 1) >= safe_bytes) {
                group += k;
                goto tail;
            }
            uint64_t out = unpack_planes_to_lanes_pext(unpack_load_nibbles(base, nib + (uint32_t)has_sign, size), gtli);
            if (has_sign) {
                out |= unpack_sign_spread[unpack_one_nibble(base, nib)];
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
            const uint64_t out = unpack_planes_to_lanes_pext(acc, gtli) | signs;
            memcpy(buf, &out, sizeof(out));
        }
        buf += GROUP_SIZE;
    }
}

TARGET_BMI2_POPCNT static void unpack_n_groups_sign_bmi2_work(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf,
                                                              uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_bmi2_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 1);
}

TARGET_BMI2_POPCNT static void unpack_n_groups_nosign_bmi2_work(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf,
                                                                uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_bmi2_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 0);
}

/* No TARGET_BMI2_POPCNT here: neither public wrapper touches BMI2/POPCNT intrinsics directly;
 * each delegates to its TARGET_BMI2_POPCNT static worker so the header declaration and definition
 * keep matching attributes while GCC specializes has_sign at compile time. */
void unpack_n_groups_bmi2(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                          uint32_t safe_bytes) {
    unpack_n_groups_sign_bmi2_work(gclis, gtli, r, buf, n_groups, safe_bytes);
}

void unpack_n_groups_nosign_bmi2(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                                 uint32_t safe_bytes) {
    unpack_n_groups_nosign_bmi2_work(gclis, gtli, r, buf, n_groups, safe_bytes);
}

SvtJxsErrorType_t unpack_data_avx2_bmi2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                        uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                        int32_t* precinct_bits_left) {
    return unpack_data_common(bitstream,
                              buf,
                              w,
                              gclis,
                              group_size,
                              gtli,
                              sign_flag,
                              leftover_signs_num,
                              precinct_bits_left,
                              unpack_n_groups_sign_bmi2_work,
                              unpack_n_groups_nosign_bmi2_work);
}

SvtJxsErrorType_t unpack_data_dequant_inv_sign_avx2_bmi2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                         uint8_t* gclis, uint32_t group_size, uint8_t gtli,
                                                         int32_t* precinct_bits_left) {
    uint8_t dummy_leftover = 0;
    const int32_t bits_before = *precinct_bits_left;
    const SvtJxsErrorType_t ret = unpack_data_common(bitstream,
                                                     buf,
                                                     w,
                                                     gclis,
                                                     group_size,
                                                     gtli,
                                                     0,
                                                     &dummy_leftover,
                                                     precinct_bits_left,
                                                     unpack_n_groups_sign_bmi2_work,
                                                     unpack_n_groups_nosign_bmi2_work);
    if (ret == SvtJxsErrorNone && *precinct_bits_left != bits_before) {
        /* If *precinct_bits_left == bits_before, every group was empty and buf is already all zero,
         * so dequantization + sign conversion is a no-op and can be skipped. Otherwise keep PEXT
         * GPR-only during unpack (avoiding per-group SSE domain crossings) and sweep buf with
         * 16-wide AVX2 dequant + inv_sign immediately while it is still L1D-hot. */
        const __m256i sign_mask_neg = _mm256_set1_epi16((short)(~BITSTREAM_MASK_SIGN));
        if (gtli == 0) {
            uint32_t i = 0;
            for (; i + 16 <= w; i += 16) {
                const __m256i v = _mm256_loadu_si256((const __m256i*)(buf + i));
                const __m256i mag = _mm256_and_si256(v, sign_mask_neg);
                const __m256i sm = _mm256_srai_epi16(v, 15);
                _mm256_storeu_si256((__m256i*)(buf + i), _mm256_sub_epi16(_mm256_xor_si256(mag, sm), sm));
            }
            for (; i < w; i++) {
                const uint16_t val = buf[i];
                buf[i] = (uint16_t)((val & BITSTREAM_MASK_SIGN) ? -(val & ~BITSTREAM_MASK_SIGN) : val);
            }
        }
        else {
            const uint16_t gtli_move = (uint16_t)((gtli > 0 && gtli <= TRUNCATION_MAX) ? (1u << (gtli - 1)) : 0u);
            const __m256i gtli_move_vec = _mm256_set1_epi16((short)gtli_move);
            const __m256i zero = _mm256_setzero_si256();
            uint32_t i = 0;
            for (; i + 16 <= w; i += 16) {
                const __m256i v = _mm256_loadu_si256((const __m256i*)(buf + i));
                __m256i mag = _mm256_and_si256(v, sign_mask_neg);
                const __m256i is_zero = _mm256_cmpeq_epi16(mag, zero);
                mag = _mm256_or_si256(mag, _mm256_andnot_si256(is_zero, gtli_move_vec));
                const __m256i sm = _mm256_srai_epi16(v, 15);
                _mm256_storeu_si256((__m256i*)(buf + i), _mm256_sub_epi16(_mm256_xor_si256(mag, sm), sm));
            }
            for (; i < w; i++) {
                const uint16_t val = buf[i];
                uint16_t mag = val & (uint16_t)(~BITSTREAM_MASK_SIGN);
                if (mag) {
                    mag |= gtli_move;
                }
                buf[i] = (uint16_t)((val & BITSTREAM_MASK_SIGN) ? -mag : mag);
            }
        }
    }
    return ret;
}

/* Four-group inverse bit-transpose using 256-bit VEX GFNI (exact AVX2 counterpart of
 * unpack_gfni_transpose8). Each 64-bit lane of `all` holds 16 nibbles (plane 0..14 in nibbles
 * 0..14 and sign bits in nibble 15), where nibble p contains {c0[p], c1[p], c2[p], c3[p]}.
 * We shuffle first so each byte pair holds the target planes, then shift and mask per
 * 16-bit word into 8-byte affine matrices M[k] = {plane(7-k), plane(15-k)} so a single 256-bit
 * VGF2P8AFFINEQB with unit rows 0x0110022004400880 produces all 16 uint16_t coefficients directly. */
TARGET_GFNI_BMI2 UNPACK_BMI2_INLINE __m256i unpack_gfni_transpose4_avx2(__m256i all) {
    const __m256i shuf_hi = _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 3, 2, 2, 1, 1, 0, 0, 11, 11, 10, 10, 9, 9, 8, 8));
    const __m256i shuf_lo = _mm256_broadcastsi128_si256(_mm_setr_epi8(7, 7, 6, 6, 5, 5, 4, 4, 15, 15, 14, 14, 13, 13, 12, 12));
    const __m256i mask_00F0 = _mm256_set1_epi16(0x00F0);
    const __m256i mask_0F00 = _mm256_set1_epi16(0x0F00);
    const __m256i unpack_unit = _mm256_set1_epi64x((long long)0x0110022004400880ULL);

    const __m256i h = _mm256_shuffle_epi8(all, shuf_hi);
    const __m256i l = _mm256_shuffle_epi8(all, shuf_lo);
    const __m256i hi_m = _mm256_or_si256(_mm256_and_si256(h, mask_00F0), _mm256_slli_epi16(_mm256_and_si256(h, mask_0F00), 4));
    const __m256i lo_m = _mm256_or_si256(_mm256_srli_epi16(_mm256_and_si256(l, mask_00F0), 4), _mm256_and_si256(l, mask_0F00));
    return _mm256_gf2p8affine_epi64_epi8(unpack_unit, _mm256_or_si256(hi_m, lo_m), 0);
}

static INLINE void unpack_zero_groups_avx2(uint16_t* dst, uint32_t n_groups, __m256i zero) {
    uint32_t k = 0;
    for (; k + 4u <= n_groups; k += 4u) {
        _mm256_storeu_si256((__m256i*)(dst + (size_t)k * GROUP_SIZE), zero);
    }
    const uint64_t z = 0;
    for (; k < n_groups; k++) {
        memcpy(dst + (size_t)k * GROUP_SIZE, &z, sizeof(z));
    }
}

static INLINE uint64_t unpack_load_aligned64(const uint8_t* base, uint32_t nib) {
    uint64_t raw;
    memcpy(&raw, base + (nib >> 1), sizeof(raw));
    return SVT_BSWAP64(raw) << ((nib & 1u) * 4u);
}

static INLINE void store_dequant_deadzone_inv_sign_u64_sse(uint16_t* dst, uint64_t out, __m128i sign_mask_neg,
                                                           __m128i gtli_move, __m128i zero, const int has_gtli) {
    const __m128i v = _mm_cvtsi64_si128((long long)out);
    __m128i mag = _mm_and_si128(v, sign_mask_neg);
    if (has_gtli) {
        const __m128i is_zero = _mm_cmpeq_epi16(mag, zero);
        mag = _mm_or_si128(mag, _mm_andnot_si128(is_zero, gtli_move));
    }
    const __m128i sign_mask = _mm_srai_epi16(v, 15);
    _mm_storel_epi64((__m128i*)dst, _mm_sub_epi16(_mm_xor_si128(mag, sign_mask), sign_mask));
}

/* fuse_mode: 0 = unpack only, 1 = fused inv_sign (caller guarantees gtli == 0),
 * 2 = fused deadzone dequant + inv_sign (gtli > 0). */
TARGET_GFNI_BMI2_POPCNT UNPACK_BMI2_INLINE void unpack_n_groups_avx2_gfni_impl(uint8_t* gclis, uint8_t gtli, reader_short_t* r,
                                                                               uint16_t* buf, uint32_t n_groups, uint32_t safe_bytes,
                                                                               const int has_sign, const int fuse_mode) {
    uint8_t* const base = r->mem;
    uint32_t nib = r->bits_used ? 1u : 0u;
    uint32_t group = 0;

    const __m256i gtli_vec = _mm256_set1_epi8((char)gtli);
    const __m128i gtli_vec128 = _mm256_castsi256_si128(gtli_vec);
    const __m128i gtli4_shift = _mm_cvtsi32_si128(4 * gtli);
    /* Dual invariant for the fast path:
     * 1) Every active group has size = gcli - gtli <= 14 so 1 sign + <=14 data nibbles (<=15 nibbles)
     *    always fit in a single 64-bit load even when starting on an odd nibble offset (nib & 1).
     * 2) gcli <= TRUNCATION_MAX (15) so shifting planes left by 4 * gtli never overflows nibble 14
     *    into the sign nibble (nibble 15). Both hold iff gcli <= (gtli == 0 ? 14 : 15). */
    const __m256i max_fast_gcli = _mm256_set1_epi8((char)(gtli == 0 ? 14u : TRUNCATION_MAX));
    const __m256i zero = _mm256_setzero_si256();
    const __m128i zero_128 = _mm_setzero_si128();
    const __m256i sixty_four = _mm256_set1_epi64x(64);
    const __m256i top_nib_mask = _mm256_set1_epi64x((long long)0xF000000000000000ULL);
    const __m256i sign_mask_neg_256 = _mm256_set1_epi16((short)(~BITSTREAM_MASK_SIGN));
    const __m128i sign_mask_neg_128 = _mm256_castsi256_si128(sign_mask_neg_256);
    const __m256i gtli_move_256 = _mm256_set1_epi16((short)((gtli > 0 && gtli <= TRUNCATION_MAX) ? (1u << (gtli - 1)) : 0u));
    const __m128i gtli_move_128 = _mm256_castsi256_si128(gtli_move_256);

    while (group < n_groups) {
        const uint32_t rem = n_groups - group;
        if (rem < 32 && n_groups < 32) {
            for (uint32_t k = 0; k < rem; k++) {
                const uint32_t g = gclis[group + k];
                if (g <= gtli) {
                    const uint64_t z = 0;
                    memcpy(buf + (size_t)(group + k) * GROUP_SIZE, &z, sizeof(z));
                    continue;
                }
                const uint32_t size = g - gtli;
                if (size > TRUNCATION_MAX || ((nib + (uint32_t)has_sign) >> 1) >= safe_bytes) {
                    group += k;
                    goto tail;
                }
                uint64_t out;
                if (size <= 14 && ((nib + size + (uint32_t)has_sign) >> 1) < safe_bytes) {
                    out = unpack_one_fast_bmi2(base, nib, size, gtli, has_sign);
                }
                else {
                    out = unpack_planes_to_lanes_pext(unpack_load_nibbles(base, nib + (uint32_t)has_sign, size), gtli);
                    if (has_sign) {
                        out |= unpack_sign_spread[unpack_one_nibble(base, nib)];
                    }
                }
                if (has_sign && fuse_mode) {
                    store_dequant_deadzone_inv_sign_u64_sse(
                        buf + (size_t)(group + k) * GROUP_SIZE, out, sign_mask_neg_128, gtli_move_128, zero_128, fuse_mode == 2);
                }
                else {
                    memcpy(buf + (size_t)(group + k) * GROUP_SIZE, &out, sizeof(out));
                }
                nib += size + (uint32_t)has_sign;
            }
            group = n_groups;
            break;
        }

        /* When n_groups >= 32, a trailing partial chunk (rem < 32) can safely load 32 bytes ending
         * at gclis + n_groups (starting at group - shift_off >= 0) and right-shift the resulting
         * 32-bit mask by shift_off so lane 0 aligns with gclis[group]. This avoids copying into a
         * stack padded[32] buffer and the resulting store-to-load forwarding stall. */
        const uint32_t chunk = (rem >= 32) ? 32u : rem;
        const uint32_t shift_off = 32u - chunk;
        const __m256i gcli_vec = _mm256_loadu_si256((const __m256i*)(gclis + group - shift_off));
        uint32_t todo = (~(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_subs_epu8(gcli_vec, gtli_vec), zero))) >>
                        shift_off;
        if (!todo) {
            unpack_zero_groups_avx2(buf + (size_t)group * GROUP_SIZE, chunk, zero);
            group += chunk;
            continue;
        }

        const uint32_t active_cnt = (uint32_t)_mm_popcnt_u32(todo);
        const __m256i over14 = _mm256_subs_epu8(gcli_vec, max_fast_gcli);
        const uint32_t over14_mask = (~(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(over14, zero))) >> shift_off;
        if (over14_mask == 0 && ((nib + active_cnt * (14u + (uint32_t)has_sign)) >> 1) < safe_bytes) {
            uint16_t* const dst = buf + (size_t)group * GROUP_SIZE;
            const uint8_t* const g_ptr = gclis + group;

            if (chunk == 32u && todo == ~0u) {
                /* All 32 groups active (lossless / dense low bands): 8 branchless 4-group GFNI steps. */
                for (uint32_t sub = 0; sub < 32u; sub += 4u) {
                    uint32_t g4;
                    memcpy(&g4, g_ptr + sub, sizeof(g4));
                    const __m256i sizes = _mm256_cvtepu8_epi64(_mm_subs_epu8(_mm_cvtsi32_si128((int)g4), gtli_vec128));
                    const uint32_t s0 = (uint32_t)g_ptr[sub + 0] - gtli;
                    const uint32_t s1 = (uint32_t)g_ptr[sub + 1] - gtli;
                    const uint32_t s2 = (uint32_t)g_ptr[sub + 2] - gtli;
                    const uint32_t s3 = (uint32_t)g_ptr[sub + 3] - gtli;
                    const uint32_t n0 = nib;
                    const uint32_t n1 = n0 + s0 + (uint32_t)has_sign;
                    const uint32_t n2 = n1 + s1 + (uint32_t)has_sign;
                    const uint32_t n3 = n2 + s2 + (uint32_t)has_sign;
                    nib = n3 + s3 + (uint32_t)has_sign;

                    const __m256i aligned = _mm256_set_epi64x((long long)unpack_load_aligned64(base, n3),
                                                              (long long)unpack_load_aligned64(base, n2),
                                                              (long long)unpack_load_aligned64(base, n1),
                                                              (long long)unpack_load_aligned64(base, n0));
                    const __m256i rshift = _mm256_sub_epi64(sixty_four, _mm256_slli_epi64(sizes, 2));
                    __m256i all;
                    if (has_sign) {
                        __m256i planes = _mm256_srlv_epi64(_mm256_slli_epi64(aligned, 4), rshift);
                        if (fuse_mode != 1 && gtli) {
                            planes = _mm256_sll_epi64(planes, gtli4_shift);
                        }
                        all = _mm256_or_si256(planes, _mm256_and_si256(aligned, top_nib_mask));
                    }
                    else {
                        __m256i planes = _mm256_srlv_epi64(aligned, rshift);
                        if (gtli) {
                            planes = _mm256_sll_epi64(planes, gtli4_shift);
                        }
                        all = planes;
                    }
                    __m256i out = unpack_gfni_transpose4_avx2(all);
                    if (has_sign && fuse_mode) {
                        __m256i mag = _mm256_and_si256(out, sign_mask_neg_256);
                        if (fuse_mode == 2) {
                            const __m256i is_zero = _mm256_cmpeq_epi16(mag, zero);
                            mag = _mm256_or_si256(mag, _mm256_andnot_si256(is_zero, gtli_move_256));
                        }
                        const __m256i sm = _mm256_srai_epi16(out, 15);
                        out = _mm256_sub_epi16(_mm256_xor_si256(mag, sm), sm);
                    }
                    _mm256_storeu_si256((__m256i*)(dst + (size_t)sub * GROUP_SIZE), out);
                }
                group += chunk;
                continue;
            }

            if (chunk == 32u && active_cnt >= 16u) {
                /* Medium-dense chunk (>=50% active): 8 branchless 4-group GFNI steps, zero per-subblock branches. */
                for (uint32_t sub = 0; sub < 32u; sub += 4u) {
                    uint32_t g4;
                    memcpy(&g4, g_ptr + sub, sizeof(g4));
                    const __m256i sizes = _mm256_cvtepu8_epi64(_mm_subs_epu8(_mm_cvtsi32_si128((int)g4), gtli_vec128));
                    const uint32_t g0 = g_ptr[sub + 0], g1 = g_ptr[sub + 1], g2 = g_ptr[sub + 2], g3 = g_ptr[sub + 3];
                    const uint32_t st0 = (g0 > gtli) ? (g0 - gtli + (uint32_t)has_sign) : 0u;
                    const uint32_t st1 = (g1 > gtli) ? (g1 - gtli + (uint32_t)has_sign) : 0u;
                    const uint32_t st2 = (g2 > gtli) ? (g2 - gtli + (uint32_t)has_sign) : 0u;
                    const uint32_t st3 = (g3 > gtli) ? (g3 - gtli + (uint32_t)has_sign) : 0u;
                    const uint32_t n0 = nib;
                    const uint32_t n1 = n0 + st0;
                    const uint32_t n2 = n1 + st1;
                    const uint32_t n3 = n2 + st2;
                    nib = n3 + st3;

                    const __m256i aligned = _mm256_set_epi64x((long long)unpack_load_aligned64(base, n3),
                                                              (long long)unpack_load_aligned64(base, n2),
                                                              (long long)unpack_load_aligned64(base, n1),
                                                              (long long)unpack_load_aligned64(base, n0));
                    const __m256i rshift = _mm256_sub_epi64(sixty_four, _mm256_slli_epi64(sizes, 2));
                    /* Inactive lanes have size == 0 -> rshift == 64. x86 VPSRLVQ saturates shifts >= 64
                     * to zero (unlike scalar C shifts), so inactive lanes produce planes == 0; masking
                     * top_nib_mask by active_mask clears their sign nibble as well. */
                    __m256i all;
                    if (has_sign) {
                        __m256i planes = _mm256_srlv_epi64(_mm256_slli_epi64(aligned, 4), rshift);
                        if (fuse_mode != 1 && gtli) {
                            planes = _mm256_sll_epi64(planes, gtli4_shift);
                        }
                        const __m256i active_mask = _mm256_cmpgt_epi64(sizes, zero);
                        all = _mm256_or_si256(planes, _mm256_and_si256(aligned, _mm256_and_si256(active_mask, top_nib_mask)));
                    }
                    else {
                        __m256i planes = _mm256_srlv_epi64(aligned, rshift);
                        if (gtli) {
                            planes = _mm256_sll_epi64(planes, gtli4_shift);
                        }
                        all = planes;
                    }
                    __m256i out = unpack_gfni_transpose4_avx2(all);
                    if (has_sign && fuse_mode) {
                        __m256i mag = _mm256_and_si256(out, sign_mask_neg_256);
                        if (fuse_mode == 2) {
                            const __m256i is_zero = _mm256_cmpeq_epi16(mag, zero);
                            mag = _mm256_or_si256(mag, _mm256_andnot_si256(is_zero, gtli_move_256));
                        }
                        const __m256i sm = _mm256_srai_epi16(out, 15);
                        out = _mm256_sub_epi16(_mm256_xor_si256(mag, sm), sm);
                    }
                    _mm256_storeu_si256((__m256i*)(dst + (size_t)sub * GROUP_SIZE), out);
                }
                group += chunk;
                continue;
            }

            /* Sparse chunk (<16 active groups or partial tail): zero chunk inline, GPR-only BMI2 PEXT,
             * then L1D-hot 16-wide AVX2 dequant+inv_sign over the chunk when fuse_mode != 0. */
            unpack_zero_groups_avx2(dst, chunk, zero);
            while (todo) {
                const uint32_t k = svt_first_set_bit(todo);
                todo &= todo - 1u;
                const uint32_t size = (uint32_t)g_ptr[k] - gtli;
                const uint64_t out = unpack_one_fast_bmi2(base, nib, size, gtli, has_sign);
                memcpy(dst + (size_t)k * GROUP_SIZE, &out, sizeof(out));
                nib += size + (uint32_t)has_sign;
            }
            if (has_sign && fuse_mode) {
                const uint32_t n_coeffs = chunk * GROUP_SIZE;
                uint32_t i = 0;
                for (; i + 16u <= n_coeffs; i += 16u) {
                    const __m256i v = _mm256_loadu_si256((const __m256i*)(dst + i));
                    __m256i mag = _mm256_and_si256(v, sign_mask_neg_256);
                    if (fuse_mode == 2) {
                        const __m256i is_zero = _mm256_cmpeq_epi16(mag, zero);
                        mag = _mm256_or_si256(mag, _mm256_andnot_si256(is_zero, gtli_move_256));
                    }
                    const __m256i sm = _mm256_srai_epi16(v, 15);
                    _mm256_storeu_si256((__m256i*)(dst + i), _mm256_sub_epi16(_mm256_xor_si256(mag, sm), sm));
                }
                for (; i + 4u <= n_coeffs; i += 4u) {
                    uint64_t w64;
                    memcpy(&w64, dst + i, sizeof(w64));
                    store_dequant_deadzone_inv_sign_u64_sse(
                        dst + i, w64, sign_mask_neg_128, gtli_move_128, zero_128, fuse_mode == 2);
                }
            }
            group += chunk;
            continue;
        }
        unpack_zero_groups_avx2(buf + (size_t)group * GROUP_SIZE, chunk, zero);
        while (todo) {
            const uint32_t k = svt_first_set_bit(todo);
            const uint32_t size = (uint32_t)gclis[group + k] - gtli;
            if (size > TRUNCATION_MAX || ((nib + (uint32_t)has_sign) >> 1) >= safe_bytes) {
                group += k;
                goto tail;
            }
            uint64_t out = unpack_planes_to_lanes_pext(unpack_load_nibbles(base, nib + (uint32_t)has_sign, size), gtli);
            if (has_sign) {
                out |= unpack_sign_spread[unpack_one_nibble(base, nib)];
                if (fuse_mode) {
                    store_dequant_deadzone_inv_sign_u64_sse(
                        buf + (size_t)(group + k) * GROUP_SIZE, out, sign_mask_neg_128, gtli_move_128, zero_128, fuse_mode == 2);
                    nib += size + 1u;
                    todo &= todo - 1;
                    continue;
                }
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
            const uint64_t out = unpack_planes_to_lanes_pext(acc, gtli) | signs;
            if (has_sign && fuse_mode) {
                store_dequant_deadzone_inv_sign_u64_sse(buf, out, sign_mask_neg_128, gtli_move_128, zero_128, fuse_mode == 2);
                buf += GROUP_SIZE;
                continue;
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

TARGET_GFNI_BMI2_POPCNT static void unpack_n_groups_sign_gfni_work(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf,
                                                                   uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_avx2_gfni_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 1, 0);
}

TARGET_GFNI_BMI2_POPCNT static void unpack_n_groups_nosign_gfni_work(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf,
                                                                     uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_avx2_gfni_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 0, 0);
}

TARGET_GFNI_BMI2_POPCNT static void unpack_n_groups_inv_sign_gfni_work(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf,
                                                                       uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_avx2_gfni_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 1, 1);
}

TARGET_GFNI_BMI2_POPCNT static void unpack_n_groups_dq_gfni_work(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf,
                                                                 uint32_t n_groups, uint32_t safe_bytes) {
    unpack_n_groups_avx2_gfni_impl(gclis, gtli, r, buf, n_groups, safe_bytes, 1, 2);
}

SvtJxsErrorType_t unpack_data_avx2_gfni(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                        uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                        int32_t* precinct_bits_left) {
    return unpack_data_common(bitstream,
                              buf,
                              w,
                              gclis,
                              group_size,
                              gtli,
                              sign_flag,
                              leftover_signs_num,
                              precinct_bits_left,
                              unpack_n_groups_sign_gfni_work,
                              unpack_n_groups_nosign_gfni_work);
}

SvtJxsErrorType_t unpack_data_dequant_inv_sign_avx2_gfni(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                         uint8_t* gclis, uint32_t group_size, uint8_t gtli,
                                                         int32_t* precinct_bits_left) {
    uint8_t dummy_leftover = 0;
    return unpack_data_common(bitstream,
                              buf,
                              w,
                              gclis,
                              group_size,
                              gtli,
                              0,
                              &dummy_leftover,
                              precinct_bits_left,
                              gtli == 0 ? unpack_n_groups_inv_sign_gfni_work : unpack_n_groups_dq_gfni_work,
                              unpack_n_groups_nosign_gfni_work);
}

/* The signs of thirty-two coefficients, buf[0] to buf[31], from the stream at *offset and *bits_used.
 *
 * Their non-zero mask is taken in reverse order: bit t is set when buf[31 - t] is not zero. The step
 * reads as many bits as the mask has set bits, k, as one k-bit number whose most significant bit is the
 * first bit of the stream. PDEP puts the bits of that number on the set bits of the mask, lowest to
 * lowest, so the first bit read lands on the highest set bit, which is the first non-zero coefficient:
 * the stream order. The result has the sign of buf[j] at bit 31 - j.
 *
 * Returns 1 if the k bits are more than *bits_left; the stream is not read and *bits_left is not
 * changed then. */
TARGET_BMI2_POPCNT static SVT_ALWAYS_INLINE int32_t unpack_sign_32_avx2_bmi2_impl(
    const uint8_t* mem, uint32_t size, uint32_t* offset, uint32_t* bits_used, uint16_t* buf, int32_t* bits_left,
    __m256i gtli_move_vec, const int fuse_dq, const int has_gtli) {
    const __m256i zero = _mm256_setzero_si256();
    /* Reverses the eight bytes of each quadword */
    const __m256i reverse_bytes = _mm256_setr_epi8(
        7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8);
    __m256i a = _mm256_loadu_si256((const __m256i*)buf);
    __m256i b = _mm256_loadu_si256((const __m256i*)(buf + 16));

    /* One byte per coefficient, 0xFF where it is zero. The pack works per 128-bit lane, so the
     * quadwords hold buf[0..7], buf[16..23], buf[8..15] and buf[24..31]. */
    __m256i zeros = _mm256_packs_epi16(_mm256_cmpeq_epi16(a, zero), _mm256_cmpeq_epi16(b, zero));
    /* Quadwords in reverse order (buf[24..31] first), then each of them reversed: byte t is buf[31 - t] */
    zeros = _mm256_permute4x64_epi64(zeros, 0x27);
    zeros = _mm256_shuffle_epi8(zeros, reverse_bytes);
    const uint32_t mask = ~(uint32_t)_mm256_movemask_epi8(zeros);
    if (mask == 0) {
        return 0;
    }

    const uint32_t k = (uint32_t)_mm_popcnt_u32(mask);
    if (*bits_left < (int32_t)k) {
        return 1;
    }
    *bits_left -= (int32_t)k;
    const uint32_t signs = _pdep_u32(unpack_read_sign_bits(mem, size, offset, bits_used, k), mask);

    /* Coefficient j of each half has its sign at bit 15 - j of the half of signs: multiplied by 2^j,
     * the bit moves to bit 15, the sign bit */
    const __m256i to_sign_bit = _mm256_setr_epi16(
        1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80, 0x100, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, (int16_t)0x8000);
    const __m256i sign_bit = _mm256_set1_epi16((int16_t)BITSTREAM_MASK_SIGN);
    const __m256i signs_a = _mm256_mullo_epi16(_mm256_set1_epi16((int16_t)(signs >> 16)), to_sign_bit);
    const __m256i signs_b = _mm256_mullo_epi16(_mm256_set1_epi16((int16_t)(signs & 0xFFFF)), to_sign_bit);
    const __m256i sa = _mm256_or_si256(a, _mm256_and_si256(signs_a, sign_bit));
    const __m256i sb = _mm256_or_si256(b, _mm256_and_si256(signs_b, sign_bit));
    if (fuse_dq) {
        const __m256i sign_mask_neg = _mm256_set1_epi16((short)(~BITSTREAM_MASK_SIGN));
        __m256i ma = _mm256_and_si256(a, sign_mask_neg);
        __m256i mb = _mm256_and_si256(b, sign_mask_neg);
        if (has_gtli) {
            ma = _mm256_or_si256(ma, _mm256_andnot_si256(_mm256_cmpeq_epi16(ma, zero), gtli_move_vec));
            mb = _mm256_or_si256(mb, _mm256_andnot_si256(_mm256_cmpeq_epi16(mb, zero), gtli_move_vec));
        }
        const __m256i sma = _mm256_srai_epi16(sa, 15);
        const __m256i smb = _mm256_srai_epi16(sb, 15);
        _mm256_storeu_si256((__m256i*)buf, _mm256_sub_epi16(_mm256_xor_si256(ma, sma), sma));
        _mm256_storeu_si256((__m256i*)(buf + 16), _mm256_sub_epi16(_mm256_xor_si256(mb, smb), smb));
    }
    else {
        _mm256_storeu_si256((__m256i*)buf, sa);
        _mm256_storeu_si256((__m256i*)(buf + 16), sb);
    }
    return 0;
}

/* Copies n coefficients, n below thirty-two, as copies of 16, 8, 4, 2 and 1 by the bits of n. Each copy
 * has a fixed size, so it compiles to moves, not to a call of memcpy. */
static INLINE void copy_coefficients_below_32(uint16_t* dst, const uint16_t* src, uint32_t n) {
    assert(n < 32);
    if (n & 16) {
        memcpy(dst, src, 16 * sizeof(uint16_t));
        dst += 16;
        src += 16;
    }
    if (n & 8) {
        memcpy(dst, src, 8 * sizeof(uint16_t));
        dst += 8;
        src += 8;
    }
    if (n & 4) {
        memcpy(dst, src, 4 * sizeof(uint16_t));
        dst += 4;
        src += 4;
    }
    if (n & 2) {
        memcpy(dst, src, 2 * sizeof(uint16_t));
        dst += 2;
        src += 2;
    }
    if (n & 1) {
        *dst = *src;
    }
}

TARGET_BMI2_POPCNT static SVT_ALWAYS_INLINE SvtJxsErrorType_t unpack_sign_avx2_bmi2_impl(
    bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint32_t group_size, uint8_t gtli, uint8_t leftover_signs_num,
    int32_t* precinct_bits_left, const int fuse_dq, const int has_gtli) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    uint32_t offset = bitstream->offset;
    uint32_t bits_used = bitstream->bits_used;
    int32_t bits_left = *precinct_bits_left;
    int32_t short_of_bits = 0;
    const __m256i gtli_move_vec =
        (fuse_dq && has_gtli) ? _mm256_set1_epi16((short)((gtli > 0 && gtli <= TRUNCATION_MAX) ? (1u << (gtli - 1)) : 0u))
                              : _mm256_setzero_si256();

    uint32_t i = 0;
    for (; i + 32 <= w && !short_of_bits; i += 32) {
        short_of_bits = unpack_sign_32_avx2_bmi2_impl(
            bitstream->mem, bitstream->size, &offset, &bits_used, buf + i, &bits_left, gtli_move_vec, fuse_dq, has_gtli);
    }
    if (i < w && !short_of_bits) {
        uint16_t tail[32] = {0};
        copy_coefficients_below_32(tail, buf + i, w - i);
        short_of_bits = unpack_sign_32_avx2_bmi2_impl(
            bitstream->mem, bitstream->size, &offset, &bits_used, tail, &bits_left, gtli_move_vec, fuse_dq, has_gtli);
        if (!short_of_bits) {
            copy_coefficients_below_32(buf + i, tail, w - i);
        }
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

/* Same result as unpack_sign_c, which reads one bit per non-zero coefficient: here thirty-two
 * coefficients take one load and one PDEP. A line that does not end on a multiple of thirty-two
 * finishes in a zero-padded copy; the zeros add no set bit to the mask, so they read nothing.
 *
 * On a corrupt stream (more signs than bits left in the precinct) both return the same error, but
 * this one stops at the step of thirty-two that runs out, so the signs set and the bits counted
 * before the error can differ. The caller drops the precinct on that error. */
TARGET_BMI2_POPCNT SvtJxsErrorType_t unpack_sign_avx2_bmi2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                           uint32_t group_size, uint8_t leftover_signs_num,
                                                           int32_t* precinct_bits_left) {
    return unpack_sign_avx2_bmi2_impl(bitstream, buf, w, group_size, 0, leftover_signs_num, precinct_bits_left, 0, 0);
}

TARGET_BMI2_POPCNT SvtJxsErrorType_t unpack_sign_dequant_inv_sign_avx2_bmi2(bitstream_reader_t* bitstream, uint16_t* buf,
                                                                            uint32_t w, uint32_t group_size, uint8_t gtli,
                                                                            uint8_t leftover_signs_num,
                                                                            int32_t* precinct_bits_left) {
    if (gtli) {
        return unpack_sign_avx2_bmi2_impl(bitstream, buf, w, group_size, gtli, leftover_signs_num, precinct_bits_left, 1, 1);
    }
    return unpack_sign_avx2_bmi2_impl(bitstream, buf, w, group_size, 0, leftover_signs_num, precinct_bits_left, 1, 0);
}

/* A run of GCLI unary codes, as many as there are or as fit before byte_limit.
 *
 * The scalar reader finds the end of a code with a leading-zero count and shifts the register by it
 * before it can look for the next one, so every code waits for the previous one.
 *
 * Here the stream is first turned into the list of the positions where the codes end: in an inverted
 * byte every set bit ends one code, and a table gives the positions of the set bits of any byte, in
 * stream order. They are stored, offset by the position of the byte, straight after those of the bytes
 * before, so the only chain left from one byte to the next is the add of their number. The length of
 * every code is then the difference of two neighbouring positions, sixteen codes per subtract.
 *
 * The positions are 16-bit, counted from the first byte of a chunk of at most CHUNK codes and
 * UNARY_RUN_CHUNK_BYTES bytes, so they cannot wrap. A code longer than thirty-two bits is a corrupt
 * stream, the same condition under which the scalar reader fails. Only bytes below byte_limit are read,
 * one at a time. Returns the number of codes decoded, bit_pos is advanced past them. */
#define UNARY_RUN_CHUNK       256
#define UNARY_RUN_CHUNK_BYTES 2048

// clang-format off
static const uint8_t unary_run_ends[256][8] = {
    {0, 0, 0, 0, 0, 0, 0, 0},
    {7, 0, 0, 0, 0, 0, 0, 0},
    {6, 0, 0, 0, 0, 0, 0, 0},
    {6, 7, 0, 0, 0, 0, 0, 0},
    {5, 0, 0, 0, 0, 0, 0, 0},
    {5, 7, 0, 0, 0, 0, 0, 0},
    {5, 6, 0, 0, 0, 0, 0, 0},
    {5, 6, 7, 0, 0, 0, 0, 0},
    {4, 0, 0, 0, 0, 0, 0, 0},
    {4, 7, 0, 0, 0, 0, 0, 0},
    {4, 6, 0, 0, 0, 0, 0, 0},
    {4, 6, 7, 0, 0, 0, 0, 0},
    {4, 5, 0, 0, 0, 0, 0, 0},
    {4, 5, 7, 0, 0, 0, 0, 0},
    {4, 5, 6, 0, 0, 0, 0, 0},
    {4, 5, 6, 7, 0, 0, 0, 0},
    {3, 0, 0, 0, 0, 0, 0, 0},
    {3, 7, 0, 0, 0, 0, 0, 0},
    {3, 6, 0, 0, 0, 0, 0, 0},
    {3, 6, 7, 0, 0, 0, 0, 0},
    {3, 5, 0, 0, 0, 0, 0, 0},
    {3, 5, 7, 0, 0, 0, 0, 0},
    {3, 5, 6, 0, 0, 0, 0, 0},
    {3, 5, 6, 7, 0, 0, 0, 0},
    {3, 4, 0, 0, 0, 0, 0, 0},
    {3, 4, 7, 0, 0, 0, 0, 0},
    {3, 4, 6, 0, 0, 0, 0, 0},
    {3, 4, 6, 7, 0, 0, 0, 0},
    {3, 4, 5, 0, 0, 0, 0, 0},
    {3, 4, 5, 7, 0, 0, 0, 0},
    {3, 4, 5, 6, 0, 0, 0, 0},
    {3, 4, 5, 6, 7, 0, 0, 0},
    {2, 0, 0, 0, 0, 0, 0, 0},
    {2, 7, 0, 0, 0, 0, 0, 0},
    {2, 6, 0, 0, 0, 0, 0, 0},
    {2, 6, 7, 0, 0, 0, 0, 0},
    {2, 5, 0, 0, 0, 0, 0, 0},
    {2, 5, 7, 0, 0, 0, 0, 0},
    {2, 5, 6, 0, 0, 0, 0, 0},
    {2, 5, 6, 7, 0, 0, 0, 0},
    {2, 4, 0, 0, 0, 0, 0, 0},
    {2, 4, 7, 0, 0, 0, 0, 0},
    {2, 4, 6, 0, 0, 0, 0, 0},
    {2, 4, 6, 7, 0, 0, 0, 0},
    {2, 4, 5, 0, 0, 0, 0, 0},
    {2, 4, 5, 7, 0, 0, 0, 0},
    {2, 4, 5, 6, 0, 0, 0, 0},
    {2, 4, 5, 6, 7, 0, 0, 0},
    {2, 3, 0, 0, 0, 0, 0, 0},
    {2, 3, 7, 0, 0, 0, 0, 0},
    {2, 3, 6, 0, 0, 0, 0, 0},
    {2, 3, 6, 7, 0, 0, 0, 0},
    {2, 3, 5, 0, 0, 0, 0, 0},
    {2, 3, 5, 7, 0, 0, 0, 0},
    {2, 3, 5, 6, 0, 0, 0, 0},
    {2, 3, 5, 6, 7, 0, 0, 0},
    {2, 3, 4, 0, 0, 0, 0, 0},
    {2, 3, 4, 7, 0, 0, 0, 0},
    {2, 3, 4, 6, 0, 0, 0, 0},
    {2, 3, 4, 6, 7, 0, 0, 0},
    {2, 3, 4, 5, 0, 0, 0, 0},
    {2, 3, 4, 5, 7, 0, 0, 0},
    {2, 3, 4, 5, 6, 0, 0, 0},
    {2, 3, 4, 5, 6, 7, 0, 0},
    {1, 0, 0, 0, 0, 0, 0, 0},
    {1, 7, 0, 0, 0, 0, 0, 0},
    {1, 6, 0, 0, 0, 0, 0, 0},
    {1, 6, 7, 0, 0, 0, 0, 0},
    {1, 5, 0, 0, 0, 0, 0, 0},
    {1, 5, 7, 0, 0, 0, 0, 0},
    {1, 5, 6, 0, 0, 0, 0, 0},
    {1, 5, 6, 7, 0, 0, 0, 0},
    {1, 4, 0, 0, 0, 0, 0, 0},
    {1, 4, 7, 0, 0, 0, 0, 0},
    {1, 4, 6, 0, 0, 0, 0, 0},
    {1, 4, 6, 7, 0, 0, 0, 0},
    {1, 4, 5, 0, 0, 0, 0, 0},
    {1, 4, 5, 7, 0, 0, 0, 0},
    {1, 4, 5, 6, 0, 0, 0, 0},
    {1, 4, 5, 6, 7, 0, 0, 0},
    {1, 3, 0, 0, 0, 0, 0, 0},
    {1, 3, 7, 0, 0, 0, 0, 0},
    {1, 3, 6, 0, 0, 0, 0, 0},
    {1, 3, 6, 7, 0, 0, 0, 0},
    {1, 3, 5, 0, 0, 0, 0, 0},
    {1, 3, 5, 7, 0, 0, 0, 0},
    {1, 3, 5, 6, 0, 0, 0, 0},
    {1, 3, 5, 6, 7, 0, 0, 0},
    {1, 3, 4, 0, 0, 0, 0, 0},
    {1, 3, 4, 7, 0, 0, 0, 0},
    {1, 3, 4, 6, 0, 0, 0, 0},
    {1, 3, 4, 6, 7, 0, 0, 0},
    {1, 3, 4, 5, 0, 0, 0, 0},
    {1, 3, 4, 5, 7, 0, 0, 0},
    {1, 3, 4, 5, 6, 0, 0, 0},
    {1, 3, 4, 5, 6, 7, 0, 0},
    {1, 2, 0, 0, 0, 0, 0, 0},
    {1, 2, 7, 0, 0, 0, 0, 0},
    {1, 2, 6, 0, 0, 0, 0, 0},
    {1, 2, 6, 7, 0, 0, 0, 0},
    {1, 2, 5, 0, 0, 0, 0, 0},
    {1, 2, 5, 7, 0, 0, 0, 0},
    {1, 2, 5, 6, 0, 0, 0, 0},
    {1, 2, 5, 6, 7, 0, 0, 0},
    {1, 2, 4, 0, 0, 0, 0, 0},
    {1, 2, 4, 7, 0, 0, 0, 0},
    {1, 2, 4, 6, 0, 0, 0, 0},
    {1, 2, 4, 6, 7, 0, 0, 0},
    {1, 2, 4, 5, 0, 0, 0, 0},
    {1, 2, 4, 5, 7, 0, 0, 0},
    {1, 2, 4, 5, 6, 0, 0, 0},
    {1, 2, 4, 5, 6, 7, 0, 0},
    {1, 2, 3, 0, 0, 0, 0, 0},
    {1, 2, 3, 7, 0, 0, 0, 0},
    {1, 2, 3, 6, 0, 0, 0, 0},
    {1, 2, 3, 6, 7, 0, 0, 0},
    {1, 2, 3, 5, 0, 0, 0, 0},
    {1, 2, 3, 5, 7, 0, 0, 0},
    {1, 2, 3, 5, 6, 0, 0, 0},
    {1, 2, 3, 5, 6, 7, 0, 0},
    {1, 2, 3, 4, 0, 0, 0, 0},
    {1, 2, 3, 4, 7, 0, 0, 0},
    {1, 2, 3, 4, 6, 0, 0, 0},
    {1, 2, 3, 4, 6, 7, 0, 0},
    {1, 2, 3, 4, 5, 0, 0, 0},
    {1, 2, 3, 4, 5, 7, 0, 0},
    {1, 2, 3, 4, 5, 6, 0, 0},
    {1, 2, 3, 4, 5, 6, 7, 0},
    {0, 0, 0, 0, 0, 0, 0, 0},
    {0, 7, 0, 0, 0, 0, 0, 0},
    {0, 6, 0, 0, 0, 0, 0, 0},
    {0, 6, 7, 0, 0, 0, 0, 0},
    {0, 5, 0, 0, 0, 0, 0, 0},
    {0, 5, 7, 0, 0, 0, 0, 0},
    {0, 5, 6, 0, 0, 0, 0, 0},
    {0, 5, 6, 7, 0, 0, 0, 0},
    {0, 4, 0, 0, 0, 0, 0, 0},
    {0, 4, 7, 0, 0, 0, 0, 0},
    {0, 4, 6, 0, 0, 0, 0, 0},
    {0, 4, 6, 7, 0, 0, 0, 0},
    {0, 4, 5, 0, 0, 0, 0, 0},
    {0, 4, 5, 7, 0, 0, 0, 0},
    {0, 4, 5, 6, 0, 0, 0, 0},
    {0, 4, 5, 6, 7, 0, 0, 0},
    {0, 3, 0, 0, 0, 0, 0, 0},
    {0, 3, 7, 0, 0, 0, 0, 0},
    {0, 3, 6, 0, 0, 0, 0, 0},
    {0, 3, 6, 7, 0, 0, 0, 0},
    {0, 3, 5, 0, 0, 0, 0, 0},
    {0, 3, 5, 7, 0, 0, 0, 0},
    {0, 3, 5, 6, 0, 0, 0, 0},
    {0, 3, 5, 6, 7, 0, 0, 0},
    {0, 3, 4, 0, 0, 0, 0, 0},
    {0, 3, 4, 7, 0, 0, 0, 0},
    {0, 3, 4, 6, 0, 0, 0, 0},
    {0, 3, 4, 6, 7, 0, 0, 0},
    {0, 3, 4, 5, 0, 0, 0, 0},
    {0, 3, 4, 5, 7, 0, 0, 0},
    {0, 3, 4, 5, 6, 0, 0, 0},
    {0, 3, 4, 5, 6, 7, 0, 0},
    {0, 2, 0, 0, 0, 0, 0, 0},
    {0, 2, 7, 0, 0, 0, 0, 0},
    {0, 2, 6, 0, 0, 0, 0, 0},
    {0, 2, 6, 7, 0, 0, 0, 0},
    {0, 2, 5, 0, 0, 0, 0, 0},
    {0, 2, 5, 7, 0, 0, 0, 0},
    {0, 2, 5, 6, 0, 0, 0, 0},
    {0, 2, 5, 6, 7, 0, 0, 0},
    {0, 2, 4, 0, 0, 0, 0, 0},
    {0, 2, 4, 7, 0, 0, 0, 0},
    {0, 2, 4, 6, 0, 0, 0, 0},
    {0, 2, 4, 6, 7, 0, 0, 0},
    {0, 2, 4, 5, 0, 0, 0, 0},
    {0, 2, 4, 5, 7, 0, 0, 0},
    {0, 2, 4, 5, 6, 0, 0, 0},
    {0, 2, 4, 5, 6, 7, 0, 0},
    {0, 2, 3, 0, 0, 0, 0, 0},
    {0, 2, 3, 7, 0, 0, 0, 0},
    {0, 2, 3, 6, 0, 0, 0, 0},
    {0, 2, 3, 6, 7, 0, 0, 0},
    {0, 2, 3, 5, 0, 0, 0, 0},
    {0, 2, 3, 5, 7, 0, 0, 0},
    {0, 2, 3, 5, 6, 0, 0, 0},
    {0, 2, 3, 5, 6, 7, 0, 0},
    {0, 2, 3, 4, 0, 0, 0, 0},
    {0, 2, 3, 4, 7, 0, 0, 0},
    {0, 2, 3, 4, 6, 0, 0, 0},
    {0, 2, 3, 4, 6, 7, 0, 0},
    {0, 2, 3, 4, 5, 0, 0, 0},
    {0, 2, 3, 4, 5, 7, 0, 0},
    {0, 2, 3, 4, 5, 6, 0, 0},
    {0, 2, 3, 4, 5, 6, 7, 0},
    {0, 1, 0, 0, 0, 0, 0, 0},
    {0, 1, 7, 0, 0, 0, 0, 0},
    {0, 1, 6, 0, 0, 0, 0, 0},
    {0, 1, 6, 7, 0, 0, 0, 0},
    {0, 1, 5, 0, 0, 0, 0, 0},
    {0, 1, 5, 7, 0, 0, 0, 0},
    {0, 1, 5, 6, 0, 0, 0, 0},
    {0, 1, 5, 6, 7, 0, 0, 0},
    {0, 1, 4, 0, 0, 0, 0, 0},
    {0, 1, 4, 7, 0, 0, 0, 0},
    {0, 1, 4, 6, 0, 0, 0, 0},
    {0, 1, 4, 6, 7, 0, 0, 0},
    {0, 1, 4, 5, 0, 0, 0, 0},
    {0, 1, 4, 5, 7, 0, 0, 0},
    {0, 1, 4, 5, 6, 0, 0, 0},
    {0, 1, 4, 5, 6, 7, 0, 0},
    {0, 1, 3, 0, 0, 0, 0, 0},
    {0, 1, 3, 7, 0, 0, 0, 0},
    {0, 1, 3, 6, 0, 0, 0, 0},
    {0, 1, 3, 6, 7, 0, 0, 0},
    {0, 1, 3, 5, 0, 0, 0, 0},
    {0, 1, 3, 5, 7, 0, 0, 0},
    {0, 1, 3, 5, 6, 0, 0, 0},
    {0, 1, 3, 5, 6, 7, 0, 0},
    {0, 1, 3, 4, 0, 0, 0, 0},
    {0, 1, 3, 4, 7, 0, 0, 0},
    {0, 1, 3, 4, 6, 0, 0, 0},
    {0, 1, 3, 4, 6, 7, 0, 0},
    {0, 1, 3, 4, 5, 0, 0, 0},
    {0, 1, 3, 4, 5, 7, 0, 0},
    {0, 1, 3, 4, 5, 6, 0, 0},
    {0, 1, 3, 4, 5, 6, 7, 0},
    {0, 1, 2, 0, 0, 0, 0, 0},
    {0, 1, 2, 7, 0, 0, 0, 0},
    {0, 1, 2, 6, 0, 0, 0, 0},
    {0, 1, 2, 6, 7, 0, 0, 0},
    {0, 1, 2, 5, 0, 0, 0, 0},
    {0, 1, 2, 5, 7, 0, 0, 0},
    {0, 1, 2, 5, 6, 0, 0, 0},
    {0, 1, 2, 5, 6, 7, 0, 0},
    {0, 1, 2, 4, 0, 0, 0, 0},
    {0, 1, 2, 4, 7, 0, 0, 0},
    {0, 1, 2, 4, 6, 0, 0, 0},
    {0, 1, 2, 4, 6, 7, 0, 0},
    {0, 1, 2, 4, 5, 0, 0, 0},
    {0, 1, 2, 4, 5, 7, 0, 0},
    {0, 1, 2, 4, 5, 6, 0, 0},
    {0, 1, 2, 4, 5, 6, 7, 0},
    {0, 1, 2, 3, 0, 0, 0, 0},
    {0, 1, 2, 3, 7, 0, 0, 0},
    {0, 1, 2, 3, 6, 0, 0, 0},
    {0, 1, 2, 3, 6, 7, 0, 0},
    {0, 1, 2, 3, 5, 0, 0, 0},
    {0, 1, 2, 3, 5, 7, 0, 0},
    {0, 1, 2, 3, 5, 6, 0, 0},
    {0, 1, 2, 3, 5, 6, 7, 0},
    {0, 1, 2, 3, 4, 0, 0, 0},
    {0, 1, 2, 3, 4, 7, 0, 0},
    {0, 1, 2, 3, 4, 6, 0, 0},
    {0, 1, 2, 3, 4, 6, 7, 0},
    {0, 1, 2, 3, 4, 5, 0, 0},
    {0, 1, 2, 3, 4, 5, 7, 0},
    {0, 1, 2, 3, 4, 5, 6, 0},
    {0, 1, 2, 3, 4, 5, 6, 7},
};

static const uint8_t unary_run_ends_num[256] = {
    0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4,
    1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5,
    1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
    1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
    3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
    4, 5, 5, 6, 5, 6, 6, 7, 5, 6, 6, 7, 6, 7, 7, 8,
};
// clang-format on

uint32_t unpack_gclis_unary_run_avx2(const uint8_t* mem, uint32_t* bit_pos, uint32_t byte_limit, uint8_t* out, uint32_t count,
                                     int8_t gtli, int32_t* error) {
    /* ends[0] is the end of the code before the chunk, then come the ones of the chunk. The last byte
     * may add up to seven positions past what is taken, and every store writes eight. */
    uint16_t ends[1 + UNARY_RUN_CHUNK + 16];
    uint16_t* const chunk_ends = ends + 1;
    const __m256i max_length = _mm256_set1_epi16(32);
    const __m256i value_offset = _mm256_set1_epi16((int16_t)(gtli - 1));
    uint32_t pos = *bit_pos;
    uint32_t done = 0;
    __m256i too_long = _mm256_setzero_si256();
    int32_t err = 0;
    while (done < count) {
        const uint32_t want = MIN(count - done, UNARY_RUN_CHUNK);
        const uint32_t base = pos >> 3;
        const uint32_t end = MIN(byte_limit, base + UNARY_RUN_CHUNK_BYTES);
        if (base >= end) {
            break;
        }
        /* The bits of the first byte already used end no code. Before them is position -1 modulo
         * 2^16, which the 16-bit subtract below takes as it should. */
        ends[0] = (uint16_t)((pos & 7) - 1);
        uint32_t byte_value = (uint8_t)~mem[base] & (0xFFu >> (pos & 7));
        _mm_storeu_si128((__m128i*)chunk_ends, _mm_cvtepu8_epi16(_mm_loadl_epi64((const __m128i*)unary_run_ends[byte_value])));
        uint32_t n = unary_run_ends_num[byte_value];
        for (uint32_t byte = base + 1; n < want && byte < end; byte++) {
            byte_value = (uint8_t)~mem[byte];
            const __m128i ends_byte = _mm_cvtepu8_epi16(_mm_loadl_epi64((const __m128i*)unary_run_ends[byte_value]));
            _mm_storeu_si128((__m128i*)(chunk_ends + n), _mm_add_epi16(ends_byte, _mm_set1_epi16((int16_t)((byte - base) * 8))));
            n += unary_run_ends_num[byte_value];
        }
        const uint32_t m = MIN(n, want);
        if (!m) {
            break;
        }
        uint32_t k = 0;
        for (; k + 16 <= m; k += 16) {
            const __m256i length = _mm256_sub_epi16(_mm256_loadu_si256((const __m256i*)(chunk_ends + k)),
                                                    _mm256_loadu_si256((const __m256i*)(ends + k)));
            too_long = _mm256_or_si256(too_long, _mm256_cmpgt_epi16(length, max_length));
            const __m256i value = _mm256_add_epi16(length, value_offset);
            _mm_storeu_si128((__m128i*)(out + done + k),
                             _mm_packus_epi16(_mm256_castsi256_si128(value), _mm256_extracti128_si256(value, 1)));
        }
        for (; k < m; k++) {
            const int32_t length = (uint16_t)(chunk_ends[k] - ends[k]);
            err |= length > 32;
            out[done + k] = (uint8_t)(gtli + length - 1);
        }
        pos = base * 8 + chunk_ends[m - 1] + 1;
        done += m;
        if (m < want) {
            break;
        }
    }
    *bit_pos = pos;
    *error = err | !_mm256_testz_si256(too_long, too_long);
    return done;
}

static INLINE uint64_t unpack_budget_nibbles_avx2(const uint8_t* gclis, uint32_t total_groups, uint8_t gtli,
                                                  const int has_sign) {
    const __m256i gtli_vec = _mm256_set1_epi8((char)gtli);
    const __m256i zero = _mm256_setzero_si256();
    const __m256i one = _mm256_set1_epi8(1);
    __m256i sum = zero;
    uint32_t i = 0;
    for (; i + 32 <= total_groups; i += 32) {
        const __m256i bits = _mm256_subs_epu8(_mm256_loadu_si256((const __m256i*)(gclis + i)), gtli_vec);
        sum = _mm256_add_epi64(sum, _mm256_sad_epu8(bits, zero));
        if (has_sign) {
            const __m256i nz = _mm256_andnot_si256(_mm256_cmpeq_epi8(bits, zero), one);
            sum = _mm256_add_epi64(sum, _mm256_sad_epu8(nz, zero));
        }
    }
    const __m128i s128 = _mm_add_epi64(_mm256_castsi256_si128(sum), _mm256_extracti128_si256(sum, 1));
    uint64_t nib_sum = (uint64_t)_mm_cvtsi128_si64(s128) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(s128, s128));
    for (; i < total_groups; i++) {
        if (gclis[i] > gtli) {
            nib_sum += (uint64_t)(gclis[i] - gtli) + (uint64_t)has_sign;
        }
    }
    return nib_sum;
}

SvtJxsErrorType_t unpack_data_common(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                     uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                     int32_t* precinct_bits_left, unpack_groups_fn groups_sign, unpack_groups_fn groups_nosign) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    assert((bitstream->bits_used != 0) || (bitstream->bits_used != 4));
    const uint32_t group_num = w / GROUP_SIZE;
    const uint32_t leftover = w % GROUP_SIZE;
    const uint32_t total_groups = group_num + (leftover != 0);
    const uint32_t safe_bytes = unpack_safe_byte_count(bitstream->size > bitstream->offset ? bitstream->size - bitstream->offset
                                                                                           : 0);
    const uint64_t nib_sum = (sign_flag == 0) ? unpack_budget_nibbles_avx2(gclis, total_groups, gtli, 1)
                                              : unpack_budget_nibbles_avx2(gclis, total_groups, gtli, 0);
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
        groups_sign(gclis, gtli, &reader, buf, group_num, safe_bytes);
        if (leftover) {
            buf += group_num * GROUP_SIZE;
            gclis += group_num;
            uint16_t buf_tmp[GROUP_SIZE];
            groups_sign(gclis, gtli, &reader, buf_tmp, 1, 0);
            memcpy(buf, buf_tmp, sizeof(uint16_t) * (leftover));
        }
    }
    else {
        groups_nosign(gclis, gtli, &reader, buf, group_num, safe_bytes);
        if (leftover) {
            buf += group_num * GROUP_SIZE;
            gclis += group_num;
            uint16_t buf_tmp[GROUP_SIZE];
            groups_nosign(gclis, gtli, &reader, buf_tmp, 1, 0);
            *leftover_signs_num = 0;
            for (uint32_t leftover_id = leftover; leftover_id < GROUP_SIZE; leftover_id++) {
                *leftover_signs_num += !!buf_tmp[leftover_id];
            }
            memcpy(buf, buf_tmp, sizeof(uint16_t) * (leftover));
        }
    }
    bitstream->offset = (uint32_t)(reader.mem - bitstream->mem);
    bitstream->bits_used = reader.bits_used;

    return SvtJxsErrorNone;
}

SvtJxsErrorType_t unpack_data_avx2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis, uint32_t group_size,
                                   uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num, int32_t* precinct_bits_left) {
    return unpack_data_common(bitstream,
                              buf,
                              w,
                              gclis,
                              group_size,
                              gtli,
                              sign_flag,
                              leftover_signs_num,
                              precinct_bits_left,
                              unpack_n_groups,
                              unpack_n_groups_nosign);
}

/* See unpack_raw_gclis_bytes_c(). Each byte is widened to a 16-bit lane, which then holds the high
 * nibble in its low byte and the low nibble in its high byte - the two GCLIs in stream order. */
void unpack_raw_gclis_bytes_avx2(const uint8_t* mem, uint8_t* gclis, uint32_t bytes) {
    const __m256i low_nibble = _mm256_set1_epi16(0x0F);
    uint32_t i = 0;
    for (; i + 16 <= bytes; i += 16) {
        const __m256i v = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(mem + i)));
        const __m256i out = _mm256_or_si256(_mm256_srli_epi16(v, 4), _mm256_slli_epi16(_mm256_and_si256(v, low_nibble), 8));
        _mm256_storeu_si256((__m256i*)(gclis + 2 * i), out);
    }
    for (; i < bytes; i++) {
        gclis[2 * i] = mem[i] >> 4;
        gclis[2 * i + 1] = mem[i] & 0xF;
    }
}

/* Group q of the GCLIs of a line, at gclis + 8 * q. The GCLIs of a line can start at any byte, so the
 * groups are copied with memcpy, which compiles to one move, not through a uint64_t pointer: its
 * accesses would be misaligned, which is undefined behaviour. */
static INLINE uint64_t gclis_group(const uint8_t* gclis, uint32_t q) {
    uint64_t group;
    memcpy(&group, gclis + (size_t)q * SIGNIFICANCE_GROUP_SIZE, sizeof(group));
    return group;
}

static INLINE void set_gclis_group(uint8_t* gclis, uint32_t q, uint64_t group) {
    memcpy(gclis + (size_t)q * SIGNIFICANCE_GROUP_SIZE, &group, sizeof(group));
}

/* Backward scatter of 8-byte significance groups using AVX2 fast paths for all-inactive and
 * all-active 8-group chunks, with safe backward scalar scatter for mixed chunks. */
void unpack_gclis_sig_scatter_avx2(uint8_t* gclis, const uint8_t* significances, uint32_t group_num, uint32_t src_bytes,
                                   uint8_t gtli) {
    const __m256i gtli_vec = _mm256_set1_epi8((char)gtli);
    const __m128i zero128 = _mm_setzero_si128();
    const uint64_t gtli64 = 0x0101010101010101ULL * gtli;
    uint32_t src_q = src_bytes >> 3;
    uint32_t g = group_num;

    while (g >= 8) {
        g -= 8;
        if (src_q == g + 8) {
            return;
        }
        const __m128i sig8 = _mm_loadl_epi64((const __m128i*)(significances + g));
        const uint32_t sig_mask = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(sig8, zero128)) & 0xFFu;
        if (sig_mask == 0) {
            _mm256_storeu_si256((__m256i*)(gclis + (size_t)g * SIGNIFICANCE_GROUP_SIZE), gtli_vec);
            _mm256_storeu_si256((__m256i*)(gclis + (size_t)(g + 4) * SIGNIFICANCE_GROUP_SIZE), gtli_vec);
        }
        else if (sig_mask == 0xFFu) {
            src_q -= 8;
            const __m256i v0 = _mm256_loadu_si256((const __m256i*)(gclis + (size_t)src_q * SIGNIFICANCE_GROUP_SIZE));
            const __m256i v1 = _mm256_loadu_si256((const __m256i*)(gclis + (size_t)(src_q + 4) * SIGNIFICANCE_GROUP_SIZE));
            _mm256_storeu_si256((__m256i*)(gclis + (size_t)g * SIGNIFICANCE_GROUP_SIZE), v0);
            _mm256_storeu_si256((__m256i*)(gclis + (size_t)(g + 4) * SIGNIFICANCE_GROUP_SIZE), v1);
        }
        else {
            for (int32_t j = 7; j >= 0; --j) {
                set_gclis_group(gclis, g + (uint32_t)j, (sig_mask & (1u << j)) ? gclis_group(gclis, --src_q) : gtli64);
            }
        }
    }
    while (g > 0 && src_q != g) {
        --g;
        set_gclis_group(gclis, g, (significances[g] == 0) ? gclis_group(gclis, --src_q) : gtli64);
    }
}
