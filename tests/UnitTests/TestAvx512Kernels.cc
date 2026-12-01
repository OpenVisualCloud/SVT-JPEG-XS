/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "gtest/gtest.h"
#include "random.h"
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "BitstreamWriter.h"
#include "Codestream.h"
#include "Definitions.h"
#include "Dequant.h"
#include "Dwt.h"
#include "EncDec.h"
#include "GcStageProcess.h"
#include "Idwt.h"
#include "Mct.h"
#include "MctEnc.h"
#include "NltDec.h"
#include "NltEnc.h"
#include "PackPrecinct.h"
#include "Packing.h"
#include "Precinct.h"
#include "RateControl.h"
#include "SvtUtility.h"

#ifdef ARCH_X86_64
#include "Dequant_avx512.h"
#include "Enc_avx512.h"
#include "Mct_avx512.h"
#include "NltDec_avx512.h"
#include "Pack_avx512.h"
#include "UnPack_avx512.h"
#include "idwt-avx512.h"
#endif /* ARCH_X86_64 */

/* Portable C reference tests (run on all architectures including AArch64). */

TEST(rc_lut_derive_c, matches_direct_formula) {
    svt_jxs_test_tool::SVTRandom rnd(0, 500);
    for (int iter = 0; iter < 50; ++iter) {
        uint16_t orig_gc[TRUNCATION_MAX + 1];
        uint16_t orig_sig[TRUNCATION_MAX + 1];
        uint16_t gc_hist[TRUNCATION_MAX + 1];
        uint16_t sig_hist[TRUNCATION_MAX + 1];
        uint32_t no_sign[TRUNCATION_MAX + 1];
        uint32_t sign[TRUNCATION_MAX + 1];

        for (uint32_t i = 0; i <= TRUNCATION_MAX; ++i) {
            orig_gc[i] = gc_hist[i] = static_cast<uint16_t>(rnd.random());
            orig_sig[i] = sig_hist[i] = static_cast<uint16_t>(rnd.random() & 0xFF);
        }

        rc_lut_derive_c(gc_hist, no_sign, sign, sig_hist);

        uint32_t gc_pref = 0;
        uint32_t sig_pref = 0;
        for (uint32_t g = 0; g <= TRUNCATION_MAX; ++g) {
            gc_pref += orig_gc[g];
            sig_pref += orig_sig[g];
            EXPECT_EQ(gc_hist[g], static_cast<uint16_t>(gc_pref));
            EXPECT_EQ(sig_hist[g], static_cast<uint16_t>(sig_pref));

            uint32_t exp_nosign = 0;
            uint32_t exp_sign = 0;
            for (uint32_t j = g + 1; j <= TRUNCATION_MAX; ++j) {
                exp_nosign += (j - g + 1) * orig_gc[j];
                exp_sign += (j - g) * orig_gc[j];
            }
            EXPECT_EQ(no_sign[g], exp_nosign);
            EXPECT_EQ(sign[g], exp_sign);
        }
    }
}

TEST(idwt_vertical_line_output_c, matches_separate_idwt_and_scaling) {
    svt_jxs_test_tool::SVTRandom rnd(-600000, 600000);
    const uint32_t widths[] = {2, 3, 15, 16, 17, 31, 32, 33, 64, 67};
    const uint32_t bw = 20;

    for (uint32_t w : widths) {
        std::vector<int32_t> lf(w), hf0(w), hf1(w), out0(w);
        for (uint32_t i = 0; i < w; ++i) {
            lf[i] = rnd.random();
            hf0[i] = rnd.random();
            hf1[i] = rnd.random();
            out0[i] = rnd.random();
        }

        /* Reference separate vertical IDWT + linear output scaling. */
        std::vector<int32_t> ref_out1(w), ref_out2(w), dummy3(w);
        int32_t* ref_ptrs[4] = {out0.data(), ref_out1.data(), ref_out2.data(), dummy3.data()};
        idwt_vertical_line_c(lf.data(), hf0.data(), hf1.data(), ref_ptrs, w, 0, 0, 16);

        /* 8-bit */
        std::vector<uint8_t> ref_odd8(w), ref_even8(w), tst_odd8(w), tst_even8(w);
        std::vector<int32_t> tst_out2(w);
        linear_output_scaling_8bit_line_c(ref_out1.data(), bw, 8, ref_odd8.data(), w);
        linear_output_scaling_8bit_line_c(ref_out2.data(), bw, 8, ref_even8.data(), w);
        idwt_vertical_line_output_8bit_c(
            lf.data(), hf0.data(), hf1.data(), out0.data(), tst_out2.data(), tst_odd8.data(), tst_even8.data(), w, bw, 8);
        EXPECT_EQ(tst_out2, ref_out2);
        EXPECT_EQ(tst_odd8, ref_odd8);
        EXPECT_EQ(tst_even8, ref_even8);

        /* 16-bit (10-bit and 12-bit, LSB and MSB aligned) */
        for (uint32_t depth : {10u, 12u}) {
            for (uint8_t msb : {uint8_t(0), uint8_t(1)}) {
                std::vector<uint16_t> ref_odd16(w), ref_even16(w), tst_odd16(w), tst_even16(w);
                if (msb) {
                    linear_output_scaling_16bit_line_msb_c(ref_out1.data(), bw, depth, ref_odd16.data(), w);
                    linear_output_scaling_16bit_line_msb_c(ref_out2.data(), bw, depth, ref_even16.data(), w);
                }
                else {
                    linear_output_scaling_16bit_line_c(ref_out1.data(), bw, depth, ref_odd16.data(), w);
                    linear_output_scaling_16bit_line_c(ref_out2.data(), bw, depth, ref_even16.data(), w);
                }
                idwt_vertical_line_output_16bit_c(lf.data(),
                                                  hf0.data(),
                                                  hf1.data(),
                                                  out0.data(),
                                                  tst_out2.data(),
                                                  tst_odd16.data(),
                                                  tst_even16.data(),
                                                  w,
                                                  bw,
                                                  depth,
                                                  msb);
                EXPECT_EQ(tst_out2, ref_out2);
                EXPECT_EQ(tst_odd16, ref_odd16);
                EXPECT_EQ(tst_even16, ref_even16);
            }
        }
    }
}

TEST(inverse_rct_output_c, matches_separate_rct_and_scaling) {
    svt_jxs_test_tool::SVTRandom rnd(-600000, 600000);
    const uint32_t widths[] = {1, 7, 15, 16, 17, 32, 33, 65};
    const uint32_t bw = 20;

    for (uint32_t w : widths) {
        std::vector<int32_t> c0(w), c1(w), c2(w);
        for (uint32_t i = 0; i < w; ++i) {
            c0[i] = rnd.random();
            c1[i] = rnd.random();
            c2[i] = rnd.random();
        }
        std::vector<int32_t> r0 = c0, r1 = c1, r2 = c2;
        int32_t* comps[MAX_COMPONENTS_NUM] = {r0.data(), r1.data(), r2.data(), nullptr};
        inverse_rct_c(comps, static_cast<int32_t>(w), 1);

        std::vector<uint8_t> ro0(w), ro1(w), ro2(w), to0(w), to1(w), to2(w);
        linear_output_scaling_8bit_line_c(r0.data(), bw, 8, ro0.data(), w);
        linear_output_scaling_8bit_line_c(r1.data(), bw, 8, ro1.data(), w);
        linear_output_scaling_8bit_line_c(r2.data(), bw, 8, ro2.data(), w);
        inverse_rct_output_8bit_line_c(c0.data(), c1.data(), c2.data(), bw, 8, to0.data(), to1.data(), to2.data(), w);
        EXPECT_EQ(to0, ro0);
        EXPECT_EQ(to1, ro1);
        EXPECT_EQ(to2, ro2);

        for (uint32_t depth : {10u, 12u}) {
            for (uint8_t msb : {uint8_t(0), uint8_t(1)}) {
                std::vector<uint16_t> ro16_0(w), ro16_1(w), ro16_2(w), to16_0(w), to16_1(w), to16_2(w);
                if (msb) {
                    linear_output_scaling_16bit_line_msb_c(r0.data(), bw, depth, ro16_0.data(), w);
                    linear_output_scaling_16bit_line_msb_c(r1.data(), bw, depth, ro16_1.data(), w);
                    linear_output_scaling_16bit_line_msb_c(r2.data(), bw, depth, ro16_2.data(), w);
                }
                else {
                    linear_output_scaling_16bit_line_c(r0.data(), bw, depth, ro16_0.data(), w);
                    linear_output_scaling_16bit_line_c(r1.data(), bw, depth, ro16_1.data(), w);
                    linear_output_scaling_16bit_line_c(r2.data(), bw, depth, ro16_2.data(), w);
                }
                inverse_rct_output_16bit_line_c(
                    c0.data(), c1.data(), c2.data(), bw, depth, to16_0.data(), to16_1.data(), to16_2.data(), w, msb);
                EXPECT_EQ(to16_0, ro16_0);
                EXPECT_EQ(to16_1, ro16_1);
                EXPECT_EQ(to16_2, ro16_2);
            }
        }
    }
}

#ifdef ARCH_X86_64

static bool has_avx512_bmi2() {
    const CPU_FLAGS req = CPU_FLAGS_AVX512F | CPU_FLAGS_AVX512BW | CPU_FLAGS_AVX512DQ | CPU_FLAGS_AVX512VL |
                          CPU_FLAGS_AVX512CD | CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT;
    return (get_cpu_flags() & req) == req;
}

TEST(avx512_kernels, dequant_inv_sign) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd16(0, 0xFFFF);
    svt_jxs_test_tool::SVTRandom rnd_gcli(0, TRUNCATION_MAX);
    const uint32_t widths[] = {1, 3, 4, 15, 31, 32, 33, 63, 64, 65, 96, 129};
    const uint32_t guard = 16;

    for (QUANT_TYPE qtype : {QUANT_TYPE_DEADZONE, QUANT_TYPE_UNIFORM}) {
        for (uint8_t gtli = 0; gtli <= TRUNCATION_MAX; ++gtli) {
            for (uint32_t w : widths) {
                const uint32_t g_cnt = (w + GROUP_SIZE - 1) / GROUP_SIZE;
                std::vector<uint8_t> gclis(g_cnt);
                for (uint32_t g = 0; g < g_cnt; ++g) {
                    gclis[g] = static_cast<uint8_t>(rnd_gcli.random());
                }
                std::vector<uint16_t> ref(w + guard, 0xBEEF);
                std::vector<uint16_t> tst(w + guard, 0xBEEF);
                for (uint32_t i = 0; i < w; ++i) {
                    /* Match valid unpacked representation: mag < (1 << gcli) and lower gtli bits cleared. */
                    const uint8_t g = gclis[i / GROUP_SIZE];
                    uint16_t v = 0;
                    if (g > gtli) {
                        const uint16_t hi_mask = static_cast<uint16_t>((1u << g) - 1u);
                        const uint16_t lo_mask = static_cast<uint16_t>(~((1u << gtli) - 1u));
                        const uint16_t raw = static_cast<uint16_t>(rnd16.random());
                        const uint16_t mag = static_cast<uint16_t>(raw & hi_mask & lo_mask);
                        if (mag != 0) {
                            v = static_cast<uint16_t>((raw & BITSTREAM_MASK_SIGN) | mag);
                        }
                    }
                    ref[i] = tst[i] = v;
                }
                dequant_c(ref.data(), w, gclis.data(), GROUP_SIZE, gtli, qtype);
                inv_sign_c(ref.data(), w);
                dequant_inv_sign_avx512(tst.data(), w, gclis.data(), GROUP_SIZE, gtli, qtype);
                ASSERT_EQ(tst, ref) << "qtype=" << qtype << " gtli=" << (int)gtli << " w=" << w;
            }
        }
    }
}

TEST(avx512_kernels, inv_sign) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd16(0, 0xFFFF);
    const uint32_t widths[] = {0, 1, 15, 31, 32, 33, 63, 64, 65, 129};
    const uint32_t guard = 16;

    for (uint32_t w : widths) {
        std::vector<uint16_t> ref(w + guard, 0xCAFE);
        std::vector<uint16_t> tst(w + guard, 0xCAFE);
        for (uint32_t i = 0; i < w; ++i) {
            uint16_t v = static_cast<uint16_t>(rnd16.random());
            if (i == 0) {
                v = 0;
            }
            else if (i == 1) {
                v = BITSTREAM_MASK_SIGN;
            }
            ref[i] = tst[i] = v;
        }
        inv_sign_c(ref.data(), w);
        inv_sign_avx512(tst.data(), w);
        ASSERT_EQ(tst, ref) << "w=" << w;
    }
}

TEST(avx512_kernels, gc_precinct_sigflags_max) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, TRUNCATION_MAX);
    const uint32_t widths[] = {1, 7, 8, 9, 31, 63, 64, 65, 127, 128, 129, 193};
    const uint32_t guard = 16;

    for (uint32_t w : widths) {
        std::vector<uint8_t> gcli(w);
        for (uint32_t i = 0; i < w; ++i) {
            gcli[i] = static_cast<uint8_t>(rnd.random());
        }
        const uint32_t sig_w = (w + SIGNIFICANCE_GROUP_SIZE - 1) / SIGNIFICANCE_GROUP_SIZE;
        std::vector<uint8_t> ref(sig_w + guard, 0xA5);
        std::vector<uint8_t> tst(sig_w + guard, 0xA5);
        gc_precinct_sigflags_max_c(ref.data(), gcli.data(), SIGNIFICANCE_GROUP_SIZE, w);
        gc_precinct_sigflags_max_avx512(tst.data(), gcli.data(), SIGNIFICANCE_GROUP_SIZE, w);
        ASSERT_EQ(tst, ref) << "w=" << w;
    }
}

TEST(avx512_kernels, forward_rct_line) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-500000, 500000);
    const uint32_t widths[] = {1, 7, 15, 16, 17, 31, 32, 33, 64, 65};
    const uint32_t guard = 8;

    for (uint32_t w : widths) {
        std::vector<int32_t> r0(w + guard, 0x1234567), r1(w + guard, 0x1234567), r2(w + guard, 0x1234567);
        for (uint32_t i = 0; i < w; ++i) {
            r0[i] = rnd.random();
            r1[i] = rnd.random();
            r2[i] = rnd.random();
        }
        std::vector<int32_t> t0 = r0, t1 = r1, t2 = r2;
        forward_rct_line(r0.data(), r1.data(), r2.data(), w);
        forward_rct_line_avx512(t0.data(), t1.data(), t2.data(), w);
        ASSERT_EQ(t0, r0) << "w=" << w;
        ASSERT_EQ(t1, r1) << "w=" << w;
        ASSERT_EQ(t2, r2) << "w=" << w;
    }
}

TEST(avx512_kernels, gc_lossless_stats_gtli0) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, TRUNCATION_MAX);
    const uint32_t widths[] = {0, 1, 7, 15, 63, 64, 65, 128, 193};

    for (uint32_t w : widths) {
        std::vector<uint8_t> data(w);
        for (uint32_t i = 0; i < w; ++i) {
            data[i] = static_cast<uint8_t>((i % 3 == 0) ? 0 : rnd.random());
        }
        uint32_t ref_sum = 0, tst_sum = 0;
        uint16_t ref_zero = 0, tst_zero = 0;
        gc_lossless_stats_gtli0_c(data.data(), w, &ref_sum, &ref_zero);
        gc_lossless_stats_gtli0_avx512(data.data(), w, &tst_sum, &tst_zero);
        ASSERT_EQ(tst_sum, ref_sum) << "w=" << w;
        ASSERT_EQ(tst_zero, ref_zero) << "w=" << w;
    }
}

TEST(avx512_kernels, rc_lut_derive) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, 500);
    for (int mode = 0; mode < 4; ++mode) {
        const bool with_sign = (mode & 1) != 0;
        const bool with_sig = (mode & 2) != 0;
        for (int iter = 0; iter < 20; ++iter) {
            uint16_t gc_ref[TRUNCATION_MAX + 1], gc_tst[TRUNCATION_MAX + 1];
            uint16_t sig_ref[TRUNCATION_MAX + 1], sig_tst[TRUNCATION_MAX + 1];
            uint32_t ns_ref[TRUNCATION_MAX + 1], ns_tst[TRUNCATION_MAX + 1];
            uint32_t s_ref[TRUNCATION_MAX + 1], s_tst[TRUNCATION_MAX + 1];
            for (uint32_t i = 0; i <= TRUNCATION_MAX; ++i) {
                gc_ref[i] = gc_tst[i] = static_cast<uint16_t>(rnd.random());
                sig_ref[i] = sig_tst[i] = static_cast<uint16_t>(rnd.random() & 0xFF);
                ns_ref[i] = ns_tst[i] = 0xDEADBEEF;
                s_ref[i] = s_tst[i] = 0xDEADBEEF;
            }
            rc_lut_derive_c(gc_ref, ns_ref, with_sign ? s_ref : nullptr, with_sig ? sig_ref : nullptr);
            rc_lut_derive_avx512(gc_tst, ns_tst, with_sign ? s_tst : nullptr, with_sig ? sig_tst : nullptr);
            ASSERT_EQ(std::memcmp(gc_tst, gc_ref, sizeof(gc_ref)), 0);
            ASSERT_EQ(std::memcmp(ns_tst, ns_ref, sizeof(ns_ref)), 0);
            ASSERT_EQ(std::memcmp(s_tst, s_ref, sizeof(s_ref)), 0);
            ASSERT_EQ(std::memcmp(sig_tst, sig_ref, sizeof(sig_ref)), 0);
        }
    }
}

TEST(avx512_kernels, inverse_rct_output_8bit_and_16bit) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-800000, 800000);
    const uint32_t widths[] = {1, 7, 15, 16, 17, 31, 32, 33, 64, 65};
    const uint32_t guard = 16;
    const uint32_t bw = 20;

    for (uint32_t w : widths) {
        std::vector<int32_t> c0(w), c1(w), c2(w);
        for (uint32_t i = 0; i < w; ++i) {
            c0[i] = rnd.random();
            c1[i] = rnd.random();
            c2[i] = rnd.random();
        }
        std::vector<uint8_t> r0(w + guard, 0x5A), r1(w + guard, 0x5A), r2(w + guard, 0x5A);
        std::vector<uint8_t> t0(w + guard, 0x5A), t1(w + guard, 0x5A), t2(w + guard, 0x5A);
        inverse_rct_output_8bit_line_c(c0.data(), c1.data(), c2.data(), bw, 8, r0.data(), r1.data(), r2.data(), w);
        inverse_rct_output_8bit_line_avx512(c0.data(), c1.data(), c2.data(), bw, 8, t0.data(), t1.data(), t2.data(), w);
        ASSERT_EQ(t0, r0) << "w=" << w;
        ASSERT_EQ(t1, r1) << "w=" << w;
        ASSERT_EQ(t2, r2) << "w=" << w;

        for (uint32_t depth : {10u, 12u}) {
            for (uint8_t msb : {uint8_t(0), uint8_t(1)}) {
                std::vector<uint16_t> r16_0(w + guard, 0x5A5A), r16_1(w + guard, 0x5A5A), r16_2(w + guard, 0x5A5A);
                std::vector<uint16_t> t16_0(w + guard, 0x5A5A), t16_1(w + guard, 0x5A5A), t16_2(w + guard, 0x5A5A);
                inverse_rct_output_16bit_line_c(
                    c0.data(), c1.data(), c2.data(), bw, depth, r16_0.data(), r16_1.data(), r16_2.data(), w, msb);
                inverse_rct_output_16bit_line_avx512(
                    c0.data(), c1.data(), c2.data(), bw, depth, t16_0.data(), t16_1.data(), t16_2.data(), w, msb);
                ASSERT_EQ(t16_0, r16_0) << "w=" << w << " depth=" << depth << " msb=" << (int)msb;
                ASSERT_EQ(t16_1, r16_1) << "w=" << w << " depth=" << depth << " msb=" << (int)msb;
                ASSERT_EQ(t16_2, r16_2) << "w=" << w << " depth=" << depth << " msb=" << (int)msb;
            }
        }
    }
}

static void expect_bitstream_eq(bitstream_writer_t& tst, bitstream_writer_t& ref) {
    const uint32_t used_tst = bitstream_writer_get_used_bits(&tst);
    const uint32_t used_ref = bitstream_writer_get_used_bits(&ref);
    ASSERT_EQ(used_tst, used_ref);
    ASSERT_EQ(tst.offset, ref.offset);
    ASSERT_EQ(tst.bits_used, ref.bits_used);
    const uint32_t full_bytes = used_ref >> 3;
    const uint32_t rem_bits = used_ref & 7u;
    if (full_bytes > 0) {
        ASSERT_EQ(0, memcmp(tst.mem, ref.mem, full_bytes));
    }
    if (rem_bits > 0) {
        const uint8_t mask = static_cast<uint8_t>(0xFFu << (8u - rem_bits));
        ASSERT_EQ(tst.mem[full_bytes] & mask, ref.mem[full_bytes] & mask);
    }
}

TEST(avx512_kernels, pack_significance) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, TRUNCATION_MAX);
    const uint32_t widths[] = {1, 7, 8, 9, 31, 32, 33, 63, 64, 65, 131};

    for (uint32_t w : widths) {
        std::vector<uint8_t> sig_max(w);
        for (uint32_t i = 0; i < w; ++i) {
            sig_max[i] = static_cast<uint8_t>(rnd.random());
        }
        for (uint8_t gtli : {uint8_t(0), uint8_t(4), uint8_t(15)}) {
            for (uint32_t pre_bits : {0u, 3u, 7u}) {
                for (bool tight_buf : {false, true}) {
                    const size_t buf_sz = tight_buf ? ((w + 7) / 8 + 2) : 256;
                    std::vector<uint8_t> ref_buf(buf_sz, 0), tst_buf(buf_sz, 0);
                    bitstream_writer_t bw_ref, bw_tst;
                    bitstream_writer_init(&bw_ref, ref_buf.data(), buf_sz);
                    bitstream_writer_init(&bw_tst, tst_buf.data(), buf_sz);
                    if (pre_bits) {
                        write_N_bits(&bw_ref, 0x5, pre_bits);
                        write_N_bits(&bw_tst, 0x5, pre_bits);
                    }
                    pack_significance_c(&bw_ref, gtli, sig_max.data(), w);
                    pack_significance_avx512(&bw_tst, gtli, sig_max.data(), w);
                    SCOPED_TRACE("w=" + std::to_string(w) + " gtli=" + std::to_string(gtli) +
                                 " tight=" + std::to_string(tight_buf));
                    expect_bitstream_eq(bw_tst, bw_ref);
                }
            }
        }
    }
}

TEST(avx512_kernels, pack_bitplane_count_significance_and_nosig) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, TRUNCATION_MAX);
    const uint32_t widths[] = {1, 7, 8, 9, 31, 32, 33, 64, 71, 131, 256, 263, 512, 523};

    for (uint32_t w : widths) {
        const uint32_t sig_w = (w + SIGNIFICANCE_GROUP_SIZE - 1) / SIGNIFICANCE_GROUP_SIZE;
        std::vector<uint8_t> bp(w);
        std::vector<uint8_t> sig_max(sig_w, 0);

        for (int pattern = 0; pattern < 3; ++pattern) {
            for (uint32_t i = 0; i < w; ++i) {
                if (pattern == 0) {
                    bp[i] = 0; /* all-zero fast path */
                }
                else if (pattern == 1) {
                    bp[i] = TRUNCATION_MAX; /* >56-bit group overflow fallback */
                }
                else {
                    bp[i] = static_cast<uint8_t>(rnd.random());
                }
            }
            gc_precinct_sigflags_max_c(sig_max.data(), bp.data(), SIGNIFICANCE_GROUP_SIZE, w);

            for (int8_t gtli : {int8_t(0), int8_t(3), int8_t(12)}) {
                for (bool tight_buf : {false, true}) {
                    const size_t buf_sz = tight_buf ? (w * 2 + 4) : (w * 4 + 64);
                    std::vector<uint8_t> ref_buf(buf_sz, 0), tst_buf(buf_sz, 0);
                    bitstream_writer_t bw_ref, bw_tst;

                    /* No significance */
                    bitstream_writer_init(&bw_ref, ref_buf.data(), buf_sz);
                    bitstream_writer_init(&bw_tst, tst_buf.data(), buf_sz);
                    write_N_bits(&bw_ref, 0x3, 3);
                    write_N_bits(&bw_tst, 0x3, 3);
                    pack_bitplane_count_no_significance_c(&bw_ref, bp.data(), w, gtli);
                    pack_bitplane_count_no_significance_avx512(&bw_tst, bp.data(), w, gtli);
                    {
                        SCOPED_TRACE("nosig w=" + std::to_string(w) + " pat=" + std::to_string(pattern) +
                                     " gtli=" + std::to_string(gtli));
                        expect_bitstream_eq(bw_tst, bw_ref);
                    }

                    /* With significance */
                    std::fill(ref_buf.begin(), ref_buf.end(), 0);
                    std::fill(tst_buf.begin(), tst_buf.end(), 0);
                    bitstream_writer_init(&bw_ref, ref_buf.data(), buf_sz);
                    bitstream_writer_init(&bw_tst, tst_buf.data(), buf_sz);
                    write_N_bits(&bw_ref, 0x5, 5);
                    write_N_bits(&bw_tst, 0x5, 5);
                    pack_bitplane_count_significance_c(&bw_ref, bp.data(), w, gtli, sig_max.data(), SIGNIFICANCE_GROUP_SIZE);
                    pack_bitplane_count_significance_avx512(&bw_tst, bp.data(), w, gtli, sig_max.data(), SIGNIFICANCE_GROUP_SIZE);
                    {
                        SCOPED_TRACE("sig w=" + std::to_string(w) + " pat=" + std::to_string(pattern) +
                                     " gtli=" + std::to_string(gtli));
                        expect_bitstream_eq(bw_tst, bw_ref);
                    }
                }
            }
        }
    }
}

TEST(avx512_kernels, unpack_gclis_sig_scatter) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, TRUNCATION_MAX);
    const uint32_t group_nums[] = {1, 2, 7, 8, 9, 15, 16, 17, 33};
    const uint32_t guard = 16;

    for (uint32_t gnum : group_nums) {
        const uint32_t total_bytes = gnum * SIGNIFICANCE_GROUP_SIZE;
        for (int pat = 0; pat < 3; ++pat) {
            std::vector<uint8_t> sigs(gnum);
            uint32_t active_groups = 0;
            for (uint32_t g = 0; g < gnum; ++g) {
                if (pat == 0) {
                    sigs[g] = 0; /* all active */
                }
                else if (pat == 1) {
                    sigs[g] = 1; /* none active */
                }
                else {
                    sigs[g] = static_cast<uint8_t>(rnd.random() & 1);
                }
                if (sigs[g] == 0) {
                    ++active_groups;
                }
            }
            const uint32_t src_bytes = active_groups * SIGNIFICANCE_GROUP_SIZE;
            for (uint8_t gtli : {uint8_t(0), uint8_t(5), uint8_t(15)}) {
                /* The GCLIs of a line start at any byte: also at an offset that is not a multiple of 8 */
                for (uint32_t offset : {0u, 1u, 3u}) {
                    std::vector<uint8_t> ref(offset + total_bytes + guard, 0xCC);
                    std::vector<uint8_t> tst(offset + total_bytes + guard, 0xCC);
                    for (uint32_t i = 0; i < src_bytes; ++i) {
                        ref[offset + i] = tst[offset + i] = static_cast<uint8_t>(rnd.random());
                    }
                    unpack_gclis_sig_scatter_c(ref.data() + offset, sigs.data(), gnum, src_bytes, gtli);
                    unpack_gclis_sig_scatter_avx512(tst.data() + offset, sigs.data(), gnum, src_bytes, gtli);
                    ASSERT_EQ(tst, ref) << "gnum=" << gnum << " pat=" << pat << " gtli=" << (int)gtli << " offset=" << offset;
                }
            }
        }
    }
}

TEST(avx512_kernels, idwt_vertical_line_output_8bit_and_16bit) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-700000, 700000);
    const uint32_t widths[] = {2, 3, 15, 16, 17, 31, 32, 33, 64, 67};
    const uint32_t guard = 16;
    const uint32_t bw = 20;

    for (uint32_t w : widths) {
        std::vector<int32_t> lf(w), hf0(w), hf1(w), out0(w);
        for (uint32_t i = 0; i < w; ++i) {
            lf[i] = rnd.random();
            hf0[i] = rnd.random();
            hf1[i] = rnd.random();
            out0[i] = rnd.random();
        }
        std::vector<int32_t> r_out2(w + guard, 0x13579), t_out2(w + guard, 0x13579);
        std::vector<uint8_t> r_odd8(w + guard, 0x5A), r_even8(w + guard, 0x5A);
        std::vector<uint8_t> t_odd8(w + guard, 0x5A), t_even8(w + guard, 0x5A);

        idwt_vertical_line_output_8bit_c(
            lf.data(), hf0.data(), hf1.data(), out0.data(), r_out2.data(), r_odd8.data(), r_even8.data(), w, bw, 8);
        idwt_vertical_line_output_8bit_avx512(
            lf.data(), hf0.data(), hf1.data(), out0.data(), t_out2.data(), t_odd8.data(), t_even8.data(), w, bw, 8);
        ASSERT_EQ(t_out2, r_out2) << "8bit w=" << w;
        ASSERT_EQ(t_odd8, r_odd8) << "8bit w=" << w;
        ASSERT_EQ(t_even8, r_even8) << "8bit w=" << w;

        for (uint32_t depth : {10u, 12u}) {
            for (uint8_t msb : {uint8_t(0), uint8_t(1)}) {
                std::fill(r_out2.begin(), r_out2.end(), 0x13579);
                std::fill(t_out2.begin(), t_out2.end(), 0x13579);
                std::vector<uint16_t> r_odd16(w + guard, 0xA5A5), r_even16(w + guard, 0xA5A5);
                std::vector<uint16_t> t_odd16(w + guard, 0xA5A5), t_even16(w + guard, 0xA5A5);

                idwt_vertical_line_output_16bit_c(lf.data(),
                                                  hf0.data(),
                                                  hf1.data(),
                                                  out0.data(),
                                                  r_out2.data(),
                                                  r_odd16.data(),
                                                  r_even16.data(),
                                                  w,
                                                  bw,
                                                  depth,
                                                  msb);
                idwt_vertical_line_output_16bit_avx512(lf.data(),
                                                       hf0.data(),
                                                       hf1.data(),
                                                       out0.data(),
                                                       t_out2.data(),
                                                       t_odd16.data(),
                                                       t_even16.data(),
                                                       w,
                                                       bw,
                                                       depth,
                                                       msb);
                ASSERT_EQ(t_out2, r_out2) << "16bit w=" << w << " depth=" << depth << " msb=" << (int)msb;
                ASSERT_EQ(t_odd16, r_odd16) << "16bit w=" << w << " depth=" << depth << " msb=" << (int)msb;
                ASSERT_EQ(t_even16, r_even16) << "16bit w=" << w << " depth=" << depth << " msb=" << (int)msb;
            }
        }
    }
}

TEST(avx512_kernels, idwt_vertical_line_rct_output_8bit_and_16bit) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-600000, 600000);
    const uint32_t widths[] = {2, 3, 15, 16, 17, 31, 32, 33, 64, 67};
    const uint32_t guard = 16;
    const uint32_t bw = 20;

    for (uint32_t w : widths) {
        std::vector<int32_t> lf[3], hf0[3], hf1[3], out0[3];
        std::vector<int32_t> ref_out1[3], ref_out2[3], dummy3[3], tst_out2[3];
        for (int c = 0; c < 3; ++c) {
            lf[c].resize(w);
            hf0[c].resize(w);
            hf1[c].resize(w);
            out0[c].resize(w);
            for (uint32_t i = 0; i < w; ++i) {
                lf[c][i] = rnd.random();
                hf0[c][i] = rnd.random();
                hf1[c][i] = rnd.random();
                out0[c][i] = rnd.random();
            }
            ref_out1[c].assign(w, 0);
            ref_out2[c].assign(w + guard, 0x13579);
            dummy3[c].assign(w, 0);
            tst_out2[c].assign(w + guard, 0x13579);
            int32_t* ptrs[4] = {out0[c].data(), ref_out1[c].data(), ref_out2[c].data(), dummy3[c].data()};
            idwt_vertical_line_c(lf[c].data(), hf0[c].data(), hf1[c].data(), ptrs, w, 0, 0, 16);
        }

        const int32_t* p_lf[3] = {lf[0].data(), lf[1].data(), lf[2].data()};
        const int32_t* p_hf0[3] = {hf0[0].data(), hf0[1].data(), hf0[2].data()};
        const int32_t* p_hf1[3] = {hf1[0].data(), hf1[1].data(), hf1[2].data()};
        const int32_t* p_out0[3] = {out0[0].data(), out0[1].data(), out0[2].data()};
        int32_t* p_tst_out2[3] = {tst_out2[0].data(), tst_out2[1].data(), tst_out2[2].data()};

        std::vector<uint8_t> ro[3], re[3], to[3], te[3];
        for (int c = 0; c < 3; ++c) {
            ro[c].assign(w + guard, 0x5A);
            re[c].assign(w + guard, 0x5A);
            to[c].assign(w + guard, 0x5A);
            te[c].assign(w + guard, 0x5A);
        }
        inverse_rct_output_8bit_line_c(
            ref_out1[0].data(), ref_out1[1].data(), ref_out1[2].data(), bw, 8, ro[0].data(), ro[1].data(), ro[2].data(), w);
        inverse_rct_output_8bit_line_c(
            ref_out2[0].data(), ref_out2[1].data(), ref_out2[2].data(), bw, 8, re[0].data(), re[1].data(), re[2].data(), w);
        uint8_t* p_to[3] = {to[0].data(), to[1].data(), to[2].data()};
        uint8_t* p_te[3] = {te[0].data(), te[1].data(), te[2].data()};
        idwt_vertical_line_rct_output_8bit_avx512(p_lf, p_hf0, p_hf1, p_out0, p_tst_out2, p_to, p_te, w, bw, 8);
        for (int c = 0; c < 3; ++c) {
            ASSERT_EQ(tst_out2[c], ref_out2[c]) << "8bit out2 c=" << c << " w=" << w;
            ASSERT_EQ(to[c], ro[c]) << "8bit odd c=" << c << " w=" << w;
            ASSERT_EQ(te[c], re[c]) << "8bit even c=" << c << " w=" << w;
        }

        for (uint32_t depth : {10u, 12u}) {
            for (uint8_t msb : {uint8_t(0), uint8_t(1)}) {
                std::vector<uint16_t> ro16[3], re16[3], to16[3], te16[3];
                for (int c = 0; c < 3; ++c) {
                    tst_out2[c].assign(w + guard, 0x13579);
                    ro16[c].assign(w + guard, 0xA5A5);
                    re16[c].assign(w + guard, 0xA5A5);
                    to16[c].assign(w + guard, 0xA5A5);
                    te16[c].assign(w + guard, 0xA5A5);
                }
                inverse_rct_output_16bit_line_c(ref_out1[0].data(),
                                                ref_out1[1].data(),
                                                ref_out1[2].data(),
                                                bw,
                                                depth,
                                                ro16[0].data(),
                                                ro16[1].data(),
                                                ro16[2].data(),
                                                w,
                                                msb);
                inverse_rct_output_16bit_line_c(ref_out2[0].data(),
                                                ref_out2[1].data(),
                                                ref_out2[2].data(),
                                                bw,
                                                depth,
                                                re16[0].data(),
                                                re16[1].data(),
                                                re16[2].data(),
                                                w,
                                                msb);
                uint16_t* p_to16[3] = {to16[0].data(), to16[1].data(), to16[2].data()};
                uint16_t* p_te16[3] = {te16[0].data(), te16[1].data(), te16[2].data()};
                idwt_vertical_line_rct_output_16bit_avx512(
                    p_lf, p_hf0, p_hf1, p_out0, p_tst_out2, p_to16, p_te16, w, bw, depth, msb);
                for (int c = 0; c < 3; ++c) {
                    ASSERT_EQ(tst_out2[c], ref_out2[c]) << "16bit out2 c=" << c << " w=" << w;
                    ASSERT_EQ(to16[c], ro16[c]) << "16bit odd c=" << c << " w=" << w << " depth=" << depth << " msb=" << (int)msb;
                    ASSERT_EQ(te16[c], re16[c]) << "16bit even c=" << c << " w=" << w << " depth=" << depth << " msb=" << (int)msb;
                }
            }
        }
    }
}

TEST(avx512_kernels, transform_vertical_loop_input_and_rct_8bit) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, 0xFFFF);
    const uint32_t widths[] = {1, 2, 15, 16, 17, 31, 32, 33, 64, 67};
    const uint32_t guard = 16;
    const uint32_t bw = 20;

    for (uint32_t w : widths) {
        std::vector<int32_t> hf_prev(w);
        for (uint32_t i = 0; i < w; ++i) {
            hf_prev[i] = static_cast<int32_t>(rnd.random()) - 32768;
        }

        /* 8-bit fused V2 vertical DWT + input scaling & RCT */
        {
            const uint8_t shift = (uint8_t)(bw - 8);
            const int32_t offset = -(1 << (bw - 1));
            std::vector<uint8_t> l0(w), l1(w), l2(w);
            for (uint32_t i = 0; i < w; ++i) {
                l0[i] = static_cast<uint8_t>(rnd.random() & 0xFF);
                l1[i] = static_cast<uint8_t>(rnd.random() & 0xFF);
                l2[i] = static_cast<uint8_t>(rnd.random() & 0xFF);
            }
            std::vector<int32_t> s0(w), s1(w), s2(w);
            linear_input_scaling_line_8bit_c(l0.data(), s0.data(), w, shift, offset);
            linear_input_scaling_line_8bit_c(l1.data(), s1.data(), w, shift, offset);
            linear_input_scaling_line_8bit_c(l2.data(), s2.data(), w, shift, offset);
            std::vector<int32_t> r_lf(w + guard, 0x112233), r_hf(w + guard, 0x445566);
            std::vector<int32_t> t_lf(w + guard, 0x112233), t_hf(w + guard, 0x445566);
            transform_vertical_loop_lf_hf_hf_line_x_c(w, r_lf.data(), r_hf.data(), hf_prev.data(), s0.data(), s1.data(), s2.data());
            transform_vertical_loop_lf_hf_hf_line_x_input_8bit_avx512(
                w, t_lf.data(), t_hf.data(), hf_prev.data(), l0.data(), l1.data(), l2.data(), shift, offset);
            ASSERT_EQ(t_lf, r_lf) << "8bit avx512 lf w=" << w;
            ASSERT_EQ(t_hf, r_hf) << "8bit avx512 hf w=" << w;

            std::vector<int32_t> r0 = s0, r1 = s1, r2 = s2;
            forward_rct_line(r0.data(), r1.data(), r2.data(), w);
            r0.insert(r0.end(), guard, 0x778899);
            r1.insert(r1.end(), guard, 0x778899);
            r2.insert(r2.end(), guard, 0x778899);
            std::vector<int32_t> rt0(w + guard, 0x778899), rt1(w + guard, 0x778899), rt2(w + guard, 0x778899);
            linear_input_scaling_rct_8bit_avx512(
                l0.data(), l1.data(), l2.data(), rt0.data(), rt1.data(), rt2.data(), w, shift, offset);
            ASSERT_EQ(rt0, r0) << "rct avx512 0 w=" << w;
            ASSERT_EQ(rt1, r1) << "rct avx512 1 w=" << w;
            ASSERT_EQ(rt2, r2) << "rct avx512 2 w=" << w;
        }

        for (uint8_t depth : {uint8_t(10), uint8_t(12)}) {
            const uint8_t shift = (uint8_t)(bw - depth);
            const uint8_t shift_msb = (uint8_t)(bw - 16);
            const int32_t offset = -(1 << (bw - 1));
            std::vector<uint16_t> l0(w), l1(w), l2(w);
            for (uint32_t i = 0; i < w; ++i) {
                l0[i] = static_cast<uint16_t>(rnd.random());
                l1[i] = static_cast<uint16_t>(rnd.random());
                l2[i] = static_cast<uint16_t>(rnd.random());
            }
            std::vector<int32_t> s0(w), s1(w), s2(w);
            linear_input_scaling_line_16bit_c(l0.data(), s0.data(), w, shift, offset, depth);
            linear_input_scaling_line_16bit_c(l1.data(), s1.data(), w, shift, offset, depth);
            linear_input_scaling_line_16bit_c(l2.data(), s2.data(), w, shift, offset, depth);
            std::vector<int32_t> r_lf(w + guard, 0x112233), r_hf(w + guard, 0x445566);
            std::vector<int32_t> t_lf(w + guard, 0x112233), t_hf(w + guard, 0x445566);
            transform_vertical_loop_lf_hf_hf_line_x_c(w, r_lf.data(), r_hf.data(), hf_prev.data(), s0.data(), s1.data(), s2.data());
            transform_vertical_loop_lf_hf_hf_line_x_input_16bit_avx512(
                w, t_lf.data(), t_hf.data(), hf_prev.data(), l0.data(), l1.data(), l2.data(), shift, offset, depth);
            ASSERT_EQ(t_lf, r_lf) << "16bit avx512 lf w=" << w << " depth=" << (int)depth;
            ASSERT_EQ(t_hf, r_hf) << "16bit avx512 hf w=" << w << " depth=" << (int)depth;

            linear_input_scaling_line_16bit_msb_c(l0.data(), s0.data(), w, shift_msb, offset, depth);
            linear_input_scaling_line_16bit_msb_c(l1.data(), s1.data(), w, shift_msb, offset, depth);
            linear_input_scaling_line_16bit_msb_c(l2.data(), s2.data(), w, shift_msb, offset, depth);
            std::fill(r_lf.begin(), r_lf.end(), 0x112233);
            std::fill(r_hf.begin(), r_hf.end(), 0x445566);
            std::fill(t_lf.begin(), t_lf.end(), 0x112233);
            std::fill(t_hf.begin(), t_hf.end(), 0x445566);
            transform_vertical_loop_lf_hf_hf_line_x_c(w, r_lf.data(), r_hf.data(), hf_prev.data(), s0.data(), s1.data(), s2.data());
            transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_avx512(
                w, t_lf.data(), t_hf.data(), hf_prev.data(), l0.data(), l1.data(), l2.data(), shift_msb, offset);
            ASSERT_EQ(t_lf, r_lf) << "16bit_msb avx512 lf w=" << w << " depth=" << (int)depth;
            ASSERT_EQ(t_hf, r_hf) << "16bit_msb avx512 hf w=" << w << " depth=" << (int)depth;
        }
    }
}

#endif /* ARCH_X86_64 */
