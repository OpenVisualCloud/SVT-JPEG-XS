/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "Packing.h"
#include "SvtUtility.h"
#include "BitstreamReader.h"
#include "EncDec.h"
#include "Codestream.h"
#include "decoder_dsp_rtcd.h"
#include "SvtLog.h"
#include <string.h>

typedef struct vlc_reader {
    uint8_t const* mem;
    uint32_t bits_to_use;
    uint32_t bits_used;
    uint64_t register64; //Always keep 32 bits in left boundary
    uint32_t register_bits;
} vlc_reader_t;

static INLINE void vlc_reader_init(vlc_reader_t* vlc_reader, bitstream_reader_t* bitstream, int32_t param_bits_to_use) {
    vlc_reader->mem = bitstream->mem + bitstream->offset;
    vlc_reader->register64 = 0; //Always keep 32 bits in left boundary
    vlc_reader->register_bits = 0;
    vlc_reader->bits_used = 0;
    vlc_reader->bits_to_use = param_bits_to_use;
    if (bitstream->bits_used) {
        vlc_reader->register64 = ((uint64_t)((~*vlc_reader->mem) & ((1 << (8 - bitstream->bits_used)) - 1)))
            << (56 + bitstream->bits_used);
        vlc_reader->register_bits = 8 - bitstream->bits_used;
        vlc_reader->mem++;
    }
}

static INLINE uint32_t vlc_reader_end(vlc_reader_t* vlc_reader, bitstream_reader_t* bitstream) {
    bitstream->offset += (bitstream->bits_used + vlc_reader->bits_used) / 8;
    bitstream->bits_used = (bitstream->bits_used + vlc_reader->bits_used) % 8;
    return vlc_reader->bits_used;
}

static INLINE int8_t vlc_reader_get_next_value(vlc_reader_t* vlc_reader) {
    if (!(vlc_reader->register64 >> 32)) { //Because can not be more than 32 bits for test
        if (vlc_reader->register_bits <= 32) {
            /* One 64-bit load instead of "32 bits, then a loop of 16-bit top-ups".
             * The bytes of a code run from most to least significant, so the word is
             * reversed with bswap rather than assembled from bytes by shifts. The
             * condition is stricter than the former one by exactly register_bits:
             * eight bytes are read only when they are certainly there, and the end
             * of the stream keeps the previous careful path. */
            if (vlc_reader->bits_to_use >= vlc_reader->bits_used + vlc_reader->register_bits + 64) {
                uint64_t word;
                memcpy(&word, vlc_reader->mem, sizeof(word));
                word = ~SVT_BSWAP64(word);
                /* Only whole bytes are appended: the positions below register_bits must
                 * stay zero, otherwise the next refill would land on top of them. */
                const uint32_t add = (64 - vlc_reader->register_bits) & ~7u;
                const uint64_t keep = (add == 64) ? word : ((word >> (64 - add)) << (64 - add));
                vlc_reader->register64 |= keep >> vlc_reader->register_bits;
                vlc_reader->mem += add >> 3;
                vlc_reader->register_bits += add;
            }
            else if (vlc_reader->bits_to_use >= vlc_reader->bits_used + 64) {
                //Load 32
                vlc_reader->register64 |= ((uint64_t)((uint32_t)~(
                                              (((uint32_t)vlc_reader->mem[0]) << 24) | (((uint32_t)vlc_reader->mem[1]) << 16) |
                                              (((uint32_t)vlc_reader->mem[2]) << 8) | ((uint32_t)vlc_reader->mem[3]))))
                    << (32 - vlc_reader->register_bits);
                /*const __m128i shuffle_mask = _mm_setr_epi8(3, 2, 1, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255);
                __m128i val_128 = _mm_cvtsi32_si128(*(int32_t*)mem);
                val_128 = _mm_shuffle_epi8(val_128, shuffle_mask);
                val_128 = _mm_xor_si128(val_128, _mm_set1_epi32(-1));
                uint32_t val = _mm_cvtsi128_si32(val_128);
                val64 = val64 << 32 | val;
                */
                vlc_reader->mem += 4;
                vlc_reader->register_bits += 32;

                while (vlc_reader->register_bits <= 48) {
                    //Load 16
                    //vlc_reader->register64 |= ((uint64_t)((~((((uint32_t)vlc_reader->mem[0]) << 8) | (((uint32_t)vlc_reader->mem[1])))) & 0xFFFF)) << (48 - vlc_reader->register_bits);
                    vlc_reader->register64 |=
                        ((uint64_t)((uint16_t)(~((((uint16_t)vlc_reader->mem[0]) << 8) | (((uint16_t)vlc_reader->mem[1]))))))
                        << (48 - vlc_reader->register_bits);
                    vlc_reader->mem += 2;
                    vlc_reader->register_bits += 16;
                }

                /* Not see benefits to load an end in bytes.
                while (vlc_reader->register_bits <= 56) {
                    //Load 8
                    vlc_reader->register64 |= ((uint64_t)((uint8_t)(~vlc_reader->mem[0]))) << (56 - vlc_reader->register_bits);
                    vlc_reader->mem += 1;
                    vlc_reader->register_bits += 8;
                }*/
            }
            else {
                /*When bitstream can be too short, fill 0*/
                if (vlc_reader->bits_to_use > vlc_reader->bits_used + vlc_reader->register_bits) {
                    uint32_t left_bits = vlc_reader->bits_to_use - vlc_reader->bits_used - vlc_reader->register_bits;
                    for (uint8_t byte = 0; byte < 4; ++byte) {
                        if (left_bits >= 8) {
                            vlc_reader->register64 |= ((uint64_t)((uint8_t)(~(uint8_t)*vlc_reader->mem)))
                                << (56 - vlc_reader->register_bits);
                            vlc_reader->mem++;
                            left_bits -= 8;
                        }
                        else if (left_bits) {
                            vlc_reader->register64 |= ((uint64_t)(((uint8_t)(~(uint8_t)*vlc_reader->mem)) >> (8 - left_bits)))
                                << (64 - vlc_reader->register_bits - left_bits);
                            left_bits = 0;
                        }
                        /*When bitstream is too short fill 0 to not find 1 in bitstream (values in val64 are negative).*/
                        vlc_reader->register_bits += 8;
                    }
                }
                else {
                    /*Fill 0*/
                    vlc_reader->register_bits = 64;
                }
            }
        }
        assert(vlc_reader->register_bits >= 32);
        if (!(vlc_reader->register64 >> 32)) { //Because can not be more than 32 bits for test
            return -1;
        }
    }

    int8_t res = vlc_leading_run((uint32_t)(vlc_reader->register64 >> 32)); //Possible values: 1-32
    vlc_reader->register_bits -= res;
    vlc_reader->bits_used += res;
    vlc_reader->register64 <<= res;
    return res - 1;
}

static void unpack_data_single_group(bitstream_reader_t* bitstream, uint16_t* buf, int32_t size, int8_t gtli) {
    uint8_t val;
    uint32_t tmp_buf[4] = {0};
    /* A corrupt stream can carry a GCLI far above the truncation maximum: the caller's
     * budget check only verifies that the declared cost fits the remaining bits, not that
     * a single group's plane count is sane, so size can arrive here as large as 254. The
     * AVX2 and AVX512 sequential readers cap their equivalent read at TRUNCATION_MAX for
     * exactly this reason (see UnPack_avx2.c/UnPack_avx512.c); this scalar path needs the
     * same bound, or it reads far past the plane count any real group can have. */
    const int32_t read_planes = (size > TRUNCATION_MAX) ? TRUNCATION_MAX : size;
    for (int32_t bits = 0; bits < (read_planes - 1); bits++) {
        val = read_4_bits_align4(bitstream);
        tmp_buf[3] = (tmp_buf[3] | (val & 1)) << 1;
        tmp_buf[2] = (tmp_buf[2] | (val & 2)) << 1;
        tmp_buf[1] = (tmp_buf[1] | (val & 4)) << 1;
        tmp_buf[0] = (tmp_buf[0] | (val & 8)) << 1;
    }
    val = read_4_bits_align4(bitstream);
    buf[3] = (uint16_t)(((tmp_buf[3] | (val & 1)) >> 0) << gtli);
    buf[2] = (uint16_t)(((tmp_buf[2] | (val & 2)) >> 1) << gtli);
    buf[1] = (uint16_t)(((tmp_buf[1] | (val & 4)) >> 2) << gtli);
    buf[0] = (uint16_t)(((tmp_buf[0] | (val & 8)) >> 3) << gtli);
}

SvtJxsErrorType_t unpack_data_c(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis, uint32_t group_size,
                                uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num, int32_t* precinct_bits_left) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    const uint32_t group_num = w / group_size;
    const uint32_t leftover = w % group_size;

    if (sign_flag == 0) {
        uint8_t val;
        uint16_t s0, s1, s2, s3;
        for (uint32_t group = 0; group < group_num; group++) {
            memset(buf, 0, sizeof(uint16_t) * GROUP_SIZE);
            int32_t bitplanes_size = gclis[group] - gtli;
            if (bitplanes_size > 0) {
                *precinct_bits_left -= 4 * (bitplanes_size + 1);
                if (*precinct_bits_left < 0) {
                    return SvtJxsErrorDecoderInvalidBitstream;
                }
                val = read_4_bits_align4(bitstream);
                s3 = (uint16_t)((unsigned)val << (BITSTREAM_BIT_POSITION_SIGN));
                s2 = (uint16_t)((unsigned)(val & 2) << (BITSTREAM_BIT_POSITION_SIGN - 1));
                s1 = (uint16_t)((unsigned)(val & 4) << (BITSTREAM_BIT_POSITION_SIGN - 2));
                s0 = (uint16_t)((unsigned)(val & 8) << (BITSTREAM_BIT_POSITION_SIGN - 3));
                unpack_data_single_group(bitstream, buf, bitplanes_size, gtli);

                buf[0] |= s0;
                buf[1] |= s1;
                buf[2] |= s2;
                buf[3] |= s3;
            }
            buf += GROUP_SIZE;
        }
        if (leftover) {
            uint16_t buf_tmp[GROUP_SIZE] = {0};
            int32_t bitplanes_size = gclis[group_num] - gtli;
            if (bitplanes_size > 0) {
                *precinct_bits_left -= 4 * (bitplanes_size + 1);
                if (*precinct_bits_left < 0) {
                    return SvtJxsErrorDecoderInvalidBitstream;
                }
                val = read_4_bits_align4(bitstream);
                s3 = (uint16_t)((unsigned)val << (BITSTREAM_BIT_POSITION_SIGN));
                s2 = (uint16_t)((unsigned)(val & 2) << (BITSTREAM_BIT_POSITION_SIGN - 1));
                s1 = (uint16_t)((unsigned)(val & 4) << (BITSTREAM_BIT_POSITION_SIGN - 2));
                s0 = (uint16_t)((unsigned)(val & 8) << (BITSTREAM_BIT_POSITION_SIGN - 3));
                unpack_data_single_group(bitstream, buf_tmp, bitplanes_size, gtli);
                buf_tmp[0] |= s0;
                buf_tmp[1] |= s1;
                buf_tmp[2] |= s2;
                buf_tmp[3] |= s3;
            }
            memcpy(buf, buf_tmp, sizeof(uint16_t) * (leftover));
        }
    }
    else {
        for (uint32_t group = 0; group < group_num; group++) {
            memset(buf, 0, sizeof(uint16_t) * GROUP_SIZE);
            int32_t bitplanes_size = gclis[group] - gtli;
            if (bitplanes_size > 0) {
                *precinct_bits_left -= 4 * (bitplanes_size);
                if (*precinct_bits_left < 0) {
                    return SvtJxsErrorDecoderInvalidBitstream;
                }
                unpack_data_single_group(bitstream, buf, bitplanes_size, gtli);
            }
            buf += GROUP_SIZE;
        }
        if (leftover) {
            uint16_t buf_tmp[GROUP_SIZE] = {0};
            int32_t bitplanes_size = gclis[group_num] - gtli;
            if (bitplanes_size > 0) {
                *precinct_bits_left -= 4 * (bitplanes_size);
                if (*precinct_bits_left < 0) {
                    return SvtJxsErrorDecoderInvalidBitstream;
                }
                unpack_data_single_group(bitstream, buf_tmp, bitplanes_size, gtli);
            }
            *leftover_signs_num = 0;
            for (uint32_t leftover_id = leftover; leftover_id < GROUP_SIZE; leftover_id++) {
                *leftover_signs_num += !!buf_tmp[leftover_id];
            }
            memcpy(buf, buf_tmp, sizeof(uint16_t) * (leftover));
        }
    }
    return SvtJxsErrorNone;
}

SvtJxsErrorType_t unpack_sign_c(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint32_t group_size,
                                uint8_t leftover_signs_num, int32_t* precinct_bits_left) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);

    for (uint32_t i = 0; i < w; i++) {
        if (buf[i] != 0) {
            (*precinct_bits_left)--;
            if (*precinct_bits_left >= 0) {
                uint16_t sign = read_1_bit(bitstream);
                buf[i] |= sign << BITSTREAM_BIT_POSITION_SIGN;
            }
            else {
                return SvtJxsErrorDecoderInvalidBitstream;
            }
        }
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

/* Raw GCLI coding: one nibble per GCLI, the first GCLI in the high nibble of a byte. Each byte
 * becomes two GCLIs. */
void unpack_raw_gclis_bytes_c(const uint8_t* mem, uint8_t* gclis, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) {
        gclis[2 * i] = mem[i] >> 4;
        gclis[2 * i + 1] = mem[i] & 0xF;
    }
}

/* The caller has already checked that the w nibbles are within the precinct. A GCLI left over at
 * either end, where the line does not start or end on a byte boundary, is read one nibble at a
 * time; the whole bytes in between go to the dispatched kernel. */
void unpack_raw_gclis(bitstream_reader_t* bitstream, uint8_t* gclis, uint32_t w) {
    uint32_t i = 0;
    if (w > 0 && bitstream->bits_used == 4) {
        gclis[i++] = read_4_bits_align4(bitstream);
    }
    const uint32_t bytes = (w - i) / 2;
    unpack_raw_gclis_bytes(bitstream->mem + bitstream->offset, gclis + i, bytes);
    bitstream->offset += bytes;
    i += 2 * bytes;
    if (i < w) {
        gclis[i] = read_4_bits_align4(bitstream);
    }
}

static INLINE void unpack_gclis_significance(bitstream_reader_t* bitstream, precinct_band_t* b_data, precinct_band_info_t* b_info,
                                             uint32_t ypos) {
    uint8_t* data = b_data->significance_data + ypos * b_info->significance_width;
    const uint32_t width = b_info->significance_width;
    if (width == 0) {
        return;
    }

#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || defined(_MSC_VER)
    const uint32_t u = bitstream->bits_used;
    const uint32_t total_bits = u + width;
    const uint32_t bytes_needed = (total_bits + 7u) >> 3;
    if (bitstream->offset <= bitstream->size && bytes_needed <= bitstream->size - bitstream->offset) {
        const uint8_t* src = bitstream->mem + bitstream->offset;
        uint32_t i = 0;
        if (u == 0) {
            for (; i + 8u <= width; i += 8u) {
                const uint64_t spread = (((uint64_t)(*src++) * 0x8040201008040201ULL) >> 7) & 0x0101010101010101ULL;
                memcpy(data + i, &spread, sizeof(spread));
            }
            const uint32_t rem = width - i;
            if (rem) {
                const uint64_t spread = (((uint64_t)(*src) * 0x8040201008040201ULL) >> 7) & 0x0101010101010101ULL;
                memcpy(data + i, &spread, rem);
            }
        }
        else {
            const uint32_t rshift = 8u - u;
            for (; i + 8u <= width; i += 8u) {
                const uint32_t word = ((uint32_t)src[0] << 8) | (uint32_t)src[1];
                const uint32_t b8 = (word >> rshift) & 0xFFu;
                const uint64_t spread = (((uint64_t)b8 * 0x8040201008040201ULL) >> 7) & 0x0101010101010101ULL;
                memcpy(data + i, &spread, sizeof(spread));
                src++;
            }
            const uint32_t rem = width - i;
            if (rem) {
                const uint32_t b8 = (u + rem > 8u) ? ((((uint32_t)src[0] << 8) | (uint32_t)src[1]) >> rshift) & 0xFFu
                                                   : ((uint32_t)src[0] << u) & 0xFFu;
                const uint64_t spread = (((uint64_t)b8 * 0x8040201008040201ULL) >> 7) & 0x0101010101010101ULL;
                memcpy(data + i, &spread, rem);
            }
        }
        bitstream->offset += total_bits >> 3;
        bitstream->bits_used = total_bits & 7u;
        return;
    }
#endif
    for (uint32_t i = 0; i < width; i++) {
        data[i] = read_1_bit(bitstream);
    }
}

static INLINE void vpred_reconstruct_gclis(uint8_t* dst, const uint8_t* src_x, const uint8_t* top, uint32_t count,
                                           uint8_t gtli, uint8_t t) {
    for (uint32_t i = 0; i < count; i++) {
        const int m_top = (top[i] > t) ? (int)top[i] : (int)t;
        const int treshold = m_top - (int)gtli;
        const int x = (int)(int8_t)src_x[i];
        const int half = (x + 1) >> 1;
        const int delta_m = (x > 2 * treshold) ? (x - treshold) : ((x & 1) ? -half : half);
        dst[i] = (uint8_t)(m_top + delta_m);
    }
}

/* Forward declaration: unpack_gclis_unary is defined right below and shared with zero-prediction paths. */
static INLINE SvtJxsErrorType_t unpack_gclis_unary(bitstream_reader_t* bitstream, uint8_t* out, uint32_t count, int8_t gtli,
                                                   int32_t* precinct_bits_left);

/*Return 0 if read success, Negative when return error.
  Pointer to precinct_bits_left, if success subtract number of reads bits.*/
SvtJxsErrorType_t unpack_verical_pred_gclis_significance(bitstream_reader_t* bitstream, precinct_band_t* b_data,
                                                         precinct_band_t* b_data_top, precinct_band_info_t* b_info,
                                                         const int ypos, int run_mode, int32_t band_max_lines,
                                                         int32_t* precinct_bits_left) {
    const uint8_t gtli = b_data->gtli;
    const uint8_t gtli_top = (ypos == 0) ? (b_data_top->gtli) : (gtli);
    const uint8_t t = MAX(gtli_top, gtli);
    const uint32_t gcli_width = b_info->gcli_width;
    const uint8_t* gclis_top = (ypos == 0) ? (b_data_top->gcli_data + (band_max_lines - 1) * gcli_width)
                                           : (b_data->gcli_data + (ypos - 1) * gcli_width);

    uint8_t* gclis = b_data->gcli_data + ypos * gcli_width;
    const uint8_t* significances = b_data->significance_data + ypos * b_info->significance_width;
    const uint32_t group_num = (gcli_width / SIGNIFICANCE_GROUP_SIZE);
    const uint32_t leftover = (gcli_width % SIGNIFICANCE_GROUP_SIZE);

    uint32_t insig = 0;
    for (uint32_t group_idx = 0; group_idx < group_num; group_idx++) {
        assert(significances[group_idx] <= 1);
        insig += significances[group_idx];
    }
    uint32_t count = (group_num - insig) * SIGNIFICANCE_GROUP_SIZE;
    if (leftover && !significances[group_num]) {
        count += leftover;
    }

    if (count == 0) {
        if (run_mode) {
            memset(gclis, gtli, gcli_width);
        }
        else {
            for (uint32_t i = 0; i < gcli_width; i++) {
                gclis[i] = (gclis_top[i] > t) ? gclis_top[i] : t;
            }
        }
        return SvtJxsErrorNone;
    }

    /* Decode all significant groups' unary codes in one SIMD pass into the start of gclis, then
     * scatter & reconstruct backwards so every group is written without overwriting unread codes. */
    const SvtJxsErrorType_t ret = unpack_gclis_unary(bitstream, gclis, count, 0, precinct_bits_left);

    uint32_t src = count;
    if (leftover) {
        uint8_t* dst = gclis + group_num * SIGNIFICANCE_GROUP_SIZE;
        const uint8_t* top = gclis_top + group_num * SIGNIFICANCE_GROUP_SIZE;
        if (!significances[group_num]) {
            src -= leftover;
            uint8_t x_tmp[SIGNIFICANCE_GROUP_SIZE];
            memcpy(x_tmp, gclis + src, leftover);
            vpred_reconstruct_gclis(dst, x_tmp, top, leftover, gtli, t);
        }
        else if (run_mode) {
            memset(dst, gtli, leftover);
        }
        else {
            for (uint32_t i = 0; i < leftover; i++) {
                dst[i] = (top[i] > t) ? top[i] : t;
            }
        }
    }

    for (uint32_t group_idx = group_num; group_idx-- > 0;) {
        uint8_t* dst = gclis + group_idx * SIGNIFICANCE_GROUP_SIZE;
        const uint8_t* top = gclis_top + group_idx * SIGNIFICANCE_GROUP_SIZE;
        if (!significances[group_idx]) {
            src -= SIGNIFICANCE_GROUP_SIZE;
            uint8_t x_tmp[SIGNIFICANCE_GROUP_SIZE];
            memcpy(x_tmp, gclis + src, SIGNIFICANCE_GROUP_SIZE);
            vpred_reconstruct_gclis(dst, x_tmp, top, SIGNIFICANCE_GROUP_SIZE, gtli, t);
        }
        else if (run_mode) {
            memset(dst, gtli, SIGNIFICANCE_GROUP_SIZE);
        }
        else {
            for (uint32_t i = 0; i < SIGNIFICANCE_GROUP_SIZE; i++) {
                dst[i] = (top[i] > t) ? top[i] : t;
            }
        }
    }

    return ret;
}

/*Return 0 if read success, Negative when return error.
  Pointer to precinct_bits_left, if success subtract number of reads bits.*/
SvtJxsErrorType_t unpack_verical_pred_gclis_no_significance(bitstream_reader_t* bitstream, precinct_band_t* b_data,
                                                            precinct_band_t* b_data_top, precinct_band_info_t* b_info,
                                                            const int ypos, int32_t band_max_lines, int32_t* precinct_bits_left) {
    const uint8_t gtli = b_data->gtli;
    const uint8_t gtli_top = (ypos == 0) ? (b_data_top->gtli) : (gtli);
    const uint8_t t = MAX(gtli_top, gtli);
    const uint32_t gcli_width = b_info->gcli_width;
    const uint8_t* gclis_top = (ypos == 0) ? (b_data_top->gcli_data + (band_max_lines - 1) * gcli_width)
                                           : (b_data->gcli_data + (ypos - 1) * gcli_width);
    uint8_t* gclis = b_data->gcli_data + ypos * gcli_width;

    const SvtJxsErrorType_t ret = unpack_gclis_unary(bitstream, gclis, gcli_width, 0, precinct_bits_left);
    vpred_reconstruct_gclis(gclis, gclis, gclis_top, gcli_width, gtli, t);
    return ret;
}

/* The C version decodes nothing and is never called: unpack_gclis_unary sees it
 * in the RTCD slot and goes to the scalar reader directly. It exists only
 * because every slot needs a C entry. The SIMD ones (see UnPack_avx2.c and
 * UnPack_avx512.c) take the bulk of the line and leave only the last bytes. */
uint32_t unpack_gclis_unary_run_c(const uint8_t* mem, uint32_t* bit_pos, uint32_t byte_limit, uint8_t* out, uint32_t count,
                                  int8_t gtli, int32_t* error) {
    UNUSED(mem);
    UNUSED(bit_pos);
    UNUSED(byte_limit);
    UNUSED(out);
    UNUSED(count);
    UNUSED(gtli);
    *error = 0;
    return 0;
}

/* count codes one at a time with the scalar reader. */
static SvtJxsErrorType_t unpack_gclis_unary_scalar(bitstream_reader_t* bitstream, uint8_t* out, uint32_t count, int8_t gtli,
                                                   int32_t* precinct_bits_left) {
    vlc_reader_t vlc_reader;
    vlc_reader_init(&vlc_reader, bitstream, *precinct_bits_left);
    int8_t error = 0;
    for (uint32_t i = 0; i < count; i++) {
        int8_t res = vlc_reader_get_next_value(&vlc_reader);
        error |= res;
        out[i] = gtli + res;
    }

    /*Check only error at the end.*/
    if (error < 0) {
        return SvtJxsErrorDecoderInvalidBitstream;
    }
    *precinct_bits_left -= vlc_reader_end(&vlc_reader, bitstream);
    return SvtJxsErrorNone;
}

/* count codes: the bulk through unpack_gclis_unary_run, the rest - and all of
 * them on a build without a fast version - with the scalar reader.
 *
 * On a corrupt stream the line is redone from its start with the scalar reader
 * alone, so the output, the error and the reader state it leaves behind stay
 * exactly what they were before the fast path existed. */
static INLINE SvtJxsErrorType_t unpack_gclis_unary(bitstream_reader_t* bitstream, uint8_t* out, uint32_t count, int8_t gtli,
                                                   int32_t* precinct_bits_left) {
    /* No fast version: skip the indirect call and the reader state copy */
    if (unpack_gclis_unary_run == unpack_gclis_unary_run_c || *precinct_bits_left <= 0) {
        return unpack_gclis_unary_scalar(bitstream, out, count, gtli, precinct_bits_left);
    }
    const uint32_t start_offset = bitstream->offset;
    const uint32_t start_bits_used = bitstream->bits_used;
    const int32_t start_bits_left = *precinct_bits_left;
    /* Positions are counted from the start of the current byte, so the load limit covers the
     * bits of this byte that were already consumed as well. */
    uint32_t pos = start_bits_used;
    const uint32_t byte_limit = (start_bits_used + (uint32_t)start_bits_left) >> 3;
    int32_t err = 0;
    const uint32_t done = unpack_gclis_unary_run(bitstream->mem + start_offset, &pos, byte_limit, out, count, gtli, &err);
    if (!err) {
        *precinct_bits_left -= (int32_t)(pos - start_bits_used);
        bitstream->offset = start_offset + (pos >> 3);
        bitstream->bits_used = pos & 7;
        if (done == count) {
            return SvtJxsErrorNone;
        }
        if (unpack_gclis_unary_scalar(bitstream, out + done, count - done, gtli, precinct_bits_left) == SvtJxsErrorNone) {
            return SvtJxsErrorNone;
        }
        bitstream->offset = start_offset;
        bitstream->bits_used = start_bits_used;
        *precinct_bits_left = start_bits_left;
    }
    return unpack_gclis_unary_scalar(bitstream, out, count, gtli, precinct_bits_left);
}

/*Return 0 if read success, Negative when return error.
  Pointer to precinct_bits_left, if success subtract number of reads bits.*/
SvtJxsErrorType_t unpack_pred_zero_gclis_no_significance(bitstream_reader_t* bitstream, precinct_band_t* b_data,
                                                         precinct_band_info_t* b_info, const int ypos,
                                                         int32_t* precinct_bits_left) {
    const uint32_t gcli_width = b_info->gcli_width;
    uint8_t* gclis = b_data->gcli_data + ypos * gcli_width;
    return unpack_gclis_unary(bitstream, gclis, gcli_width, b_data->gtli, precinct_bits_left);
}

void unpack_gclis_sig_scatter_c(uint8_t* gclis, const uint8_t* significances, uint32_t group_num, uint32_t src_bytes,
                                uint8_t gtli) {
    uint32_t src = src_bytes;
    for (uint32_t group_idx = group_num; group_idx-- > 0;) {
        uint8_t* dst = gclis + group_idx * SIGNIFICANCE_GROUP_SIZE;
        if (!significances[group_idx]) {
            src -= SIGNIFICANCE_GROUP_SIZE;
            if (dst == gclis + src) {
                /* every group below is significant and already in place */
                break;
            }
            memmove(dst, gclis + src, SIGNIFICANCE_GROUP_SIZE);
        }
        else {
            memset(dst, gtli, SIGNIFICANCE_GROUP_SIZE);
        }
    }
}

/*Return 0 if read success, Negative when return error.
  Pointer to precinct_bits_left, if success subtract number of reads bits.*/
SvtJxsErrorType_t unpack_pred_zero_gclis_significance(bitstream_reader_t* bitstream, precinct_band_t* b_data,
                                                      precinct_band_info_t* b_info, const int ypos, int32_t* precinct_bits_left) {
    const int8_t gtli = b_data->gtli;
    const uint32_t gcli_width = b_info->gcli_width;

    uint8_t* gclis = b_data->gcli_data + ypos * gcli_width;
    const uint8_t* significances = b_data->significance_data + ypos * b_info->significance_width;
    const uint32_t group_num = (gcli_width / SIGNIFICANCE_GROUP_SIZE);
    const uint32_t leftover = (gcli_width % SIGNIFICANCE_GROUP_SIZE);

    /* Only the significant groups have codes in the stream, and they follow each other with
     * nothing in between, so they are one run of codes as on a line without significance.
     * They are decoded in one go into the start of the line, which lets the fast reader
     * take whole runs of them instead of a group at a time, and then moved to their groups
     * from the last one down, the others filled with gtli. A group never moves towards the
     * start of the line, so walking down never overwrites codes not yet moved. */
    uint32_t insig = 0;
    for (uint32_t group_idx = 0; group_idx < group_num; group_idx++) {
        assert(significances[group_idx] <= 1);
        insig += significances[group_idx];
    }
    uint32_t count = (group_num - insig) * SIGNIFICANCE_GROUP_SIZE;
    if (leftover && !significances[group_num]) {
        count += leftover;
    }

    if (count == 0) {
        memset(gclis, gtli, gcli_width);
        return SvtJxsErrorNone;
    }

    /* On a corrupt stream the codes are moved all the same, so the groups read before the error are
     * where they were when the codes were read a group at a time. */
    const SvtJxsErrorType_t ret = unpack_gclis_unary(bitstream, gclis, count, gtli, precinct_bits_left);

    uint32_t src = count;
    if (leftover) {
        uint8_t* dst = gclis + group_num * SIGNIFICANCE_GROUP_SIZE;
        if (!significances[group_num]) {
            src -= leftover;
            memmove(dst, gclis + src, leftover);
        }
        else {
            memset(dst, gtli, leftover);
        }
    }
    unpack_gclis_sig_scatter(gclis, significances, group_num, src, (uint8_t)gtli);
    return ret;
}

SvtJxsErrorType_t unpack_precinct(bitstream_reader_t* bitstream, precinct_t* prec, precinct_t* prec_top, const pi_t* pi,
                                  const picture_header_dynamic_t* picture_header_dynamic, uint32_t verbose) {
    uint32_t len_before_subpkt_bytes = 0;
    CodingModeFlag coding_modes[MAX_BANDS_NUM];
    uint32_t subpkt_len_bytes;

    /***************Precinct header BEGIN****************/
    if (!bitstream_reader_is_enough_bytes(bitstream, 5 + DIV_ROUND_UP(pi->bands_num_exists * 2, 8))) {
        return SvtJxsErrorDecoderBitstreamTooShort;
    }
    const uint32_t precinct_len_bytes = read_24_bits(bitstream);
    if (precinct_len_bytes > PRECINCT_MAX_BYTES_SIZE) {
        return SvtJxsErrorDecoderInvalidBitstream;
    }
    const uint8_t quantization = read_8_bits(bitstream);
    const uint8_t refinement = read_8_bits(bitstream);
    const int32_t long_hdr = picture_header_dynamic->hdr_Lh || (!pi->use_short_header);

    for (uint32_t band = 0; band < pi->bands_num_all; ++band) {
        if (pi->global_band_info[band].band_id == BAND_NOT_EXIST) {
            coding_modes[band] = CODING_MODE_FLAG_INVALID;
            continue;
        }
        coding_modes[band] = read_2_bit(bitstream);
        if (prec_top == NULL && (coding_modes[band] & CODING_MODE_FLAG_VERTICAL_PRED)) {
            if (verbose >= VERBOSE_ERRORS) {
                SVT_ERROR("Error: First precinct in Slice could not have Vertical Prediction!\n");
            }
            return SvtJxsErrorDecoderInvalidBitstream;
        }
    }
    align_bitstream_reader_to_next_byte(bitstream);
    /***************Precinct header END****************/

    /*Bits left calculate from end of header*/
    if ((precinct_len_bytes >= (1 << 20)) || !bitstream_reader_is_enough_bytes(bitstream, precinct_len_bytes)) {
        return SvtJxsErrorDecoderBitstreamTooShort;
    }
    int32_t precinct_bits_left = precinct_len_bytes * 8;
    const uint32_t byte_pos_precinct = bitstream_reader_get_used_bytes(bitstream);

    // Equivalent to: Table C.10 - Computation of the truncation position
    precinct_compute_truncation_light(pi, prec, quantization, refinement);
    memset(prec->band_nz_mask, 0, sizeof(prec->band_nz_mask));
    packet_header_t pkt_header;
    /* Fuse data unpack with deadzone dequantization and sign-magnitude conversion when signs are
     * inline (hdr_Fs == 0) and deadzone quantization is active. Keep this condition strictly in
     * sync with Decoder.c where the separate inv_precinct_calculate_data() pass is skipped. */
    const int fuse_dq = (picture_header_dynamic->hdr_Fs == 0) && (picture_header_dynamic->hdr_Qpih == QUANT_TYPE_DEADZONE) &&
        (unpack_data_dequant_inv_sign != NULL);
    /* Fuse sign sub-packet unpack with deadzone dequantization and sign-magnitude conversion when
     * separate signs are active (hdr_Fs != 0) and deadzone quantization is active. Keep strictly in
     * sync with Decoder.c where the separate inv_precinct_calculate_data() pass is skipped. */
    const int fuse_sign_dq = (picture_header_dynamic->hdr_Fs != 0) &&
        (picture_header_dynamic->hdr_Qpih == QUANT_TYPE_DEADZONE) && (unpack_sign_dequant_inv_sign != NULL);

    for (uint32_t packet_idx = 0; packet_idx < pi->packets_num; packet_idx++) {
        /***************Packet header BEGIN****************/
        // Packet header exist if at least one band is included, for 420 some bands does not exist
        // Empty packets can happen for last precinct in slice
        int8_t skip_packet = 1;
        for (uint32_t band_idx = pi->packets[packet_idx].band_start; band_idx < pi->packets[packet_idx].band_stop; band_idx++) {
            assert(pi->global_band_info[band_idx].band_id != BAND_NOT_EXIST);
            const uint32_t b = pi->global_band_info[band_idx].band_id;
            const uint32_t c = pi->global_band_info[band_idx].comp_id;
            const uint32_t ypos = pi->packets[packet_idx].line_idx;
            if (ypos < prec->p_info->b_info[c][b].height) {
                const int32_t packet_header_size_bytes = long_hdr ? 7 : 5;
                const int32_t packet_header_size_bits = packet_header_size_bytes * 8;
                precinct_bits_left -= packet_header_size_bits;
                if (precinct_bits_left < 0) {
                    return SvtJxsErrorDecoderInvalidBitstream;
                }
                // Fix: Validate that the underlying buffer has enough bytes before
                // calling get_packet_header(), which reads directly from memory
                // without bounds checking.
                if (!bitstream_reader_is_enough_bytes(bitstream, packet_header_size_bytes)) {
                    return SvtJxsErrorDecoderBitstreamTooShort;
                }
                get_packet_header(bitstream, long_hdr, &pkt_header);
                skip_packet = 0;
                break;
            }
        }
        if (skip_packet) {
            continue;
        }
        /***************Packet header END****************/
        if ((uint32_t)precinct_bits_left < ((pkt_header.data_len + pkt_header.gcli_len + pkt_header.sign_len) * 8)) {
            return SvtJxsErrorDecoderInvalidBitstream;
        }

        if (pkt_header.raw_mode_flag) {
            len_before_subpkt_bytes = (int)bitstream_reader_get_used_bytes(bitstream);
            /*************GCLI sub-packet BEGIN****************************/
            for (uint32_t band_idx = pi->packets[packet_idx].band_start; band_idx < pi->packets[packet_idx].band_stop;
                 band_idx++) {
                assert(pi->global_band_info[band_idx].band_id != BAND_NOT_EXIST);
                const uint32_t b = pi->global_band_info[band_idx].band_id;
                const uint32_t c = pi->global_band_info[band_idx].comp_id;
                const uint32_t ypos = pi->packets[packet_idx].line_idx;
                const uint32_t gcli_w = prec->p_info->b_info[c][b].gcli_width;
                if (ypos < prec->p_info->b_info[c][b].height) {
                    precinct_bits_left -= gcli_w * 4;
                    if (precinct_bits_left < 0) {
                        return SvtJxsErrorDecoderInvalidBitstream;
                    }
                    unpack_raw_gclis(bitstream, prec->bands[c][b].gcli_data + ypos * gcli_w, gcli_w);
                }
            }
        }
        else {
            /***************Significance sub-packet BEGIN****************/
            //This sub-packet is optional. It is only included if bit #1 of the D[p,b] field of the precinct header is set to 1 and
            //the raw mode override flag Dr[p,s] is set to 0.
            for (uint32_t band_idx = pi->packets[packet_idx].band_start; band_idx < pi->packets[packet_idx].band_stop;
                 band_idx++) {
                assert(pi->global_band_info[band_idx].band_id != BAND_NOT_EXIST);
                const uint32_t b = pi->global_band_info[band_idx].band_id;
                const uint32_t c = pi->global_band_info[band_idx].comp_id;
                const uint32_t ypos = pi->packets[packet_idx].line_idx;
                if (ypos < prec->p_info->b_info[c][b].height) {
                    assert(coding_modes[band_idx] != CODING_MODE_FLAG_INVALID);
                    if (coding_modes[band_idx] & CODING_MODE_FLAG_SIGNIFICANCE) {
                        precinct_bits_left -= prec->p_info->b_info[c][b].significance_width;
                        if (precinct_bits_left < 0) {
                            return SvtJxsErrorDecoderInvalidBitstream;
                        }
                        unpack_gclis_significance(bitstream, &prec->bands[c][b], &prec->p_info->b_info[c][b], ypos);
                    }
                }
            }

            align_bitstream_reader_to_next_byte(bitstream);
            precinct_bits_left -= precinct_bits_left & 7; /*Align left bits to byte.*/
            /***************Significance sub-packet END****************/
            len_before_subpkt_bytes = (int)bitstream_reader_get_used_bytes(bitstream);

            /*************GCLI sub-packet BEGIN****************************/
            for (uint32_t band_idx = pi->packets[packet_idx].band_start; band_idx < pi->packets[packet_idx].band_stop;
                 band_idx++) {
                assert(pi->global_band_info[band_idx].band_id != BAND_NOT_EXIST);
                const uint32_t b = pi->global_band_info[band_idx].band_id;
                const uint32_t c = pi->global_band_info[band_idx].comp_id;
                const uint32_t ypos = pi->packets[packet_idx].line_idx;
                if (ypos < prec->p_info->b_info[c][b].height) {
                    assert(coding_modes[band_idx] != CODING_MODE_FLAG_INVALID);
                    if (coding_modes[band_idx] & CODING_MODE_FLAG_SIGNIFICANCE) {
                        //Vertical prediction
                        if (coding_modes[band_idx] & CODING_MODE_FLAG_VERTICAL_PRED) {
                            SvtJxsErrorType_t ret = unpack_verical_pred_gclis_significance(
                                bitstream,
                                &prec->bands[c][b],
                                &prec_top->bands[c][b],
                                &prec->p_info->b_info[c][b],
                                ypos,
                                picture_header_dynamic->hdr_Rm,
                                pi->components[c].bands[b].height_lines_num,
                                &precinct_bits_left);
                            if (ret) {
                                if (verbose >= VERBOSE_ERRORS) {
                                    SVT_ERROR(
                                            "Error: Invalid Variable Length Coding, Vertical Prediction Significance!!!\n");
                                }
                                return SvtJxsErrorDecoderInvalidBitstream;
                            }
                        }
                        //prediction from zero
                        else {
                            SvtJxsErrorType_t ret = unpack_pred_zero_gclis_significance(
                                bitstream, &prec->bands[c][b], &prec->p_info->b_info[c][b], ypos, &precinct_bits_left);
                            if (ret) {
                                if (verbose >= VERBOSE_ERRORS) {
                                    SVT_ERROR("Error: Invalid Variable Length Coding, Predict from zero Significance!!!\n");
                                }
                                return SvtJxsErrorDecoderInvalidBitstream;
                            }
                        }
                    }
                    else {
                        //Vertical prediction
                        if (coding_modes[band_idx] & CODING_MODE_FLAG_VERTICAL_PRED) {
                            SvtJxsErrorType_t ret = unpack_verical_pred_gclis_no_significance(
                                bitstream,
                                &prec->bands[c][b],
                                &prec_top->bands[c][b],
                                &prec->p_info->b_info[c][b],
                                ypos,
                                pi->components[c].bands[b].height_lines_num,
                                &precinct_bits_left);
                            if (ret) {
                                if (verbose >= VERBOSE_ERRORS) {
                                    SVT_ERROR(
                                            "Error: Invalid Variable Length Coding, Vertical Prediction Non Significance!!!\n");
                                }
                                return SvtJxsErrorDecoderInvalidBitstream;
                            }
                        }
                        //prediction from zero
                        else {
                            SvtJxsErrorType_t ret = unpack_pred_zero_gclis_no_significance(
                                bitstream, &prec->bands[c][b], &prec->p_info->b_info[c][b], ypos, &precinct_bits_left);
                            if (ret) {
                                if (verbose >= VERBOSE_ERRORS) {
                                    SVT_ERROR(
                                            "Error: Invalid Variable Length Coding, Predict from zero Non Significance!!!\n");
                                }
                                return SvtJxsErrorDecoderInvalidBitstream;
                            }
                        }
                    }
                }
            }
        }
        align_bitstream_reader_to_next_byte(bitstream);
        precinct_bits_left -= precinct_bits_left & 7; /*Align left bits to byte.*/
        /*************GCLI sub-packet END****************************/

        subpkt_len_bytes = bitstream_reader_get_used_bytes(bitstream) - len_before_subpkt_bytes;
        if (subpkt_len_bytes != (pkt_header.gcli_len)) {
            int32_t leftover = (int32_t)pkt_header.gcli_len - (int32_t)subpkt_len_bytes;
            if (leftover > 0 && bitstream_reader_is_enough_bytes(bitstream, leftover)) {
                if (verbose >= VERBOSE_WARNINGS) {
                    SVT_WARN("WARNING: (GCLI) skipped=%d\n", leftover);
                }
                bitstream_reader_add_padding(bitstream, leftover);
                // Fix: Deduct padding from budget to prevent drift between
                // precinct_bits_left and actual bitstream position.
                precinct_bits_left -= leftover * 8;
            }
            else {
                if (verbose >= VERBOSE_ERRORS) {
                    SVT_ERROR(
                            "Error: (GCLI) corruption detected - unpacked=%d , expected=%d\n",
                            subpkt_len_bytes,
                            pkt_header.gcli_len);
                }
                return SvtJxsErrorDecoderInvalidBitstream;
            }
        }

        len_before_subpkt_bytes = (int)bitstream_reader_get_used_bytes(bitstream);

        /*************Data sub-packet BEGIN****************************/
        for (uint32_t band_idx = pi->packets[packet_idx].band_start; band_idx < pi->packets[packet_idx].band_stop; band_idx++) {
            assert(pi->global_band_info[band_idx].band_id != BAND_NOT_EXIST);
            const uint32_t b = pi->global_band_info[band_idx].band_id;
            const uint32_t c = pi->global_band_info[band_idx].comp_id;
            const uint32_t data_w = prec->p_info->b_info[c][b].width;
            const uint32_t gcli_w = prec->p_info->b_info[c][b].gcli_width;
            const uint32_t ypos = pi->packets[packet_idx].line_idx;
            assert(ypos < MAX_BAND_LINES);
            if (ypos < prec->p_info->b_info[c][b].height) {
                const int8_t gtli = prec->bands[c][b].gtli;
                const int32_t bits_before = precinct_bits_left;
                SvtJxsErrorType_t ret;
                if (fuse_dq) {
                    ret = unpack_data_dequant_inv_sign(bitstream,
                                                       prec->bands[c][b].coeff_data + ypos * pi->components[c].bands[b].width,
                                                       data_w,
                                                       prec->bands[c][b].gcli_data + ypos * gcli_w,
                                                       pi->coeff_group_size,
                                                       gtli,
                                                       &precinct_bits_left);
                }
                else {
                    ret = unpack_data(bitstream,
                                      prec->bands[c][b].coeff_data + ypos * pi->components[c].bands[b].width,
                                      data_w,
                                      prec->bands[c][b].gcli_data + ypos * gcli_w,
                                      pi->coeff_group_size,
                                      gtli,
                                      picture_header_dynamic->hdr_Fs,
                                      &prec->bands[c][b].leftover_signs_to_read[ypos],
                                      &precinct_bits_left);
                }

                if (ret) {
                    if (verbose >= VERBOSE_ERRORS) {
                        SVT_ERROR("Error: unpack_data, invalid bitstream!!!\n");
                    }
                    return SvtJxsErrorDecoderInvalidBitstream;
                }
                if (precinct_bits_left != bits_before) {
                    prec->band_nz_mask[c] |= ((uint64_t)1 << (4u * b + ypos));
                }
            }
        }
        align_bitstream_reader_to_next_byte(bitstream);
        precinct_bits_left -= precinct_bits_left & 7; /*Align left bits to byte.*/
        /*************Data sub-packet END****************************/

        subpkt_len_bytes = bitstream_reader_get_used_bytes(bitstream) - len_before_subpkt_bytes;
        if (subpkt_len_bytes != (pkt_header.data_len)) {
            int32_t leftover = (int32_t)pkt_header.data_len - (int32_t)subpkt_len_bytes;
            if (leftover > 0 && bitstream_reader_is_enough_bytes(bitstream, leftover)) {
                if (verbose >= VERBOSE_WARNINGS) {
                    SVT_WARN("WARNING: (DATA) skipped=%d\n", leftover);
                }
                bitstream_reader_add_padding(bitstream, leftover);
                // Fix: Deduct padding from budget to prevent drift between
                // precinct_bits_left and actual bitstream position.
                precinct_bits_left -= leftover * 8;
            }
            else {
                if (verbose >= VERBOSE_ERRORS) {
                    SVT_ERROR(
                            "Error: (DATA) corruption detected - unpacked=%d , expected=%d\n",
                            subpkt_len_bytes,
                            pkt_header.data_len);
                }
                return SvtJxsErrorDecoderInvalidBitstream;
            }
        }

        /*************Sign sub-packet BEGIN****************************/
        if (picture_header_dynamic->hdr_Fs) {
            len_before_subpkt_bytes = (int)bitstream_reader_get_used_bytes(bitstream);
            for (uint32_t band_idx = pi->packets[packet_idx].band_start; band_idx < pi->packets[packet_idx].band_stop;
                 band_idx++) {
                assert(pi->global_band_info[band_idx].band_id != BAND_NOT_EXIST);
                const uint32_t b = pi->global_band_info[band_idx].band_id;
                const uint32_t c = pi->global_band_info[band_idx].comp_id;
                const uint32_t data_w = prec->p_info->b_info[c][b].width;
                const uint32_t ypos = pi->packets[packet_idx].line_idx;
                if (ypos < prec->p_info->b_info[c][b].height) {
                    if (!PRECINCT_BAND_LINE_NZ(prec->band_nz_mask[c], b, ypos)) {
                        continue;
                    }
                    SvtJxsErrorType_t ret = fuse_sign_dq
                        ? unpack_sign_dequant_inv_sign(bitstream,
                                                       prec->bands[c][b].coeff_data + ypos * pi->components[c].bands[b].width,
                                                       data_w,
                                                       pi->coeff_group_size,
                                                       prec->bands[c][b].gtli,
                                                       prec->bands[c][b].leftover_signs_to_read[ypos],
                                                       &precinct_bits_left)
                        : unpack_sign(bitstream,
                                      prec->bands[c][b].coeff_data + ypos * pi->components[c].bands[b].width,
                                      data_w,
                                      pi->coeff_group_size,
                                      prec->bands[c][b].leftover_signs_to_read[ypos],
                                      &precinct_bits_left);
                    if (ret) {
                        if (verbose >= VERBOSE_ERRORS) {
                            SVT_ERROR("Error: unpack_sign, invalid bitstream!!!\n");
                        }
                        return SvtJxsErrorDecoderInvalidBitstream;
                    }
                }
            }
            align_bitstream_reader_to_next_byte(bitstream);
            precinct_bits_left -= precinct_bits_left & 7; /*Align left bits to byte.*/
                                                          /*************Sign sub-packet END****************************/
            subpkt_len_bytes = bitstream_reader_get_used_bytes(bitstream) - len_before_subpkt_bytes;
            if (subpkt_len_bytes != ((uint32_t)pkt_header.sign_len)) {
                int32_t leftover = (int32_t)pkt_header.sign_len - (int32_t)subpkt_len_bytes;
                if (leftover > 0 && bitstream_reader_is_enough_bytes(bitstream, leftover)) {
                    if (verbose >= VERBOSE_WARNINGS) {
                        SVT_WARN("WARNING: (SIGN) skipped=%d\n", leftover);
                    }
                    bitstream_reader_add_padding(bitstream, leftover);
                    // Fix: Deduct padding from budget to prevent drift between
                    // precinct_bits_left and actual bitstream position.
                    precinct_bits_left -= leftover * 8;
                }
                else {
                    if (verbose >= VERBOSE_ERRORS) {
                        SVT_ERROR(
                                "Error: (SIGN) corruption detected - unpacked=%d , expected=%d\n",
                                subpkt_len_bytes,
                                pkt_header.sign_len);
                    }
                    return SvtJxsErrorDecoderInvalidBitstream;
                }
            }
        }
    }

    const int32_t padding_len_bytes = (int32_t)precinct_len_bytes -
        ((int32_t)bitstream_reader_get_used_bytes(bitstream) - (int32_t)byte_pos_precinct);
    if (padding_len_bytes < 0) {
        if (verbose >= VERBOSE_ERRORS) {
            SVT_ERROR(
                    "Error: (PRECINCT) corruption detected size, expected max =%d , get=%d\n",
                    precinct_len_bytes,
                    bitstream_reader_get_used_bytes(bitstream) + (int32_t)byte_pos_precinct);
        }
        return SvtJxsErrorDecoderInvalidBitstream;
    }

    bitstream_reader_add_padding(bitstream, padding_len_bytes);
    return SvtJxsErrorNone;
}
