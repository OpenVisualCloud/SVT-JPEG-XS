/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "gtest/gtest.h"
#include <algorithm>
#include <vector>
#include "random.h"
#include "Packing.h"
#include "Dequant.h"
#include "BitstreamWriter.h"
extern "C" void inv_sign_c(uint16_t* in_out, uint32_t width);
#include "common_dsp_rtcd.h"
#include "SvtUtility.h"
#include "EncDec.h" /* TRUNCATION_MAX */

#include "Codestream.h"

#ifdef ARCH_AARCH64
#include "UnPack_neon.h"
#endif /* ARCH_AARCH64 */

#ifdef ARCH_X86_64
#include "unpack_common.h"
#include "UnPack_avx2.h"
#include "UnPack_avx512.h"
#endif /* ARCH_X86_64 */

typedef SvtJxsErrorType_t (*unpack_data)(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                         uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                         int32_t* precinct_bits_left);

SvtJxsErrorType_t unpack_data_old(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis, uint32_t group_size,
                                  uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num, int32_t* precinct_bits_left) {
    uint32_t idx = 0;
    const uint32_t group_num = w / group_size;
    const uint32_t leftover = w % group_size;
    if (sign_flag == 0) {
        for (uint32_t group = 0; group < group_num; group++) {
            memset(&buf[idx], 0, sizeof(uint16_t) * group_size);
            if (gclis[group] > gtli) {
                for (uint32_t i = 0; i < group_size; i++) {
                    if (--(*precinct_bits_left) < 0) {
                        return SvtJxsErrorDecoderInvalidBitstream;
                    }
                    buf[idx + i] = read_1_bit(bitstream);
                    buf[idx + i] <<= BITSTREAM_BIT_POSITION_SIGN;
                }
                for (int32_t bits = gclis[group] - 1; bits >= gtli; --bits) {
                    for (uint32_t i = 0; i < group_size; i++) {
                        if (--(*precinct_bits_left) < 0) {
                            return SvtJxsErrorDecoderInvalidBitstream;
                        }
                        buf[idx + i] |= (uint16_t)(read_1_bit(bitstream)) << bits;
                    }
                }
            }
            idx += group_size;
        }

        if (leftover) {
            if (gclis[group_num] > gtli) {
                for (uint32_t i = 0; i < group_size; i++) {
                    if (i < leftover) {
                        if (--(*precinct_bits_left) < 0) {
                            return SvtJxsErrorDecoderInvalidBitstream;
                        }
                        buf[idx + i] = read_1_bit(bitstream);
                        buf[idx + i] <<= BITSTREAM_BIT_POSITION_SIGN;
                    }
                    else {
                        if (--(*precinct_bits_left) < 0) {
                            return SvtJxsErrorDecoderInvalidBitstream;
                        }
                        read_1_bit(bitstream);
                    }
                }
                for (int32_t bits = gclis[group_num] - 1; bits >= gtli; --bits) {
                    for (uint32_t i = 0; i < group_size; i++) {
                        if (i < leftover) {
                            if (--(*precinct_bits_left) < 0) {
                                return SvtJxsErrorDecoderInvalidBitstream;
                            }
                            buf[idx + i] |= (uint16_t)(read_1_bit(bitstream)) << bits;
                        }
                        else {
                            if (--(*precinct_bits_left) < 0) {
                                return SvtJxsErrorDecoderInvalidBitstream;
                            }
                            read_1_bit(bitstream);
                        }
                    }
                }
            }
        }
    }
    else {
        for (uint32_t group = 0; group < group_num; group++) {
            memset(&buf[idx], 0, sizeof(uint16_t) * group_size);
            if (gclis[group] > gtli) {
                for (int32_t bits = gclis[group] - 1; bits >= gtli; --bits) {
                    for (uint32_t i = 0; i < group_size; i++) {
                        if (--(*precinct_bits_left) < 0) {
                            return SvtJxsErrorDecoderInvalidBitstream;
                        }
                        buf[idx + i] |= (uint16_t)(read_1_bit(bitstream)) << bits;
                    }
                }
            }
            idx += group_size;
        }
        if (leftover) {
            memset(&buf[idx], 0, sizeof(uint16_t) * group_size);
            *leftover_signs_num = 0;
            if (gclis[group_num] > gtli) {
                uint16_t tmp[10];
                memset(tmp, 0, sizeof(tmp));
                if (group_size > 10) {
                    return SvtJxsErrorDecoderInvalidBitstream;
                }
                for (int32_t bits = gclis[group_num] - 1; bits >= gtli; --bits) {
                    for (uint32_t i = 0; i < group_size; i++) {
                        if (i < leftover) {
                            if (--(*precinct_bits_left) < 0) {
                                return SvtJxsErrorDecoderInvalidBitstream;
                            }
                            buf[idx + i] |= (uint16_t)(read_1_bit(bitstream)) << bits;
                        }
                        else {
                            if (--(*precinct_bits_left) < 0) {
                                return SvtJxsErrorDecoderInvalidBitstream;
                            }
                            tmp[i] |= read_1_bit(bitstream);
                        }
                    }
                }
                for (uint32_t aa = leftover; aa < group_size; ++aa) {
                    if (tmp[aa]) {
                        (*leftover_signs_num)++;
                    }
                }
            }
        }
    }
    return SvtJxsErrorNone;
}

static void unpack_test(unpack_data unpack_data_test) {
    const uint32_t gcli_size = 50;
    const uint32_t bitstream_reader_size = 80;
    const uint32_t out_buffer_size = 1024;
    svt_jxs_test_tool::SVTRandom* rnd = new svt_jxs_test_tool::SVTRandom(32, false);

    uint8_t* bitstream_mem = (uint8_t*)malloc(bitstream_reader_size * sizeof(uint8_t));
    uint16_t* buf_ref = (uint16_t*)malloc(out_buffer_size * sizeof(uint16_t));
    uint16_t* buf_mod = (uint16_t*)malloc(out_buffer_size * sizeof(uint16_t));
    uint8_t* gclis = (uint8_t*)malloc(gcli_size * sizeof(int8_t));

    uint8_t leftover_ref[MAX_BAND_LINES] = {0};
    uint8_t leftover_mod[MAX_BAND_LINES] = {0};

    ASSERT_TRUE(NULL != bitstream_mem);
    ASSERT_TRUE(NULL != buf_ref);
    ASSERT_TRUE(NULL != buf_mod);
    ASSERT_TRUE(NULL != gclis);

    for (uint32_t test_num = 0; test_num < 1000; test_num++) {
        const uint8_t sign_flag = test_num % 2;
        const uint8_t gtli = test_num % 15;
        const uint32_t offset = rnd->Rand8() % 2 ? 0 : 4;

        for (uint32_t i = 0; i < bitstream_reader_size; i++) {
            bitstream_mem[i] = rnd->Rand8();
        }

        for (uint32_t i = 0; i < gcli_size; i++) {
            gclis[i] = rnd->Rand8() % 15;
        }

        for (uint32_t width = 1; width < 52; ++width) {
            //Test cut bitstream
            int32_t bitstream_to_read = 1; //Value will be updated in LOOP when cut_bits will be negative
            for (int32_t cut_bits = -1; cut_bits <= 200 && cut_bits <= bitstream_to_read; ++cut_bits) {
                bitstream_reader_t bitstream_ref;
                bitstream_reader_init(&bitstream_ref, bitstream_mem, bitstream_reader_size);
                bitstream_reader_skip_bits(&bitstream_ref, offset);
                bitstream_reader_t bitstream_mod = bitstream_ref;

                if (cut_bits <= 0) {
                    memset((void*)buf_mod, 0, out_buffer_size * sizeof(uint16_t));
                    memset((void*)buf_ref, 0, out_buffer_size * sizeof(uint16_t));
                    memset((void*)leftover_ref, 0, MAX_BAND_LINES * sizeof(uint8_t));
                    memset((void*)leftover_mod, 0, MAX_BAND_LINES * sizeof(uint8_t));
                }

                int32_t precinct_bits_left_ref = (int32_t)bitstream_reader_get_left_bits(&bitstream_ref);
                int32_t precinct_bits_left_mod = (int32_t)bitstream_reader_get_left_bits(&bitstream_mod);
                ASSERT_EQ(precinct_bits_left_ref, precinct_bits_left_mod);
                int32_t precinct_bits_left_org = precinct_bits_left_mod;
                if (cut_bits >= 0) {
                    precinct_bits_left_ref = bitstream_to_read - cut_bits;
                    precinct_bits_left_mod = bitstream_to_read - cut_bits;
                }

                int32_t precinct_bits_left_before_call = precinct_bits_left_ref;
                int32_t ret_ref = unpack_data_old(
                    &bitstream_ref, buf_ref, width, gclis, GROUP_SIZE, gtli, sign_flag, leftover_ref, &precinct_bits_left_ref);
                int32_t ret_mod = unpack_data_test(
                    &bitstream_mod, buf_mod, width, gclis, GROUP_SIZE, gtli, sign_flag, leftover_mod, &precinct_bits_left_mod);
                ASSERT_EQ(ret_ref, ret_mod);

                if (cut_bits <= 0) {
                    ASSERT_EQ(ret_ref, 0);
                    ASSERT_EQ(precinct_bits_left_ref, precinct_bits_left_mod);

                    //Check correct decrement parameter precinct_bits_left
                    int32_t precinct_bits_left_after_ref = (int32_t)bitstream_reader_get_left_bits(&bitstream_ref);
                    int32_t precinct_bits_left_after_mod = (int32_t)bitstream_reader_get_left_bits(&bitstream_mod);
                    int32_t read_bits_real_ref = precinct_bits_left_org - precinct_bits_left_after_ref;
                    int32_t read_bits_real_mod = precinct_bits_left_org - precinct_bits_left_after_mod;
                    int32_t read_bits_return_ref = precinct_bits_left_before_call - precinct_bits_left_ref;
                    int32_t read_bits_return_mod = precinct_bits_left_before_call - precinct_bits_left_mod;
                    ASSERT_EQ(read_bits_real_ref, read_bits_return_ref);
                    ASSERT_EQ(read_bits_real_mod, read_bits_return_mod);

                    ASSERT_EQ(memcmp(buf_ref, buf_mod, out_buffer_size * sizeof(uint16_t)), 0);
                    ASSERT_EQ(memcmp(leftover_ref, leftover_mod, MAX_BAND_LINES * sizeof(uint8_t)), 0);

                    if (cut_bits < 0) {
                        //Set size of useful bitstream from first execute without cut
                        bitstream_to_read = precinct_bits_left_org - precinct_bits_left_ref;
                    }
                }
                else {
                    ASSERT_TRUE(ret_ref < 0);
                }
            }
        }
    }

    free(bitstream_mem);
    free(buf_ref);
    free(buf_mod);
    free(gclis);
    delete rnd;
}

TEST(unpack_data_test, unpack_data_C) {
    unpack_test(unpack_data_c);
}

#ifdef ARCH_X86_64
TEST(unpack_data_test, unpack_data_AVX2) {
    unpack_test(unpack_data_avx2);
}
#endif /* ARCH_X86_64 */

#ifdef ARCH_X86_64
TEST(unpack_data_test, unpack_data_AVX2_BMI2) {
    /* BMI2 is independent of AVX2 - unpack_data_avx2_bmi2 uses both. */
    const CPU_FLAGS required = CPU_FLAGS_AVX2 | CPU_FLAGS_BMI2;
    if ((get_cpu_flags() & required) != required) {
        GTEST_SKIP();
    }
    unpack_test(unpack_data_avx2_bmi2);
}

TEST(unpack_data_test, unpack_data_AVX2_GFNI) {
    const CPU_FLAGS required = CPU_FLAGS_AVX2 | CPU_FLAGS_BMI2;
    if ((get_cpu_flags() & required) != required || !host_has_gfni()) {
        GTEST_SKIP();
    }
    unpack_test(unpack_data_avx2_gfni);
}

TEST(unpack_data_test, unpack_data_AVX512_GFNI) {
    const CPU_FLAGS required =
        CPU_FLAGS_AVX512F | CPU_FLAGS_AVX512BW | CPU_FLAGS_AVX512DQ | CPU_FLAGS_AVX512VL | CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT;
    if ((get_cpu_flags() & required) != required || !host_has_gfni() || !host_has_avx512_vbmi2()) {
        GTEST_SKIP();
    }
    unpack_test(unpack_data_avx512_gfni);
}

typedef SvtJxsErrorType_t (*unpack_dq_inv_sign_fn)(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                                   uint32_t group_size, uint8_t gtli, int32_t* precinct_bits_left);

static void unpack_dequant_inv_sign_test(unpack_dq_inv_sign_fn fn) {
    svt_jxs_test_tool::SVTRandom rnd(0, 0xFFFF);
    const uint32_t widths[] = {1, 3, 4, 5, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 131, 260, 515};
    const uint32_t guard = 16;

    for (uint32_t w : widths) {
        const uint32_t total_groups = (w + GROUP_SIZE - 1) / GROUP_SIZE;
        std::vector<uint8_t> gclis(total_groups);
        for (int pattern = 0; pattern < 4; ++pattern) {
            for (uint8_t gtli : {uint8_t(0), uint8_t(1), uint8_t(4), uint8_t(11), uint8_t(14), uint8_t(15)}) {
                for (uint32_t g = 0; g < total_groups; ++g) {
                    if (pattern == 0) {
                        gclis[g] = gtli; /* all zero / nib_sum == 0 */
                    }
                    else if (pattern == 1) {
                        gclis[g] = (rnd.random() % 8 == 0) ? (uint8_t)(rnd.random() % (TRUNCATION_MAX + 1)) : gtli; /* sparse */
                    }
                    else if (pattern == 2) {
                        gclis[g] = (rnd.random() % 2) ? (uint8_t)(rnd.random() % (TRUNCATION_MAX + 1)) : gtli; /* ~50% */
                    }
                    else {
                        gclis[g] = (uint8_t)std::min<uint32_t>(TRUNCATION_MAX, (uint32_t)gtli + 1u + (rnd.random() % 6u));
                    }
                }
                if (pattern == 3 && total_groups > 0 && gtli == 0) {
                    gclis[0] = TRUNCATION_MAX; /* cover size == 15 slow path */
                }
                const size_t bs_size = (size_t)total_groups * 10 + 32;
                std::vector<uint8_t> mem(bs_size);
                for (auto& b : mem) {
                    b = static_cast<uint8_t>(rnd.random() & 0xFF);
                }

                for (uint32_t bit_off : {0u, 4u}) {
                    bitstream_reader_t bs_ref, bs_tst;
                    bitstream_reader_init(&bs_ref, mem.data(), bs_size);
                    bitstream_reader_skip_bits(&bs_ref, bit_off);
                    bs_tst = bs_ref;

                    std::vector<uint16_t> ref(w + guard, 0xBEEF);
                    std::vector<uint16_t> tst(w + guard, 0xBEEF);
                    uint8_t dummy_leftover = 0;
                    int32_t bits_ref = (int32_t)bitstream_reader_get_left_bits(&bs_ref);
                    int32_t bits_tst = bits_ref;

                    const SvtJxsErrorType_t r_ref = unpack_data_c(
                        &bs_ref, ref.data(), w, gclis.data(), GROUP_SIZE, gtli, 0, &dummy_leftover, &bits_ref);
                    ASSERT_EQ(r_ref, SvtJxsErrorNone);
                    dequant_c(ref.data(), w, gclis.data(), GROUP_SIZE, gtli, QUANT_TYPE_DEADZONE);
                    inv_sign_c(ref.data(), w);

                    const SvtJxsErrorType_t r_tst = fn(&bs_tst, tst.data(), w, gclis.data(), GROUP_SIZE, gtli, &bits_tst);
                    ASSERT_EQ(r_tst, SvtJxsErrorNone)
                        << "w=" << w << " pat=" << pattern << " gtli=" << (int)gtli << " off=" << bit_off;
                    ASSERT_EQ(bits_tst, bits_ref);
                    ASSERT_EQ(bs_tst.offset, bs_ref.offset);
                    ASSERT_EQ(bs_tst.bits_used, bs_ref.bits_used);
                    ASSERT_EQ(tst, ref) << "w=" << w << " pat=" << pattern << " gtli=" << (int)gtli << " off=" << bit_off;

                    /* Insufficient budget must fail cleanly. */
                    const int32_t consumed = (int32_t)bitstream_reader_get_left_bits(&bs_ref) - bits_ref;
                    if (consumed > 0) {
                        bitstream_reader_t bs_short;
                        bitstream_reader_init(&bs_short, mem.data(), bs_size);
                        bitstream_reader_skip_bits(&bs_short, bit_off);
                        int32_t short_bits = consumed - 1;
                        ASSERT_EQ(fn(&bs_short, tst.data(), w, gclis.data(), GROUP_SIZE, gtli, &short_bits),
                                  SvtJxsErrorDecoderInvalidBitstream);
                    }
                }
            }
        }
    }
}

TEST(unpack_data_test, unpack_data_dequant_inv_sign_AVX2_BMI2) {
    const CPU_FLAGS required = CPU_FLAGS_AVX2 | CPU_FLAGS_BMI2;
    if ((get_cpu_flags() & required) != required) {
        GTEST_SKIP();
    }
    unpack_dequant_inv_sign_test(unpack_data_dequant_inv_sign_avx2_bmi2);
}

TEST(unpack_data_test, unpack_data_dequant_inv_sign_AVX2_GFNI) {
    const CPU_FLAGS required = CPU_FLAGS_AVX2 | CPU_FLAGS_BMI2;
    if ((get_cpu_flags() & required) != required || !host_has_gfni()) {
        GTEST_SKIP();
    }
    unpack_dequant_inv_sign_test(unpack_data_dequant_inv_sign_avx2_gfni);
}

TEST(unpack_data_test, unpack_data_dequant_inv_sign_AVX512_GFNI) {
    const CPU_FLAGS required =
        CPU_FLAGS_AVX512F | CPU_FLAGS_AVX512BW | CPU_FLAGS_AVX512DQ | CPU_FLAGS_AVX512VL | CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT;
    if ((get_cpu_flags() & required) != required || !host_has_gfni() || !host_has_avx512_vbmi2()) {
        GTEST_SKIP();
    }
    unpack_dequant_inv_sign_test(unpack_data_dequant_inv_sign_avx512_gfni);
}

TEST(unpack_data_test, unpack_data_dequant_inv_sign_AVX512_GFNI_vbmi_boundaries) {
    const CPU_FLAGS required =
        CPU_FLAGS_AVX512F | CPU_FLAGS_AVX512BW | CPU_FLAGS_AVX512DQ | CPU_FLAGS_AVX512VL | CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT;
    if ((get_cpu_flags() & required) != required || !host_has_gfni() || !host_has_avx512_vbmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, 0xFFFF);
    /* Exercise exact VPERMB/gather transitions in the GFNI fast path: total_nibs in {112,113,114,120},
     * buffer tail bytes_left around 64 (vbmi_safe_limit boundary), popcnt(m8) in {1,2,3,8},
     * active_cnt in {5,6,7}, and both fused deadzone (has_sign=1) & standalone (sign_flag=0,1). */
    const uint32_t n_groups = 64;
    const uint32_t w = n_groups * GROUP_SIZE;
    const uint32_t guard = 16;

    for (uint8_t gtli : {uint8_t(0), uint8_t(1), uint8_t(3)}) {
        const uint8_t max_sz = (gtli == 0) ? 14u : (uint8_t)(TRUNCATION_MAX - gtli);
        for (int mode = 0; mode < 6; ++mode) {
            std::vector<uint8_t> gclis(n_groups, gtli);
            if (mode == 0) {
                /* 3 sub-blocks hitting total_nibs == 112 (8*14), 113 (7*14+15), and 120 (8*15). */
                for (uint32_t g = 0; g < 8; ++g) {
                    gclis[g] = (uint8_t)(gtli + std::min<uint8_t>(max_sz, 13u));
                }
                for (uint32_t g = 8; g < 16; ++g) {
                    gclis[g] = (uint8_t)(gtli + std::min<uint8_t>(max_sz, (g == 8) ? 14u : 13u));
                }
                for (uint32_t g = 16; g < 24; ++g) {
                    gclis[g] = (uint8_t)(gtli + max_sz);
                }
            }
            else if (mode == 1) {
                /* active_cnt == 5 (<6 scalar chunk path) */
                for (uint32_t g : {0u, 7u, 15u, 33u, 63u}) {
                    gclis[g] = (uint8_t)(gtli + 1u + (g % 5u));
                }
            }
            else if (mode == 2) {
                /* active_cnt == 6 (>=6 sub-block path, mix of popcnt(m8) == 1 and 2) */
                for (uint32_t g : {1u, 9u, 10u, 17u, 18u, 26u}) {
                    gclis[g] = (uint8_t)(gtli + 2u);
                }
            }
            else if (mode == 3) {
                /* popcnt(m8) == 2 in every 8-group sub-block */
                for (uint32_t sub = 0; sub < 64; sub += 8) {
                    gclis[sub + 1] = (uint8_t)(gtli + 3u);
                    gclis[sub + 6] = (uint8_t)(gtli + 4u);
                }
            }
            else if (mode == 4) {
                /* active_cnt == 7 so (7*15)>>1 == 52 < safe_bytes(62)=55: enters fast path right at
                 * bytes_left in {62, 63, 64, 65, 66} (exact vbmi_safe_limit transition). */
                for (uint32_t g : {0u, 1u, 2u, 8u, 9u, 16u, 17u}) {
                    gclis[g] = (uint8_t)(gtli + 2u);
                }
            }
            else {
                /* All 64 active with varying sizes */
                for (uint32_t g = 0; g < 64; ++g) {
                    gclis[g] = (uint8_t)(gtli + 1u + (g % std::min<uint32_t>(max_sz, 7u)));
                }
            }

            uint32_t active_cnt = 0;
            uint32_t need_nibs = 0;
            for (uint8_t g : gclis) {
                if (g > gtli) {
                    active_cnt++;
                    need_nibs += (uint32_t)(g - gtli) + 1u;
                }
            }
            const size_t min_bytes = (need_nibs + 3u) / 2u + 2u;
            /* Fast path requires ((nib + active_cnt * 15) >> 1) < (bs_size - 7). */
            const size_t fast_min = (size_t)((active_cnt * 15u + 1u) >> 1) + 9u;
            const size_t sizes_to_test[] = {
                min_bytes,
                std::max<size_t>(min_bytes, fast_min),
                std::max<size_t>(min_bytes, fast_min + 62u),
                std::max<size_t>(min_bytes, fast_min + 63u),
                std::max<size_t>(min_bytes, fast_min + 64u),
                std::max<size_t>(min_bytes, (size_t)62u),
                std::max<size_t>(min_bytes, (size_t)63u),
                std::max<size_t>(min_bytes, (size_t)64u),
                std::max<size_t>(min_bytes, (size_t)65u),
                std::max<size_t>(min_bytes, fast_min + 128u),
            };
            for (size_t bs_size : sizes_to_test) {
                std::vector<uint8_t> mem(bs_size);
                for (auto& b : mem) {
                    b = static_cast<uint8_t>(rnd.random() & 0xFF);
                }
                for (uint32_t bit_off : {0u, 4u}) {
                    /* 1) Fused deadzone unpack_data_dequant_inv_sign_avx512_gfni */
                    {
                        bitstream_reader_t bs_ref, bs_tst;
                        bitstream_reader_init(&bs_ref, mem.data(), bs_size);
                        bitstream_reader_skip_bits(&bs_ref, bit_off);
                        bs_tst = bs_ref;

                        std::vector<uint16_t> ref(w + guard, 0xBEEF);
                        std::vector<uint16_t> tst(w + guard, 0xBEEF);
                        uint8_t dummy_leftover = 0;
                        int32_t bits_ref = (int32_t)bitstream_reader_get_left_bits(&bs_ref);
                        int32_t bits_tst = bits_ref;

                        ASSERT_EQ(unpack_data_c(
                                      &bs_ref, ref.data(), w, gclis.data(), GROUP_SIZE, gtli, 0, &dummy_leftover, &bits_ref),
                                  SvtJxsErrorNone);
                        dequant_c(ref.data(), w, gclis.data(), GROUP_SIZE, gtli, QUANT_TYPE_DEADZONE);
                        inv_sign_c(ref.data(), w);

                        ASSERT_EQ(unpack_data_dequant_inv_sign_avx512_gfni(
                                      &bs_tst, tst.data(), w, gclis.data(), GROUP_SIZE, gtli, &bits_tst),
                                  SvtJxsErrorNone)
                            << "dq gtli=" << (int)gtli << " mode=" << mode << " sz=" << bs_size << " off=" << bit_off;
                        ASSERT_EQ(bits_tst, bits_ref);
                        ASSERT_EQ(bs_tst.offset, bs_ref.offset);
                        ASSERT_EQ(bs_tst.bits_used, bs_ref.bits_used);
                        ASSERT_EQ(tst, ref)
                            << "dq gtli=" << (int)gtli << " mode=" << mode << " sz=" << bs_size << " off=" << bit_off;
                    }
                    /* 2) Standalone unpack_data_avx512_gfni (both sign_flag=0 and sign_flag=1) */
                    for (uint8_t sign_flag : {uint8_t(0), uint8_t(1)}) {
                        bitstream_reader_t bs_ref, bs_tst;
                        bitstream_reader_init(&bs_ref, mem.data(), bs_size);
                        bitstream_reader_skip_bits(&bs_ref, bit_off);
                        bs_tst = bs_ref;

                        std::vector<uint16_t> ref(w + guard, 0xBEEF);
                        std::vector<uint16_t> tst(w + guard, 0xBEEF);
                        uint8_t lo_ref = 0, lo_tst = 0;
                        int32_t bits_ref = (int32_t)bitstream_reader_get_left_bits(&bs_ref);
                        int32_t bits_tst = bits_ref;

                        ASSERT_EQ(unpack_data_c(
                                      &bs_ref, ref.data(), w, gclis.data(), GROUP_SIZE, gtli, sign_flag, &lo_ref, &bits_ref),
                                  SvtJxsErrorNone);
                        ASSERT_EQ(unpack_data_avx512_gfni(
                                      &bs_tst, tst.data(), w, gclis.data(), GROUP_SIZE, gtli, sign_flag, &lo_tst, &bits_tst),
                                  SvtJxsErrorNone)
                            << "raw sf=" << (int)sign_flag << " gtli=" << (int)gtli << " mode=" << mode << " sz=" << bs_size;
                        ASSERT_EQ(bits_tst, bits_ref);
                        ASSERT_EQ(bs_tst.offset, bs_ref.offset);
                        ASSERT_EQ(bs_tst.bits_used, bs_ref.bits_used);
                        ASSERT_EQ(lo_tst, lo_ref);
                        ASSERT_EQ(tst, ref)
                            << "raw sf=" << (int)sign_flag << " gtli=" << (int)gtli << " mode=" << mode << " sz=" << bs_size;
                    }
                }
            }
        }
    }
}
#endif /* ARCH_X86_64 */

#ifdef ARCH_AARCH64
TEST(unpack_data_test, unpack_data_NEON) {
    unpack_test(unpack_data_neon);
}
#endif /* ARCH_AARCH64 */

/* GCLI out of range is what a corrupt stream looks like: the unary code yields
 * up to thirty-one, and vertical prediction can wrap the byte to any value at
 * all. Two properties are checked here.
 *
 * The parsers have to stay inside the language. A group that large does not fit
 * the single load the vector parsers use - it holds fifteen bit planes at most -
 * and the shift that would extract it is undefined, so such a group has to be
 * recognised and left to the sequential reader. This test is the one that walks
 * that path; under the sanitizer builds it is also what proves the shift is
 * gone.
 *
 * The vector levels have to agree with each other, so that a malformed stream
 * cannot make the output depend on the processor the decoder happens to run on.
 * The C implementation is deliberately not the reference here: on out-of-range
 * GCLI it is a different algorithm (it keeps the lowest bits of every plane in
 * a separate accumulator) and it has never matched the vector paths on such
 * input, upstream included. */
static void unpack_test_gcli_out_of_range(unpack_data unpack_ref, unpack_data unpack_cmp) {
    const uint32_t gcli_size = 50;
    const uint32_t bitstream_reader_size = 80;
    const uint32_t out_buffer_size = 1024;
    svt_jxs_test_tool::SVTRandom* rnd = new svt_jxs_test_tool::SVTRandom(32, false);

    uint8_t* bitstream_mem = (uint8_t*)malloc(bitstream_reader_size * sizeof(uint8_t));
    uint16_t* buf_ref = (uint16_t*)malloc(out_buffer_size * sizeof(uint16_t));
    uint16_t* buf_cmp = (uint16_t*)malloc(out_buffer_size * sizeof(uint16_t));
    uint8_t* gclis = (uint8_t*)malloc(gcli_size * sizeof(uint8_t));

    uint8_t leftover_ref[MAX_BAND_LINES] = {0};
    uint8_t leftover_cmp[MAX_BAND_LINES] = {0};

    ASSERT_TRUE(NULL != bitstream_mem);
    ASSERT_TRUE(NULL != buf_ref);
    ASSERT_TRUE(NULL != buf_cmp);
    ASSERT_TRUE(NULL != gclis);

    for (uint32_t test_num = 0; test_num < 200; test_num++) {
        const uint8_t sign_flag = test_num % 2;
        const uint8_t gtli = test_num % 15;
        const uint32_t offset = rnd->Rand8() % 2 ? 0 : 4;

        for (uint32_t i = 0; i < bitstream_reader_size; i++) {
            bitstream_mem[i] = rnd->Rand8();
        }
        /* The whole byte range, not only the sixteen legal values: a difference
         * above one hundred and twenty-seven is what tells a signed group mask
         * from an unsigned one. */
        for (uint32_t i = 0; i < gcli_size; i++) {
            gclis[i] = rnd->Rand8();
        }

        for (uint32_t width = 1; width < 52; ++width) {
            bitstream_reader_t bitstream_ref;
            bitstream_reader_init(&bitstream_ref, bitstream_mem, bitstream_reader_size);
            bitstream_reader_skip_bits(&bitstream_ref, offset);
            bitstream_reader_t bitstream_cmp = bitstream_ref;

            memset((void*)buf_ref, 0, out_buffer_size * sizeof(uint16_t));
            memset((void*)buf_cmp, 0, out_buffer_size * sizeof(uint16_t));
            memset((void*)leftover_ref, 0, MAX_BAND_LINES * sizeof(uint8_t));
            memset((void*)leftover_cmp, 0, MAX_BAND_LINES * sizeof(uint8_t));

            int32_t bits_left_ref = (int32_t)bitstream_reader_get_left_bits(&bitstream_ref);
            int32_t bits_left_cmp = bits_left_ref;

            SvtJxsErrorType_t ret_ref = unpack_ref(
                &bitstream_ref, buf_ref, width, gclis, GROUP_SIZE, gtli, sign_flag, leftover_ref, &bits_left_ref);
            if (unpack_cmp == NULL) {
                continue;
            }
            SvtJxsErrorType_t ret_cmp = unpack_cmp(
                &bitstream_cmp, buf_cmp, width, gclis, GROUP_SIZE, gtli, sign_flag, leftover_cmp, &bits_left_cmp);

            /* A rejected stream promises nothing about the output, so there
             * only the verdict itself is compared. */
            ASSERT_EQ(ret_ref, ret_cmp);
            if (ret_ref == SvtJxsErrorNone) {
                ASSERT_EQ(bits_left_ref, bits_left_cmp);
                ASSERT_EQ(memcmp(buf_ref, buf_cmp, out_buffer_size * sizeof(uint16_t)), 0);
                ASSERT_EQ(memcmp(leftover_ref, leftover_cmp, MAX_BAND_LINES * sizeof(uint8_t)), 0);
            }
        }
    }

    free(bitstream_mem);
    free(buf_ref);
    free(buf_cmp);
    free(gclis);
    delete rnd;
}

#ifdef ARCH_X86_64
TEST(unpack_data_test, unpack_data_out_of_range_gcli) {
    /* Same condition the decoder dispatch uses: the AVX-512 directory is built
     * with -mbmi2, so the tier is only usable when the processor has BMI2 too. */
    const CPU_FLAGS required = CPU_FLAGS_AVX512F | CPU_FLAGS_BMI2;
    const bool has_avx512 = (get_cpu_flags() & required) == required;
    unpack_test_gcli_out_of_range(unpack_data_avx2, has_avx512 ? unpack_data_avx512 : NULL);

    /* The BMI2 spread is a third vector level, taken over plain AVX2 wherever the
     * host has BMI2 and AVX-512 is not in play, so it has to agree on a corrupt
     * stream too. */
    const CPU_FLAGS required_bmi2 = CPU_FLAGS_AVX2 | CPU_FLAGS_BMI2;
    if ((get_cpu_flags() & required_bmi2) == required_bmi2) {
        unpack_test_gcli_out_of_range(unpack_data_avx2, unpack_data_avx2_bmi2);
        if (host_has_gfni()) {
            unpack_test_gcli_out_of_range(unpack_data_avx2, unpack_data_avx2_gfni);
        }
    }
    const CPU_FLAGS required_avx512_full =
        CPU_FLAGS_AVX512F | CPU_FLAGS_AVX512BW | CPU_FLAGS_AVX512DQ | CPU_FLAGS_AVX512VL | CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT;
    if ((get_cpu_flags() & required_avx512_full) == required_avx512_full && host_has_gfni() && host_has_avx512_vbmi2()) {
        unpack_test_gcli_out_of_range(unpack_data_avx2, unpack_data_avx512_gfni);
    }
}
#endif /* ARCH_X86_64 */

#ifdef ARCH_AARCH64
/* Only one vector level exists on AArch64, so there is no second one to agree
 * with: what is checked here is that the parser stays inside the language on an
 * out-of-range GCLI. */
TEST(unpack_data_test, unpack_data_out_of_range_gcli_NEON) {
    unpack_test_gcli_out_of_range(unpack_data_neon, NULL);
}
#endif /* ARCH_AARCH64 */

typedef SvtJxsErrorType_t (*unpack_sign_fn)(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint32_t group_size,
                                            uint8_t leftover_signs_num, int32_t* precinct_bits_left);

static void unpack_sign_test(unpack_sign_fn unpack_sign_impl) {
    const uint32_t bitstream_reader_size = 80;
    const uint32_t out_buffer_size = 1024;
    svt_jxs_test_tool::SVTRandom* rnd = new svt_jxs_test_tool::SVTRandom(32, false);

    uint8_t* bitstream_mem = (uint8_t*)malloc(bitstream_reader_size * sizeof(uint8_t));
    uint16_t* buf = (uint16_t*)malloc(out_buffer_size * sizeof(uint16_t));
    uint16_t* buf_expected = (uint16_t*)malloc(out_buffer_size * sizeof(uint16_t));

    ASSERT_TRUE(NULL != bitstream_mem);
    ASSERT_TRUE(NULL != buf);
    for (uint8_t leftover_signs_num = 0; leftover_signs_num < 5; ++leftover_signs_num) {
        for (uint32_t width = 1; width < 52; ++width) {
            for (uint32_t offset = 0; offset < 10; offset++) {
                int32_t bits_writed = 0;
                {
                    bitstream_writer_t bitstream_writer;
                    bitstream_writer_init(&bitstream_writer, bitstream_mem, bitstream_reader_size);
                    write_N_bits(&bitstream_writer, 0x0, offset);
                    for (uint32_t i = 0; i < width; ++i) {
                        buf_expected[i] = i;
                        if (i > 0) {
                            uint8_t flag_sign = rnd->Rand8() % 2;
                            buf_expected[i] |= (flag_sign << BITSTREAM_BIT_POSITION_SIGN);
                            write_1_bit(&bitstream_writer, flag_sign);
                            bits_writed++;
                        }
                    }
                    write_N_bits(&bitstream_writer, 0x0, leftover_signs_num);
                    bits_writed += leftover_signs_num;
                }

                //Test cut bitstream
                ASSERT_TRUE(-1 <= bits_writed);
                for (int32_t cut_bits = -1; cut_bits <= bits_writed; ++cut_bits) {
                    for (uint32_t i = 0; i < width; ++i) {
                        buf[i] = i;
                    }
                    bitstream_reader_t bitstream_reader;
                    bitstream_reader_init(&bitstream_reader, bitstream_mem, bitstream_reader_size);
                    bitstream_reader_skip_bits(&bitstream_reader, offset);

                    int32_t precinct_bits_left = (int32_t)bitstream_reader_get_left_bits(&bitstream_reader);
                    int32_t precinct_bits_left_org = precinct_bits_left;
                    if (cut_bits >= 0) {
                        precinct_bits_left = bits_writed - cut_bits;
                    }

                    int32_t precinct_bits_left_before_call = precinct_bits_left;
                    int32_t ret = unpack_sign_impl(
                        &bitstream_reader, buf, width, GROUP_SIZE, leftover_signs_num, &precinct_bits_left);

                    if (cut_bits <= 0 ||
                        (leftover_signs_num && (width % GROUP_SIZE == 0) && (bits_writed - cut_bits >= ((int32_t)width - 1)))) {
                        ASSERT_EQ(ret, 0);
                        //Check correct decrement parameter precinct_bits_left
                        int32_t precinct_bits_left_after = (int32_t)bitstream_reader_get_left_bits(&bitstream_reader);
                        int32_t read_bits_real = precinct_bits_left_org - precinct_bits_left_after;
                        int32_t read_bits_return = precinct_bits_left_before_call - precinct_bits_left;
                        ASSERT_EQ(read_bits_real, read_bits_return);

                        if (cut_bits < 0) {
                            if (width % GROUP_SIZE) {
                                ASSERT_EQ(precinct_bits_left_org - bits_writed, precinct_bits_left);
                            }
                            else {
                                ASSERT_EQ(leftover_signs_num, precinct_bits_left - (precinct_bits_left_org - bits_writed));
                            }
                        }
                        else {
                            if (width % GROUP_SIZE) {
                                ASSERT_EQ(0, precinct_bits_left);
                            }
                            else {
                                ASSERT_TRUE(leftover_signs_num >= precinct_bits_left);
                            }
                        }
                        ASSERT_EQ(memcmp(buf, buf_expected, width * sizeof(uint16_t)), 0);
                    }
                    else {
                        ASSERT_TRUE(ret < 0);
                    }
                }
            }
        }
    }

    free(bitstream_mem);
    free(buf);
    free(buf_expected);
    delete rnd;
}

TEST(unpack_data_test, unpack_sign) {
    unpack_sign_test(unpack_sign_c);
}

/* A line of no coefficient reads no bit and changes nothing, also with signs left over: they belong to
 * a last group that is not whole, and an empty line has no group. */
static void unpack_sign_empty_line_test(unpack_sign_fn unpack_sign_impl) {
    uint8_t stream[8] = {0xA5, 0x5A, 0xFF, 0x00, 0x81, 0x18, 0x7E, 0xE7};
    for (uint8_t leftover_signs_num : {(uint8_t)0, (uint8_t)3}) {
        bitstream_reader_t reader;
        bitstream_reader_init(&reader, stream, sizeof(stream));
        bitstream_reader_skip_bits(&reader, 3);
        const bitstream_reader_t before = reader;
        uint16_t buf[1] = {0x1234};
        int32_t bits_left = 17;

        EXPECT_EQ(unpack_sign_impl(&reader, buf, 0, GROUP_SIZE, leftover_signs_num, &bits_left), SvtJxsErrorNone);
        EXPECT_EQ(reader.offset, before.offset);
        EXPECT_EQ(reader.bits_used, before.bits_used);
        EXPECT_EQ(bits_left, 17);
        EXPECT_EQ(buf[0], 0x1234);
    }
}

TEST(unpack_sign, empty_line_C) {
    unpack_sign_empty_line_test(unpack_sign_c);
}

#ifdef ARCH_X86_64
static bool host_has_avx2_bmi2_popcnt() {
    const CPU_FLAGS required = CPU_FLAGS_AVX2 | CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT;
    return (get_cpu_flags() & required) == required;
}

TEST(unpack_data_test, unpack_sign_AVX2_BMI2) {
    if (!host_has_avx2_bmi2_popcnt()) {
        GTEST_SKIP() << "no AVX2 with BMI2 and POPCNT";
    }
    unpack_sign_test(unpack_sign_avx2_bmi2);
}

/* A sign kernel against unpack_sign_c on random lines: widths on both sides of the steps of thirty-two
 * coefficients, from no zero coefficient to all of them zero, every first bit inside a byte, with and
 * without signs left over in the last group. The stream buffer ends at the byte of the last sign, so the
 * shortened load at the end of the buffer is used, and a sanitizer build sees any read past it. The
 * coefficients are in a buffer of exactly the width, so it sees any access past the line too. With one
 * bit fewer than the signs need, both must fail. */
static void sign_kernel_matches_c_test(unpack_sign_fn kernel) {
    svt_jxs_test_tool::SVTRandom rnd(0, 0x7FFF, 0x5164u);
    std::vector<uint32_t> widths;
    for (uint32_t w = 1; w <= 70; w++) {
        widths.push_back(w);
    }
    for (uint32_t w : {95u, 96u, 97u, 127u, 128u, 129u, 255u, 256u, 257u, 960u, 1001u, 1920u}) {
        widths.push_back(w);
    }
    for (uint32_t width : widths) {
        for (uint32_t zero_percent : {0u, 10u, 50u, 90u, 100u}) {
            for (uint32_t first_bit = 0; first_bit < 8; first_bit++) {
                for (uint8_t leftover_signs_num : {(uint8_t)0, (uint8_t)3}) {
                    std::vector<uint16_t> coeffs(width);
                    uint32_t non_zero = 0;
                    for (uint32_t i = 0; i < width; i++) {
                        const bool is_zero = (uint32_t)(rnd.random() % 100) < zero_percent;
                        coeffs[i] = is_zero ? 0 : (uint16_t)(1 + rnd.random() % 0x7FFF);
                        non_zero += !is_zero;
                    }
                    const uint32_t leftover = (width % GROUP_SIZE) ? leftover_signs_num : 0;
                    const uint32_t signs_bits = non_zero + leftover;
                    const uint32_t stream_bytes = (first_bit + signs_bits + 7) / 8;
                    std::vector<uint8_t> stream(stream_bytes);
                    for (uint8_t& byte : stream) {
                        byte = (uint8_t)rnd.random();
                    }

                    for (int32_t missing_bits = 0; missing_bits <= (signs_bits ? 1 : 0); missing_bits++) {
                        bitstream_reader_t reader_c, reader_kernel;
                        bitstream_reader_init(&reader_c, stream.data(), stream_bytes);
                        bitstream_reader_skip_bits(&reader_c, first_bit);
                        reader_kernel = reader_c;
                        int32_t bits_left_c = (int32_t)signs_bits - missing_bits;
                        int32_t bits_left_kernel = bits_left_c;
                        std::vector<uint16_t> buf_c = coeffs;
                        std::vector<uint16_t> buf_kernel = coeffs;

                        const SvtJxsErrorType_t ret_c = unpack_sign_c(
                            &reader_c, buf_c.data(), width, GROUP_SIZE, leftover_signs_num, &bits_left_c);
                        const SvtJxsErrorType_t ret_kernel = kernel(
                            &reader_kernel, buf_kernel.data(), width, GROUP_SIZE, leftover_signs_num, &bits_left_kernel);

                        ASSERT_EQ(ret_c, ret_kernel) << "width " << width << ", zeros " << zero_percent << "%, first bit "
                                                     << first_bit << ", missing bits " << missing_bits;
                        if (missing_bits) {
                            ASSERT_NE(ret_c, SvtJxsErrorNone);
                            continue;
                        }
                        ASSERT_EQ(ret_c, SvtJxsErrorNone);
                        ASSERT_EQ(buf_c, buf_kernel)
                            << "width " << width << ", zeros " << zero_percent << "%, first bit " << first_bit;
                        ASSERT_EQ(reader_c.offset, reader_kernel.offset);
                        ASSERT_EQ(reader_c.bits_used, reader_kernel.bits_used);
                        ASSERT_EQ(bits_left_c, bits_left_kernel);
                        ASSERT_EQ(bits_left_c, 0);
                    }
                }
            }
        }
    }
}

TEST(unpack_sign, AVX2_BMI2_matches_C) {
    if (!host_has_avx2_bmi2_popcnt()) {
        GTEST_SKIP() << "no AVX2 with BMI2 and POPCNT";
    }
    sign_kernel_matches_c_test(unpack_sign_avx2_bmi2);
}

TEST(unpack_sign, empty_line_AVX2_BMI2) {
    if (!host_has_avx2_bmi2_popcnt()) {
        GTEST_SKIP() << "no AVX2 with BMI2 and POPCNT";
    }
    unpack_sign_empty_line_test(unpack_sign_avx2_bmi2);
}

/* The host keeps the AVX-512 tier (see setup_decoder_rtcd_internal) and has POPCNT */
static bool host_has_avx512_sign_kernel() {
    const CPU_FLAGS required = CPU_FLAGS_AVX512F | CPU_FLAGS_AVX512BW | CPU_FLAGS_AVX512DQ | CPU_FLAGS_AVX512VL | CPU_FLAGS_BMI2 |
        CPU_FLAGS_POPCNT;
    return (get_cpu_flags() & required) == required;
}

TEST(unpack_data_test, unpack_sign_AVX512) {
    if (!host_has_avx512_sign_kernel()) {
        GTEST_SKIP() << "no AVX-512 with BMI2 and POPCNT";
    }
    unpack_sign_test(unpack_sign_avx512);
}

TEST(unpack_sign, AVX512_matches_C) {
    if (!host_has_avx512_sign_kernel()) {
        GTEST_SKIP() << "no AVX-512 with BMI2 and POPCNT";
    }
    sign_kernel_matches_c_test(unpack_sign_avx512);
}

TEST(unpack_sign, empty_line_AVX512) {
    if (!host_has_avx512_sign_kernel()) {
        GTEST_SKIP() << "no AVX-512 with BMI2 and POPCNT";
    }
    unpack_sign_empty_line_test(unpack_sign_avx512);
}
#endif /* ARCH_X86_64 */

/* The AVX-512 parser on well-formed streams. Until now it was only reached by
 * the corrupt-stream test above, so the ordinary path - the one that actually
 * decodes pictures - had no test of its own on this tier. */
#ifdef ARCH_X86_64
TEST(unpack_data_test, unpack_data_AVX512) {
    const CPU_FLAGS required = CPU_FLAGS_AVX512F | CPU_FLAGS_BMI2;
    if ((get_cpu_flags() & required) != required) {
        GTEST_SKIP();
    }
    unpack_test(unpack_data_avx512);
}
#endif /* ARCH_X86_64 */

#ifdef ARCH_X86_64
/* The logic shared by both vector parsers - counting the consumed bits, the end
 * of the line, handing the position back to the common reader - with the group
 * parser passed in. Both wrappers are nothing but a choice of that pair, so it
 * is checked here on its own. */
static SvtJxsErrorType_t unpack_data_common_avx2_parsers(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                                         uint32_t group_size, uint8_t gtli, uint8_t sign_flag,
                                                         uint8_t* leftover_signs_num, int32_t* precinct_bits_left) {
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
#endif /* ARCH_X86_64 */

#ifdef ARCH_X86_64
TEST(unpack_data_test, unpack_data_common) {
    unpack_test(unpack_data_common_avx2_parsers);
}
#endif /* ARCH_X86_64 */

#ifdef ARCH_X86_64
/* Nibble n of the stream: bytes carry the high nibble first. */
static uint32_t one_nibble_ref(const uint8_t* mem, uint32_t nib) {
    return (nib & 1) ? (mem[nib >> 1] & 0xF) : (uint32_t)(mem[nib >> 1] >> 4);
}
#endif /* ARCH_X86_64 */

#ifdef ARCH_X86_64
/* The single load that takes a whole group has to give the same nibbles the
 * per-nibble reader gives, at both halves of the starting byte and at every
 * length the group can have - up to fifteen bit planes. */
TEST(unpack_common, load_nibbles_matches_one_nibble) {
    const uint32_t mem_size = 64;
    svt_jxs_test_tool::SVTRandom* rnd = new svt_jxs_test_tool::SVTRandom(32, false);
    uint8_t mem[64];

    for (uint32_t test_num = 0; test_num < 500; test_num++) {
        for (uint32_t i = 0; i < mem_size; i++) {
            mem[i] = rnd->Rand8();
        }
        /* the load reaches eight bytes past the start of the group */
        for (uint32_t nib = 0; nib + 15 < 2 * (mem_size - 8); nib++) {
            ASSERT_EQ(one_nibble_ref(mem, nib), unpack_one_nibble(mem, nib));
            for (uint32_t count = 1; count <= 15; count++) {
                uint64_t ref = 0;
                for (uint32_t i = 0; i < count; i++) {
                    ref = (ref << 4) | one_nibble_ref(mem, nib + i);
                }
                ASSERT_EQ(ref, unpack_load_nibbles(mem, nib, count)) << "nib " << nib << " count " << count;
            }
        }
    }
    delete rnd;
}
#endif /* ARCH_X86_64 */

#ifdef ARCH_X86_64
/* The right to make an over-reading load: eight bytes have to remain past the
 * start of the group, and a count is returned so that zero means "not at all". */
TEST(unpack_common, safe_byte_count) {
    for (uint32_t bytes_left = 0; bytes_left < 8; bytes_left++) {
        ASSERT_EQ(0u, unpack_safe_byte_count(bytes_left));
    }
    for (uint32_t bytes_left = 8; bytes_left < 100; bytes_left++) {
        ASSERT_EQ(bytes_left - 7, unpack_safe_byte_count(bytes_left));
    }
}
#endif /* ARCH_X86_64 */

/* The two group parsers of a line, called by their own names rather than
 * through the wrappers. Random memory is a legitimate input here: the parser is
 * driven by the GCLI table, and both levels have to read the same nibbles out
 * of it and leave the reader in the same place.
 *
 * safe_bytes is walked from zero upwards, because it is what splits the fast
 * path from the sequential tail: at zero every group goes the slow way. */
#ifdef ARCH_X86_64
TEST(unpack_n_groups, AVX512_matches_AVX2) {
    const CPU_FLAGS required = CPU_FLAGS_AVX512F | CPU_FLAGS_BMI2;
    if ((get_cpu_flags() & required) != required) {
        GTEST_SKIP();
    }

    const uint32_t max_groups = 40;
    const uint32_t mem_size = 1024;
    svt_jxs_test_tool::SVTRandom* rnd = new svt_jxs_test_tool::SVTRandom(32, false);

    /* Two separately allocated source buffers, not one shared by both readers:
     * a read that runs past the intended data reads past the end of a
     * specific allocation, and two distinct allocations are never adjacent to
     * the same bytes. A shared buffer would let such a read return identical
     * garbage to both tiers, agree with itself, and hide the very thing this
     * test exists to catch - the parser is trusted to stay in its lane, this
     * is what checks that trust. */
    uint8_t* mem_ref = (uint8_t*)malloc(mem_size);
    uint8_t* mem_cmp = (uint8_t*)malloc(mem_size);
    uint8_t* gclis = (uint8_t*)malloc(max_groups);
    uint16_t* buf_ref = (uint16_t*)malloc(max_groups * GROUP_SIZE * sizeof(uint16_t));
    uint16_t* buf_cmp = (uint16_t*)malloc(max_groups * GROUP_SIZE * sizeof(uint16_t));
    ASSERT_TRUE(mem_ref != NULL && mem_cmp != NULL && gclis != NULL && buf_ref != NULL && buf_cmp != NULL);

    for (uint32_t nosign = 0; nosign < 2; nosign++) {
        for (uint32_t test_num = 0; test_num < 400; test_num++) {
            for (uint32_t i = 0; i < mem_size; i++) {
                mem_ref[i] = mem_cmp[i] = rnd->Rand8();
            }
            const uint32_t n_groups = 1 + rnd->Rand8() % max_groups;
            const uint8_t gtli = (uint8_t)(rnd->Rand8() % (TRUNCATION_MAX + 1));
            /* Half the runs keep GCLI legal, [0, TRUNCATION_MAX]; the other
             * half let it be anything a byte can hold. The unary code that
             * carries GCLI in the real stream yields up to thirty-one, and
             * vertical prediction can wrap it further still, so a corrupt or
             * adversarial stream can and does present values past fifteen -
             * that is exactly the input this parser has to survive without
             * the two tiers disagreeing or either one reading past its data. */
            const bool corrupt_domain = (test_num % 2) != 0;
            for (uint32_t i = 0; i < n_groups; i++) {
                gclis[i] = corrupt_domain ? rnd->Rand8() : (uint8_t)(rnd->Rand8() % (TRUNCATION_MAX + 1));
            }
            const uint8_t start_bits_used = (uint8_t)(rnd->Rand8() % 2 ? 4 : 0);
            /* zero, a boundary and a value that lets every group take the fast
             * path; the parser never leaves the buffer either way */
            const uint32_t safe_choice = rnd->Rand8() % 3;
            const uint32_t safe_bytes = safe_choice == 0 ? 0 : (safe_choice == 1 ? 1 + rnd->Rand8() % 16 : mem_size - 8);

            memset(buf_ref, 0, max_groups * GROUP_SIZE * sizeof(uint16_t));
            memset(buf_cmp, 0, max_groups * GROUP_SIZE * sizeof(uint16_t));

            reader_short_t r_ref, r_cmp;
            r_ref.mem = mem_ref;
            r_cmp.mem = mem_cmp;
            r_ref.bits_used = r_cmp.bits_used = start_bits_used;

            if (nosign) {
                unpack_n_groups_nosign(gclis, gtli, &r_ref, buf_ref, n_groups, safe_bytes);
                unpack_n_groups_nosign_avx512(gclis, gtli, &r_cmp, buf_cmp, n_groups, safe_bytes);
            }
            else {
                unpack_n_groups(gclis, gtli, &r_ref, buf_ref, n_groups, safe_bytes);
                unpack_n_groups_avx512(gclis, gtli, &r_cmp, buf_cmp, n_groups, safe_bytes);
            }

            ASSERT_EQ(r_ref.mem - mem_ref, r_cmp.mem - mem_cmp)
                << "n_groups=" << n_groups << " gtli=" << (int)gtli << " corrupt_domain=" << corrupt_domain
                << " safe_bytes=" << safe_bytes;
            ASSERT_EQ(r_ref.bits_used, r_cmp.bits_used);
            ASSERT_EQ(memcmp(buf_ref, buf_cmp, n_groups * GROUP_SIZE * sizeof(uint16_t)), 0)
                << "n_groups=" << n_groups << " gtli=" << (int)gtli << " corrupt_domain=" << corrupt_domain
                << " safe_bytes=" << safe_bytes;
        }
    }

    free(mem_ref);
    free(mem_cmp);
    free(gclis);
    free(buf_ref);
    free(buf_cmp);
    delete rnd;
}
#endif /* ARCH_X86_64 */

/* The two bit scans that replaced dispatched calls on the hot paths. Both are
 * undefined on zero and neither is asked for it. */
TEST(bit_scan, svt_first_set_bit) {
    for (uint32_t bit = 0; bit < 64; bit++) {
        const uint64_t mask = (uint64_t)1 << bit;
        ASSERT_EQ(bit, svt_first_set_bit(mask));
        /* the higher bits must not shift the answer */
        ASSERT_EQ(bit, svt_first_set_bit(mask | (mask << 1)));
        ASSERT_EQ(bit, svt_first_set_bit(~(uint64_t)0 << bit));
    }

    svt_jxs_test_tool::SVTRandom* rnd = new svt_jxs_test_tool::SVTRandom(32, false);
    for (uint32_t test_num = 0; test_num < 10000; test_num++) {
        uint64_t mask = 0;
        for (uint32_t i = 0; i < 4; i++) {
            mask = (mask << 16) | rnd->Rand16();
        }
        if (mask == 0) {
            continue;
        }
        uint32_t ref = 0;
        while (!((mask >> ref) & 1)) {
            ref++;
        }
        ASSERT_EQ(ref, svt_first_set_bit(mask));
    }
    delete rnd;
}

TEST(bit_scan, vlc_leading_run) {
    for (uint32_t bit = 0; bit < 32; bit++) {
        /* the length of a unary code is the number of leading zeroes plus one */
        const uint32_t v = 1u << bit;
        ASSERT_EQ((int8_t)(32 - bit), vlc_leading_run(v));
        /* the lower bits must not shift the answer */
        ASSERT_EQ((int8_t)(32 - bit), vlc_leading_run(v | (v - 1)));
    }

    svt_jxs_test_tool::SVTRandom* rnd = new svt_jxs_test_tool::SVTRandom(32, false);
    for (uint32_t test_num = 0; test_num < 10000; test_num++) {
        const uint32_t v = ((uint32_t)rnd->Rand16() << 16) | rnd->Rand16();
        if (v == 0) {
            continue;
        }
        uint32_t top = 31;
        while (!((v >> top) & 1)) {
            top--;
        }
        ASSERT_EQ((int8_t)(32 - top), vlc_leading_run(v));
    }
    delete rnd;
}

/* The budget precheck in unpack_data_common sums per-group bit costs in 16-bit
 * SIMD lanes before widening to 32 bits. At group_num=1024 with every GCLI
 * corrupted to 255 (gtli=0, sign_flag=0), each of the four values entering the
 * last 16-bit hadd stage is exactly 32768, and 32768+32768 wraps to 0 - the
 * computed bits_sum is 0 instead of the true 262144. precinct_bits_left is
 * then reduced by zero instead of by 262144*4 bits, so a stream requesting a
 * precinct with almost no declared budget left is accepted instead of
 * rejected. This models an 8K+-class band line: level-1 band width for a
 * >=8192-wide image - already an existing, named level - exceeds the
 * ~1024-group threshold where this wrap starts.
 *
 * The backing buffer is sized for the fixed per-group read bound (at most one
 * sign nibble plus TRUNCATION_MAX data nibbles, i.e. 8 bytes/group here) so
 * that whichever way the budget check goes, the parser that follows it never
 * runs past real data - this test is about the wrong verdict, not about
 * re-triggering the over-read the bound already fixed.
 *
 * Currently fails: the wrap lets the stream through. Passes once the
 * accumulation is widened to 32 bits, as the correct answer is rejection. */
#ifdef ARCH_X86_64
TEST(unpack_data_common, budget_precheck_does_not_wrap) {
    const uint32_t n_groups = 1024;
    const uint32_t width = n_groups * GROUP_SIZE;
    uint8_t* gclis = (uint8_t*)malloc(n_groups + 1);
    ASSERT_TRUE(gclis != NULL);
    for (uint32_t i = 0; i < n_groups; i++) {
        gclis[i] = 255; // corrupt: far above TRUNCATION_MAX
    }

    const uint32_t bitstream_buf_size = 16384; // >= 8 bytes/group * n_groups, see comment above
    uint8_t* bitstream_mem = (uint8_t*)malloc(bitstream_buf_size);
    ASSERT_TRUE(bitstream_mem != NULL);
    memset(bitstream_mem, 0xAA, bitstream_buf_size);

    uint16_t* buf = (uint16_t*)malloc((n_groups + 1) * GROUP_SIZE * sizeof(uint16_t));
    ASSERT_TRUE(buf != NULL);
    uint8_t leftover_signs_num = 0;

    bitstream_reader_t bitstream;
    bitstream_reader_init(&bitstream, bitstream_mem, bitstream_buf_size);

    int32_t precinct_bits_left = 10; // far short of the true 262144*4-bit cost
    SvtJxsErrorType_t ret =
        unpack_data_avx2(&bitstream, buf, width, gclis, GROUP_SIZE, 0, 0, &leftover_signs_num, &precinct_bits_left);

    /* 10 bits cannot possibly cover 1024 groups' worth of GCLI=255 data, so a
     * correct budget computation must reject this stream. */
    EXPECT_EQ(ret, SvtJxsErrorDecoderInvalidBitstream);

    free(gclis);
    free(bitstream_mem);
    free(buf);
}
#endif /* ARCH_X86_64 */

/* unpack_data_single_group (Packing.c, the scalar/C group reader) never got the
 * plane-count bound that bbe0e0f added to the AVX2/AVX512 sequential tail
 * readers. Its caller, unpack_data_c, checks the budget per group before
 * calling it - *precinct_bits_left -= 4 * (bitplanes_size + 1) - but that check
 * only verifies the corrupt stream's *declared* cost fits the remaining
 * budget; it does not bound how many planes a single group can really have.
 * A single group with GCLI corrupted to 254 declares a cost of only
 * 4*(254+1)=1020 bits, comfortably affordable by almost any real precinct's
 * remaining budget, so the check passes and unpack_data_single_group then
 * reads 254 planes with no cap - the same unbounded read bbe0e0f fixed in the
 * two vector siblings, just reached through a per-group budget check that
 * happens to be large enough, instead of a whole-line sum that wraps.
 *
 * The backing buffer here is sized generously so the read itself never runs
 * past real memory regardless of which way this test goes - this is about the
 * wrong bit count, not about re-triggering the over-read directly. */
TEST(unpack_data_c, single_group_plane_read_is_bounded) {
    const uint32_t bitstream_buf_size = 512; // >> worst case (1 sign + 254 planes) nibbles
    uint8_t* bitstream_mem = (uint8_t*)malloc(bitstream_buf_size);
    ASSERT_TRUE(bitstream_mem != NULL);
    memset(bitstream_mem, 0xAA, bitstream_buf_size);

    uint8_t gclis[1] = {254}; // corrupt: far above TRUNCATION_MAX
    const uint8_t gtli = 0;
    uint16_t buf[GROUP_SIZE];
    uint8_t leftover_signs_num = 0;

    bitstream_reader_t bitstream;
    bitstream_reader_init(&bitstream, bitstream_mem, bitstream_buf_size);

    // Comfortably covers this one group's declared cost (4*(254+1)=1020 bits);
    // the point is that the check passes, same as it would for any real precinct.
    int32_t precinct_bits_left = 2000;
    SvtJxsErrorType_t ret =
        unpack_data_c(&bitstream, buf, GROUP_SIZE, gclis, GROUP_SIZE, gtli, 0, &leftover_signs_num, &precinct_bits_left);
    ASSERT_EQ(ret, SvtJxsErrorNone); // the budget check is not the bug; it correctly affords the declared cost

    // The physical read must stay bounded to one sign nibble plus at most
    // TRUNCATION_MAX plane nibbles, matching the bound already applied to the
    // AVX2/AVX512 tail readers - not the full (corrupt) 254 planes.
    const uint64_t bits_used = (uint64_t)bitstream_buf_size * 8 - bitstream_reader_get_left_bits(&bitstream);
    const uint64_t max_expected_bits = 4ULL * (1 + TRUNCATION_MAX);
    EXPECT_LE(bits_used, max_expected_bits) << "bits_used=" << bits_used << " max_expected=" << max_expected_bits;

    free(bitstream_mem);
}

#ifdef ARCH_X86_64
typedef uint32_t (*unary_run_fn)(const uint8_t* mem, uint32_t* bit_pos, uint32_t byte_limit, uint8_t* out, uint32_t count,
                                 int8_t gtli, int32_t* error);

/* Writes the unary codes (values[i] ones and a zero), most significant bit first, after first_bit bits of padding.
 * Returns the length in bits, padding included. */
static uint32_t write_unary_codes(std::vector<uint8_t>& mem, uint32_t first_bit, const std::vector<uint32_t>& values) {
    uint32_t pos = first_bit;
    for (uint32_t v : values) {
        for (uint32_t i = 0; i <= v; i++, pos++) {
            if (i < v) {
                mem[pos >> 3] |= (uint8_t)(0x80 >> (pos & 7));
            }
        }
    }
    return pos;
}

static void check_unary_run(unary_run_fn fn) {
    svt_jxs_test_tool::SVTRandom rnd(0, 255, 7);
    for (int test = 0; test < 2000; test++) {
        const uint32_t count = 1 + rnd.random() % 300;
        /* Mostly short codes, like real GCLIs, with now and then a long one */
        std::vector<uint32_t> values(count);
        for (auto& v : values) {
            v = (rnd.random() % 16) ? rnd.random() % 6 : rnd.random() % 32;
        }
        const uint32_t first_bit = rnd.random() % 8;
        std::vector<uint8_t> mem(count * 4 + 16, 0);
        const uint32_t end_bit = write_unary_codes(mem, first_bit, values);
        const int8_t gtli = (int8_t)(rnd.random() % 8);
        std::vector<uint8_t> out(count, 0xAA);

        uint32_t pos = first_bit;
        int32_t err = 1;
        const uint32_t byte_limit = (end_bit + 7) / 8;
        /* Exactly byte_limit bytes, so that a load past it shows under ASan or valgrind */
        const std::vector<uint8_t> stream(mem.begin(), mem.begin() + byte_limit);
        const uint32_t done = fn(stream.data(), &pos, byte_limit, out.data(), count, gtli, &err);

        ASSERT_EQ(err, 0) << "test " << test;
        ASSERT_LE(done, count) << "test " << test;
        uint32_t expected_pos = first_bit;
        for (uint32_t i = 0; i < done; i++) {
            ASSERT_EQ(out[i], (uint8_t)(gtli + values[i])) << "test " << test << " code " << i;
            expected_pos += values[i] + 1;
        }
        ASSERT_EQ(pos, expected_pos) << "test " << test;
        ASSERT_LE((pos + 7) / 8, byte_limit) << "test " << test;
        if (count >= 16 && end_bit >= first_bit + 128) {
            ASSERT_GT(done, 0u) << "test " << test;
        }
    }

    /* A code longer than thirty-one bits is an error, as for the scalar reader */
    std::vector<uint32_t> values(40, 1);
    values[20] = 40;
    std::vector<uint8_t> mem(64, 0);
    const uint32_t end_bit = write_unary_codes(mem, 3, values);
    const std::vector<uint8_t> stream(mem.begin(), mem.begin() + (end_bit + 7) / 8);
    std::vector<uint8_t> out(values.size());
    uint32_t pos = 3;
    int32_t err = 0;
    fn(stream.data(), &pos, (uint32_t)stream.size(), out.data(), (uint32_t)values.size(), 0, &err);
    ASSERT_EQ(err, 1);
}

TEST(unpack_gclis_unary_run, AVX2) {
    if (!(get_cpu_flags() & CPU_FLAGS_AVX2)) {
        GTEST_SKIP() << "no AVX2";
    }
    check_unary_run(unpack_gclis_unary_run_avx2);
}

TEST(unpack_gclis_unary_run, AVX512_VBMI2) {
    const CPU_FLAGS required = CPU_FLAGS_AVX512F | CPU_FLAGS_AVX512BW | CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT;
    if ((get_cpu_flags() & required) != required || !host_has_avx512_vbmi2()) {
        GTEST_SKIP() << "no AVX-512 with VBMI2, BMI2 and POPCNT";
    }
    check_unary_run(unpack_gclis_unary_run_avx512_vbmi2);
}
#endif /* ARCH_X86_64 */

#ifdef ARCH_X86_64
/* Byte counts around the vector widths of both tiers (16 and 32 bytes per iteration), so the main
 * loop, the scalar or masked remainder and their combinations are all covered. The output is
 * followed by a guard area that must stay untouched. */
static const uint32_t raw_gclis_byte_counts[] = {0, 1, 2, 15, 16, 17, 31, 32, 33, 47, 63, 64, 65, 100, 240, 961};

static void test_unpack_raw_gclis_bytes(void (*fn)(const uint8_t*, uint8_t*, uint32_t)) {
    svt_jxs_test_tool::SVTRandom rnd(0, 255);
    const uint32_t guard = 128;
    for (uint32_t bytes : raw_gclis_byte_counts) {
        std::vector<uint8_t> mem(bytes);
        for (auto& v : mem) {
            v = (uint8_t)rnd.random();
        }
        std::vector<uint8_t> ref(2 * bytes + guard, 0xAA);
        std::vector<uint8_t> tst(2 * bytes + guard, 0xAA);
        unpack_raw_gclis_bytes_c(mem.data(), ref.data(), bytes);
        fn(mem.data(), tst.data(), bytes);
        for (size_t i = 0; i < ref.size(); i++) {
            ASSERT_EQ(ref[i], tst[i]) << "bytes " << bytes << " index " << i;
        }
    }
}

TEST(unpack_raw_gclis_bytes, AVX2) {
    if (!(CPU_FLAGS_AVX2 & get_cpu_flags())) {
        GTEST_SKIP();
    }
    test_unpack_raw_gclis_bytes(unpack_raw_gclis_bytes_avx2);
}

TEST(unpack_raw_gclis_bytes, AVX512) {
    if (!(CPU_FLAGS_AVX512F & get_cpu_flags())) {
        GTEST_SKIP();
    }
    test_unpack_raw_gclis_bytes(unpack_raw_gclis_bytes_avx512);
}
#endif /* ARCH_X86_64 */
